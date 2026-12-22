/*
 * SPDX-License-Identifier: BSD-2-Clause
 * SPDX-FileCopyrightText: Copyright 2026 amigazen project
 *
 * Copyright (c) 2026, amigazen project
 * All rights reserved.
 *
 * Redistribution and use in source and binary forms, with or without
 * modification, are permitted provided that the following conditions
 * are met:
 *
 * 1. Redistributions of source code must retain the above copyright
 *    notice, this list of conditions and the following disclaimer.
 *
 * 2. Redistributions in binary form must reproduce the above copyright
 *    notice, this list of conditions and the following disclaimer in
 *    the documentation and/or other materials provided with the
 *    distribution.
 *
 * THIS SOFTWARE IS PROVIDED BY THE COPYRIGHT HOLDERS AND CONTRIBUTORS
 * "AS IS" AND ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT
 * LIMITED TO, THE IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS
 * FOR A PARTICULAR PURPOSE ARE DISCLAIMED. IN NO EVENT SHALL THE
 * COPYRIGHT HOLDER OR CONTRIBUTORS BE LIABLE FOR ANY DIRECT, INDIRECT,
 * INCIDENTAL, SPECIAL, EXEMPLARY, OR CONSEQUENTIAL DAMAGES (INCLUDING,
 * BUT NOT LIMITED TO, PROCUREMENT OF SUBSTITUTE GOODS OR SERVICES;
 * LOSS OF USE, DATA, OR PROFITS; OR BUSINESS INTERRUPTION) HOWEVER
 * CAUSED AND ON ANY THEORY OF LIABILITY, WHETHER IN CONTRACT, STRICT
 * LIABILITY, OR TORT (INCLUDING NEGLIGENCE OR OTHERWISE) ARISING IN
 * ANY WAY OUT OF THE USE OF THIS SOFTWARE, EVEN IF ADVISED OF THE
 * POSSIBILITY OF SUCH DAMAGE.
 */

/*
 * pcm_codec.c - PCM format conversion for AHI (target S16BE interleaved stereo)
 */

#include <exec/types.h>
#include <exec/memory.h>
#include <proto/exec.h>
#include <proto/utility.h>
#include <proto/dos.h>

#include <libraries/ffplugin.h>
#include <fastforward/ff_string.h>

#include "pcm_convert.h"

#define FF_LOG_COMPONENT "pcm.codec"
#include <fastforward/ff_log.h>

struct PcmCodecPriv {
    struct FFAudioFormat cp_In;
    UBYTE             cp_HaveFormat;
    UBYTE             cp_FirstPushLogged;
    UBYTE             cp_FirstPullLogged;
    UBYTE             cp_PullEofLogged;
    UBYTE            *cp_Src;
    ULONG             cp_SrcLen;
    ULONG             cp_TotalPushBytes;
    ULONG             cp_TotalPullBytes;
    ULONG             cp_PushCalls;
    ULONG             cp_PullCalls;
    ULONG             cp_MaxRate;    /* FFT_DecodeMaxRate (trace only)   */
    ULONG             cp_MaxChans;   /* FFT_DecodeMaxChannels            */
    UBYTE             cp_Fmt;        /* PCF_* input layout               */
    UBYTE             cp_FmtPad[3];
};

const UBYTE version[] =
    "$VER: pcm.codec 0.1 (FastForward)";

static LONG FF_PLUGIN_ENTRY CodecProbe(struct FFHost *host,
    struct FFProbe *probe);
static struct FFInstance *FF_PLUGIN_ENTRY CodecOpen(struct FFHost *host);
static LONG FF_PLUGIN_ENTRY CodecPush(struct FFInstance *inst,
    struct FFBuffer *buf);
static LONG FF_PLUGIN_ENTRY CodecPull(struct FFInstance *inst,
    struct FFBuffer *buf);
static void FF_PLUGIN_ENTRY CodecClose(struct FFInstance *inst);

static LONG FF_PLUGIN_ENTRY CodecConfigure(struct FFInstance *inst,
    struct TagItem *tags);
static void CodecConvertBlock(struct PcmCodecPriv *priv, const UBYTE *src,
    ULONG srclen, UBYTE *dst, ULONG dstcap, ULONG *outlen);

