/*
 * SPDX-License-Identifier: BSD-2-Clause
 * SPDX-FileCopyrightText: Copyright 2026 amigazen project
 *
 * mpegaudio_codec.c - MPEG audio (layer I/II/III) decoder plugin
 *
 * Compressed MPEG audio frames arrive as FFBT_PACKET buffers from
 * mpegaudio.demux, mpeg.demux and the other demuxers; this plugin
 * queues them, decodes them through the ffmpa_* API (ff_mpadec.h) and
 * emits FFBT_PCM S16BE interleaved stereo for audio.sink.
 *
 * The decoder behind the API depends on the build; this file is the
 * same object in both:
 *
 *   native  ff_mpadec.c       mpega.library (LGPL, opened at run time)
 *   Wasm    ff_mpadec_warp.c  minimp3 as a WARP Wasm kernel
 *
 * LGPL stays at the mpega.library boundary - this plugin is BSD-2.
 */

#include <exec/types.h>
#include <exec/memory.h>
#include <proto/exec.h>
#include <proto/dos.h>

#include <libraries/ffplugin.h>
#include <fastforward/ff_string.h>
#define FF_LOG_COMPONENT "mpegaudio.codec"
#include <fastforward/ff_log.h>

#include "ff_mpadec.h"

#define MPA_CODEC_QUEUE_INIT  65536
#define MPA_CODEC_QUEUE_MAX   (512UL * 1024UL)

/*
 * Streaming model: compressed packets are appended to cp_Q by Push;
 * the decoder (ff_mpadec.h) reads them from cp_Q.mq_Head. One decoder
 * stream stays open for the whole movie. mpega treats a 0-byte read as
 * end of stream, and minimp3 needs a whole frame and the next header,
 * so Pull only decodes while at least MPA_CODEC_MIN_INPUT unread bytes
 * are queued (more than one maximal frame plus the next header) or
 * after the upstream EOF.
 */
#define MPA_CODEC_MIN_INPUT   4096UL
/*
 * Output rate: the engine passes the audio sink's highest useful rate
 * as FFT_DecodeMaxRate (0 = no limit). freq_div halves the output rate
 * while the halved rate still reaches that limit, so for Paula (22050)
 * 44.1 kHz decodes at 22050 and 48 kHz at 24000: full-rate output
 * there was wasted CPU and made 320 kbps layer 3 stutter. (mpega
 * synthesises at the lower rate; the minimp3 kernel averages.)
 */
/* Bytes to queue before starting a stream: mpega probes headers then
 * seeks back, and minimp3 confirms its first sync on the next frames. */
#define MPA_CODEC_OPEN_INPUT  16384UL

struct DosLibrary *DOSBase = NULL;

/* Give up on a Pull after this many consecutive undecodable frames. */
#define MPA_CODEC_MAX_BAD     16

struct MpaCodecPriv {
    struct FFHost        *cp_Host;      /* the instance's host (logging) */
    struct FFAudioFormat  cp_In;
    UBYTE                 cp_HaveFormat;
    UBYTE                 cp_StreamOpen;
    UBYTE                 cp_Eos;
    UBYTE                 cp_Pad;
    struct FFMpaQueue     cp_Q;          /* compressed bytes */
    ULONG                 cp_OutRate;    /* decoded rate, Hz */
    WORD                  cp_FreqDiv;    /* 1, 2 or 4 */
    ULONG                 cp_MaxRate;    /* FFT_DecodeMaxRate, 0 = none */
    ffmpa_t              *cp_Dec;
};

static CONST_STRPTR MpaCodecTypes[] = {
    "mpga",
    "mp1 ",
    "mp2 ",
    "mp3 ",
    ".mp3",        /* QuickTime MP3 sample description */
    "0x6D730055",  /* QuickTime 'ms' + WAVE tag 0x0055 (MP3) */
    "0x57410055",  /* AVI WAVE tag 0x0055 (MP3), from avi.demux */
    "0x57410050",  /* AVI WAVE tag 0x0050 (MPEG layer 1/2) */
    NULL
};

const UBYTE version[] =
    "$VER: mpegaudio.codec 0.1 (FastForward)";

static LONG FF_PLUGIN_ENTRY MpaCodecProbe(struct FFHost *host,
    struct FFProbe *probe);
static struct FFInstance *FF_PLUGIN_ENTRY MpaCodecOpen(struct FFHost *host);
static LONG FF_PLUGIN_ENTRY MpaCodecPush(struct FFInstance *inst,
    struct FFBuffer *buf);
static LONG FF_PLUGIN_ENTRY MpaCodecPull(struct FFInstance *inst,
    struct FFBuffer *buf);
