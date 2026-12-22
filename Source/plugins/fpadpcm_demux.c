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
 * fpadpcm_demux.c - FP_ADPCM (FlowerPower / MT_ADPCM) audio demuxer
 *
 * FP_ADPCM is a flat Amiga sample-compression format (Christian
 * "FlowerPower" Buchner; ANSI-C re-write MT_ADPCM by Tobias Seiler,
 * Aminet util/pack). The container is trivial:
 *
 *   Offset   Size   Field
 *   0        6      Identifier ASCII "ADPCMn" where n = '2', '3' or '4'
 *                   (the compressed sample width in bits)
 *   6        4      Sample rate in Hz, big-endian
 *   10       ...    Raw FP_ADPCM payload, runs to EOF
 *
 * This demuxer recognises the magic, strips the 10-byte header and
 * forwards the payload as 'FPAD' packets. Because the file carries no
 * data-size field the payload simply runs to end of input, so - like
 * mpegaudio.demux - Pull reports a zero-length packet when the queue
 * is drained and relies on the source for overall EOF.
 *
 * The compressed sample width (2/3/4) is passed to fpadpcm.codec in
 * the spare FFAudioFormat.af_Pad slot of each packet; the codec needs
 * it to pick the right decode tables. The decoded stream is mono.
 */

#include <exec/types.h>
#include <exec/memory.h>
#include <proto/exec.h>
#include <proto/utility.h>
#include <proto/dos.h>

#include <libraries/ffplugin.h>
#include <libraries/fastforward.h>
#include <fastforward/ff_string.h>

/*
 * Configure() calls GetTagData (utility.library). LoadSeg plugins get no
 * C startup, so this demuxer must own its own _UtilityBase: lazy-open it
 * on the first instance and refcount across instances (PLUGIN_GUIDE.md
 * §2.3). Probe makes no library calls, so UtilityBase may be NULL there.
 */
struct Library *UtilityBase = NULL;
static UWORD FpAdpcmDemuxUtilityRefCount = 0;

/*
 * Configure reads the 10-byte header and file size from FFT_Path so
 * duration is known before playback; borrow the library's DOSBase
 * (fh_DOSBase) as LoadSeg plugins have no startup code.
 */
struct DosLibrary *DOSBase = NULL;

#define FF_MIME_FPADPCM   "audio/x-fp-adpcm"

/* 'FPAD' as a big-endian fourcc; matches fpadpcm.codec's "FPAD" type. */
#define FPADPCM_FOURCC    0x46504144UL

#define FPADPCM_HEADER    10UL    /* 6-byte id + 4-byte BE sample rate */

struct FpAdpcmDemuxPriv {
    struct FFAudioFormat dp_Audio;
    UBYTE               *dp_Queue;
    ULONG                dp_QueueSize;   /* allocated capacity */
    ULONG                dp_QueueUsed;   /* bytes written      */
    ULONG                dp_QueueRead;   /* bytes consumed     */
    UBYTE                dp_Bits;
    UBYTE                dp_HeaderSeen;
    UBYTE                dp_HeaderKnown; /* header read at Configure */
    UBYTE                dp_Pad;
    ULONG                dp_FileSize;    /* 0 if unknown             */
    ULONG                dp_SeekPos;     /* byte pos for the source  */
};

static CONST_STRPTR FpAdpcmDemuxTypes[] = {
    FF_MIME_FPADPCM,
    NULL
};

const UBYTE version[] =
    "$VER: fpadpcm.demux 0.1 (FastForward)";

static LONG FF_PLUGIN_ENTRY FpAdpcmDemuxProbe(struct FFHost *host,
    struct FFProbe *probe);
static struct FFInstance *FF_PLUGIN_ENTRY FpAdpcmDemuxOpen(
    struct FFHost *host);
static LONG FF_PLUGIN_ENTRY FpAdpcmDemuxConfigure(struct FFInstance *inst,
    struct TagItem *tags);
static LONG FF_PLUGIN_ENTRY FpAdpcmDemuxPush(struct FFInstance *inst,
    struct FFBuffer *buf);
static LONG FF_PLUGIN_ENTRY FpAdpcmDemuxPull(struct FFInstance *inst,
    struct FFBuffer *buf);
static LONG FF_PLUGIN_ENTRY FpAdpcmSeek(struct FFInstance *inst,
    const struct FFTime *time, ULONG flags);
static LONG FF_PLUGIN_ENTRY FpAdpcmQueryFormat(struct FFInstance *inst,
    struct TagItem *tags);
