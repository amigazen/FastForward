/*
 * SPDX-License-Identifier: GPL-2.0-or-later
 * wma_codec.c - Windows Media Audio v1 / v2 decoder plugin (GPL)
 *
 * Decoder: Rockbox's fixed-point libwma (from ffmpeg's wmadec), see
 * libwma/FASTFORWARD_CHANGES.md. Built with FF_WMA_NO_INT64: every
 * 64-bit product is built from 16x16 partial products, bit-exact with
 * the original int64_t code. WMA Pro, Lossless and Voice are not
 * supported (different codecs).
 *
 * Input: one ASF media object per FFBT_PACKET (asf.demux), i.e. one or
 * more superframes of nBlockAlign bytes. cs_CodecFourCC is the 'WA' +
 * WAVEFORMATEX tag convention (0x57410160 WMAv1, 0x57410161 WMAv2).
 * cs_ExtraData should be the whole WAVEFORMATEX (asf.demux passes it):
 * nAvgBytesPerSec sets the bit rate the decoder derives its band layout
 * from, and the extra bytes carry the coding flags. When only the extra
 * bytes are given (cbSize data), rate/channels come from fb_Audio and
 * the bit rate is estimated from the block size.
 *
 * Output: S16BE, interleaved stereo (mono duplicated), or mono when the
 * engine passes FFT_DecodeMaxChannels = 1. FFT_DecodeMaxRate halves the
 * output by pair averaging while the halved rate still reaches it (as
 * aac.codec; decoding cost is unchanged). FFBF_DISCONT (after a seek)
 * resets the bit reservoir and the overlap buffer.
 *
 * libwma keeps its tables and work buffers in static storage, so only
 * one instance can be open at a time (a second Open fails).
 */

#include <exec/types.h>
#include <exec/memory.h>
#include <exec/execbase.h>
#include <proto/exec.h>
#include <proto/dos.h>

#include <libraries/ffplugin.h>
#include <libraries/fastforward.h>
#include <fastforward/ff_string.h>
#define FF_LOG_COMPONENT "wma.codec"
#include <fastforward/ff_log.h>

#include "libwma/ff_wma_api.h"

#define WMA_PCM_INIT    32768UL
#define WMA_PCM_MAX     (256UL * 1024UL)
#define WMA_IN_SIZE     (FFWMA_MAX_SUPERFRAME + FFWMA_PAD)

struct WmaCodecPriv {
    struct FFHost        *cp_Host;      /* the instance's host (logging) */
    APTR                  cp_Dec;       /* libwma context */
    ULONG                 cp_DecSize;
    ULONG                 cp_BlockAlign;
    UBYTE                 cp_Init;
    UBYTE                 cp_Failed;
    UBYTE                 cp_Shift;     /* decimation 1 << cp_Shift */
    UBYTE                 cp_Mono;      /* FFT_DecodeMaxChannels == 1 */
    ULONG                 cp_MaxRate;
    ULONG                 cp_OutRate;
    ULONG                 cp_BadRun;
    UBYTE                *cp_In;        /* one zero-padded superframe */
    UBYTE                *cp_Pcm;       /* S16BE backlog */
    ULONG                 cp_PcmSize;
    ULONG                 cp_PcmUsed;
};

struct DosLibrary *DOSBase = NULL;
struct Library *UtilityBase = NULL;
static UWORD WmaOpenCount = 0;

static CONST_STRPTR WmaCodecTypes[] = { "0x57410160", "0x57410161", NULL };
const UBYTE version[] = "$VER: wma.codec 0.1 (GPL FastForward)";

#ifdef __SASC
/* sc.lib helpers reference the C-startup hooks; a LoadSeg plugin has
 * no startup (see h264video_codec.c). */
int _XCEXIT(void)
{
    return 0;
}
void __regargs __chkabort(void) { }
void __regargs _CXBRK(void)     { }
#endif

