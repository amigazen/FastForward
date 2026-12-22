/*
 * SPDX-License-Identifier: BSD-2-Clause
 * SPDX-FileCopyrightText: Copyright 2026 amigazen project
 *
 * opus_codec.c - Opus decoder plugin (vendored libopus 1.3.1, Xiph BSD)
 *
 * libopus is built decoder-only, FIXED_POINT, generic C, with its
 * 64-bit arithmetic replaced by 32-bit code (3rdparty/libopus,
 * FASTFORWARD_CHANGES.md). Output is bit-exact with upstream's 32-bit
 * fixed-point build.
 *
 * Input. The OpusHead identification header arrives either in-band
 * (ogg.demux: the first packet, then OpusTags) or as the track's
 * CodecPrivate in fb_CodecSetup.cs_ExtraData (mkv.demux A_OPUS).
 * Both are recognised; without any header the stream is decoded as
 * stereo, family 0. Mapping family 0 (mono/stereo) uses the plain
 * decoder; family 1 (up to 7.1, Vorbis channel order) uses the
 * multistream decoder and is folded down to stereo here.
 *
 * Output. S16BE interleaved, stereo (mono when FFT_DecodeMaxChannels
 * is 1). Opus decodes natively at 8/12/16/24/48 kHz: the lowest rate
 * that reaches FFT_DecodeMaxRate is used (Paula's 22050 -> 24000;
 * no limit -> 48000). The OpusHead pre-skip is dropped at the start
 * and after every FFBF_DISCONT, which also resets the decoder. The
 * OpusHead output gain is applied by libopus.
 *
 * libopus takes its scratch memory from one global pseudostack
 * (ff_opus_glue.h), so every libopus call runs under OpusLock.
 */

#include <exec/types.h>
#include <exec/memory.h>
#include <exec/execbase.h>
#include <exec/semaphores.h>
#include <proto/exec.h>
#include <proto/dos.h>

#include <libraries/ffplugin.h>
#include <libraries/fastforward.h>
#include <fastforward/ff_string.h>
#define FF_LOG_COMPONENT "opus.codec"
#include <fastforward/ff_log.h>

/* Bare includes; smakefile adds INCLUDEDIR=/3rdparty/libopus for
 * this object so '..' is never written here (SAS/C rejects '..'
 * in #include). */
#include "opus.h"
#include "opus_multistream.h"
#include "ff_opus_glue.h"

#define OPUS_MAX_FRAME    5760UL        /* 120 ms at 48 kHz */
#define OPUS_MAX_CHANNELS 8
#define OPUS_PCM_INIT     32768UL
#define OPUS_PCM_MAX      (256UL * 1024UL)
#define OPUS_BAD_MAX      64

struct OpusCodecPriv {
    struct FFHost    *cp_Host;      /* the instance's host (logging) */
    OpusDecoder      *cp_Dec;       /* family 0 */
    OpusMSDecoder    *cp_MSDec;     /* family 1 */
    WORD             *cp_Dbuf;      /* decode buffer, cp_DecChans wide */
    ULONG             cp_DbufSize;
    UBYTE            *cp_Pcm;       /* S16BE backlog, cp_OutChans wide */
    ULONG             cp_PcmSize;
    ULONG             cp_PcmUsed;
    ULONG             cp_MaxRate;   /* FFT_DecodeMaxRate, 0 = none */
    ULONG             cp_MaxChans;  /* FFT_DecodeMaxChannels, 0 = none */
    ULONG             cp_Rate;      /* decode / output rate */
    ULONG             cp_PreSkip;   /* OpusHead pre-skip, 48 kHz units */
    ULONG             cp_Skip;      /* output frames still to drop */
    ULONG             cp_BadRun;
    WORD              cp_Gain;      /* OpusHead output gain, Q8 dB */
    UBYTE             cp_Channels;  /* OpusHead channel count */
    UBYTE             cp_Family;
    UBYTE             cp_Streams;
    UBYTE             cp_Coupled;
    UBYTE             cp_Map[OPUS_MAX_CHANNELS];
    UBYTE             cp_HaveHead;
    UBYTE             cp_SeenAudio; /* past the in-band headers */
    UBYTE             cp_Failed;
    UBYTE             cp_DecChans;  /* channels libopus writes */
    UBYTE             cp_OutChans;  /* channels we emit (1 or 2) */
    UBYTE             cp_Pad[3];
};

struct DosLibrary *DOSBase = NULL;

