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
 * au_demux.c - Sun / NeXT .au audio file demuxer
 *
 * The .au container is one of the simplest audio file formats ever
 * shipped: a 24-byte big-endian header followed by raw sample data,
 * with no chunk wrapping at all. Files start with the magic ".snd"
 * (0x2E736E64) and the most commonly seen encodings on Amiga are
 * 8-bit mu-law (encoding 1) and 16-bit linear big-endian (encoding 3).
 * All of encodings 1-7 and 27 are forwarded to pcm.codec, which
 * converts them (G.711, 24/32-bit, float) to S16BE stereo.
 *
 * Header layout (all multi-byte fields BE):
 *
 *   Offset   Size   Field
 *   0        4      Magic ".snd"
 *   4        4      Header length (>= 24, <= file size)
 *   8        4      Data size (0xFFFFFFFF if unknown)
 *   12       4      Encoding (1=mu-law, 2=8-bit linear, 3=16-bit BE,
 *                            4=24-bit BE, 5=32-bit BE, 6=float, 7=double,
 *                            27=8-bit alaw, ... others ignored)
 *   16       4      Sample rate (Hz)
 *   20       4      Channels (1=mono, 2=stereo)
 *
 * After (header_len) bytes of optional info text the raw samples
 * follow until EOF. We treat the source bytes as already-correct
 * audio for encodings 2, 3, 4 and 5 and defer mu-law / a-law / float
 * to a future au.codec; pcm.codec then picks up the bytes.
 */

#include <exec/types.h>
#include <exec/memory.h>
#include <proto/exec.h>
#include <proto/utility.h>
#include <proto/dos.h>

#include <libraries/ffplugin.h>
#include <libraries/fastforward.h>
#include <fastforward/ff_string.h>

#define FF_MIME_AU   "audio/basic"

#define AU_MAGIC     0x2E736E64UL  /* '.snd' */

#define AU_ENC_ULAW  1
#define AU_ENC_S8    2
#define AU_ENC_S16BE 3
#define AU_ENC_S24BE 4
#define AU_ENC_S32BE 5
#define AU_ENC_FLOAT 6
#define AU_ENC_DBL   7
#define AU_ENC_ALAW  27

/*
 * Configure reads the header straight from FFT_Path so duration is
 * known before any byte is pushed (the probe asks right after
 * Configure). LoadSeg plugins have no startup, so borrow the
 * library's DOSBase via fh_DOSBase like the other demuxers.
 */
struct DosLibrary *DOSBase = NULL;

struct AuDemuxPriv {
    struct FFAudioFormat ad_Audio;
    ULONG                ad_HeaderLen;
    ULONG                ad_DataSize;
    ULONG                ad_DataPos;
    ULONG                ad_Encoding;
    ULONG                ad_FileSize;     /* 0 if unknown              */
    ULONG                ad_SeekPos;      /* byte pos for the source   */
    UBYTE                ad_HeaderConsumed;
    UBYTE                ad_HeaderKnown;  /* fields valid (Configure)  */
    UBYTE                ad_Pad[2];
    ULONG                ad_FourCC;       /* pcm.codec selector        */
    ULONG                ad_StreamPos;    /* file pos of next pushed byte */
    UBYTE               *ad_Queue;        /* payload bytes not yet pulled */
    ULONG                ad_QueueSize;
    ULONG                ad_QueueUsed;
    ULONG                ad_QueueRead;
};

static CONST_STRPTR AuTypes[] = {
    FF_MIME_AU,
    NULL
};

const UBYTE version[] =
    "$VER: au.demux 0.1 (FastForward)";

static LONG FF_PLUGIN_ENTRY AuDemuxProbe(struct FFHost *host,
    struct FFProbe *probe);
static struct FFInstance *FF_PLUGIN_ENTRY AuDemuxOpen(struct FFHost *host);
static LONG FF_PLUGIN_ENTRY AuDemuxConfigure(struct FFInstance *inst,
    struct TagItem *tags);