static LONG FF_PLUGIN_ENTRY FpAdpcmQueryDuration(struct FFInstance *inst,
    struct FFTime *out);
static void FF_PLUGIN_ENTRY FpAdpcmDemuxClose(struct FFInstance *inst);

struct FFPlugin FpAdpcmDemuxPlugin = {
    FF_PLUGIN_HEADER("org.amigazen.fpadpcm.demux", FFK_DEMUX,
                     FFC_AUDIO | FFC_REENTRANT | FFC_SEEK, 0, 1),
    "FP_ADPCM (FlowerPower) audio demuxer",
    FpAdpcmDemuxTypes,
    FpAdpcmDemuxProbe, FpAdpcmDemuxOpen, FpAdpcmDemuxConfigure,
    FpAdpcmDemuxPush, FpAdpcmDemuxPull, FpAdpcmDemuxClose,
    NULL, FpAdpcmSeek, FpAdpcmQueryFormat, FpAdpcmQueryDuration
};

static ULONG
FpReadBE32(const UBYTE *p)
{
    return ((ULONG)p[0] << 24) | ((ULONG)p[1] << 16) |
           ((ULONG)p[2] << 8) | (ULONG)p[3];
}

static LONG
FpIsValidId(const UBYTE *p)
{
    if (p[0] != 'A' || p[1] != 'D' || p[2] != 'P' ||
        p[3] != 'C' || p[4] != 'M') {
        return 0;
    }
    if (p[5] != '2' && p[5] != '3' && p[5] != '4') {
        return 0;
    }
    return 1;
}

static LONG
FpQueueAppend(struct FFHost *host, struct FpAdpcmDemuxPriv *priv,
    const UBYTE *data, ULONG len)
{
    if (len == 0) {
        return 0;
    }

    if (priv->dp_Queue == NULL ||
        priv->dp_QueueUsed + len > priv->dp_QueueSize) {
        ULONG newsize;
        UBYTE *nq;

        newsize = priv->dp_QueueSize;
        if (newsize == 0) {
            newsize = 16384UL;
        }
        while (priv->dp_QueueUsed + len > newsize) {
            newsize = newsize << 1;   /* power-of-two grow: no 32-bit mul */
        }
        nq = (UBYTE *)host->fh_Alloc(newsize, MEMF_ANY);
        if (nq == NULL) {
            return -1;
        }
        if (priv->dp_Queue != NULL) {
            if (priv->dp_QueueUsed > 0) {
                FFCopyBytes(priv->dp_Queue, nq, priv->dp_QueueUsed);
            }
            host->fh_Free(priv->dp_Queue, priv->dp_QueueSize);
        }
        priv->dp_Queue = nq;
        priv->dp_QueueSize = newsize;
    }

    FFCopyBytes(data, priv->dp_Queue + priv->dp_QueueUsed, len);
    priv->dp_QueueUsed += len;
    return 0;
}

static void
FpQueueCompact(struct FpAdpcmDemuxPriv *priv)
{
    ULONG remain;

    if (priv->dp_QueueRead == 0) {
        return;
    }
    remain = priv->dp_QueueUsed - priv->dp_QueueRead;
    if (remain > 0) {
        FFCopyBytes(priv->dp_Queue + priv->dp_QueueRead, priv->dp_Queue,
            remain);
    }
    priv->dp_QueueUsed = remain;
    priv->dp_QueueRead = 0;
}

static LONG FF_PLUGIN_ENTRY
FpAdpcmDemuxProbe(struct FFHost *host, struct FFProbe *probe)
{
    const UBYTE *p;

    (void)host;
    if (probe == NULL || probe->fp_Header == NULL ||
        probe->fp_HeaderLen < 6) {
        return 0;
    }

    p = (const UBYTE *)probe->fp_Header;
    if (!FpIsValidId(p)) {
        return 0;
    }

    probe->fp_Mime = (STRPTR)FF_MIME_FPADPCM;
    return 90;
}

