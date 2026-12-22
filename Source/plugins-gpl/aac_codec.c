/*
 * SPDX-License-Identifier: GPL-2.0
 * aac_codec.c - AAC decoder plugin (FAAD2 2.7 fixed point, GPL)
 *
 * Packets arrive either as raw access units from an MP4/MOV demuxer,
 * with the AudioSpecificConfig in fb_CodecSetup.cs_ExtraData (esds
 * DecSpecificInfo), or as ADTS frames ("aac " streams). The decoder is
 * initialised from the first packet: from the ASC when there is one,
 * from the ADTS/ADIF header otherwise.
 *
 * Each Push decodes one frame into a PCM backlog; Pull hands out as
 * much of it as fits (S16BE interleaved stereo). The engine passes the
 * sink's highest useful rate as FFT_DecodeMaxRate (0 = no limit). Below
 * 32 kHz HE-AAC SBR is skipped (the half-rate core is decoded, ~5x less
 * CPU), and the output is halved by pair averaging while the halved
 * rate still reaches the limit: for Paula (22050) 44.1 kHz -> 22050,
 * 48 kHz -> 24000. FFBF_DISCONT (a seek) resets the decoder and drops
 * the backlog.
 *
 * The decoder is reached only through ff_aacdec.h, so this object is
 * the same in both builds of aac.codec: the native one links
 * ff_aacdec.c and FAAD2 as 68k code, the Wasm one (wasm/aac.codec)
 * links ff_aacdec_warp.c, which runs FAAD2 in warp.library. See
 * Docs/WASM_BUILDS.md.
 *
 * The native FAAD2 build's 32-bit multiplies/divides go through
 * utility.library (UTILLIB), so UtilityBase is opened here.
 */

#include <exec/types.h>
#include <exec/memory.h>
#include <exec/execbase.h>
#include <exec/tasks.h>
#include <exec/semaphores.h>
#include <proto/exec.h>
#include <proto/dos.h>

#include <libraries/ffplugin.h>
#include <fastforward/ff_string.h>
#define FF_LOG_COMPONENT "aac.codec"
#include <fastforward/ff_log.h>

#include "ff_aacdec.h"

/* Sinks limited below this cannot play SBR's upper band: skip SBR. */
#define AAC_SBR_MIN_RATE  32000UL
#define AAC_PCM_INIT      32768UL
#define AAC_PCM_MAX       (256UL * 1024UL)

struct AacCodecPriv {
    struct FFHost        *cp_Host;      /* the instance's host (logging) */
    struct FFAudioFormat  cp_In;
    ffaac_t              *cp_Dec;
    UBYTE                 cp_Init;      /* decoder initialised */
    UBYTE                 cp_Failed;    /* init failed: drop input */
    UWORD                 cp_Pad;
    ULONG                 cp_OutRate;   /* 0 until the first frame */
    ULONG                 cp_BadRun;
    ULONG                 cp_MaxRate;   /* FFT_DecodeMaxRate, 0 = none */
    UBYTE                *cp_Pcm;       /* S16BE stereo backlog */
    ULONG                 cp_PcmSize;
    ULONG                 cp_PcmUsed;
};

/* Kept for any DOS call; diagnostics go through <fastforward/ff_log.h>. */
struct DosLibrary *DOSBase = NULL;

struct Library *UtilityBase = NULL;
static UWORD AacUtilityRefCount = 0;

static CONST_STRPTR AacCodecTypes[] = { "aac ", "mp4a", NULL };
const UBYTE version[] = "$VER: aac.codec 0.3 (GPL FastForward)";

static LONG FF_PLUGIN_ENTRY AacProbe(struct FFHost *host, struct FFProbe *probe);
static struct FFInstance *FF_PLUGIN_ENTRY AacOpen(struct FFHost *host);
static LONG FF_PLUGIN_ENTRY AacPush(struct FFInstance *inst, struct FFBuffer *buf);
static LONG FF_PLUGIN_ENTRY AacPull(struct FFInstance *inst, struct FFBuffer *buf);
static void FF_PLUGIN_ENTRY AacClose(struct FFInstance *inst);
static LONG FF_PLUGIN_ENTRY AacConfigure(struct FFInstance *inst,
    struct TagItem *tags);

struct FFPlugin AacCodecPlugin = {
    FF_PLUGIN_HEADER("org.amigazen.aac.codec", FFK_CODEC,
                     FFC_AUDIO, 0, 1),
    "AAC decoder (FAAD2, GPL)",
    AacCodecTypes,
    AacProbe, AacOpen, AacConfigure,
    AacPush, AacPull, AacClose,
    NULL, NULL, NULL, NULL
};

/* Skip HE-AAC SBR when the sink cannot use its upper band. */
static int
AacSkipSbr(struct AacCodecPriv *priv)
{
    return (priv->cp_MaxRate != 0 && priv->cp_MaxRate < AAC_SBR_MIN_RATE);
}

