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
 * pcm_demux.c - demux WAV, AIFF, IFF 8SVX and IFF 16SV to PCM packets
 */

#include <exec/types.h>
#include <exec/memory.h>
#include <proto/exec.h>
#include <proto/utility.h>
#include <proto/dos.h>

#include <libraries/ffplugin.h>
#include <libraries/fastforward.h>
#include <fastforward/ff_string.h>
#include "ff_tags.h"

#define FF_LOG_COMPONENT "pcm.demux"
#include <fastforward/ff_log.h>

/* dos.library comes from the host (file header parse). */
struct DosLibrary *DOSBase = NULL;

#define PCM_DEMUX_DOS(host) \
    do { \
        if (DOSBase == NULL && (host) != NULL) { \
            DOSBase = (struct DosLibrary *)(host)->fh_DOSBase; \
        } \
    } while (0)

struct PcmDemuxPriv {
    STRPTR            dp_Mime;
    ULONG             dp_DataOffset;
    ULONG             dp_DataSize;
    ULONG             dp_StreamPos;
    struct FFAudioFormat dp_Audio;
    UBYTE             dp_HeaderDone;
    UBYTE             dp_FirstPushLogged;
    UBYTE             dp_FirstPullLogged;
    UBYTE             dp_PullEofLogged;
    UBYTE             dp_HeaderKnown;   /* format/offsets read at Configure */
    UBYTE             dp_Pad[3];
    ULONG             dp_FileSize;      /* 0 if unknown                     */
    ULONG             dp_SeekPos;       /* byte pos handed to the source    */
    UBYTE            *dp_Queue;
    ULONG             dp_QueueSize;
    ULONG             dp_QueueUsed;
    ULONG             dp_QueueRead;
    ULONG             dp_TotalPushBytes;
    ULONG             dp_TotalPullBytes;
    ULONG             dp_PushCalls;
    ULONG             dp_PullCalls;
    ULONG             dp_FourCC;        /* codec selector, see PDSetFourCC */
    ULONG             dp_BlockAlign;    /* WAV nBlockAlign                 */
    ULONG             dp_AvgBytes;      /* WAV nAvgBytesPerSec             */
    UBYTE             dp_Compressed;    /* not plain PCM: byte rate math   */
    UBYTE             dp_Pad2[3];
    struct FFTags     dp_Tags;          /* INFO / IFF text / ID3 metadata */
    struct FFTagPic   dp_Pic;           /* 'ID3 ' chunk APIC cover art     */
};

static CONST_STRPTR DemuxTypes[] = {
    FF_MIME_WAV,
    FF_MIME_AIFF,
    FF_MIME_8SVX,
    FF_MIME_16SV,
    NULL
};

const UBYTE version[] =
    "$VER: pcm.demux 0.1 (FastForward)";

static ULONG PDReadBE32(const UBYTE *p);
static ULONG PDReadLE32(const UBYTE *p);
static UWORD PDReadLE16(const UBYTE *p);
static LONG PDParseHeader(struct PcmDemuxPriv *priv, const UBYTE *data, ULONG len);
static LONG PDQueueBytes(struct FFHost *host, struct PcmDemuxPriv *priv,
    const UBYTE *data, ULONG len);
static LONG FF_PLUGIN_ENTRY DemuxProbe(struct FFHost *host,
    struct FFProbe *probe);
static struct FFInstance *FF_PLUGIN_ENTRY DemuxOpen(struct FFHost *host);
static LONG FF_PLUGIN_ENTRY DemuxConfigure(struct FFInstance *inst,
    struct TagItem *tags);
static LONG FF_PLUGIN_ENTRY DemuxPush(struct FFInstance *inst,
    struct FFBuffer *buf);
static LONG FF_PLUGIN_ENTRY DemuxPull(struct FFInstance *inst,
    struct FFBuffer *buf);
static LONG FF_PLUGIN_ENTRY PcmSeek(struct FFInstance *inst,
    const struct FFTime *time, ULONG flags);
static LONG FF_PLUGIN_ENTRY PcmQueryFormat(struct FFInstance *inst,
    struct TagItem *tags);
static LONG FF_PLUGIN_ENTRY PcmQueryDuration(struct FFInstance *inst,
    struct FFTime *out);
static void FF_PLUGIN_ENTRY DemuxClose(struct FFInstance *inst);

struct FFPlugin PcmDemuxPlugin = {
    FF_PLUGIN_HEADER("org.amigazen.pcm.demux", FFK_DEMUX,
                     FFC_AUDIO | FFC_REENTRANT | FFC_SEEK, 0, 1),
    "PCM file demuxer (WAV/AIFF/8SVX/16SV)",
    DemuxTypes,
    DemuxProbe, DemuxOpen, DemuxConfigure,
    DemuxPush, DemuxPull, DemuxClose,
    NULL, PcmSeek, PcmQueryFormat, PcmQueryDuration
};

static ULONG
PDReadBE32(const UBYTE *p)
{
    return ((ULONG)p[0] << 24) | ((ULONG)p[1] << 16) |
           ((ULONG)p[2] << 8) | (ULONG)p[3];
}

static ULONG
PDReadLE32(const UBYTE *p)
{
    return (ULONG)p[0] | ((ULONG)p[1] << 8) |
           ((ULONG)p[2] << 16) | ((ULONG)p[3] << 24);
}

static UWORD
PDReadLE16(const UBYTE *p)
{
    return (UWORD)((UWORD)p[0] | ((UWORD)p[1] << 8));
}