static struct FFInstance *FF_PLUGIN_ENTRY
FpAdpcmDemuxOpen(struct FFHost *host)
{
    struct FFInstance *in;
    struct FpAdpcmDemuxPriv *priv;

    if (host == NULL) {
        return NULL;
    }

    if (FpAdpcmDemuxUtilityRefCount == 0) {
        UtilityBase = (struct Library *)host->fh_OpenLibrary(
            (CONST_STRPTR)"utility.library", 37);
        if (UtilityBase == NULL) {
            return NULL;
        }
    }

    in = (struct FFInstance *)host->fh_Alloc(sizeof(struct FFInstance),
        MEMF_CLEAR | MEMF_ANY);
    if (in == NULL) {
        if (FpAdpcmDemuxUtilityRefCount == 0 && UtilityBase != NULL) {
            host->fh_CloseLibrary((APTR)UtilityBase);
            UtilityBase = NULL;
        }
        return NULL;
    }

    priv = (struct FpAdpcmDemuxPriv *)host->fh_Alloc(
        sizeof(struct FpAdpcmDemuxPriv), MEMF_CLEAR | MEMF_ANY);
    if (priv == NULL) {
        host->fh_Free(in, sizeof(struct FFInstance));
        if (FpAdpcmDemuxUtilityRefCount == 0 && UtilityBase != NULL) {
            host->fh_CloseLibrary((APTR)UtilityBase);
            UtilityBase = NULL;
        }
        return NULL;
    }

    in->fi_Plugin = &FpAdpcmDemuxPlugin;
    in->fi_Host = host;
    in->fi_Private = priv;
    FpAdpcmDemuxUtilityRefCount++;

    return in;
}

/* Fill format fields from the 10-byte header (Pull and Configure). */
static void
FpSetFormat(struct FpAdpcmDemuxPriv *priv, const UBYTE *hdr)
{
    priv->dp_Bits = (UBYTE)(hdr[5] - '0');
    priv->dp_Audio.af_SampleRate = FpReadBE32(hdr + 6);
    priv->dp_Audio.af_Channels = 1;
    priv->dp_Audio.af_Format = FFAF_S8;
    priv->dp_Audio.af_Bits = 8;
    priv->dp_Audio.af_Pad = (UWORD)priv->dp_Bits;
}

static LONG FF_PLUGIN_ENTRY
FpAdpcmDemuxConfigure(struct FFInstance *inst, struct TagItem *tags)
{
    ULONG *outfourcc;
    struct FFCodecSetup *outsetup;
    struct FpAdpcmDemuxPriv *priv;
    STRPTR path;
    BPTR fh;
    UBYTE hdr[FPADPCM_HEADER];
    LONG n;

    path = (STRPTR)GetTagData(FFT_Path, 0UL, tags);
    if (DOSBase == NULL && inst != NULL && inst->fi_Host != NULL) {
        DOSBase = (struct DosLibrary *)inst->fi_Host->fh_DOSBase;
    }
    if (path != NULL && DOSBase != NULL && inst != NULL &&
        inst->fi_Private != NULL) {
        priv = (struct FpAdpcmDemuxPriv *)inst->fi_Private;
        fh = Open(path, MODE_OLDFILE);
        if (fh != 0) {
            n = Read(fh, hdr, (LONG)FPADPCM_HEADER);
            if (n == (LONG)FPADPCM_HEADER && FpIsValidId(hdr)) {
                FpSetFormat(priv, hdr);
                Seek(fh, 0, OFFSET_END);
                n = Seek(fh, 0, OFFSET_BEGINNING);
                priv->dp_FileSize = (n > 0) ? (ULONG)n : 0UL;
                priv->dp_HeaderKnown = 1;
            }
            Close(fh);
        }
    }

    outfourcc = (ULONG *)GetTagData(FFT_TrackCodecFourCC, 0UL, tags);
    if (outfourcc != NULL) {
        *outfourcc = FPADPCM_FOURCC;
    }
    outsetup = (struct FFCodecSetup *)GetTagData(FFT_TrackCodecSetup,
        0UL, tags);
    if (outsetup != NULL) {
        outsetup->cs_CodecFourCC = 0;
        outsetup->cs_CodecTag = 0;
        outsetup->cs_BlockAlign = 0;
        outsetup->cs_ExtraData = NULL;
        outsetup->cs_ExtraDataLen = 0;
        outsetup->cs_Flags = 0;
        outsetup->cs_CodecFourCC = FPADPCM_FOURCC;
        outsetup->cs_CodecTag = FPADPCM_FOURCC;
    }
    return 0;
}

static LONG FF_PLUGIN_ENTRY
FpAdpcmDemuxPush(struct FFInstance *inst, struct FFBuffer *buf)
{
    struct FpAdpcmDemuxPriv *priv;

    if (inst == NULL || inst->fi_Private == NULL || buf == NULL) {
        return -1;
    }
    priv = (struct FpAdpcmDemuxPriv *)inst->fi_Private;

    if (buf->fb_Data != NULL && buf->fb_Size > 0) {
        if (FpQueueAppend(inst->fi_Host, priv,
                (const UBYTE *)buf->fb_Data, buf->fb_Size) != 0) {
            return -1;
        }
    }
    return 0;
}