/* Engine -> codec: FFT_DecodeMaxRate from the audio sink. */
static LONG FF_PLUGIN_ENTRY
AacConfigure(struct FFInstance *inst, struct TagItem *tags)
{
    struct AacCodecPriv *priv;
    struct TagItem *t;

    if (inst == NULL || inst->fi_Private == NULL || tags == NULL) {
        return 0;
    }
    priv = (struct AacCodecPriv *)inst->fi_Private;
    for (t = tags; t->ti_Tag != TAG_DONE; t++) {
        if (t->ti_Tag == FFT_DecodeMaxRate) {
            priv->cp_MaxRate = t->ti_Data;
        }
    }
    FFPLogDebug(inst->fi_Host, "Configure maxRate=%lu skipSbr=%lu",
        (ULONG)priv->cp_MaxRate, (ULONG)AacSkipSbr(priv));
    return 0;
}

static LONG FF_PLUGIN_ENTRY AacProbe(struct FFHost *host, struct FFProbe *probe)
{
    (void)host;
    (void)probe;
    return 0;
}

static void
AacUtilityClose(struct FFHost *host)
{
    if (AacUtilityRefCount == 0 && UtilityBase != NULL) {
        host->fh_CloseLibrary((APTR)UtilityBase);
        UtilityBase = NULL;
    }
}

static struct FFInstance *FF_PLUGIN_ENTRY
AacOpen(struct FFHost *host)
{
    struct FFInstance *in;
    struct AacCodecPriv *priv;

    if (host == NULL) {
        return NULL;
    }
    /* Built with CPU=68020 (inline 32-bit MULS.L/DIVS.L). */
    if (((*(struct ExecBase **)4L)->AttnFlags & AFF_68020) == 0) {
        return NULL;
    }
    if (AacUtilityRefCount == 0) {
        UtilityBase = (struct Library *)host->fh_OpenLibrary(
            (CONST_STRPTR)"utility.library", 37);
        if (UtilityBase == NULL) {
            return NULL;
        }
    }
    if (DOSBase == NULL) {
        DOSBase = (struct DosLibrary *)host->fh_DOSBase;
    }

    in = (struct FFInstance *)host->fh_Alloc(sizeof(struct FFInstance),
        MEMF_CLEAR | MEMF_ANY);
    if (in == NULL) {
        AacUtilityClose(host);
        return NULL;
    }
    priv = (struct AacCodecPriv *)host->fh_Alloc(sizeof(struct AacCodecPriv),
        MEMF_CLEAR | MEMF_ANY);
    if (priv == NULL) {
        host->fh_Free(in, sizeof(struct FFInstance));
        AacUtilityClose(host);
        return NULL;
    }
    priv->cp_Dec = ffaac_open(host);
    if (priv->cp_Dec == NULL) {
        host->fh_Free(priv, sizeof(struct AacCodecPriv));
        host->fh_Free(in, sizeof(struct FFInstance));
        AacUtilityClose(host);
        return NULL;
    }
    in->fi_Plugin = &AacCodecPlugin;
    priv->cp_Host = host;
    in->fi_Host = host;
    in->fi_Private = priv;
    AacUtilityRefCount++;
    return in;
}