/*
 * WAVEFORMATEX -> codec fourcc. Follows avi.demux's convention: the
 * WAVE tag travels as 'WA' + LE16 tag, and pcm.codec / msadpcm.codec /
 * dviadpcm.codec / mpegaudio.codec list the tags they decode.
 *   0x0001 PCM (8-bit unsigned, wider signed LE)  pcm.codec
 *   0x0003 IEEE float LE (32/64)                   pcm.codec
 *   0x0006 A-law, 0x0007 mu-law                    pcm.codec
 *   0x0002 MS ADPCM                                msadpcm.codec
 *   0x0011 IMA/DVI ADPCM                           dviadpcm.codec
 *   0x0050 MPEG-1 L1/L2, 0x0055 MP3                mpegaudio.codec
 *   0xFFFE WAVE_FORMAT_EXTENSIBLE: real tag = SubFormat GUID[0..1]
 * AC-3 (0x2000) and AAC (0x00FF/0x1610) are left as their raw tags:
 * a52.codec and aac.codec want one frame per packet and a WAV data
 * chunk is an unframed byte stream, so they would not decode here.
 */
static void
PDParseWavFmt(struct PcmDemuxPriv *priv, const UBYTE *f, ULONG flen)
{
    UWORD tag;
    UWORD bits;

    if (flen < 16) {
        return;
    }
    tag = PDReadLE16(f);
    priv->dp_Audio.af_Channels = PDReadLE16(f + 2);
    priv->dp_Audio.af_SampleRate = PDReadLE32(f + 4);
    priv->dp_AvgBytes = PDReadLE32(f + 8);
    priv->dp_BlockAlign = PDReadLE16(f + 12);
    bits = PDReadLE16(f + 14);
    if (tag == 0xFFFE && flen >= 26) {
        tag = PDReadLE16(f + 24);
    }
    if (tag == 0x0006 || tag == 0x0007) {
        bits = 8;
    }
    priv->dp_Audio.af_Bits = bits;
    priv->dp_Audio.af_BlockAlign = (UWORD)priv->dp_BlockAlign;
    priv->dp_Audio.af_Format = 0;
    if (tag == 0x0001 && bits == 16) {
        priv->dp_Audio.af_Format = FFAF_S16LE;
    } else if (tag == 0x0001 && bits == 8) {
        priv->dp_Audio.af_Format = FFAF_U8;
    }
    priv->dp_FourCC = 0x57410000UL | (ULONG)tag;
    priv->dp_Compressed = (UBYTE)(tag != 0x0001 && tag != 0x0003 &&
        tag != 0x0006 && tag != 0x0007);
}

/* 80-bit IEEE extended (AIFF COMM rate) -> integer Hz, no FPU. */
static ULONG
PDReadExt80(const UBYTE *p)
{
    UWORD e;
    ULONG m;

    e = (UWORD)(((UWORD)(p[0] & 0x7F) << 8) | p[1]);
    m = PDReadBE32(p + 2);
    if (e < 16383 || e > 16383 + 31) {
        return 0;
    }
    return m >> (31 - (e - 16383));
}

static LONG
PDParseWav(struct PcmDemuxPriv *priv, const UBYTE *data, ULONG len)
{
    ULONG pos;
    ULONG id;
    ULONG chunksize;

    if (len < 12) {
        return -1;
    }

    /*
     * WAV files use the RIFF container. FourCCs ('RIFF', 'WAVE',
     * 'fmt ', 'data') are stored as literal byte sequences, so they
     * must be read MSB-first to match the natural ('RIFF') constants
     * - which is what PDReadBE32 does. Only the sizes and the fmt
     * fields (channels, sample rate, bits per sample) are stored
     * little-endian inside a WAV; those still use PDReadLE32/16.
     *
     * The previous code used PDReadLE32 for the FourCCs against the
     * MSB-first constants, so every well-formed WAV failed parse with
     * "PDParseHeader failed first 65536 bytes" even though probe had
     * already accepted the file by MIME.
     */
    if (PDReadBE32(data) != 0x52494646UL) {
        return -1;
    }
    if (PDReadBE32(data + 8) != 0x57415645UL) {
        return -1;
    }

    pos = 12;
    while (pos + 8 <= len) {
        id = PDReadBE32(data + pos);
        chunksize = PDReadLE32(data + pos + 4);
        pos += 8;

        if (id == 0x666D7420UL) {
            if (pos + 16 > len) {
                return -1;
            }
            PDParseWavFmt(priv, data + pos,
                (chunksize < len - pos) ? chunksize : len - pos);
            pos += chunksize;
            /* RIFF chunks pad to even length. */
            if (chunksize & 1) {
                pos++;
            }
        } else if (id == 0x64617461UL) {
            priv->dp_DataOffset = pos;
            priv->dp_DataSize = chunksize;
            priv->dp_HeaderDone = 1;
            return 0;
        } else {
            pos += chunksize;
            if (chunksize & 1) {
                pos++;
            }
        }
    }

    return -1;
}

/*
 * COMM: channels(2) numFrames(4) sampleSize(2) rate(ext80) and, in
 * AIFF-C, compressionType(4). The rate is the 80-bit float at +8 (the
 * BE32 at +2 is the frame count, not the rate). AIFF samples are
 * signed big-endian of any width, so 'twos' + af_Bits covers 8/16/24/
 * 32-bit; AIFF-C names its own layout:
 *   NONE/twos  signed BE      sowt  signed LE      fl32/fl64  float BE
 *   ulaw/alaw  G.711          ima4  QuickTime IMA  (ima4.codec)
 */