static LONG FF_PLUGIN_ENTRY AuDemuxPush(struct FFInstance *inst,
    struct FFBuffer *buf);
static LONG FF_PLUGIN_ENTRY AuDemuxPull(struct FFInstance *inst,
    struct FFBuffer *buf);
static LONG FF_PLUGIN_ENTRY AuSeek(struct FFInstance *inst,
    const struct FFTime *time, ULONG flags);
static LONG FF_PLUGIN_ENTRY AuQueryFormat(struct FFInstance *inst,
    struct TagItem *tags);
static LONG FF_PLUGIN_ENTRY AuQueryDuration(struct FFInstance *inst,
    struct FFTime *out);
static void FF_PLUGIN_ENTRY AuDemuxClose(struct FFInstance *inst);

static ULONG AuReadBE32(const UBYTE *p);
static LONG AuParseHeader(struct AuDemuxPriv *priv, const UBYTE *data,
    ULONG len);

struct FFPlugin AuDemuxPlugin = {
    FF_PLUGIN_HEADER("org.amigazen.au.demux", FFK_DEMUX,
                     FFC_AUDIO | FFC_REENTRANT | FFC_SEEK, 0, 1),
    "Sun / NeXT .au audio demuxer",
    AuTypes,
    AuDemuxProbe, AuDemuxOpen, AuDemuxConfigure,
    AuDemuxPush, AuDemuxPull, AuDemuxClose,
    NULL, AuSeek, AuQueryFormat, AuQueryDuration
};

static ULONG
AuReadBE32(const UBYTE *p)
{
    return ((ULONG)p[0] << 24) | ((ULONG)p[1] << 16) |
           ((ULONG)p[2] << 8) | (ULONG)p[3];
}

static LONG
AuParseHeader(struct AuDemuxPriv *priv, const UBYTE *data, ULONG len)
{
    ULONG hdrlen;
    ULONG datasize;
    ULONG encoding;
    ULONG rate;
    ULONG channels;
    UWORD bits;
    UWORD format;

    if (data == NULL || len < 24) {
        return -1;
    }
    if (AuReadBE32(data) != AU_MAGIC) {
        return -1;
    }

    hdrlen = AuReadBE32(data + 4);
    datasize = AuReadBE32(data + 8);
    encoding = AuReadBE32(data + 12);
    rate = AuReadBE32(data + 16);
    channels = AuReadBE32(data + 20);

    if (hdrlen < 24) {
        return -1;
    }
    /* pcm.codec folds up to 8 channels to stereo. */
    if (channels < 1 || channels > 8) {
        return -1;
    }
    if (rate < 1000 || rate > 192000) {
        return -1;
    }

    /*
     * Every common encoding maps to a pcm.codec fourcc; the codec does
     * the conversion (G.711 tables, top-16-bit reduction, integer
     * IEEE float decode). af_Format is only set for the two layouts
     * the FFAF_* codes can describe.
     */
    format = 0;
    switch (encoding) {
        case AU_ENC_ULAW:
            bits = 8;
            priv->ad_FourCC = 0x756C6177UL;   /* 'ulaw' */
            break;
        case AU_ENC_ALAW:
            bits = 8;
            priv->ad_FourCC = 0x616C6177UL;   /* 'alaw' */
            break;
        case AU_ENC_S8:
            bits = 8;
            format = FFAF_S8;
            priv->ad_FourCC = 0x74776F73UL;   /* 'twos' */
            break;
        case AU_ENC_S16BE:
            bits = 16;
            format = FFAF_S16BE;
            priv->ad_FourCC = 0x74776F73UL;
            break;
        case AU_ENC_S24BE:
            bits = 24;
            priv->ad_FourCC = 0x74776F73UL;
            break;
        case AU_ENC_S32BE:
            bits = 32;
            priv->ad_FourCC = 0x74776F73UL;
            break;
        case AU_ENC_FLOAT:
            bits = 32;
            priv->ad_FourCC = 0x666C3332UL;   /* 'fl32' */
            break;
        case AU_ENC_DBL:
            bits = 64;
            priv->ad_FourCC = 0x666C3634UL;   /* 'fl64' */
            break;
        default:
            return -1;
    }

    priv->ad_Audio.af_SampleRate = rate;
    priv->ad_Audio.af_Channels = (UWORD)channels;
    priv->ad_Audio.af_Format = format;
    priv->ad_Audio.af_Bits = bits;
    priv->ad_Audio.af_Pad = 0;
    priv->ad_HeaderLen = hdrlen;
    priv->ad_DataSize = datasize;
    priv->ad_DataPos = 0;
    priv->ad_Encoding = encoding;
    priv->ad_HeaderConsumed = 0;
    return 0;
}