/*
 * Shared by all instances: allocator, scratch block, lock. Only the
 * host's allocator entry points are kept (they live in the library's
 * code, valid while it is loaded), never the host itself: the first
 * instance's per-graph host is freed with its movie while later
 * instances still allocate.
 */
static APTR (FF_ABI *OpusAllocFn)(ULONG size, ULONG flags) = NULL;
static void (FF_ABI *OpusFreeFn)(APTR ptr, ULONG size) = NULL;
static struct SignalSemaphore OpusLock;
static UWORD OpusRefCount = 0;

static CONST_STRPTR OpusCodecTypes[] = { "opus", NULL };
const UBYTE version[] = "$VER: opus.codec 1.0 (FastForward)";

static LONG FF_PLUGIN_ENTRY OpusProbe(struct FFHost *host, struct FFProbe *probe);
static struct FFInstance *FF_PLUGIN_ENTRY OpusOpen(struct FFHost *host);
static LONG FF_PLUGIN_ENTRY OpusConfigure(struct FFInstance *inst,
    struct TagItem *tags);
static LONG FF_PLUGIN_ENTRY OpusPush(struct FFInstance *inst, struct FFBuffer *buf);
static LONG FF_PLUGIN_ENTRY OpusPull(struct FFInstance *inst, struct FFBuffer *buf);
static void FF_PLUGIN_ENTRY OpusClose(struct FFInstance *inst);

struct FFPlugin OpusCodecPlugin = {
    FF_PLUGIN_HEADER("org.amigazen.opus.codec", FFK_CODEC,
                     FFC_AUDIO | FFC_REENTRANT | FFC_DRAIN, 0, 1),
    "Opus audio decoder (libopus)",
    OpusCodecTypes,
    OpusProbe, OpusOpen, OpusConfigure,
    OpusPush, OpusPull, OpusClose,
    NULL, NULL, NULL, NULL
};

#ifdef __SASC
/*
 * sc.lib helpers (memcpy/memset/memmove, 32-bit math) reference the
 * C-startup hooks. A LoadSeg plugin has no startup and never reaches
 * them, so provide empty stubs (as h264video_codec.c does); this also
 * keeps sc.lib's startup units out of the link.
 */
int _XCEXIT(void)
{
    return 0;
}
void __regargs __chkabort(void) { }
void __regargs _CXBRK(void)     { }
#endif

/*
 * libopus allocator (ff_opus_glue.h). The host wants the size back on
 * free, so each block carries it in an 8-byte header.
 */
void *
ff_opus_alloc(unsigned long size)
{
    ULONG *p;

    if (OpusAllocFn == NULL) {
        return NULL;
    }
    p = (ULONG *)OpusAllocFn((ULONG)size + 8UL, MEMF_ANY);
    if (p == NULL) {
        return NULL;
    }
    p[0] = (ULONG)size + 8UL;
    return (void *)(p + 2);
}

void
ff_opus_free(void *ptr)
{
    ULONG *p;

    if (ptr == NULL || OpusFreeFn == NULL) {
        return;
    }
    p = (ULONG *)ptr - 2;
    OpusFreeFn(p, p[0]);
}

static LONG FF_PLUGIN_ENTRY
OpusProbe(struct FFHost *host, struct FFProbe *probe)
{
    (void)host;
    (void)probe;
    return 0;
}

/* Engine -> codec: the audio sink's limits. */
static LONG FF_PLUGIN_ENTRY
OpusConfigure(struct FFInstance *inst, struct TagItem *tags)
{
    struct OpusCodecPriv *priv;
    struct TagItem *t;

    if (inst == NULL || inst->fi_Private == NULL || tags == NULL) {
        return 0;
    }
    priv = (struct OpusCodecPriv *)inst->fi_Private;
    for (t = tags; t->ti_Tag != TAG_DONE; t++) {
        if (t->ti_Tag == FFT_DecodeMaxRate) {
            priv->cp_MaxRate = t->ti_Data;
        } else if (t->ti_Tag == FFT_DecodeMaxChannels) {
            priv->cp_MaxChans = t->ti_Data;
        }
    }
    FFPLogDebug(inst->fi_Host, "Configure maxRate=%lu maxChans=%lu",
        priv->cp_MaxRate, priv->cp_MaxChans);
    return 0;
}