static CONST_STRPTR PcmCodecTypes[] = {
    "twos",
    "sowt",
    "raw",
    "raw ",   /* QuickTime 8-bit unsigned: the fourcc has a trailing space */
    /*
     * "CDX8" is the private fourcc cdxl.demux returns for the audio
     * track in a CDXL container. The samples in the packet are
     * signed 8-bit PCM (mono unchanged, stereo de-interleaved by
     * the demuxer into LR LR LR ...); the codec maps that fourcc to
     * FFAF_S8 in its dispatch table and the S8 conversion path
     * below expands each sample to S16BE for audio.sink.
     */
    "CDX8",
    /*
     * Wider PCM and G.711. The QuickTime names double as the canonical
     * fourccs pcm.demux / au.demux / mkv.demux hand out:
     *   in24/in32  signed 24/32-bit big-endian (top 16 bits kept)
     *   fl32/fl64  IEEE float big-endian (integer-only conversion)
     *   ulaw/alaw  G.711, table expansion
     *   NONE       AIFF-C uncompressed (= twos)
     * 'twos'/'sowt' also carry 24/32-bit when af_Bits says so.
     */
    "in24",
    "in32",
    "fl32",
    "fl64",
    "ulaw",
    "alaw",
    "NONE",
    /*
     * WAVE wFormatTag values as 'WA' + LE16 tag (avi.demux, pcm.demux):
     * 0x0001 PCM (8-bit unsigned, wider signed LE), 0x0003 IEEE float
     * LE, 0x0006 A-law, 0x0007 mu-law.
     */
    "0x57410001",
    "0x57410003",
    "0x57410006",
    "0x57410007",
    NULL
};

struct FFPlugin PcmCodecPlugin = {
    FF_PLUGIN_HEADER("org.amigazen.pcm.codec", FFK_CODEC,
                     FFC_AUDIO | FFC_REENTRANT, 0, 1),
    "PCM format converter",
    PcmCodecTypes,
    CodecProbe, CodecOpen, CodecConfigure,
    CodecPush, CodecPull, CodecClose,
    NULL, NULL, NULL, NULL
};

/*
 * Engine -> codec: sink limits. pcm.codec always emits S16BE stereo,
 * folding >2 channels down (PcmDownmix), so FFT_DecodeMaxChannels
 * needs no extra work today; it is kept for the trace. There is no
 * resampler here, so FFT_DecodeMaxRate is recorded but not acted on.
 */
static LONG FF_PLUGIN_ENTRY
CodecConfigure(struct FFInstance *inst, struct TagItem *tags)
{
    struct PcmCodecPriv *priv;
    struct TagItem *t;

    if (inst == NULL || inst->fi_Private == NULL || tags == NULL) {
        return 0;
    }
    priv = (struct PcmCodecPriv *)inst->fi_Private;
    for (t = tags; t->ti_Tag != TAG_DONE; t++) {
        if (t->ti_Tag == FFT_DecodeMaxRate) {
            priv->cp_MaxRate = t->ti_Data;
        } else if (t->ti_Tag == FFT_DecodeMaxChannels) {
            priv->cp_MaxChans = t->ti_Data;
        }
    }
    FFPLogDebug(inst->fi_Host, "Configure maxRate=%lu maxCh=%lu",
        priv->cp_MaxRate, priv->cp_MaxChans);
    return 0;
}

/*
 * Pick the PCF_* layout from the codec fourcc (fb_CodecSetup) plus
 * af_Bits, falling back to the legacy FFAF_* af_Format. For the four
 * layouts the original fast paths handle, af_Format is set to the
 * matching FFAF_* code; for the new ones it is cleared so the fast
 * paths skip and the generic converter runs.
 */