static LONG FF_PLUGIN_ENTRY
AuDemuxProbe(struct FFHost *host, struct FFProbe *probe)
{
    const UBYTE *p;

    (void)host;
    if (probe == NULL || probe->fp_Header == NULL || probe->fp_HeaderLen < 24) {
        return 0;
    }

    p = (const UBYTE *)probe->fp_Header;
    if (AuReadBE32(p) != AU_MAGIC) {
        return 0;
    }

    probe->fp_Mime = (STRPTR)FF_MIME_AU;
    return 90;
}

static struct FFInstance *FF_PLUGIN_ENTRY
AuDemuxOpen(struct FFHost *host)
{
    struct FFInstance *in;
    struct AuDemuxPriv *priv;

    if (host == NULL) {
        return NULL;
    }

    in = (struct FFInstance *)host->fh_Alloc(sizeof(struct FFInstance),
        MEMF_CLEAR | MEMF_ANY);
    if (in == NULL) {
        return NULL;
    }

    priv = (struct AuDemuxPriv *)host->fh_Alloc(sizeof(struct AuDemuxPriv),
        MEMF_CLEAR | MEMF_ANY);
    if (priv == NULL) {
        host->fh_Free(in, sizeof(struct FFInstance));
        return NULL;
    }

    in->fi_Plugin = &AuDemuxPlugin;
    in->fi_Host = host;
    in->fi_Private = priv;

    return in;
}

static void
AuFillSetup(struct AuDemuxPriv *priv, struct FFCodecSetup *cs)
{
    cs->cs_CodecFourCC = priv->ad_FourCC;
    cs->cs_CodecTag = priv->ad_FourCC;
    cs->cs_BlockAlign = 0;
    cs->cs_ExtraData = NULL;
    cs->cs_ExtraDataLen = 0;
    cs->cs_Flags = 0;
}