static void
OpusRelease(struct FFHost *host)
{
    if (OpusRefCount > 0) {
        return;
    }
    if (scratch_ptr != NULL) {
        ff_opus_free(scratch_ptr);
    }
    scratch_ptr = NULL;
    global_stack = NULL;
    (void)host;
}

static struct FFInstance *FF_PLUGIN_ENTRY
OpusOpen(struct FFHost *host)
{
    struct FFInstance *in;
    struct OpusCodecPriv *priv;

    if (host == NULL) {
        return NULL;
    }
    /* Built with CPU=68020 (inline 32-bit MULS.L/DIVS.L). */
    if (((*(struct ExecBase **)4L)->AttnFlags & AFF_68020) == 0) {
        return NULL;
    }
    if (OpusRefCount == 0) {
        InitSemaphore(&OpusLock);
        OpusAllocFn = host->fh_Alloc;
        OpusFreeFn = host->fh_Free;
        /* libopus' pseudostack, normally grabbed lazily by ALLOC_STACK
         * (which cannot report a failure). */
        scratch_ptr = (char *)ff_opus_alloc(FF_OPUS_SCRATCH_SIZE);
        global_stack = scratch_ptr;
        if (scratch_ptr == NULL) {
            return NULL;
        }
    }
    if (DOSBase == NULL) {
        DOSBase = (struct DosLibrary *)host->fh_DOSBase;
    }

    in = (struct FFInstance *)host->fh_Alloc(sizeof(struct FFInstance),
        MEMF_CLEAR | MEMF_ANY);
    if (in == NULL) {
        OpusRelease(host);
        return NULL;
    }
    priv = (struct OpusCodecPriv *)host->fh_Alloc(
        sizeof(struct OpusCodecPriv), MEMF_CLEAR | MEMF_ANY);
    if (priv == NULL) {
        host->fh_Free(in, sizeof(struct FFInstance));
        OpusRelease(host);
        return NULL;
    }
    priv->cp_Host = host;
    in->fi_Plugin = &OpusCodecPlugin;
    in->fi_Host = host;
    in->fi_Private = priv;
    OpusRefCount++;
    return in;
}

static int
OpusIsTag(const UBYTE *p, ULONG len, const char *magic)
{
    ULONG i;

    if (p == NULL || len < 8) {
        return 0;
    }
    for (i = 0; i < 8; i++) {
        if (p[i] != (UBYTE)magic[i]) {
            return 0;
        }
    }
    return 1;
}

/*
 * OpusHead (RFC 7845 5.1): "OpusHead", version, channels, pre-skip
 * LE16, input rate LE32, output gain LE16 (Q8 dB), mapping family,
 * then for family != 0: stream count, coupled count, mapping table.
 */
static int
OpusParseHead(struct OpusCodecPriv *priv, const UBYTE *p, ULONG len)
{
    ULONG ch;
    ULONG i;

    if (!OpusIsTag(p, len, "OpusHead") || len < 19) {
        return 0;
    }
    if ((p[8] & 0xF0) != 0) {           /* major version must be 0 */
        return 0;
    }
    ch = p[9];
    if (ch == 0 || ch > OPUS_MAX_CHANNELS) {
        return 0;
    }
    priv->cp_Channels = (UBYTE)ch;
    priv->cp_PreSkip = (ULONG)p[10] | ((ULONG)p[11] << 8);
    priv->cp_Gain = (WORD)((UWORD)p[16] | ((UWORD)p[17] << 8));
    priv->cp_Family = p[18];
    if (priv->cp_Family == 0) {
        if (ch > 2) {
            return 0;
        }
        priv->cp_Streams = 1;
        priv->cp_Coupled = (UBYTE)(ch - 1);
        priv->cp_Map[0] = 0;
        priv->cp_Map[1] = 1;
    } else {
        if (len < 21 + ch) {
            return 0;
        }
        priv->cp_Streams = p[19];
        priv->cp_Coupled = p[20];
        for (i = 0; i < ch; i++) {
            priv->cp_Map[i] = p[21 + i];
        }
    }
    priv->cp_HaveHead = 1;
    FFPLogDebug(priv->cp_Host,
        "OpusHead channels=%lu family=%lu preskip=%lu gain=%ld", (ULONG)ch,
        (ULONG)priv->cp_Family, priv->cp_PreSkip, (LONG)priv->cp_Gain);
    return 1;
}