static void FF_PLUGIN_ENTRY MpaCodecClose(struct FFInstance *inst);
static LONG FF_PLUGIN_ENTRY MpaCodecConfigure(struct FFInstance *inst,
    struct TagItem *tags);

static LONG MpaQueueAppend(struct FFHost *host, struct MpaCodecPriv *priv,
    const UBYTE *data, ULONG len);
static LONG MpaOpenStream(struct MpaCodecPriv *priv);
static void MpaCloseStream(struct MpaCodecPriv *priv);

struct FFPlugin MpaCodecPlugin = {
    FF_PLUGIN_HEADER("org.amigazen.mpegaudio.codec", FFK_CODEC,
                     FFC_AUDIO | FFC_REENTRANT | FFC_DRAIN, 0, 1),
    (CONST_STRPTR)FFMpaDecoderName,
    MpaCodecTypes,
    MpaCodecProbe, MpaCodecOpen, MpaCodecConfigure,
    MpaCodecPush, MpaCodecPull, MpaCodecClose,
    NULL, NULL, NULL, NULL
};

static LONG
MpaQueueAppend(struct FFHost *host, struct MpaCodecPriv *priv,
    const UBYTE *data, ULONG len)
{
    UBYTE *nb;
    ULONG newSize;
    ULONG unread;
    ULONG i;

    if (host == NULL || priv == NULL || data == NULL || len == 0) {
        return -1;
    }

    /* Drop what the decoder has already consumed. */
    unread = priv->cp_Q.mq_Used - priv->cp_Q.mq_Head;
    if (priv->cp_Q.mq_Head > 0) {
        for (i = 0; i < unread; i++) {
            priv->cp_Q.mq_Data[i] = priv->cp_Q.mq_Data[priv->cp_Q.mq_Head + i];
        }
        priv->cp_Q.mq_Used = unread;
        priv->cp_Q.mq_Base += priv->cp_Q.mq_Head;
        priv->cp_Q.mq_Head = 0;
    }

    if (priv->cp_Q.mq_Size - priv->cp_Q.mq_Used < len) {
        newSize = priv->cp_Q.mq_Size;
        if (newSize == 0) {
            newSize = MPA_CODEC_QUEUE_INIT;
        }
        while ((newSize - priv->cp_Q.mq_Used) < len) {
            newSize *= 2;
            if (newSize > MPA_CODEC_QUEUE_MAX) {
                return -1;
            }
        }
        nb = (UBYTE *)host->fh_Alloc(newSize, MEMF_ANY);
        if (nb == NULL) {
            return -1;
        }
        if (priv->cp_Q.mq_Data != NULL) {
            FFCopyBytes(priv->cp_Q.mq_Data, nb, priv->cp_Q.mq_Used);
            host->fh_Free(priv->cp_Q.mq_Data, priv->cp_Q.mq_Size);
        }
        priv->cp_Q.mq_Data = nb;
        priv->cp_Q.mq_Size = newSize;
    }

    FFCopyBytes(data, priv->cp_Q.mq_Data + priv->cp_Q.mq_Used, len);
    priv->cp_Q.mq_Used += len;
    return 0;
}

static LONG
MpaOpenStream(struct MpaCodecPriv *priv)
{
    struct FFMpaStream st;
    LONG rc;

    if (priv->cp_StreamOpen != 0) {
        return 0;
    }

    /*
     * Divider from the demuxer's rate and the sink limit; an unknown
     * rate (0) or no limit keeps full rate.
     */
    priv->cp_FreqDiv = 1;
    if (priv->cp_MaxRate != 0) {
        if ((priv->cp_In.af_SampleRate >> 2) >= priv->cp_MaxRate) {
            priv->cp_FreqDiv = 4;
        } else if ((priv->cp_In.af_SampleRate >> 1) >= priv->cp_MaxRate) {
            priv->cp_FreqDiv = 2;
        }
    }

    rc = ffmpa_start(priv->cp_Dec, &priv->cp_Q, (UWORD)priv->cp_FreqDiv,
        &st);
    if (rc != 0) {
        FFPLogError(priv->cp_Host, "stream start failed rc=%ld queued=%lu",
            (LONG)rc, (ULONG)(priv->cp_Q.mq_Used - priv->cp_Q.mq_Head));
        return -1;
    }
    priv->cp_OutRate = st.ms_OutRate;
    FFPLogDebug(priv->cp_Host,
        "stream freq=%ld out=%lu layer=%lu bitrate=%lu dec_freq=%lu"
        " dec_ch=%lu queued=%lu",
        (LONG)st.ms_Rate, (ULONG)priv->cp_OutRate, (ULONG)st.ms_Layer,
        (ULONG)st.ms_Bitrate, (ULONG)st.ms_DecRate, (ULONG)st.ms_DecChannels,
        (ULONG)(priv->cp_Q.mq_Used - priv->cp_Q.mq_Head));
    priv->cp_StreamOpen = 1;
    return 0;
}