static void
PcmResolveFormat(struct PcmCodecPriv *priv, ULONG fourcc)
{
    UWORD bits;
    UBYTE f;

    bits = priv->cp_In.af_Bits;
    f = PCF_NONE;
    switch (fourcc) {
    case 0x74776F73UL:   /* 'twos' */
    case 0x4E4F4E45UL:   /* 'NONE' */
        f = (bits == 8) ? PCF_S8 : (bits == 24) ? PCF_S24BE :
            (bits == 32) ? PCF_S32BE : PCF_S16BE;
        break;
    case 0x736F7774UL:   /* 'sowt' */
        f = (bits == 8) ? PCF_S8 : (bits == 24) ? PCF_S24LE :
            (bits == 32) ? PCF_S32LE : PCF_S16LE;
        break;
    case 0x72617720UL:   /* 'raw ' */
        f = (bits == 16) ? PCF_S16BE : PCF_U8;
        break;
    case 0x696E3234UL:   /* 'in24' */
        f = PCF_S24BE;
        break;
    case 0x696E3332UL:   /* 'in32' */
        f = PCF_S32BE;
        break;
    case 0x666C3332UL:   /* 'fl32' */
        f = PCF_F32BE;
        break;
    case 0x666C3634UL:   /* 'fl64' */
        f = PCF_F64BE;
        break;
    case 0x756C6177UL:   /* 'ulaw' */
    case 0x57410007UL:   /* WAVE mu-law */
        f = PCF_ULAW;
        break;
    case 0x616C6177UL:   /* 'alaw' */
    case 0x57410006UL:   /* WAVE A-law */
        f = PCF_ALAW;
        break;
    case 0x57410001UL:   /* WAVE PCM: 8-bit is unsigned, wider is LE */
        f = (bits <= 8) ? PCF_U8 : (bits <= 16) ? PCF_S16LE :
            (bits <= 24) ? PCF_S24LE : PCF_S32LE;
        break;
    case 0x57410003UL:   /* WAVE IEEE float, little-endian */
        f = (bits == 64) ? PCF_F64LE : PCF_F32LE;
        break;
    case 0x43445838UL:   /* 'CDX8' */
        f = PCF_S8;
        break;
    default:
        break;
    }
    if (f == PCF_NONE) {
        switch (priv->cp_In.af_Format) {
        case FFAF_U8:    f = PCF_U8;    break;
        case FFAF_S8:    f = PCF_S8;    break;
        case FFAF_S16LE: f = PCF_S16LE; break;
        case FFAF_S16BE: f = PCF_S16BE; break;
        default:
            /*
             * Legacy fourcc-in-af_Format producers (truncated UWORD)
             * and af_Format 0: assume the historical S16BE.
             */
            f = (bits == 8) ? PCF_S8 : PCF_S16BE;
            break;
        }
    }
    priv->cp_Fmt = f;
    priv->cp_In.af_Bits = (UWORD)(PcmSampleBytes(f) << 3);
    switch (f) {
    case PCF_U8:    priv->cp_In.af_Format = FFAF_U8;    break;
    case PCF_S8:    priv->cp_In.af_Format = FFAF_S8;    break;
    case PCF_S16BE: priv->cp_In.af_Format = FFAF_S16BE; break;
    case PCF_S16LE: priv->cp_In.af_Format = FFAF_S16LE; break;
    default:        priv->cp_In.af_Format = 0;          break;
    }
}

static LONG FF_PLUGIN_ENTRY
CodecProbe(struct FFHost *host, struct FFProbe *probe)
{
    (void)probe;

    FF_PTRACE((host, "Probe -> 10"));
    return 10;
}

static struct FFInstance *FF_PLUGIN_ENTRY
CodecOpen(struct FFHost *host)
{
    struct FFInstance *in;
    struct PcmCodecPriv *priv;

    if (host == NULL) {
        return NULL;
    }

    in = (struct FFInstance *)host->fh_Alloc(sizeof(struct FFInstance),
        MEMF_CLEAR | MEMF_ANY);
    if (in == NULL) {
        FFPLogError(host, "Open: instance alloc failed");
        return NULL;
    }

    priv = (struct PcmCodecPriv *)host->fh_Alloc(sizeof(struct PcmCodecPriv),
        MEMF_CLEAR | MEMF_ANY);
    if (priv == NULL) {
        host->fh_Free(in, sizeof(struct FFInstance));
        FFPLogError(host, "Open: priv alloc failed");
        return NULL;
    }

    in->fi_Host = host;
    in->fi_Plugin = &PcmCodecPlugin;
    in->fi_Private = priv;

    FF_PTRACE((host, "Open inst=%lx priv=%lx", (ULONG)in, (ULONG)priv));
    return in;
}