static LONG
PDParseAiffComm(struct PcmDemuxPriv *priv, const UBYTE *data, ULONG pos,
    ULONG len, UBYTE aifc)
{
    ULONG comp;

    if (pos + 18 > len) {
        return -1;
    }

    priv->dp_Audio.af_Channels = (UWORD)((data[pos] << 8) | data[pos + 1]);
    priv->dp_Audio.af_Bits = (UWORD)((data[pos + 6] << 8) | data[pos + 7]);
    priv->dp_Audio.af_SampleRate = PDReadExt80(data + pos + 8);
    comp = 0x74776F73UL;   /* 'twos' */
    if (aifc && pos + 22 <= len) {
        comp = PDReadBE32(data + pos + 18);
        if (comp == 0x4E4F4E45UL) {          /* 'NONE' */
            comp = 0x74776F73UL;
        } else if (comp == 0x464C3332UL) {   /* 'FL32' (older AIFC) */
            comp = 0x666C3332UL;
        } else if (comp == 0x464C3634UL) {   /* 'FL64' */
            comp = 0x666C3634UL;
        }
    }
    if (comp == 0x756C6177UL || comp == 0x616C6177UL) {
        priv->dp_Audio.af_Bits = 8;
    } else if (comp == 0x666C3332UL) {
        priv->dp_Audio.af_Bits = 32;
    } else if (comp == 0x666C3634UL) {
        priv->dp_Audio.af_Bits = 64;
    }
    priv->dp_Audio.af_Format = 0;
    if (comp == 0x74776F73UL) {
        priv->dp_Audio.af_Format = (priv->dp_Audio.af_Bits <= 8) ?
            FFAF_S8 : FFAF_S16BE;
    }
    priv->dp_FourCC = comp;
    /*
     * ima4: 34-byte packets of 64 frames per channel. Byte-rate maths
     * for seek/duration: rate * 34 / 64 per channel.
     */
    priv->dp_Compressed = (UBYTE)(comp == 0x696D6134UL);
    if (priv->dp_Compressed) {
        ULONG per;
        UWORD c;

        /* x * 34 as shifts: no utility.library mul in this plugin. */
        per = ((priv->dp_Audio.af_SampleRate >> 6) << 5) +
            ((priv->dp_Audio.af_SampleRate >> 6) << 1);
        priv->dp_BlockAlign = 0;
        priv->dp_AvgBytes = 0;
        for (c = 0; c < priv->dp_Audio.af_Channels; c++) {
            priv->dp_BlockAlign += 34UL;
            priv->dp_AvgBytes += per;
        }
    }
    return 0;
}

static LONG
PDParseAiff(struct PcmDemuxPriv *priv, const UBYTE *data, ULONG len)
{
    ULONG pos;
    ULONG form;
    ULONG id;
    ULONG chunksize;

    if (len < 12) {
        return -1;
    }

    if (PDReadBE32(data) != 0x464F524DUL) {
        return -1;
    }

    form = PDReadBE32(data + 8);
    if (form != 0x41494646UL && form != 0x41494643UL) {   /* AIFF/AIFC */
        return -1;
    }

    pos = 12;
    while (pos + 8 <= len) {
        id = PDReadBE32(data + pos);
        chunksize = PDReadBE32(data + pos + 4);
        pos += 8;

        if (id == 0x434F4D4DUL) {
            if (PDParseAiffComm(priv, data, pos, len,
                    (UBYTE)(form == 0x41494643UL)) < 0) {
                return -1;
            }
            pos += chunksize;
        } else if (id == 0x53534E44UL) {
            if (pos + 8 <= len) {
                priv->dp_DataOffset = pos + 8;
                priv->dp_DataSize = chunksize - 8;
                priv->dp_HeaderDone = 1;
                return 0;
            }
            return -1;
        } else {
            pos += chunksize;
            if (chunksize & 1) {
                pos++;
            }
        }
    }

    return -1;
}

static LONG
PDParse8svx(struct PcmDemuxPriv *priv, const UBYTE *data, ULONG len,
    UBYTE is16)
{
    ULONG pos;
    ULONG id;
    ULONG chunksize;

    if (len < 12) {
        return -1;
    }

    pos = 12;
    while (pos + 8 <= len) {
        id = PDReadBE32(data + pos);
        chunksize = PDReadBE32(data + pos + 4);
        pos += 8;

        if (id == 0x56484452UL) {
            if (pos + 20 > len) {
                return -1;
            }
            /*
             * VHDR samplesPerSec is a UWORD at +12 (the BE32 there
             * also swallowed sCompression). 8SVX bodies are SIGNED
             * 8-bit and 16SV signed 16-bit BE: 'twos' + af_Bits.
             * Fibonacci-delta (sCompression 1) is not decoded.
             */
            priv->dp_Audio.af_SampleRate =
                (ULONG)((data[pos + 12] << 8) | data[pos + 13]);
            priv->dp_Audio.af_Channels = 1;
            priv->dp_Audio.af_Bits = is16 ? 16 : 8;
            priv->dp_Audio.af_Format = is16 ? FFAF_S16BE : FFAF_S8;
            priv->dp_FourCC = 0x74776F73UL;   /* 'twos' */
            pos += chunksize;
        } else if (id == 0x424F4459UL) {
            priv->dp_DataOffset = pos;
            priv->dp_DataSize = chunksize;
            priv->dp_HeaderDone = 1;
            return 0;
        } else {
            pos += chunksize;
            if (chunksize & 1) {
                pos++;
            }
        }
    }

    return -1;
}