static void
MpaCloseStream(struct MpaCodecPriv *priv)
{
    ffmpa_stop(priv->cp_Dec);
    priv->cp_StreamOpen = 0;
}

/* Engine -> codec: FFT_DecodeMaxRate from the audio sink. */
static LONG FF_PLUGIN_ENTRY
MpaCodecConfigure(struct FFInstance *inst, struct TagItem *tags)
{
    struct MpaCodecPriv *priv;
    struct TagItem *t;

    if (inst == NULL || inst->fi_Private == NULL || tags == NULL) {
        return 0;
    }
    priv = (struct MpaCodecPriv *)inst->fi_Private;
    for (t = tags; t->ti_Tag != TAG_DONE; t++) {
        if (t->ti_Tag == FFT_DecodeMaxRate) {
            priv->cp_MaxRate = t->ti_Data;
        }
    }
    FFPLogDebug(inst->fi_Host, "Configure maxRate=%lu",
        (ULONG)priv->cp_MaxRate);
    return 0;
}

static LONG FF_PLUGIN_ENTRY
MpaCodecProbe(struct FFHost *host, struct FFProbe *probe)
{
    (void)host;
    (void)probe;
    return 0;
}

static struct FFInstance *FF_PLUGIN_ENTRY
MpaCodecOpen(struct FFHost *host)
{
    struct FFInstance *in;
    struct MpaCodecPriv *priv;

    if (host == NULL) {
        return NULL;
    }

    if (DOSBase == NULL) {
        DOSBase = (struct DosLibrary *)host->fh_DOSBase;
    }

    in = (struct FFInstance *)host->fh_Alloc(sizeof(struct FFInstance),
        MEMF_CLEAR | MEMF_ANY);
    if (in == NULL) {
        return NULL;
    }

    priv = (struct MpaCodecPriv *)host->fh_Alloc(sizeof(struct MpaCodecPriv),
        MEMF_CLEAR | MEMF_ANY);
    if (priv == NULL) {
        host->fh_Free(in, sizeof(struct FFInstance));
        return NULL;
    }

    /* mpega.library V2 (native) or warp.library V50 (Wasm build) */
    priv->cp_Dec = ffmpa_open(host);
    if (priv->cp_Dec == NULL) {
        FFPLogError(host,
            "decoder open failed (no mpega.library V2 or Wasm build)");
        host->fh_Free(priv, sizeof(struct MpaCodecPriv));
        host->fh_Free(in, sizeof(struct FFInstance));
        return NULL;
    }

    priv->cp_Host = host;
    in->fi_Plugin = &MpaCodecPlugin;
    in->fi_Host = host;
    in->fi_Private = priv;
    return in;
}

static LONG FF_PLUGIN_ENTRY
MpaCodecPush(struct FFInstance *inst, struct FFBuffer *buf)
{
    struct MpaCodecPriv *priv;

    if (inst == NULL || inst->fi_Private == NULL || buf == NULL) {
        return -1;
    }
    priv = (struct MpaCodecPriv *)inst->fi_Private;

    if ((buf->fb_Flags & FFBF_DISCONT) != 0) {
        /* Seek: restart the decoder on the next packet. */
        MpaCloseStream(priv);
        priv->cp_Q.mq_Used = 0;
        priv->cp_Q.mq_Head = 0;
        priv->cp_Q.mq_Base = 0;
        priv->cp_Eos = 0;
    }
    if ((buf->fb_Flags & FFBF_EOF) != 0) {
        priv->cp_Eos = 1;
    }
    if (buf->fb_Type == FFBT_PACKET || buf->fb_Type == FFBT_PCM) {
        CopyMem((APTR)&buf->fb_Audio, (APTR)&priv->cp_In,
            sizeof(struct FFAudioFormat));
        priv->cp_HaveFormat = 1;
    }
    if (buf->fb_Data != NULL && buf->fb_Size > 0) {
        if (MpaQueueAppend(inst->fi_Host, priv,
                (const UBYTE *)buf->fb_Data, buf->fb_Size) != 0) {
            return -1;
        }
    }
    return 0;
}

/*
 * Decode as many whole frames as fit in buf (S16BE stereo). Returns an
 * empty buffer, not an error, while the decoder is waiting for input.
 */