/* Make room for len more backlog bytes. */
static LONG
AacPcmReserve(struct FFHost *host, struct AacCodecPriv *priv, ULONG len)
{
    ULONG newSize;
    UBYTE *nb;

    if (priv->cp_PcmSize - priv->cp_PcmUsed >= len) {
        return 0;
    }
    newSize = (priv->cp_PcmSize != 0) ? priv->cp_PcmSize : AAC_PCM_INIT;
    while (newSize - priv->cp_PcmUsed < len) {
        newSize *= 2;
        if (newSize > AAC_PCM_MAX) {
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
AacInitDecoder(struct AacCodecPriv *priv, struct FFBuffer *buf)
{
    const UBYTE *asc;
    ULONG asclen;
    ULONG rate;
    ULONG ch;

    asc = (const UBYTE *)buf->fb_CodecSetup.cs_ExtraData;
    asclen = buf->fb_CodecSetup.cs_ExtraDataLen;
    if (asc == NULL || asclen < 2) {
        asc = NULL;
        asclen = 0;
        FFPLogDebug(priv->cp_Host, "init from=ADTS/ADIF size=%lu",
            (ULONG)buf->fb_Size);
    } else {
        FFPLogDebug(priv->cp_Host, "init asc_bytes=%lu first=%04lx",
            (ULONG)asclen, (ULONG)(((ULONG)asc[0] << 8) | (ULONG)asc[1]));
    }
    rate = 0;
    ch = 0;
    if (ffaac_init(priv->cp_Dec, asc, asclen, (const UBYTE *)buf->fb_Data,
            buf->fb_Size, priv->cp_MaxRate, &rate, &ch) != FFAAC_OK) {
        FFPLogError(priv->cp_Host, "decoder init failed");
        return -1;
    }
    FFPLogDebug(priv->cp_Host, "init rate=%lu ch=%lu", (ULONG)rate, (ULONG)ch);
    priv->cp_In.af_SampleRate = rate;
    priv->cp_In.af_Channels = (UWORD)ch;
    priv->cp_Init = 1;
    return 0;
}

static LONG FF_PLUGIN_ENTRY
AacPush(struct FFInstance *inst, struct FFBuffer *buf)
{
    struct AacCodecPriv *priv;
    struct FFAacFrame fr;
    UBYTE *out;
    ULONG room;
    LONG rc;

    if (inst == NULL || inst->fi_Private == NULL || buf == NULL) {
        return -1;
    }
    priv = (struct AacCodecPriv *)inst->fi_Private;
    if ((buf->fb_Flags & FFBF_DISCONT) != 0) {
        /* Seek: the backlog and the decoder's overlap are the old
         * position's. */
        if (priv->cp_Init) {
            ffaac_reset(priv->cp_Dec);
        }
        priv->cp_PcmUsed = 0;
    }
    if (buf->fb_Data == NULL || buf->fb_Size == 0 || priv->cp_Failed) {
        return 0;
    }
    if (priv->cp_Init == 0) {
        if (AacInitDecoder(priv, buf) != 0) {
            /* Retry on later packets; give up after a long run. */
            priv->cp_BadRun++;
            if (priv->cp_BadRun > 64) {
                priv->cp_Failed = 1;
                return -1;
            }
            return 0;
        }
    }

    /* Room for any frame; near AAC_PCM_MAX, whatever is left. */
    if (AacPcmReserve(inst->fi_Host, priv, FFAAC_MAXPCM) != 0 &&
        priv->cp_PcmUsed < AAC_PCM_MAX) {
        (void)AacPcmReserve(inst->fi_Host, priv,
            AAC_PCM_MAX - priv->cp_PcmUsed);
    }
    out = (priv->cp_Pcm != NULL) ? priv->cp_Pcm + priv->cp_PcmUsed : NULL;
    room = (priv->cp_Pcm != NULL) ? priv->cp_PcmSize - priv->cp_PcmUsed : 0;

    rc = ffaac_decode(priv->cp_Dec, (const UBYTE *)buf->fb_Data,
        buf->fb_Size, priv->cp_MaxRate, out, room, &fr);
    if (rc == FFAAC_ERROR) {
        /* A damaged frame is skipped; only a long run is fatal. */
        if (priv->cp_BadRun < 4) {
            FFPLogWarn(inst->fi_Host, "decode error=%lu size=%lu",
                (ULONG)fr.af_Error, (ULONG)buf->fb_Size);
        }
        priv->cp_BadRun++;
        return (priv->cp_BadRun > 64) ? -1 : 0;
    }
    priv->cp_BadRun = 0;
    if (priv->cp_OutRate == 0) {
        FFPLogDebug(inst->fi_Host, "first frame rate=%lu samples=%lu",
            (ULONG)fr.af_SampleRate, (ULONG)fr.af_Samples);
    }
    priv->cp_In.af_SampleRate = fr.af_SampleRate;
    priv->cp_In.af_Channels = (UWORD)fr.af_Channels;
    priv->cp_OutRate = fr.af_OutRate;
    if (rc == FFAAC_NOROOM) {
        return 0;                       /* backlog full: frame dropped */
    }
    priv->cp_PcmUsed += fr.af_Bytes;
    return 0;
}

static LONG FF_PLUGIN_ENTRY
AacPull(struct FFInstance *inst, struct FFBuffer *buf)
{
    struct AacCodecPriv *priv;
    ULONG cap;
    ULONG n;
    ULONG i;

    if (inst == NULL || inst->fi_Private == NULL || buf == NULL) {
        return -1;
    }
    priv = (struct AacCodecPriv *)inst->fi_Private;
    cap = (buf->fb_Data != NULL) ? (buf->fb_Size & ~3UL) : 0;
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
    buf->fb_Audio.af_Channels = 2;
    buf->fb_Audio.af_Format = FFAF_S16BE;
    buf->fb_Audio.af_Bits = 16;
    return 0;
}

static void FF_PLUGIN_ENTRY
AacClose(struct FFInstance *inst)
{
    struct FFHost *host;
    struct AacCodecPriv *priv;

    if (inst == NULL) {
        return;
    }
    host = inst->fi_Host;
    priv = (struct AacCodecPriv *)inst->fi_Private;
    if (priv != NULL) {
        if (priv->cp_Dec != NULL) {
            ffaac_close(priv->cp_Dec);
        }
        if (priv->cp_Pcm != NULL) {
            host->fh_Free(priv->cp_Pcm, priv->cp_PcmSize);
        }
        host->fh_Free(priv, sizeof(struct AacCodecPriv));
    }
    host->fh_Free(inst, sizeof(struct FFInstance));
    if (AacUtilityRefCount > 0) {
        AacUtilityRefCount--;
        AacUtilityClose(host);
    }
}