static LONG
PDParseHeader(struct PcmDemuxPriv *priv, const UBYTE *data, ULONG len)
{
    if (priv->dp_Mime == NULL) {
        return -1;
    }

    if (FFStrEqual(priv->dp_Mime, FF_MIME_WAV)) {
        return PDParseWav(priv, data, len);
    }
    if (FFStrEqual(priv->dp_Mime, FF_MIME_AIFF)) {
        return PDParseAiff(priv, data, len);
    }
    if (FFStrEqual(priv->dp_Mime, FF_MIME_8SVX)) {
        return PDParse8svx(priv, data, len, 0);
    }
    if (FFStrEqual(priv->dp_Mime, FF_MIME_16SV)) {
        return PDParse8svx(priv, data, len, 1);
    }

    return -1;
}

static LONG
PDQueueBytes(struct FFHost *host, struct PcmDemuxPriv *priv,
    const UBYTE *data, ULONG len)
{
    UBYTE *nb;
    ULONG newsize;

    if (len == 0) {
        return 0;
    }

    newsize = priv->dp_QueueUsed + len;
    if (newsize > priv->dp_QueueSize) {
        nb = (UBYTE *)host->fh_Alloc(newsize, MEMF_ANY);
        if (nb == NULL) {
            return -1;
        }
        if (priv->dp_Queue != NULL && priv->dp_QueueUsed > 0) {
            FFCopyBytes(priv->dp_Queue + priv->dp_QueueRead, nb,
                priv->dp_QueueUsed - priv->dp_QueueRead);
        }
        if (priv->dp_Queue != NULL) {
            host->fh_Free(priv->dp_Queue, priv->dp_QueueSize);
        }
        priv->dp_Queue = nb;
        priv->dp_QueueSize = newsize;
        priv->dp_QueueRead = 0;
    }

    FFCopyBytes(data, priv->dp_Queue + priv->dp_QueueUsed, len);
    priv->dp_QueueUsed += len;

    return 0;
}

static LONG FF_PLUGIN_ENTRY
DemuxProbe(struct FFHost *host, struct FFProbe *probe)
{
    const UBYTE *hdr;
    ULONG container;
    ULONG form;

    PCM_DEMUX_DOS(host);

    if (probe == NULL || probe->fp_Header == NULL ||
        probe->fp_HeaderLen < 12) {
        return 0;
    }

    /*
     * Datatypes-style recognition: this plugin owns its format
     * knowledge, so we inspect the bytes ourselves rather than
     * relying on an external sniffer to pre-classify the file.
     * Both RIFF (WAV) and IFF FORM (AIFF/8SVX/16SV) containers
     * keep the container tag at offset 0 and the form tag at
     * offset 8; the size between them is endian-different but we
     * never read it during recognition.
     *
     * On a match we stamp probe->fp_Mime so downstream stages
     * (FFProbe API, the pipeline's FFT_Mime hand-off to our own
     * Configure) can find out what we matched without re-parsing
     * the header.
     */
    hdr = (const UBYTE *)probe->fp_Header;
    container = PDReadBE32(hdr);
    form = PDReadBE32(hdr + 8);

    if (container == 0x52494646UL /* 'RIFF' */ &&
        form == 0x57415645UL /* 'WAVE' */) {
        probe->fp_Mime = (STRPTR)FF_MIME_WAV;
        FF_PTRACE((host, "Probe WAV -> 100"));
        return 100;
    }

    if (container == 0x464F524DUL /* 'FORM' */) {
        if (form == 0x41494646UL /* 'AIFF' */ ||
            form == 0x41494643UL /* 'AIFC' */) {
            probe->fp_Mime = (STRPTR)FF_MIME_AIFF;
            FF_PTRACE((host, "Probe AIFF -> 100"));
            return 100;
        }
        if (form == 0x38535658UL /* '8SVX' */) {
            probe->fp_Mime = (STRPTR)FF_MIME_8SVX;
            FF_PTRACE((host, "Probe 8SVX -> 100"));
            return 100;
        }
        if (form == 0x31365356UL /* '16SV' */) {
            probe->fp_Mime = (STRPTR)FF_MIME_16SV;
            FF_PTRACE((host, "Probe 16SV -> 100"));
            return 100;
        }
    }

    return 0;
}

static struct FFInstance *FF_PLUGIN_ENTRY
DemuxOpen(struct FFHost *host)
{
    struct FFInstance *in;
    struct PcmDemuxPriv *priv;

    if (host == NULL) {
        return NULL;
    }

    PCM_DEMUX_DOS(host);

    in = (struct FFInstance *)host->fh_Alloc(sizeof(struct FFInstance),
        MEMF_CLEAR | MEMF_ANY);
    if (in == NULL) {
        FFPLogError(host, "Open: instance alloc failed");
        return NULL;
    }

    priv = (struct PcmDemuxPriv *)host->fh_Alloc(sizeof(struct PcmDemuxPriv),
        MEMF_CLEAR | MEMF_ANY);
    if (priv == NULL) {
        host->fh_Free(in, sizeof(struct FFInstance));
        FFPLogError(host, "Open: priv alloc failed");
        return NULL;
    }

    in->fi_Host = host;
    in->fi_Plugin = &PcmDemuxPlugin;
    in->fi_Private = priv;

    FF_PTRACE((host, "Open inst=%lx priv=%lx", (ULONG)in, (ULONG)priv));
    return in;
}

#define PD_HEADER_SCAN 65536UL

/*
 * Metadata: walk the top-level chunks of the whole file (INFO is often
 * written after 'data'). RIFF: LIST 'INFO', 'id3 '. IFF FORM (AIFF,
 * 8SVX): NAME, AUTH, '(c) ', ANNO, 'ID3 '. buf is PD_HEADER_SCAN bytes
 * of scratch; file position is left undefined.
 */