static LONG FF_PLUGIN_ENTRY
AuDemuxConfigure(struct FFInstance *inst, struct TagItem *tags)
{
    struct AuDemuxPriv *priv;
    struct TagItem *t;
    STRPTR path;
    BPTR fh;
    UBYTE hdr[24];
    LONG n;

    if (inst == NULL || inst->fi_Private == NULL || tags == NULL) {
        return 0;
    }
    priv = (struct AuDemuxPriv *)inst->fi_Private;
    if (DOSBase == NULL && inst->fi_Host != NULL) {
        DOSBase = (struct DosLibrary *)inst->fi_Host->fh_DOSBase;
    }

    /* Manual tag walk: this demuxer owns no UtilityBase. */
    path = NULL;
    for (t = tags; t->ti_Tag != TAG_DONE; t++) {
        if (t->ti_Tag == FFT_Path && t->ti_Data != 0) {
            path = (STRPTR)t->ti_Data;
        }
    }
    if (path == NULL || DOSBase == NULL) {
        return 0;   /* memory / stream source: no duration, rewind only */
    }

    /* Header + file size up front: duration and seek offsets need both. */
    fh = Open(path, MODE_OLDFILE);
    if (fh == 0) {
        return 0;
    }
    n = Read(fh, hdr, 24);
    if (n == 24 && AuParseHeader(priv, hdr, 24) == 0) {
        Seek(fh, 0, OFFSET_END);
        n = Seek(fh, 0, OFFSET_BEGINNING);
        priv->ad_FileSize = (n > 0) ? (ULONG)n : 0UL;
        priv->ad_HeaderKnown = 1;
    }
    Close(fh);

    /* The engine selects the codec by fourcc: name pcm.codec's. */
    if (priv->ad_HeaderKnown) {
        for (t = tags; t->ti_Tag != TAG_DONE; t++) {
            if (t->ti_Tag == FFT_TrackCodecFourCC && t->ti_Data != 0) {
                *(ULONG *)t->ti_Data = priv->ad_FourCC;
            } else if (t->ti_Tag == FFT_TrackCodecSetup &&
                t->ti_Data != 0) {
                AuFillSetup(priv, (struct FFCodecSetup *)t->ti_Data);
            }
        }
    }
    return 0;
}

/*
 * Payload size and bytes per sample frame. The header's data size is
 * 0xFFFFFFFF on streamed files, so fall back to file size - header.
 */
static ULONG
AuDataSize(struct AuDemuxPriv *priv)
{
    ULONG size;

    size = priv->ad_DataSize;
    if (priv->ad_FileSize > priv->ad_HeaderLen &&
        (size == 0xFFFFFFFFUL ||
         size > priv->ad_FileSize - priv->ad_HeaderLen)) {
        size = priv->ad_FileSize - priv->ad_HeaderLen;
    }
    if (size == 0xFFFFFFFFUL) {
        size = 0;
    }
    return size;
}

static ULONG
AuFrameBytes(struct AuDemuxPriv *priv)
{
    ULONG fb;

    UWORD c;

    /* Summed, not multiplied: no UtilityBase for 32-bit mul here. */
    fb = 0;
    for (c = 0; c < priv->ad_Audio.af_Channels; c++) {
        fb += (ULONG)(priv->ad_Audio.af_Bits >> 3);
    }
    return (fb != 0) ? fb : 1UL;
}

static LONG FF_PLUGIN_ENTRY
AuQueryDuration(struct FFInstance *inst, struct FFTime *out)
{
    struct AuDemuxPriv *priv;
    struct FFTime t;
    ULONG size;

    if (inst == NULL || inst->fi_Private == NULL || out == NULL) {
        return -1;
    }
    priv = (struct AuDemuxPriv *)inst->fi_Private;
    if (!priv->ad_HeaderKnown || priv->ad_Audio.af_SampleRate == 0) {
        return -1;
    }
    size = AuDataSize(priv);
    if (size == 0) {
        return -1;
    }
    /* frames = size / framebytes; usec = frames * 1e6 / rate (96-bit). */
    FFTIME_SET_USEC(&t, size);
    inst->fi_Host->fh_MulDivTime(&t, &t, 1UL, AuFrameBytes(priv));
    inst->fi_Host->fh_MulDivTime(out, &t, FF_USEC_PER_SEC,
        priv->ad_Audio.af_SampleRate);
    return 0;
}

static LONG FF_PLUGIN_ENTRY
AuQueryFormat(struct FFInstance *inst, struct TagItem *tags)
{
    struct AuDemuxPriv *priv;
    struct TagItem *t;

    if (inst == NULL || inst->fi_Private == NULL || tags == NULL) {
        return -1;
    }
    priv = (struct AuDemuxPriv *)inst->fi_Private;
    for (t = tags; t->ti_Tag != TAG_DONE; t++) {
        if (t->ti_Tag == FFT_SeekBytePos && t->ti_Data != 0) {
            *(ULONG *)t->ti_Data = priv->ad_SeekPos;
        }
    }
    return 0;
}