static LONG FF_PLUGIN_ENTRY
MpaCodecPull(struct FFInstance *inst, struct FFBuffer *buf)
{
    struct MpaCodecPriv *priv;
    struct FFMpaFrame fr;
    LONG rc;
    ULONG q;
    ULONG cap;
    ULONG used;
    UBYTE *dst;
    UBYTE eof;
    ULONG bad;
    static ULONG MpaPullCalls = 0;

    if (inst == NULL || inst->fi_Private == NULL || buf == NULL) {
        return -1;
    }
    priv = (struct MpaCodecPriv *)inst->fi_Private;
    MpaPullCalls++;
    bad = 0;
    cap = (buf->fb_Data != NULL) ? buf->fb_Size : 0;
    used = 0;
    eof = 0;
    dst = (UBYTE *)buf->fb_Data;

    while (cap - used >= FFMPA_MAXPCM) {
        if (priv->cp_Eos == 0 &&
            priv->cp_Q.mq_Used - priv->cp_Q.mq_Head < MPA_CODEC_MIN_INPUT) {
            break;                      /* wait for more packets */
        }
        if (priv->cp_StreamOpen == 0) {
            if (priv->cp_Q.mq_Used == priv->cp_Q.mq_Head) {
                break;
            }
            if (priv->cp_Eos == 0 && priv->cp_Q.mq_Used -
                    priv->cp_Q.mq_Head < MPA_CODEC_OPEN_INPUT) {
                break;                  /* let the decoder probe enough */
            }
            /* The new stream starts at the current read position. */
            if (priv->cp_Q.mq_Head > 0) {
                priv->cp_Q.mq_Used -= priv->cp_Q.mq_Head;
                for (q = 0; q < priv->cp_Q.mq_Used; q++) {
                    priv->cp_Q.mq_Data[q] =
                        priv->cp_Q.mq_Data[priv->cp_Q.mq_Head + q];
                }
                priv->cp_Q.mq_Head = 0;
            }
            priv->cp_Q.mq_Base = 0;
            if (MpaOpenStream(priv) != 0) {
                buf->fb_Size = 0;
                buf->fb_Flags |= FFBF_ERROR;
                return -1;
            }
        }
        rc = ffmpa_decode(priv->cp_Dec, &priv->cp_Q, priv->cp_Eos,
            dst + used, cap - used, &fr);
        if (rc == FFMPA_EOF) {
            eof = 1;
            break;
        }
        if (rc == FFMPA_ERROR) {
            /* Bad frame: the decoder resyncs on the next call. */
            if (bad < 4) {
                FFPLogWarn(inst->fi_Host, "decode err=%ld queued=%lu",
                    (LONG)fr.mf_Error,
                    (ULONG)(priv->cp_Q.mq_Used - priv->cp_Q.mq_Head));
            }
            bad++;
            if (bad >= MPA_CODEC_MAX_BAD) {
                break;
            }
            continue;
        }
        if (rc == FFMPA_SKIP) {
            continue;                   /* input consumed, no PCM yet */
        }
        bad = 0;
        if (rc != FFMPA_OK || fr.mf_Bytes == 0) {
            break;
        }
        if (fr.mf_OutRate > 0) {
            priv->cp_In.af_SampleRate = fr.mf_OutRate;
        }
        if (fr.mf_Channels > 0) {
            priv->cp_In.af_Channels = (UWORD)fr.mf_Channels;
        }
        used += fr.mf_Bytes;
    }

    if (MpaPullCalls <= 3 || (MpaPullCalls & 0xFFUL) == 0) {
        FF_PTRACE((inst->fi_Host, "Pull call=%lu out=%lu rate=%lu queued=%lu",
            MpaPullCalls, (ULONG)used, (ULONG)priv->cp_In.af_SampleRate,
            (ULONG)(priv->cp_Q.mq_Used - priv->cp_Q.mq_Head)));
    }
    buf->fb_Size = used;
    buf->fb_Type = FFBT_PCM;
    buf->fb_Flags = (eof != 0 && used == 0) ? FFBF_EOF : 0;
    buf->fb_Audio.af_SampleRate = priv->cp_In.af_SampleRate;
    buf->fb_Audio.af_Channels = 2;
    buf->fb_Audio.af_Format = FFAF_S16BE;
    buf->fb_Audio.af_Bits = 16;
    return 0;
}

static void FF_PLUGIN_ENTRY
MpaCodecClose(struct FFInstance *inst)
{
    struct FFHost *host;
    struct MpaCodecPriv *priv;

    if (inst == NULL) {
        return;
    }
    host = inst->fi_Host;
    priv = (struct MpaCodecPriv *)inst->fi_Private;

    if (priv != NULL) {
        MpaCloseStream(priv);
        ffmpa_close(priv->cp_Dec);
        if (priv->cp_Q.mq_Data != NULL) {
            host->fh_Free(priv->cp_Q.mq_Data, priv->cp_Q.mq_Size);
        }
        host->fh_Free(priv, sizeof(struct MpaCodecPriv));
    }
    host->fh_Free(inst, sizeof(struct FFInstance));
}