static LONG FF_PLUGIN_ENTRY
CodecPush(struct FFInstance *inst, struct FFBuffer *buf)
{
    struct PcmCodecPriv *priv;
    UBYTE *nb;
    ULONG fourcc;

    if (inst == NULL || inst->fi_Private == NULL || buf == NULL) {
        return -1;
    }

    priv = (struct PcmCodecPriv *)inst->fi_Private;
    priv->cp_PushCalls++;
    priv->cp_TotalPushBytes += buf->fb_Size;

    if (buf->fb_Type == FFBT_PCM || buf->fb_Type == FFBT_PACKET) {
        priv->cp_In = buf->fb_Audio;
        /*
         * af_Format is a UWORD FFAF_* code; a container fourcc does not
         * fit in it. When the demuxer names the codec fourcc in
         * fb_CodecSetup, map the PCM fourccs from there.
         */
        fourcc = buf->fb_CodecSetup.cs_CodecFourCC;
        PcmResolveFormat(priv, fourcc);
        priv->cp_HaveFormat = 1;
    }

    if (!priv->cp_FirstPushLogged) {
        priv->cp_FirstPushLogged = 1;
        FFPLogDebug(inst->fi_Host, "first Push type=%ld size=%ld"
            " rate=%ld ch=%ld fmt=%ld",
            (LONG)buf->fb_Type, (LONG)buf->fb_Size,
            (LONG)buf->fb_Audio.af_SampleRate,
            (LONG)buf->fb_Audio.af_Channels,
            (LONG)priv->cp_In.af_Format);
    }

    if (priv->cp_Src != NULL) {
        inst->fi_Host->fh_Free(priv->cp_Src, priv->cp_SrcLen);
        priv->cp_Src = NULL;
        priv->cp_SrcLen = 0;
    }

    nb = (UBYTE *)inst->fi_Host->fh_Alloc(buf->fb_Size, MEMF_ANY);
    if (nb == NULL) {
        FFPLogError(inst->fi_Host, "Push: scratch alloc failed size=%ld",
            (LONG)buf->fb_Size);
        return -1;
    }

    FFCopyBytes(buf->fb_Data, nb, buf->fb_Size);
    priv->cp_Src = nb;
    priv->cp_SrcLen = buf->fb_Size;

    return 0;
}