/*
 * Push queues the payload bytes of each source block. ad_StreamPos is
 * the file offset of the block's first byte (0 after open/rewind, the
 * seek target after AuSeek), so header bytes are skipped by position.
 * Previously Push only parsed the header and Pull forwarded nothing.
 */
static LONG FF_PLUGIN_ENTRY
AuDemuxPush(struct FFInstance *inst, struct FFBuffer *buf)
{
    struct AuDemuxPriv *priv;
    struct FFHost *host;
    const UBYTE *src;
    ULONG len;
    ULONG start;
    ULONG skip;
    ULONG keep;
    ULONG newsize;
    UBYTE *nb;

    if (inst == NULL || inst->fi_Private == NULL || buf == NULL) {
        return -1;
    }

    priv = (struct AuDemuxPriv *)inst->fi_Private;
    host = inst->fi_Host;
    src = (const UBYTE *)buf->fb_Data;
    len = buf->fb_Size;

    if (priv->ad_HeaderConsumed == 0) {
        if (AuParseHeader(priv, src, len) != 0) {
            buf->fb_Flags |= FFBF_ERROR;
            return -1;
        }
        priv->ad_HeaderConsumed = 1;
        priv->ad_StreamPos = 0;
    }

    start = priv->ad_StreamPos;
    priv->ad_StreamPos += len;
    skip = 0;
    if (start < priv->ad_HeaderLen) {
        skip = priv->ad_HeaderLen - start;
        if (skip >= len) {
            return 0;
        }
    }
    keep = len - skip;
    if (keep == 0) {
        return 0;
    }

    /* Compact, then grow the queue if the new bytes do not fit. */
    if (priv->ad_QueueRead != 0) {
        ULONG i;

        /* Overlapping move down: plain forward loop, not CopyMem. */
        for (i = priv->ad_QueueRead; i < priv->ad_QueueUsed; i++) {
            priv->ad_Queue[i - priv->ad_QueueRead] = priv->ad_Queue[i];
        }
        priv->ad_QueueUsed -= priv->ad_QueueRead;
        priv->ad_QueueRead = 0;
    }
    newsize = priv->ad_QueueUsed + keep;
    if (newsize > priv->ad_QueueSize) {
        nb = (UBYTE *)host->fh_Alloc(newsize, MEMF_ANY);
        if (nb == NULL) {
            return -1;
        }
        if (priv->ad_Queue != NULL) {
            FFCopyBytes(priv->ad_Queue, nb, priv->ad_QueueUsed);
            host->fh_Free(priv->ad_Queue, priv->ad_QueueSize);
        }
        priv->ad_Queue = nb;
        priv->ad_QueueSize = newsize;
    }
    FFCopyBytes(src + skip, priv->ad_Queue + priv->ad_QueueUsed, keep);
    priv->ad_QueueUsed += keep;
    return 0;
}

/*
 * Hand out whole sample frames, at most fb_Size/4 of them: pcm.codec
 * writes 4 output bytes per frame into an equally sized buffer, so
 * mu-law mono (1 -> 4 bytes) must not be cut short. Empty queue ->
 * -1 so the engine pushes more source data.
 */