static LONG FF_PLUGIN_ENTRY WmaProbe(struct FFHost *host, struct FFProbe *probe);
static struct FFInstance *FF_PLUGIN_ENTRY WmaOpen(struct FFHost *host);
static LONG FF_PLUGIN_ENTRY WmaConfigure(struct FFInstance *inst,
    struct TagItem *tags);
static LONG FF_PLUGIN_ENTRY WmaPush(struct FFInstance *inst, struct FFBuffer *buf);
static LONG FF_PLUGIN_ENTRY WmaPull(struct FFInstance *inst, struct FFBuffer *buf);
static void FF_PLUGIN_ENTRY WmaClose(struct FFInstance *inst);

struct FFPlugin WmaCodecPlugin = {
    FF_PLUGIN_HEADER("org.amigazen.wma.codec", FFK_CODEC, FFC_AUDIO, 0, 1),
    "WMA v1/v2 decoder (Rockbox libwma, GPL)",
    WmaCodecTypes,
    WmaProbe, WmaOpen, WmaConfigure,
    WmaPush, WmaPull, WmaClose,
    NULL, NULL, NULL, NULL
};

static ULONG
WmaLE16(const UBYTE *p)
{
    return (ULONG)p[0] | ((ULONG)p[1] << 8);
}

static ULONG
WmaLE32(const UBYTE *p)
{
    return WmaLE16(p) | (WmaLE16(p + 2) << 16);
}

static LONG FF_PLUGIN_ENTRY
WmaProbe(struct FFHost *host, struct FFProbe *probe)
{
    (void)host;
    (void)probe;
    return 0;
}

static LONG FF_PLUGIN_ENTRY
WmaConfigure(struct FFInstance *inst, struct TagItem *tags)
{
    struct WmaCodecPriv *priv;
    struct TagItem *t;

    if (inst == NULL || inst->fi_Private == NULL || tags == NULL) {
        return 0;
    }
    priv = (struct WmaCodecPriv *)inst->fi_Private;
    for (t = tags; t->ti_Tag != TAG_DONE; t++) {
        if (t->ti_Tag == FFT_DecodeMaxRate) {
            priv->cp_MaxRate = t->ti_Data;
        } else if (t->ti_Tag == FFT_DecodeMaxChannels) {
            priv->cp_Mono = (UBYTE)(t->ti_Data == 1);
        }
    }
    return 0;
}

static void
WmaFreePriv(struct FFHost *host, struct WmaCodecPriv *priv)
{
    if (priv->cp_Dec != NULL) {
        host->fh_Free(priv->cp_Dec, priv->cp_DecSize);
    }
    if (priv->cp_In != NULL) {
        host->fh_Free(priv->cp_In, WMA_IN_SIZE);
    }
    if (priv->cp_Pcm != NULL) {
        host->fh_Free(priv->cp_Pcm, priv->cp_PcmSize);
    }
    host->fh_Free(priv, sizeof(struct WmaCodecPriv));
}