static void
PDReadTags(struct FFHost *host, struct PcmDemuxPriv *priv, BPTR fh,
    UBYTE *buf)
{
    UBYTE h[12];
    ULONG pos;
    ULONG cs;
    ULONG id;
    ULONG n;
    ULONG count;
    UBYTE riff;
    int key;

    if (Seek(fh, 0, OFFSET_BEGINNING) == -1 || Read(fh, h, 12) != 12) {
        return;
    }
    riff = (UBYTE)(PDReadBE32(h) == 0x52494646UL);
    if (!riff && PDReadBE32(h) != 0x464F524DUL) {
        return;
    }
    pos = 12;
    for (count = 0; count < 256 && pos + 8 <= priv->dp_FileSize; count++) {
        if (Seek(fh, (LONG)pos, OFFSET_BEGINNING) == -1 ||
            Read(fh, h, 12) < 8) {
            break;
        }
        id = PDReadBE32(h);
        cs = riff ? PDReadLE32(h + 4) : PDReadBE32(h + 4);
        if (cs > priv->dp_FileSize - pos - 8) {
            cs = priv->dp_FileSize - pos - 8;   /* streamed / truncated */
        }
        n = (cs > PD_HEADER_SCAN) ? PD_HEADER_SCAN : cs;
        key = -1;
        if (riff && id == 0x4C495354UL && cs > 4 &&           /* LIST */
            PDReadBE32(h + 8) == 0x494E464FUL) {               /* INFO */
            if (Seek(fh, (LONG)(pos + 12), OFFSET_BEGINNING) != -1 &&
                Read(fh, buf, (LONG)(n - 4)) == (LONG)(n - 4)) {
                FFTagRiffInfo(&priv->dp_Tags, buf, n - 4);
            }
        } else if (id == 0x69643320UL || id == 0x49443320UL) { /* id3/ID3 */
            if (Seek(fh, (LONG)(pos + 8), OFFSET_BEGINNING) != -1 &&
                Read(fh, buf, (LONG)n) == (LONG)n) {
                FFTagID3v2(&priv->dp_Tags, buf, n);
            }
            FFTagID3Pic(host, &priv->dp_Pic, fh, pos + 8);
            if (priv->dp_Pic.tp_Buf != NULL) {
                FFPLogDebug(host, "cover art: %s %lu bytes type %lu",
                    (ULONG)(priv->dp_Pic.tp_Pic.fp_Mime != NULL ?
                        priv->dp_Pic.tp_Pic.fp_Mime : (STRPTR)"?"),
                    priv->dp_Pic.tp_Pic.fp_Size,
                    priv->dp_Pic.tp_Pic.fp_Type);
            }
        } else if (!riff) {
            if (id == 0x4E414D45UL) key = FFTAG_TITLE;          /* NAME */
            else if (id == 0x41555448UL) key = FFTAG_ARTIST;    /* AUTH */
            else if (id == 0x28632920UL) key = FFTAG_COPYRIGHT; /* (c)  */
            else if (id == 0x414E4E4FUL) key = FFTAG_COMMENT;   /* ANNO */
            if (key >= 0) {
                if (n > FFTAG_LEN * 2) {
                    n = FFTAG_LEN * 2;
                }
                if (Seek(fh, (LONG)(pos + 8), OFFSET_BEGINNING) != -1 &&
                    Read(fh, buf, (LONG)n) == (LONG)n) {
                    FFTagPut(&priv->dp_Tags, key, buf, n, FFTAG_ENC_AUTO, 0);
                }
            }
        }
        pos += 8 + cs + (cs & 1);
    }
}

static void
PDReadHeaderFromFile(struct FFHost *host, struct PcmDemuxPriv *priv,
    STRPTR path)
{
    BPTR fh;
    UBYTE *scan;
    LONG got;
    LONG end;

    if (DOSBase == NULL || host == NULL) {
        return;
    }
    fh = Open(path, MODE_OLDFILE);
    if (fh == 0) {
        return;
    }
    scan = (UBYTE *)host->fh_Alloc(PD_HEADER_SCAN, MEMF_ANY);
    if (scan != NULL) {
        got = Read(fh, scan, PD_HEADER_SCAN);
        if (got > 0 && PDParseHeader(priv, scan, (ULONG)got) == 0) {
            priv->dp_HeaderKnown = 1;
            Seek(fh, 0, OFFSET_END);
            end = Seek(fh, 0, OFFSET_BEGINNING);
            priv->dp_FileSize = (end > 0) ? (ULONG)end : 0UL;
            PDReadTags(host, priv, fh, scan);
        }
        priv->dp_HeaderDone = 0;
        host->fh_Free(scan, PD_HEADER_SCAN);
    }
    Close(fh);
}

static void
PDFillSetup(struct PcmDemuxPriv *priv, struct FFCodecSetup *cs)
{
    cs->cs_CodecFourCC = priv->dp_FourCC;
    cs->cs_CodecTag = priv->dp_FourCC;
    cs->cs_BlockAlign = priv->dp_BlockAlign;
    cs->cs_ExtraData = NULL;
    cs->cs_ExtraDataLen = 0;
    cs->cs_Flags = 0;
}

/*
 * Bytes per sample frame. Added up rather than multiplied: this demuxer
 * owns no UtilityBase, and SAS/C routes 32-bit mul through it.
 */
static ULONG
PDFrameBytes(struct PcmDemuxPriv *priv)
{
    ULONG fb;
    UWORD c;

    fb = 0;
    for (c = 0; c < priv->dp_Audio.af_Channels; c++) {
        fb += (ULONG)((priv->dp_Audio.af_Bits + 7) >> 3);
    }
    return (fb != 0) ? fb : 1UL;
}