static LONG FF_PLUGIN_ENTRY
AuDemuxPull(struct FFInstance *inst, struct FFBuffer *buf)
{
    struct AuDemuxPriv *priv;
    ULONG avail;
    ULONG fbytes;
    ULONG maxframes;
    ULONG frames;
    ULONG n;

    if (inst == NULL || inst->fi_Private == NULL || buf == NULL) {
        return -1;
    }

    priv = (struct AuDemuxPriv *)inst->fi_Private;
    if (priv->ad_HeaderConsumed == 0) {
        buf->fb_Flags |= FFBF_ERROR;
        return -1;
    }

    avail = priv->ad_QueueUsed - priv->ad_QueueRead;
    fbytes = AuFrameBytes(priv);
    maxframes = buf->fb_Size >> 2;
    n = 0;
    frames = 0;
    while (n + fbytes <= avail && frames < maxframes) {
        n += fbytes;
        frames++;
    }
    if (n == 0) {
        return -1;
    }

    FFCopyBytes(priv->ad_Queue + priv->ad_QueueRead, buf->fb_Data, n);
    priv->ad_QueueRead += n;
    if (priv->ad_QueueRead >= priv->ad_QueueUsed) {
        priv->ad_QueueRead = 0;
        priv->ad_QueueUsed = 0;
    }

    buf->fb_Size = n;
    buf->fb_Type = FFBT_PCM;
    buf->fb_Flags = 0;
    CopyMem((APTR)&priv->ad_Audio, (APTR)&buf->fb_Audio,
        sizeof(struct FFAudioFormat));
    AuFillSetup(priv, &buf->fb_CodecSetup);
    return 0;
}

static void FF_PLUGIN_ENTRY
AuDemuxClose(struct FFInstance *inst)
{
    struct FFHost *host;
    struct AuDemuxPriv *priv;

    if (inst == NULL) {
        return;
    }
    host = inst->fi_Host;
    priv = (struct AuDemuxPriv *)inst->fi_Private;

    if (priv != NULL) {
        if (priv->ad_Queue != NULL) {
            host->fh_Free(priv->ad_Queue, priv->ad_QueueSize);
        }
        host->fh_Free(priv, sizeof(struct AuDemuxPriv));
    }
    host->fh_Free(inst, sizeof(struct FFInstance));
}

/*
 * Push-fed: we never read the file during playback, so a seek just
 * computes where the source must restart and returns FFSEEK_RC_SOURCE
 * (the engine fetches FFT_SeekBytePos and byte-seeks file.source).
 * Samples are fixed size, so offset = header + floor(t*rate)*frame.
 * Target 0 restarts from byte 0 and re-parses the header; any other
 * target lands in the payload, so the header must stay "consumed".
 */
static LONG FF_PLUGIN_ENTRY
AuSeek(struct FFInstance *inst, const struct FFTime *time, ULONG flags)
{
    struct AuDemuxPriv *priv;
    struct FFTime t;
    ULONG size;
    ULONG fbytes;
    ULONG off;

    (void)flags;
    if (inst == NULL || inst->fi_Private == NULL || time == NULL) {
        return -1;
    }
    priv = (struct AuDemuxPriv *)inst->fi_Private;
    priv->ad_DataPos = 0;
    priv->ad_QueueUsed = 0;
    priv->ad_QueueRead = 0;
    if (FFTIME_IS_ZERO(time) || FFTIME_IS_NEG(time)) {
        priv->ad_HeaderConsumed = 0;
        priv->ad_SeekPos = 0;
        priv->ad_StreamPos = 0;
        return FFSEEK_RC_SOURCE;
    }
    if (!priv->ad_HeaderKnown || priv->ad_Audio.af_SampleRate == 0) {
        return -1;
    }
    size = AuDataSize(priv);
    fbytes = AuFrameBytes(priv);
    /* frames = floor(t * rate / 1e6), then bytes = frames * fbytes */
    inst->fi_Host->fh_MulDivTime(&t, time, priv->ad_Audio.af_SampleRate,
        FF_USEC_PER_SEC);
    inst->fi_Host->fh_MulDivTime(&t, &t, fbytes, 1UL);
    off = FFTIME_USEC_SAT(&t);
    if (size != 0 && off >= size) {
        return -1;   /* past the end: leave the movie where it was */
    }
    priv->ad_HeaderConsumed = 1;
    priv->ad_SeekPos = priv->ad_HeaderLen + off;
    priv->ad_StreamPos = priv->ad_SeekPos;   /* next push starts here */
    return FFSEEK_RC_SOURCE;
}