static struct FFInstance *FF_PLUGIN_ENTRY
WmaOpen(struct FFHost *host)
{
    struct FFInstance *in;
    struct WmaCodecPriv *priv;

    if (host == NULL) {
        return NULL;
    }
    /* Built with CPU=68020; one decoder at a time (static state). */
    if (((*(struct ExecBase **)4L)->AttnFlags & AFF_68020) == 0 ||
        WmaOpenCount != 0) {
        return NULL;
    }
    if (DOSBase == NULL) {
        DOSBase = (struct DosLibrary *)host->fh_DOSBase;
    }
    UtilityBase = (struct Library *)host->fh_OpenLibrary(
        (CONST_STRPTR)"utility.library", 37);
    if (UtilityBase == NULL) {
        return NULL;
    }
    in = (struct FFInstance *)host->fh_Alloc(sizeof(struct FFInstance),
        MEMF_CLEAR | MEMF_ANY);
    priv = (struct WmaCodecPriv *)host->fh_Alloc(sizeof(struct WmaCodecPriv),
        MEMF_CLEAR | MEMF_ANY);
    if (priv != NULL) {
        priv->cp_DecSize = ffwma_ctx_size();
        priv->cp_Dec = host->fh_Alloc(priv->cp_DecSize,
            MEMF_CLEAR | MEMF_ANY);
        priv->cp_In = (UBYTE *)host->fh_Alloc(WMA_IN_SIZE,
            MEMF_CLEAR | MEMF_ANY);
    }
    if (in == NULL || priv == NULL || priv->cp_Dec == NULL ||
        priv->cp_In == NULL) {
        if (priv != NULL) {
            WmaFreePriv(host, priv);
        }
        if (in != NULL) {
            host->fh_Free(in, sizeof(struct FFInstance));
        }
        host->fh_CloseLibrary((APTR)UtilityBase);
        UtilityBase = NULL;
        return NULL;
    }
    in->fi_Plugin = &WmaCodecPlugin;
    priv->cp_Host = host;
    in->fi_Host = host;
    in->fi_Private = priv;
    WmaOpenCount++;
    return in;
}

/* WAVEFORMATEX (whole, or just its extra bytes) -> decoder setup. */
static LONG
WmaInit(struct WmaCodecPriv *priv, struct FFBuffer *buf)
{
    const UBYTE *x;
    ULONG xlen;
    ULONG tag;
    ULONG ch;
    ULONG rate;
    ULONG bitrate;
    ULONG align;

    tag = buf->fb_CodecSetup.cs_CodecFourCC & 0xFFFFUL;
    x = (const UBYTE *)buf->fb_CodecSetup.cs_ExtraData;
    xlen = buf->fb_CodecSetup.cs_ExtraDataLen;
    if (x != NULL && xlen >= 18 && WmaLE16(x) == tag &&
        WmaLE16(x + 16) <= xlen - 18) {
        ch = WmaLE16(x + 2);
        rate = WmaLE32(x + 4);
        bitrate = WmaLE32(x + 8) * 8UL;
        align = WmaLE16(x + 12);
        xlen = WmaLE16(x + 16);
        x += 18;
    } else {
        ch = buf->fb_Audio.af_Channels;
        rate = buf->fb_Audio.af_SampleRate;
        align = (buf->fb_CodecSetup.cs_BlockAlign != 0) ?
            buf->fb_CodecSetup.cs_BlockAlign : buf->fb_Audio.af_BlockAlign;
        if (align == 0) {
            align = buf->fb_Size;
        }
        /* guess: one superframe holds about one 2048-sample frame */
        bitrate = align * 8UL * (rate / 2048UL + 1);
        if (x == NULL) {
            xlen = 0;
        }
    }
    FFPLogDebug(priv->cp_Host, "init tag=%lx rate=%lu ch=%lu bitrate=%lu",
        (ULONG)tag, (ULONG)rate, (ULONG)ch, (ULONG)bitrate);
    if (ch < 1 || ch > FFWMA_MAX_CHANNELS || rate == 0 || rate > 48000UL ||
        bitrate == 0 || align > FFWMA_MAX_SUPERFRAME) {
        return -1;
    }
    if (ffwma_init(priv->cp_Dec, (unsigned int)tag, (unsigned int)ch, rate,
            bitrate, (unsigned int)align, x, (unsigned int)xlen) != 0) {
        return -1;
    }
    priv->cp_BlockAlign = align;
    priv->cp_Shift = 0;
    if (priv->cp_MaxRate != 0) {
        if ((rate >> 2) >= priv->cp_MaxRate) {
            priv->cp_Shift = 2;
        } else if ((rate >> 1) >= priv->cp_MaxRate) {
            priv->cp_Shift = 1;
        }
    }
    priv->cp_OutRate = rate >> priv->cp_Shift;
    priv->cp_Init = 1;
    return 0;
}