/* data chunk size, clamped to the file (streamed WAVs write 0 / ~0). */
static ULONG
PDDataSize(struct PcmDemuxPriv *priv)
{
    ULONG size;

    size = priv->dp_DataSize;
    if (priv->dp_FileSize > priv->dp_DataOffset &&
        (size == 0 || size > priv->dp_FileSize - priv->dp_DataOffset)) {
        size = priv->dp_FileSize - priv->dp_DataOffset;
    }
    if (size == 0xFFFFFFFFUL) {
        size = 0;
    }
    return size;
}

static LONG FF_PLUGIN_ENTRY
PcmQueryDuration(struct FFInstance *inst, struct FFTime *out)
{
    struct PcmDemuxPriv *priv;
    struct FFTime t;
    ULONG size;

    if (inst == NULL || inst->fi_Private == NULL || out == NULL) {
        return -1;
    }
    priv = (struct PcmDemuxPriv *)inst->fi_Private;
    if ((!priv->dp_HeaderKnown && !priv->dp_HeaderDone) ||
        priv->dp_Audio.af_SampleRate == 0) {
        return -1;
    }
    size = PDDataSize(priv);
    if (size == 0) {
        return -1;
    }
    FFTIME_SET_USEC(&t, size);
    if (priv->dp_Compressed) {
        /* ADPCM / MP3 / ima4: no fixed frame size, use the byte rate. */
        if (priv->dp_AvgBytes == 0) {
            return -1;
        }
        inst->fi_Host->fh_MulDivTime(out, &t, FF_USEC_PER_SEC,
            priv->dp_AvgBytes);
        return 0;
    }
    inst->fi_Host->fh_MulDivTime(&t, &t, 1UL, PDFrameBytes(priv));
    inst->fi_Host->fh_MulDivTime(out, &t, FF_USEC_PER_SEC,
        priv->dp_Audio.af_SampleRate);
    return 0;
}

static LONG FF_PLUGIN_ENTRY
PcmQueryFormat(struct FFInstance *inst, struct TagItem *tags)
{
    struct PcmDemuxPriv *priv;
    struct TagItem *t;

    if (inst == NULL || inst->fi_Private == NULL || tags == NULL) {
        return -1;
    }
    priv = (struct PcmDemuxPriv *)inst->fi_Private;
    for (t = tags; t->ti_Tag != TAG_DONE; t++) {
        if (t->ti_Tag == FFT_SeekBytePos && t->ti_Data != 0) {
            *(ULONG *)t->ti_Data = priv->dp_SeekPos;
        } else if (!FFTagPicQuery(&priv->dp_Pic, t)) {
            FFTagQuery(&priv->dp_Tags, t);
        }
    }
    return 0;
}

static LONG FF_PLUGIN_ENTRY
DemuxConfigure(struct FFInstance *inst, struct TagItem *tags)
{
    struct PcmDemuxPriv *priv;
    struct TagItem *t;
    ULONG len;
    STRPTR mime;

    if (inst == NULL || inst->fi_Private == NULL) {
        return -1;
    }

    if (inst->fi_Host != NULL) {
        PCM_DEMUX_DOS(inst->fi_Host);
    }

    priv = (struct PcmDemuxPriv *)inst->fi_Private;
    mime = NULL;

    /*
     * Manual TagItem walk: plugins do not own a UtilityBase handle of
     * their own (utility.library is opened by fastforward.library and
     * exposed via host services). The walker is tiny and matches the
     * style used inside text.datatype subclasses for the same reason.
     */
    for (t = tags; t->ti_Tag != TAG_DONE; t++) {
        if (t->ti_Tag == FFT_Mime && t->ti_Data != 0) {
            mime = (STRPTR)t->ti_Data;
        }
    }

    if (mime == NULL) {
        FFPLogError(inst->fi_Host, "Configure: no FFT_Mime tag");
        return -1;
    }

    len = FFStrLen(mime);
    priv->dp_Mime = (STRPTR)inst->fi_Host->fh_Alloc(len + 1, MEMF_ANY);
    if (priv->dp_Mime == NULL) {
        FFPLogError(inst->fi_Host, "Configure: mime alloc failed");
        return -1;
    }
    FFStrCopy(priv->dp_Mime, mime);

    /*
     * Parse the header straight from the file now so duration (and seek
     * offsets) are known before anything is pushed - the probe queries
     * duration right after Configure. The push path still re-parses
     * from the first pushed buffer, so restore dp_HeaderDone after.
     */
    for (t = tags; t->ti_Tag != TAG_DONE; t++) {
        if (t->ti_Tag == FFT_Path && t->ti_Data != 0) {
            PDReadHeaderFromFile(inst->fi_Host, priv, (STRPTR)t->ti_Data);
        }
    }

    /*
     * Name the codec: the engine picks it by fourcc (FFT_TrackCodec*),
     * so 24-bit / float / G.711 / ADPCM / MP3-in-WAV each reach the
     * right decoder. Only known once the header came from FFT_Path.
     */
    for (t = tags; t->ti_Tag != TAG_DONE; t++) {
        if (t->ti_Tag == FFT_TrackCodecFourCC && t->ti_Data != 0 &&
            priv->dp_FourCC != 0) {
            *(ULONG *)t->ti_Data = priv->dp_FourCC;
        } else if (t->ti_Tag == FFT_TrackCodecSetup && t->ti_Data != 0 &&
            priv->dp_FourCC != 0) {
            PDFillSetup(priv, (struct FFCodecSetup *)t->ti_Data);
        }
    }

    FFPLogDebug(inst->fi_Host, "Configure mime='%s' fourcc=%lx",
        (ULONG)priv->dp_Mime, priv->dp_FourCC);
    return 0;
}