static LONG FF_PLUGIN_ENTRY
FpAdpcmDemuxPull(struct FFInstance *inst, struct FFBuffer *buf)
{
    struct FpAdpcmDemuxPriv *priv;
    const UBYTE *hdr;
    ULONG avail;
    ULONG cap;
    ULONG n;

    if (inst == NULL || inst->fi_Private == NULL || buf == NULL) {
        return -1;
    }
    priv = (struct FpAdpcmDemuxPriv *)inst->fi_Private;

    /* Parse and strip the fixed 10-byte header once enough has arrived. */
    if (priv->dp_HeaderSeen == 0) {
        if (priv->dp_QueueUsed - priv->dp_QueueRead < FPADPCM_HEADER) {
            buf->fb_Size = 0;
            return 0;
        }
        hdr = priv->dp_Queue + priv->dp_QueueRead;
        if (!FpIsValidId(hdr)) {
            buf->fb_Flags |= FFBF_ERROR;
            buf->fb_Size = 0;
            return -1;
        }
        FpSetFormat(priv, hdr);
        priv->dp_QueueRead += FPADPCM_HEADER;
        priv->dp_HeaderSeen = 1;
    }

    avail = priv->dp_QueueUsed - priv->dp_QueueRead;
    if (avail == 0) {
        buf->fb_Size = 0;
        return 0;
    }

    n = buf->fb_Size;
    if (n == 0 || buf->fb_Data == NULL) {
        buf->fb_Flags |= FFBF_ERROR;
        return -1;
    }

    /*
     * The codec's output buffer is the same size as this packet buffer,
     * yet 2-bit FP_ADPCM expands 8:1 (3 input bytes -> 12 samples -> 24
     * S16BE bytes). Cap each packet to 1/8th of the buffer so the worst
     * case still fits the codec's Pull buffer; >>3 keeps this off the
     * 32-bit divide path (no utility.library dependency in the demux).
     */
    cap = buf->fb_Size >> 3;
    if (cap < 3) {
        cap = 3;
    }
    if (n > cap) {
        n = cap;
    }
    if (n > avail) {
        n = avail;
    }

    FFCopyBytes(priv->dp_Queue + priv->dp_QueueRead, buf->fb_Data, n);
    priv->dp_QueueRead += n;
    buf->fb_Size = n;
    buf->fb_Type = FFBT_PACKET;
    buf->fb_Flags = 0;
    CopyMem((APTR)&priv->dp_Audio, (APTR)&buf->fb_Audio,
        sizeof(struct FFAudioFormat));
    buf->fb_CodecSetup.cs_CodecFourCC = 0;
    buf->fb_CodecSetup.cs_CodecTag = 0;
    buf->fb_CodecSetup.cs_BlockAlign = 0;
    buf->fb_CodecSetup.cs_ExtraData = NULL;
    buf->fb_CodecSetup.cs_ExtraDataLen = 0;
    buf->fb_CodecSetup.cs_Flags = 0;
    buf->fb_CodecSetup.cs_CodecFourCC = FPADPCM_FOURCC;
    buf->fb_CodecSetup.cs_CodecTag = FPADPCM_FOURCC;

    if (priv->dp_QueueRead > (priv->dp_QueueSize >> 1)) {
        FpQueueCompact(priv);
    }
    return 0;
}

static void FF_PLUGIN_ENTRY
FpAdpcmDemuxClose(struct FFInstance *inst)
{
    struct FFHost *host;
    struct FpAdpcmDemuxPriv *priv;

    if (inst == NULL) {
        return;
    }
    host = inst->fi_Host;
    priv = (struct FpAdpcmDemuxPriv *)inst->fi_Private;

    if (priv != NULL) {
        if (priv->dp_Queue != NULL) {
            host->fh_Free(priv->dp_Queue, priv->dp_QueueSize);
        }
        host->fh_Free(priv, sizeof(struct FpAdpcmDemuxPriv));
    }
    host->fh_Free(inst, sizeof(struct FFInstance));
    if (FpAdpcmDemuxUtilityRefCount > 0) {
        FpAdpcmDemuxUtilityRefCount--;
        if (FpAdpcmDemuxUtilityRefCount == 0 && UtilityBase != NULL) {
            host->fh_CloseLibrary((APTR)UtilityBase);
            UtilityBase = NULL;
        }
    }
}