static LONG
WmaPcmReserve(struct FFHost *host, struct WmaCodecPriv *priv, ULONG len)
{
    ULONG newSize;
    UBYTE *nb;

    if (priv->cp_PcmSize - priv->cp_PcmUsed >= len) {
        return 0;
    }
    newSize = (priv->cp_PcmSize != 0) ? priv->cp_PcmSize : WMA_PCM_INIT;
    while (newSize - priv->cp_PcmUsed < len) {
        newSize *= 2;
        if (newSize > WMA_PCM_MAX) {
            return -1;
        }
    }
    nb = (UBYTE *)host->fh_Alloc(newSize, MEMF_ANY);
    if (nb == NULL) {
        return -1;
    }
    if (priv->cp_Pcm != NULL) {
        FFCopyBytes(priv->cp_Pcm, nb, priv->cp_PcmUsed);
        host->fh_Free(priv->cp_Pcm, priv->cp_PcmSize);
    }
    priv->cp_Pcm = nb;
    priv->cp_PcmSize = newSize;
    return 0;
}

/* Decoder output has 29 fractional bits (Rockbox DSP depth 29). */
static LONG
WmaToS16(LONG v)
{
    LONG x;

    x = (LONG)((v + (1L << 13)) >> 14);
    if (x > 32767L) {
        x = 32767L;
    } else if (x < -32768L) {
        x = -32768L;
    }
    return x;
}

/* Append n decoded samples per channel to the backlog. */
static void
WmaOutput(struct FFHost *host, struct WmaCodecPriv *priv, ULONG n)
{
    LONG *c0;
    LONG *c1;
    ULONG step;
    ULONG outch;
    ULONG i;
    ULONG k;
    LONG l;
    LONG r;
    UBYTE *dst;

    c0 = (LONG *)ffwma_output(priv->cp_Dec, 0);
    c1 = (ffwma_channels(priv->cp_Dec) >= 2) ?
        (LONG *)ffwma_output(priv->cp_Dec, 1) : c0;
    step = 1UL << priv->cp_Shift;
    outch = priv->cp_Mono ? 1UL : 2UL;
    if (WmaPcmReserve(host, priv, ((n >> priv->cp_Shift) + 1UL) * 2UL *
            outch) != 0) {
        return;                         /* backlog full: drop */
    }
    dst = priv->cp_Pcm + priv->cp_PcmUsed;
    for (i = 0; i + step <= n; i += step) {
        l = 0;
        r = 0;
        for (k = 0; k < step; k++) {
            l += WmaToS16(c0[i + k]);
            r += WmaToS16(c1[i + k]);
        }
        l >>= priv->cp_Shift;
        r >>= priv->cp_Shift;
        if (outch == 1) {
            l = (l + r) >> 1;
            dst[0] = (UBYTE)((l >> 8) & 0xFF);
            dst[1] = (UBYTE)(l & 0xFF);
            dst += 2;
        } else {
            dst[0] = (UBYTE)((l >> 8) & 0xFF);
            dst[1] = (UBYTE)(l & 0xFF);
            dst[2] = (UBYTE)((r >> 8) & 0xFF);
            dst[3] = (UBYTE)(r & 0xFF);
            dst += 4;
        }
    }
    priv->cp_PcmUsed = (ULONG)(dst - priv->cp_Pcm);
}