static LONG FF_PLUGIN_ENTRY
DemuxPush(struct FFInstance *inst, struct FFBuffer *buf)
{
    struct PcmDemuxPriv *priv;
    ULONG start;
    ULONG end;
    ULONG off;
    ULONG copylen;
    const UBYTE *pcm;
    LONG err;

    if (inst == NULL || inst->fi_Private == NULL || buf == NULL) {
        return -1;
    }

    priv = (struct PcmDemuxPriv *)inst->fi_Private;
    priv->dp_PushCalls++;
    priv->dp_TotalPushBytes += buf->fb_Size;

    if (!priv->dp_FirstPushLogged) {
        priv->dp_FirstPushLogged = 1;
        FF_PTRACE((inst->fi_Host, "first Push size=%ld headerDone=%ld",
            (LONG)buf->fb_Size, (LONG)priv->dp_HeaderDone));
    }

    if (!priv->dp_HeaderDone) {
        if (PDParseHeader(priv, (const UBYTE *)buf->fb_Data,
                buf->fb_Size) < 0) {
            FFPLogError(inst->fi_Host, "header parse failed size=%ld",
                (LONG)buf->fb_Size);
            return -1;
        }
        FFPLogDebug(inst->fi_Host,
            "header parsed dataOff=%ld dataSize=%ld"
            " rate=%ld ch=%ld",
            (LONG)priv->dp_DataOffset, (LONG)priv->dp_DataSize,
            (LONG)priv->dp_Audio.af_SampleRate,
            (LONG)priv->dp_Audio.af_Channels);
    }

    start = priv->dp_StreamPos;
    end = priv->dp_StreamPos + buf->fb_Size;
    priv->dp_StreamPos = end;

    if (end <= priv->dp_DataOffset) {
        return 0;
    }

    if (start < priv->dp_DataOffset) {
        off = priv->dp_DataOffset - start;
    } else {
        off = 0;
    }

    pcm = ((const UBYTE *)buf->fb_Data) + off;
    copylen = buf->fb_Size - off;

    if (start + copylen > priv->dp_DataOffset + priv->dp_DataSize) {
        copylen = priv->dp_DataOffset + priv->dp_DataSize - start - off;
    }

    err = PDQueueBytes(inst->fi_Host, priv, pcm, copylen);
    if (err < 0) {
        FFPLogError(inst->fi_Host, "queue failed len=%ld", (LONG)copylen);
    }
    return err;
}

static LONG FF_PLUGIN_ENTRY
DemuxPull(struct FFInstance *inst, struct FFBuffer *buf)
{
    struct PcmDemuxPriv *priv;
    ULONG avail;
    ULONG n;

    if (inst == NULL || inst->fi_Private == NULL || buf == NULL) {
        return -1;
    }

    priv = (struct PcmDemuxPriv *)inst->fi_Private;
    priv->dp_PullCalls++;
    avail = priv->dp_QueueUsed - priv->dp_QueueRead;

    if (avail == 0) {
        if (priv->dp_HeaderDone &&
            priv->dp_StreamPos >=
            priv->dp_DataOffset + priv->dp_DataSize) {
            buf->fb_Flags = FFBF_EOF;
            buf->fb_Size = 0;
            if (!priv->dp_PullEofLogged) {
                priv->dp_PullEofLogged = 1;
                FFPLogDebug(inst->fi_Host, "EOF pullBytes=%ld pullCalls=%ld",
                    (LONG)priv->dp_TotalPullBytes,
                    (LONG)priv->dp_PullCalls);
            }
            return 0;
        }
        return -1;
    }

    /*
     * The engine pulls the codec into a buffer the same size as this
     * one and pcm.codec / the ADPCM codecs truncate or drop what does
     * not fit, so hand out no more input than expands into it:
     *   PCM:        whole frames only (24-bit must not split), and at
     *               most fb_Size/4 frames (output is 4 bytes a frame)
     *   compressed: fb_Size/8 bytes (4-bit ADPCM mono -> S16 stereo
     *               is 8x); the codecs carry partial blocks.
     */
    n = buf->fb_Size;
    if (n > avail) {
        n = avail;
    }
    if (priv->dp_Compressed) {
        if (n > (buf->fb_Size >> 3)) {
            n = buf->fb_Size >> 3;
        }
        /* ima4.codec has no partial-packet carry: whole packets only. */
        if (priv->dp_FourCC == 0x696D6134UL && priv->dp_BlockAlign != 0) {
            ULONG aligned;

            aligned = 0;
            while (aligned + priv->dp_BlockAlign <= n) {
                aligned += priv->dp_BlockAlign;
            }
            n = aligned;
        }
    } else {
        ULONG fbytes;
        ULONG frames;
        ULONG maxframes;
        ULONG aligned;

        fbytes = PDFrameBytes(priv);
        maxframes = buf->fb_Size >> 2;
        frames = 0;
        aligned = 0;
        while (aligned + fbytes <= n && frames < maxframes) {
            aligned += fbytes;
            frames++;
        }
        n = aligned;
    }
    if (n == 0) {
        /* Partial frame left: wait for more bytes, or drop it at EOF. */
        if (priv->dp_HeaderDone && priv->dp_StreamPos >=
            priv->dp_DataOffset + priv->dp_DataSize) {
            priv->dp_QueueRead = 0;
            priv->dp_QueueUsed = 0;
            buf->fb_Flags = FFBF_EOF;
            buf->fb_Size = 0;
            return 0;
        }
        return -1;
    }

    FFCopyBytes(priv->dp_Queue + priv->dp_QueueRead, buf->fb_Data, n);
    priv->dp_QueueRead += n;
    priv->dp_TotalPullBytes += n;
    buf->fb_Size = n;
    buf->fb_Type = FFBT_PCM;
    buf->fb_Flags = 0;
    CopyMem((APTR)&priv->dp_Audio, (APTR)&buf->fb_Audio,
        sizeof(struct FFAudioFormat));
    if (priv->dp_FourCC != 0) {
        PDFillSetup(priv, &buf->fb_CodecSetup);
    }

    if (priv->dp_QueueRead >= priv->dp_QueueUsed) {
        priv->dp_QueueRead = 0;
        priv->dp_QueueUsed = 0;
    }

    if (!priv->dp_FirstPullLogged) {
        priv->dp_FirstPullLogged = 1;
        FF_PTRACE((inst->fi_Host, "first Pull bytes=%ld rate=%ld ch=%ld"
            " bits=%ld", (LONG)n,
            (LONG)priv->dp_Audio.af_SampleRate,
            (LONG)priv->dp_Audio.af_Channels,
            (LONG)priv->dp_Audio.af_Bits));
    }

    return 0;
}