static void
CodecConvertBlock(struct PcmCodecPriv *priv, const UBYTE *src, ULONG srclen,
    UBYTE *dst, ULONG dstcap, ULONG *outlen)
{
    ULONG i;
    ULONG samples;
    ULONG outbytes;
    UWORD s;

    *outlen = 0;

    if (!priv->cp_HaveFormat || priv->cp_In.af_Bits == 0) {
        return;
    }

    if (priv->cp_In.af_Format == FFAF_S16BE &&
        priv->cp_In.af_Channels == 2) {
        outbytes = srclen;
        if (outbytes > dstcap) {
            outbytes = dstcap;
        }
        FFCopyBytes(src, dst, outbytes);
        *outlen = outbytes;
        return;
    }

    if (priv->cp_In.af_Format == FFAF_S16LE &&
        priv->cp_In.af_Channels == 2) {
        samples = srclen / 4;
        outbytes = samples * 4;
        if (outbytes > dstcap) {
            samples = dstcap / 4;
            outbytes = samples * 4;
        }
        for (i = 0; i < samples; i++) {
            dst[i * 4 + 0] = src[i * 4 + 1];
            dst[i * 4 + 1] = src[i * 4 + 0];
            dst[i * 4 + 2] = src[i * 4 + 3];
            dst[i * 4 + 3] = src[i * 4 + 2];
        }
        *outlen = outbytes;
        return;
    }

    if (priv->cp_In.af_Format == FFAF_U8 &&
        priv->cp_In.af_Channels == 1) {
        samples = srclen;
        outbytes = samples * 4;
        if (outbytes > dstcap) {
            samples = dstcap / 4;
            outbytes = samples * 4;
        }
        for (i = 0; i < samples; i++) {
            s = (UWORD)(((UWORD)src[i] - 128) << 8);
            dst[i * 4 + 0] = (UBYTE)(s >> 8);
            dst[i * 4 + 1] = (UBYTE)(s & 0xFF);
            dst[i * 4 + 2] = dst[i * 4 + 0];
            dst[i * 4 + 3] = dst[i * 4 + 1];
        }
        *outlen = outbytes;
        return;
    }

    /* Unsigned-8 stereo (QuickTime 'raw ', interleaved LR). */
    if (priv->cp_In.af_Format == FFAF_U8 &&
        priv->cp_In.af_Channels == 2) {
        samples = srclen / 2;
        outbytes = samples * 4;
        if (outbytes > dstcap) {
            samples = dstcap / 4;
            outbytes = samples * 4;
        }
        for (i = 0; i < samples; i++) {
            dst[i * 4 + 0] = (UBYTE)(src[i * 2 + 0] ^ 0x80);
            dst[i * 4 + 1] = 0;
            dst[i * 4 + 2] = (UBYTE)(src[i * 2 + 1] ^ 0x80);
            dst[i * 4 + 3] = 0;
        }
        *outlen = outbytes;
        return;
    }

    if (priv->cp_In.af_Format == FFAF_S16BE &&
        priv->cp_In.af_Channels == 1) {
        samples = srclen / 2;
        outbytes = samples * 4;
        if (outbytes > dstcap) {
            samples = dstcap / 4;
            outbytes = samples * 4;
        }
        for (i = 0; i < samples; i++) {
            dst[i * 4 + 0] = src[i * 2 + 0];
            dst[i * 4 + 1] = src[i * 2 + 1];
            dst[i * 4 + 2] = src[i * 2 + 0];
            dst[i * 4 + 3] = src[i * 2 + 1];
        }
        *outlen = outbytes;
        return;
    }

    /*
     * Signed-8 mono (CDXL audio path). Promote each sample to a
     * signed 16-bit value by shifting the raw byte left by 8 in
     * unsigned space - this preserves the two's-complement bit
     * pattern without depending on the implementation-defined
     * behaviour of shifting a negative signed value. The result
     * gets duplicated into both audio.sink channels so the rest of
     * the pipeline stays uniform S16BE stereo.
     *
     *   s8  0x80 (-128) -> 0x8000 (-32768)
     *   s8  0x00 (   0) -> 0x0000 (     0)
     *   s8  0x7F ( 127) -> 0x7F00 ( 32512)
     */
    if (priv->cp_In.af_Format == FFAF_S8 &&
        priv->cp_In.af_Channels == 1) {
        samples = srclen;
        outbytes = samples * 4;
        if (outbytes > dstcap) {
            samples = dstcap / 4;
            outbytes = samples * 4;
        }
        for (i = 0; i < samples; i++) {
            s = (UWORD)((UWORD)src[i] << 8);
            dst[i * 4 + 0] = (UBYTE)(s >> 8);
            dst[i * 4 + 1] = (UBYTE)(s & 0xFF);
            dst[i * 4 + 2] = dst[i * 4 + 0];
            dst[i * 4 + 3] = dst[i * 4 + 1];
        }
        *outlen = outbytes;
        return;
    }

    /*
     * Signed-8 stereo (CDXL audio path, interleaved LR). Each pair
     * of input bytes produces a pair of 16-bit big-endian samples.
     * Same unsigned-shift trick as the mono path.
     */
    if (priv->cp_In.af_Format == FFAF_S8 &&
        priv->cp_In.af_Channels == 2) {
        UWORD sl16;
        UWORD sr16;

        samples = srclen / 2;
        outbytes = samples * 4;
        if (outbytes > dstcap) {
            samples = dstcap / 4;
            outbytes = samples * 4;
        }
        for (i = 0; i < samples; i++) {
            sl16 = (UWORD)((UWORD)src[i * 2 + 0] << 8);
            sr16 = (UWORD)((UWORD)src[i * 2 + 1] << 8);
            dst[i * 4 + 0] = (UBYTE)(sl16 >> 8);
            dst[i * 4 + 1] = (UBYTE)(sl16 & 0xFF);
            dst[i * 4 + 2] = (UBYTE)(sr16 >> 8);
            dst[i * 4 + 3] = (UBYTE)(sr16 & 0xFF);
        }
        *outlen = outbytes;
        return;
    }

    /*
     * Generic path: any PCF_* layout, any channel count (>2 folded to
     * stereo). Walks whole frames by pointer so no 32-bit mul/div is
     * needed; a trailing partial frame is dropped (demuxers hand out
     * frame-aligned blocks).
     */
    if (priv->cp_Fmt != PCF_NONE && priv->cp_In.af_Channels != 0) {
        LONG smp[8];
        LONG l;
        LONG r;
        UWORD sb;
        UWORD ch;
        UWORD c;
        ULONG fbytes;
        const UBYTE *p;
        const UBYTE *q;
        const UBYTE *end;
        UBYTE *d;
        UBYTE *dend;

        sb = PcmSampleBytes(priv->cp_Fmt);
        ch = priv->cp_In.af_Channels;
        fbytes = 0;
        for (c = 0; c < ch; c++) {
            fbytes += sb;
        }
        p = src;
        end = src + srclen;
        d = dst;
        dend = dst + (dstcap & ~3UL);
        while ((ULONG)(end - p) >= fbytes && d < dend) {
            q = p;
            for (c = 0; c < ch && c < 8; c++) {
                smp[c] = PcmReadSample(priv->cp_Fmt, q);
                q += sb;
            }
            if (ch == 1) {
                l = smp[0];
                r = l;
            } else if (ch == 2) {
                l = smp[0];
                r = smp[1];
            } else {
                PcmDownmix(smp, ch, &l, &r);
            }
            if (l > 32767L) l = 32767L;
            if (l < -32768L) l = -32768L;
            if (r > 32767L) r = 32767L;
            if (r < -32768L) r = -32768L;
            d[0] = (UBYTE)((ULONG)l >> 8);
            d[1] = (UBYTE)l;
            d[2] = (UBYTE)((ULONG)r >> 8);
            d[3] = (UBYTE)r;
            d += 4;
            p += fbytes;
        }
        *outlen = (ULONG)(d - dst);
        return;
    }

    {
        ULONG fallback;
        fallback = srclen > dstcap ? dstcap : srclen;
        FFCopyBytes(src, dst, fallback);
        *outlen = fallback;
    }
}