/* Lowest native Opus rate that still reaches the sink's limit. */
static ULONG
OpusPickRate(ULONG max)
{
    static const ULONG rates[] = { 8000, 12000, 16000, 24000, 48000 };
    ULONG i;

    if (max == 0) {
        return 48000UL;
    }
    for (i = 0; i < 5; i++) {
        if (rates[i] >= max) {
            return rates[i];
        }
    }
    return 48000UL;
}

/* Called with OpusLock held. */
static LONG
OpusCreateDecoder(struct FFHost *host, struct OpusCodecPriv *priv)
{
    int err;

    if (!priv->cp_HaveHead) {
        /* No header seen: assume a stereo, family 0 stream. */
        priv->cp_Channels = 2;
        priv->cp_Family = 0;
        priv->cp_PreSkip = 0;
        priv->cp_Gain = 0;
    }
    priv->cp_Rate = OpusPickRate(priv->cp_MaxRate);
    priv->cp_OutChans = (UBYTE)((priv->cp_MaxChans == 1) ? 1 : 2);
    err = OPUS_OK;
    if (priv->cp_Family == 0) {
        /* libopus mixes or duplicates to the channel count asked for. */
        priv->cp_DecChans = priv->cp_OutChans;
        priv->cp_Dec = opus_decoder_create((opus_int32)priv->cp_Rate,
            (int)priv->cp_DecChans, &err);
        if (priv->cp_Dec == NULL) {
            return -1;
        }
        if (priv->cp_Gain != 0) {
            opus_decoder_ctl(priv->cp_Dec, OPUS_SET_GAIN((int)priv->cp_Gain));
        }
    } else if (priv->cp_Family == 1) {
        priv->cp_DecChans = priv->cp_Channels;
        priv->cp_MSDec = opus_multistream_decoder_create(
            (opus_int32)priv->cp_Rate, (int)priv->cp_Channels,
            (int)priv->cp_Streams, (int)priv->cp_Coupled,
            (const unsigned char *)priv->cp_Map, &err);
        if (priv->cp_MSDec == NULL) {
            return -1;
        }
        if (priv->cp_Gain != 0) {
            opus_multistream_decoder_ctl(priv->cp_MSDec,
                OPUS_SET_GAIN((int)priv->cp_Gain));
        }
    } else {
        /* Ambisonics (2, 3) and undefined layouts (255). */
        FFPLogError(host, "unsupported mapping family=%lu channels=%lu",
            (ULONG)priv->cp_Family, (ULONG)priv->cp_Channels);
        return -1;
    }
    priv->cp_DbufSize = OPUS_MAX_FRAME * priv->cp_DecChans * 2UL;
    priv->cp_Dbuf = (WORD *)host->fh_Alloc(priv->cp_DbufSize, MEMF_ANY);
    if (priv->cp_Dbuf == NULL) {
        return -1;
    }
    priv->cp_Skip = priv->cp_PreSkip * priv->cp_Rate / 48000UL;
    FFPLogDebug(host, "decoder rate=%lu chans=%lu", priv->cp_Rate,
        (ULONG)priv->cp_OutChans);
    return 0;
}