static void FF_PLUGIN_ENTRY
DemuxClose(struct FFInstance *inst)
{
    struct PcmDemuxPriv *priv;
    struct FFHost *host;

    if (inst == NULL || inst->fi_Private == NULL) {
        return;
    }

    host = inst->fi_Host;
    priv = (struct PcmDemuxPriv *)inst->fi_Private;

    FFPLogDebug(host, "Close pushBytes=%ld pullBytes=%ld pushCalls=%ld"
        " pullCalls=%ld",
        (LONG)priv->dp_TotalPushBytes,
        (LONG)priv->dp_TotalPullBytes,
        (LONG)priv->dp_PushCalls,
        (LONG)priv->dp_PullCalls);

    if (priv->dp_Mime != NULL) {
        host->fh_Free(priv->dp_Mime, FFStrLen(priv->dp_Mime) + 1);
    }
    if (priv->dp_Queue != NULL) {
        host->fh_Free(priv->dp_Queue, priv->dp_QueueSize);
    }
    FFTagPicFree(host, &priv->dp_Pic);

    host->fh_Free(priv, sizeof(struct PcmDemuxPriv));
    host->fh_Free(inst, sizeof(struct FFInstance));
}

/*
 * Push-fed: file.source feeds us, so a seek resets the queue, records
 * the byte offset the source must restart from and returns
 * FFSEEK_RC_SOURCE (the engine reads FFT_SeekBytePos and byte-seeks
 * the source). PCM frames are fixed size, so
 * offset = data_start + floor(t * rate) * frame_bytes.
 * dp_StreamPos is the file position of the next pushed byte, which is
 * what DemuxPush uses to skip the header and stop at the data end.
 * Target 0 restarts at byte 0 and re-parses the header as before.
 */
static LONG FF_PLUGIN_ENTRY
PcmSeek(struct FFInstance *inst, const struct FFTime *time, ULONG flags)
{
    struct PcmDemuxPriv *priv;
    struct FFTime t;
    ULONG size;
    ULONG off;

    (void)flags;
    if (inst == NULL || inst->fi_Private == NULL || time == NULL) {
        return -1;
    }
    priv = (struct PcmDemuxPriv *)inst->fi_Private;
    if (FFTIME_IS_ZERO(time) || FFTIME_IS_NEG(time)) {
        priv->dp_HeaderDone = 0;
        priv->dp_StreamPos = 0;
        priv->dp_QueueUsed = 0;
        priv->dp_QueueRead = 0;
        priv->dp_PullEofLogged = 0;
        priv->dp_SeekPos = 0;
        return FFSEEK_RC_SOURCE;
    }
    if ((!priv->dp_HeaderKnown && !priv->dp_HeaderDone) ||
        priv->dp_Audio.af_SampleRate == 0) {
        return -1;
    }
    size = PDDataSize(priv);
    if (priv->dp_Compressed) {
        /*
         * Block codecs: offset = floor(t * byterate / align) * align so
         * the codec restarts on a block header (ADPCM) or near a frame
         * sync (MP3 resyncs itself).
         */
        if (priv->dp_AvgBytes == 0) {
            return -1;
        }
        inst->fi_Host->fh_MulDivTime(&t, time, priv->dp_AvgBytes,
            FF_USEC_PER_SEC);
        if (priv->dp_BlockAlign > 1) {
            inst->fi_Host->fh_MulDivTime(&t, &t, 1UL, priv->dp_BlockAlign);
            inst->fi_Host->fh_MulDivTime(&t, &t, priv->dp_BlockAlign, 1UL);
        }
    } else {
        inst->fi_Host->fh_MulDivTime(&t, time,
            priv->dp_Audio.af_SampleRate, FF_USEC_PER_SEC);
        inst->fi_Host->fh_MulDivTime(&t, &t, PDFrameBytes(priv), 1UL);
    }
    off = FFTIME_USEC_SAT(&t);
    if (size != 0 && off >= size) {
        return -1;   /* past the end: the engine stays put */
    }
    priv->dp_HeaderDone = 1;
    priv->dp_StreamPos = priv->dp_DataOffset + off;
    priv->dp_QueueUsed = 0;
    priv->dp_QueueRead = 0;
    priv->dp_PullEofLogged = 0;
    priv->dp_SeekPos = priv->dp_StreamPos;
    return FFSEEK_RC_SOURCE;
}