static LONG FF_PLUGIN_ENTRY
CodecPull(struct FFInstance *inst, struct FFBuffer *buf)
{
    struct PcmCodecPriv *priv;
    ULONG outlen;

    if (inst == NULL || inst->fi_Private == NULL || buf == NULL) {
        return -1;
    }


    priv = (struct PcmCodecPriv *)inst->fi_Private;
    priv->cp_PullCalls++;

    if (priv->cp_Src == NULL || priv->cp_SrcLen == 0) {
        buf->fb_Flags = FFBF_EOF;
        buf->fb_Size = 0;
        if (!priv->cp_PullEofLogged) {
            priv->cp_PullEofLogged = 1;
            FFPLogDebug(inst->fi_Host, "EOF pullBytes=%ld pullCalls=%ld",
                (LONG)priv->cp_TotalPullBytes,
                (LONG)priv->cp_PullCalls);
        }
        return 0;
    }

    CodecConvertBlock(priv, priv->cp_Src, priv->cp_SrcLen,
        (UBYTE *)buf->fb_Data, buf->fb_Size, &outlen);

    inst->fi_Host->fh_Free(priv->cp_Src, priv->cp_SrcLen);
    priv->cp_Src = NULL;
    priv->cp_SrcLen = 0;

    buf->fb_Size = outlen;
    buf->fb_Type = FFBT_PCM;
    buf->fb_Flags = 0;
    buf->fb_Audio.af_SampleRate = priv->cp_In.af_SampleRate;
    buf->fb_Audio.af_Channels = 2;
    buf->fb_Audio.af_Format = FFAF_S16BE;
    buf->fb_Audio.af_Bits = 16;

    priv->cp_TotalPullBytes += outlen;

    if (!priv->cp_FirstPullLogged) {
        priv->cp_FirstPullLogged = 1;
        FF_PTRACE((inst->fi_Host, "first Pull bytes=%ld inFmt=%ld inCh=%ld"
            " -> S16BE stereo", (LONG)outlen,
            (LONG)priv->cp_In.af_Format,
            (LONG)priv->cp_In.af_Channels));
    }

    return 0;
}

static void FF_PLUGIN_ENTRY
CodecClose(struct FFInstance *inst)
{
    struct PcmCodecPriv *priv;
    struct FFHost *host;

    if (inst == NULL || inst->fi_Private == NULL) {
        return;
    }

    host = inst->fi_Host;
    priv = (struct PcmCodecPriv *)inst->fi_Private;

    FFPLogDebug(host, "Close pushBytes=%ld pullBytes=%ld pushCalls=%ld"
        " pullCalls=%ld",
        (LONG)priv->cp_TotalPushBytes,
        (LONG)priv->cp_TotalPullBytes,
        (LONG)priv->cp_PushCalls,
        (LONG)priv->cp_PullCalls);

    if (priv->cp_Src != NULL) {
        host->fh_Free(priv->cp_Src, priv->cp_SrcLen);
    }

    host->fh_Free(priv, sizeof(struct PcmCodecPriv));
    host->fh_Free(inst, sizeof(struct FFInstance));
}