/* Make room for len more backlog bytes. */
static LONG
OpusPcmReserve(struct FFHost *host, struct OpusCodecPriv *priv, ULONG len)
{
    ULONG newSize;
    UBYTE *nb;

    if (priv->cp_PcmSize - priv->cp_PcmUsed >= len) {
        return 0;
    }
    newSize = (priv->cp_PcmSize != 0) ? priv->cp_PcmSize : OPUS_PCM_INIT;
    while (newSize - priv->cp_PcmUsed < len) {
        newSize *= 2;
        if (newSize > OPUS_PCM_MAX) {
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

static LONG
OpusClamp16(LONG v)
{
    if (v > 32767L) {
        return 32767L;
    }
    if (v < -32768L) {
        return -32768L;
    }
    return v;
}

/*
 * Family 1 (Vorbis channel order) to stereo. Q15 weights: fronts 0.5,
 * centre and surrounds 0.354 (-3 dB relative), rear centre 0.25 each
 * side, LFE dropped. Index = channel count - 3 (3..8 channels).
 */
static const WORD OpusMixL[6][8] = {
    { 16384, 11585, 0,     0,     0,     0,    0,     0 },  /* L C R */
    { 16384, 0,     11585, 0,     0,     0,    0,     0 },  /* FL FR RL RR */
    { 16384, 11585, 0,     11585, 0,     0,    0,     0 },  /* FL C FR RL RR */
    { 16384, 11585, 0,     11585, 0,     0,    0,     0 },  /* + LFE */
    { 16384, 11585, 0,     11585, 0,     8192, 0,     0 },  /* 6.1 */
    { 16384, 11585, 0,     11585, 0,     11585, 0,    0 }   /* 7.1 */
};
static const WORD OpusMixR[6][8] = {
    { 0,     11585, 16384, 0,     0,     0,    0,     0 },
    { 0,     16384, 0,     11585, 0,     0,    0,     0 },
    { 0,     11585, 16384, 0,     11585, 0,    0,     0 },
    { 0,     11585, 16384, 0,     11585, 0,    0,     0 },
    { 0,     11585, 16384, 0,     11585, 8192, 0,     0 },
    { 0,     11585, 16384, 0,     11585, 0,    11585, 0 }
};

/* Append frames decoded frames (minus any pending skip) as S16BE. */
static void
OpusEmit(struct FFHost *host, struct OpusCodecPriv *priv, ULONG frames)
{
    const WORD *src;
    const WORD *ml;
    const WORD *mr;
    UBYTE *dst;
    ULONG first;
    ULONG i;
    ULONG c;
    ULONG dc;
    LONG l;
    LONG r;

    first = 0;
    if (priv->cp_Skip > 0) {
        first = (priv->cp_Skip < frames) ? priv->cp_Skip : frames;
        priv->cp_Skip -= first;
    }
    if (first >= frames) {
        return;
    }
    if (OpusPcmReserve(host, priv,
            (frames - first) * (ULONG)priv->cp_OutChans * 2UL) != 0) {
        return;                         /* backlog full: drop the frame */
    }
    dc = priv->cp_DecChans;
    src = (const WORD *)priv->cp_Dbuf + first * dc;
    dst = priv->cp_Pcm + priv->cp_PcmUsed;
    ml = NULL;
    mr = NULL;
    if (dc > 2) {
        ml = OpusMixL[dc - 3];
        mr = OpusMixR[dc - 3];
    }
    for (i = first; i < frames; i++) {
        if (ml != NULL) {
            l = 0;
            r = 0;
            for (c = 0; c < dc; c++) {
                l += (LONG)src[c] * ml[c];
                r += (LONG)src[c] * mr[c];
            }
            l = OpusClamp16(l >> 15);
            r = OpusClamp16(r >> 15);
        } else {
            l = src[0];
            r = (dc >= 2) ? src[1] : l;
        }
        if (priv->cp_OutChans == 1) {
            if (ml != NULL) {
                l = (l + r) >> 1;
            }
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
        src += dc;
    }
    priv->cp_PcmUsed = (ULONG)(dst - priv->cp_Pcm);
}

/* Timeline jump: reset the decoder, drop the backlog, skip again. */
static void
OpusDiscont(struct OpusCodecPriv *priv)
{
    ObtainSemaphore(&OpusLock);
    if (priv->cp_Dec != NULL) {
        opus_decoder_ctl(priv->cp_Dec, OPUS_RESET_STATE);
    }
    if (priv->cp_MSDec != NULL) {
        opus_multistream_decoder_ctl(priv->cp_MSDec, OPUS_RESET_STATE);
    }
    ReleaseSemaphore(&OpusLock);
    priv->cp_PcmUsed = 0;
    priv->cp_SeenAudio = 0;             /* a rewind re-sends the headers */
    priv->cp_Skip = priv->cp_PreSkip * priv->cp_Rate / 48000UL;
}

static LONG FF_PLUGIN_ENTRY
OpusPush(struct FFInstance *inst, struct FFBuffer *buf)
{
    struct OpusCodecPriv *priv;
    const UBYTE *data;
    ULONG size;
    LONG rc;
    int n;

    if (inst == NULL || inst->fi_Private == NULL || buf == NULL) {
        return -1;
    }
    priv = (struct OpusCodecPriv *)inst->fi_Private;
    if (buf->fb_Flags & FFBF_DISCONT) {
        OpusDiscont(priv);
    }
    data = (const UBYTE *)buf->fb_Data;
    size = buf->fb_Size;
    if (buf->fb_Type == FFBT_EVENT || data == NULL || size == 0 ||
        priv->cp_Failed) {
        return 0;                       /* events, EOF: nothing held */
    }

    /* In-band headers (Ogg): OpusHead, then OpusTags. */
    if (!priv->cp_SeenAudio) {
        if (OpusIsTag(data, size, "OpusHead")) {
            if (priv->cp_Dec == NULL && priv->cp_MSDec == NULL) {
                (void)OpusParseHead(priv, data, size);
            }
            return 0;
        }
        if (OpusIsTag(data, size, "OpusTags")) {
            return 0;
        }
    }
    priv->cp_SeenAudio = 1;

    if (priv->cp_Dec == NULL && priv->cp_MSDec == NULL) {
        /* Out-of-band header (Matroska CodecPrivate). */
        if (!priv->cp_HaveHead &&
            buf->fb_CodecSetup.cs_ExtraData != NULL) {
            (void)OpusParseHead(priv,
                (const UBYTE *)buf->fb_CodecSetup.cs_ExtraData,
                buf->fb_CodecSetup.cs_ExtraDataLen);
        }
        ObtainSemaphore(&OpusLock);
        rc = OpusCreateDecoder(inst->fi_Host, priv);
        ReleaseSemaphore(&OpusLock);
        if (rc != 0) {
            priv->cp_Failed = 1;
            return -1;
        }
    }

    ObtainSemaphore(&OpusLock);
    if (priv->cp_Dec != NULL) {
        n = opus_decode(priv->cp_Dec, (const unsigned char *)data,
            (opus_int32)size, (opus_int16 *)priv->cp_Dbuf,
            (int)OPUS_MAX_FRAME * (int)priv->cp_Rate / 48000, 0);
    } else {
        n = opus_multistream_decode(priv->cp_MSDec,
            (const unsigned char *)data, (opus_int32)size,
            (opus_int16 *)priv->cp_Dbuf,
            (int)OPUS_MAX_FRAME * (int)priv->cp_Rate / 48000, 0);
    }
    ReleaseSemaphore(&OpusLock);
    if (n < 0) {
        /* A damaged packet is skipped; only a long run is fatal. */
        if (priv->cp_BadRun < 4) {
            FFPLogWarn(inst->fi_Host, "decode error=%ld size=%lu", (LONG)n,
                (ULONG)size);
        }
        priv->cp_BadRun++;
        return (priv->cp_BadRun > OPUS_BAD_MAX) ? -1 : 0;
    }
    priv->cp_BadRun = 0;
    OpusEmit(inst->fi_Host, priv, (ULONG)n);
    return 0;
}

static LONG FF_PLUGIN_ENTRY
OpusPull(struct FFInstance *inst, struct FFBuffer *buf)
{
    struct OpusCodecPriv *priv;
    ULONG frame;
    ULONG cap;
    ULONG n;
    ULONG i;

    if (inst == NULL || inst->fi_Private == NULL || buf == NULL) {
        return -1;
    }
    priv = (struct OpusCodecPriv *)inst->fi_Private;
    frame = (priv->cp_OutChans == 1) ? 2UL : 4UL;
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
    buf->fb_Audio.af_SampleRate = (priv->cp_Rate != 0) ? priv->cp_Rate :
        OpusPickRate(priv->cp_MaxRate);
    buf->fb_Audio.af_Channels = (UWORD)((priv->cp_OutChans != 0) ?
        priv->cp_OutChans : 2);
    buf->fb_Audio.af_Format = FFAF_S16BE;
    buf->fb_Audio.af_Bits = 16;
    return 0;
}

static void FF_PLUGIN_ENTRY
OpusClose(struct FFInstance *inst)
{
    struct FFHost *host;
    struct OpusCodecPriv *priv;

    if (inst == NULL) {
        return;
    }
    host = inst->fi_Host;
    priv = (struct OpusCodecPriv *)inst->fi_Private;
    if (priv != NULL) {
        ObtainSemaphore(&OpusLock);
        if (priv->cp_Dec != NULL) {
            opus_decoder_destroy(priv->cp_Dec);
        }
        if (priv->cp_MSDec != NULL) {
            opus_multistream_decoder_destroy(priv->cp_MSDec);
        }
        ReleaseSemaphore(&OpusLock);
        if (priv->cp_Dbuf != NULL) {
            host->fh_Free(priv->cp_Dbuf, priv->cp_DbufSize);
        }
        if (priv->cp_Pcm != NULL) {
            host->fh_Free(priv->cp_Pcm, priv->cp_PcmSize);
        }
        host->fh_Free(priv, sizeof(struct OpusCodecPriv));
    }
    host->fh_Free(inst, sizeof(struct FFInstance));
    if (OpusRefCount > 0) {
        OpusRefCount--;
        OpusRelease(host);
    }
}