static LONG FF_PLUGIN_ENTRY
WmaPush(struct FFInstance *inst, struct FFBuffer *buf)
{
    struct WmaCodecPriv *priv;
    ULONG size;
    ULONG psize;
    ULONG off;
    ULONG n;
    int i;
    int nf;
    int res;

    if (inst == NULL || inst->fi_Private == NULL || buf == NULL) {
        return -1;
    }
    priv = (struct WmaCodecPriv *)inst->fi_Private;
    if (buf->fb_Data == NULL || buf->fb_Size == 0 || priv->cp_Failed) {
        return 0;
    }
    if (!priv->cp_Init) {
        if (WmaInit(priv, buf) != 0) {
            FFPLogError(inst->fi_Host, "unsupported setup");
            priv->cp_Failed = 1;
            return -1;
        }
    } else if (buf->fb_Flags & FFBF_DISCONT) {
        ffwma_reset(priv->cp_Dec);
        priv->cp_PcmUsed = 0;
    }
    size = buf->fb_Size;
    /* An object holds one or more superframes of nBlockAlign bytes. */
    psize = size;
    if (priv->cp_BlockAlign > 0 && (size % priv->cp_BlockAlign) == 0) {
        psize = priv->cp_BlockAlign;
    }
    if (psize > FFWMA_MAX_SUPERFRAME) {
        return 0;
    }
    for (off = 0; off + psize <= size; off += psize) {
        FFCopyBytes((UBYTE *)buf->fb_Data + off, priv->cp_In, psize);
        FFFillBytes(priv->cp_In + psize, WMA_IN_SIZE - psize, 0);
        nf = ffwma_superframe(priv->cp_Dec, priv->cp_In, (int)psize);
        for (i = 0; i < nf; i++) {
            res = ffwma_frame(priv->cp_Dec, priv->cp_In, (int)psize);
            if (res < 0) {
                if (priv->cp_BadRun < 4) {
                    FFPLogWarn(inst->fi_Host, "frame error size=%lu run=%lu",
                        (ULONG)psize, (ULONG)priv->cp_BadRun);
                }
                priv->cp_BadRun++;
                if (priv->cp_BadRun > 64) {
                    priv->cp_Failed = 1;
                    return -1;
                }
                break;
            }
            priv->cp_BadRun = 0;
            n = (ULONG)res;
            if (n > 0) {
                WmaOutput(inst->fi_Host, priv, n);
            }
        }
    }
    return 0;
}

static LONG FF_PLUGIN_ENTRY
WmaPull(struct FFInstance *inst, struct FFBuffer *buf)
{
    struct WmaCodecPriv *priv;
    ULONG cap;
    ULONG n;
    ULONG i;
    ULONG frame;

    if (inst == NULL || inst->fi_Private == NULL || buf == NULL) {
        return -1;
    }
    priv = (struct WmaCodecPriv *)inst->fi_Private;
    frame = priv->cp_Mono ? 2UL : 4UL;
    cap = (buf->fb_Data != NULL) ? (buf->fb_Size / frame) * frame : 0;
    n = priv->cp_PcmUsed;
    if (n > cap) {
        n = cap;
    }
    if (n > 0) {
        FFCopyBytes(priv->cp_Pcm, buf->fb_Data, n);
        for (i = n; i < priv->cp_PcmUsed; i++) {
            priv->cp_Pcm[i - n] = priv->cp_Pcm[i];
        }
        priv->cp_PcmUsed -= n;
    }
    buf->fb_Size = n;
    buf->fb_Type = FFBT_PCM;
    buf->fb_Flags = 0;
    buf->fb_Audio.af_SampleRate = priv->cp_OutRate;
    buf->fb_Audio.af_Channels = (UWORD)(priv->cp_Mono ? 1 : 2);
    buf->fb_Audio.af_Format = FFAF_S16BE;
    buf->fb_Audio.af_Bits = 16;
    buf->fb_Audio.af_BlockAlign = 0;
    return 0;
}

static void FF_PLUGIN_ENTRY
WmaClose(struct FFInstance *inst)
{
    struct FFHost *host;

    if (inst == NULL) {
        return;
    }
    host = inst->fi_Host;
    if (inst->fi_Private != NULL) {
        WmaFreePriv(host, (struct WmaCodecPriv *)inst->fi_Private);
    }
    host->fh_Free(inst, sizeof(struct FFInstance));
    if (WmaOpenCount > 0) {
        WmaOpenCount--;
    }
    if (WmaOpenCount == 0 && UtilityBase != NULL) {
        host->fh_CloseLibrary((APTR)UtilityBase);
        UtilityBase = NULL;
    }
}