/*
 * FP_ADPCM packs samples in 3-byte groups (fpadpcm.codec only decodes
 * whole groups): 24/bits samples per group, i.e. 12 / 8 / 6 for
 * 2 / 3 / 4-bit. Seek and duration work in whole groups.
 */
static ULONG
FpSamplesPerGroup(struct FpAdpcmDemuxPriv *priv)
{
    if (priv->dp_Bits == 2) return 12UL;
    if (priv->dp_Bits == 3) return 8UL;
    return 6UL;
}

static LONG FF_PLUGIN_ENTRY
FpAdpcmQueryDuration(struct FFInstance *inst, struct FFTime *out)
{
    struct FpAdpcmDemuxPriv *priv;
    struct FFTime t;

    if (inst == NULL || inst->fi_Private == NULL || out == NULL) {
        return -1;
    }
    priv = (struct FpAdpcmDemuxPriv *)inst->fi_Private;
    if (!priv->dp_HeaderKnown || priv->dp_Audio.af_SampleRate == 0 ||
        priv->dp_FileSize <= FPADPCM_HEADER) {
        return -1;
    }
    /* groups = payload / 3; samples = groups * spg; usec = samples/rate */
    FFTIME_SET_USEC(&t, priv->dp_FileSize - FPADPCM_HEADER);
    inst->fi_Host->fh_MulDivTime(&t, &t, FpSamplesPerGroup(priv), 3UL);
    inst->fi_Host->fh_MulDivTime(out, &t, FF_USEC_PER_SEC,
        priv->dp_Audio.af_SampleRate);
    return 0;
}

static LONG FF_PLUGIN_ENTRY
FpAdpcmQueryFormat(struct FFInstance *inst, struct TagItem *tags)
{
    struct FpAdpcmDemuxPriv *priv;
    ULONG *pos;

    if (inst == NULL || inst->fi_Private == NULL || tags == NULL) {
        return -1;
    }
    priv = (struct FpAdpcmDemuxPriv *)inst->fi_Private;
    pos = (ULONG *)GetTagData(FFT_SeekBytePos, 0UL, tags);
    if (pos != NULL) {
        *pos = priv->dp_SeekPos;
    }
    return 0;
}

/*
 * Push-fed: reset the queue, remember where file.source must restart
 * and return FFSEEK_RC_SOURCE. Offset = header + whole 3-byte groups
 * before the target. Target 0 restarts at byte 0 and re-reads the
 * header; elsewhere the header stays "seen" since only payload
 * arrives. The codec's predictor restarts from the old state, which
 * the format's adaptive step recovers from within a few samples.
 */
static LONG FF_PLUGIN_ENTRY
FpAdpcmSeek(struct FFInstance *inst, const struct FFTime *time, ULONG flags)
{
    struct FpAdpcmDemuxPriv *priv;
    struct FFTime t;
    ULONG off;

    (void)flags;
    if (inst == NULL || inst->fi_Private == NULL || time == NULL) {
        return -1;
    }
    priv = (struct FpAdpcmDemuxPriv *)inst->fi_Private;
    if (FFTIME_IS_ZERO(time) || FFTIME_IS_NEG(time)) {
        priv->dp_QueueUsed = 0;
        priv->dp_QueueRead = 0;
        priv->dp_HeaderSeen = 0;
        priv->dp_SeekPos = 0;
        return FFSEEK_RC_SOURCE;
    }
    if (!priv->dp_HeaderKnown || priv->dp_Audio.af_SampleRate == 0) {
        return -1;
    }
    /* samples = t*rate/1e6; groups = samples/spg; bytes = groups*3 */
    inst->fi_Host->fh_MulDivTime(&t, time, priv->dp_Audio.af_SampleRate,
        FF_USEC_PER_SEC);
    inst->fi_Host->fh_MulDivTime(&t, &t, 1UL, FpSamplesPerGroup(priv));
    inst->fi_Host->fh_MulDivTime(&t, &t, 3UL, 1UL);
    off = FFTIME_USEC_SAT(&t);
    if (priv->dp_FileSize != 0 &&
        off >= priv->dp_FileSize - FPADPCM_HEADER) {
        return -1;
    }
    priv->dp_QueueUsed = 0;
    priv->dp_QueueRead = 0;
    priv->dp_HeaderSeen = 1;
    priv->dp_SeekPos = FPADPCM_HEADER + off;
    return FFSEEK_RC_SOURCE;
}
