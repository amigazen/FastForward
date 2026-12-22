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
 * mpeg_demux.c - MPEG-1 / MPEG-2 Program Stream demuxer
 *
 * Splits an MPEG-PS file (.mpg / .mpeg / VCD .dat / DVD .vob) into
 * elementary streams (audio + video PES packets) and forwards them to
 * downstream codecs as opaque FFBT_PACKET buffers.
 *
 * The structure of an MPEG-PS file is a sequence of "packs". Each pack
 * starts with a pack header (0x000001BA) followed by an optional
 * system header (0x000001BB) and then one or more PES packets:
 *
 *   00 00 01 BA  <pack hdr>     timing reference (SCR)
 *   00 00 01 BB  <sys hdr>      mux rate, stream limits (optional)
 *   00 00 01 E0  <video pkt>    elementary video stream 0 (MPEG video)
 *   00 00 01 C0  <audio pkt>    elementary audio stream 0 (MPEG audio)
 *   00 00 01 BD  <priv pkt>     private stream (AC-3, DTS, DVD subs)
 *   ...
 *   00 00 01 B9  <end>          program end code
 *
 * Streams 0xE0..0xEF are video, 0xC0..0xDF are audio, 0xBD is the
 * private stream (typically AC-3 in DVD VOBs), 0xBE is padding. PES
 * payloads are fed onwards as opaque packets; the codec downstream
 * decides how to interpret them.
 *
 * Naming credit: AMP2's parser/mpeg/mpeg.c uses the same codes (see
 * MarkdownDT/exampleplayers/amp/parser/mpeg/mpeg.h). The state machine
 * here is independent and BSD-2 licensed; the codes are public ISO
 * 13818-1 numbers.
 *
 * Limitations of this 0.1 cut:
 *   - Only the first audio (0xC0) and first video (0xE0) streams are
 *     emitted. Multi-program / multi-track PS files pick the first
 *     occurrence of each.
 *   - PTS is surfaced (relative to the file's first PTS) on audio
 *     packets and on the first video packet after a seek; DTS is
 *     ignored. Seeking is by byte position, proportional to the
 *     duration scanned from the file's first and last PTS.
 *   - MPEG-2 Transport Streams (.ts) are a separate beast (188-byte
 *     packets, PSI tables, etc.) and are out of scope for this file.
 *     They get their own ts.demux.
 */

#include <exec/types.h>
#include <exec/memory.h>
#include <dos/dos.h>
#include <proto/exec.h>
#include <proto/dos.h>
#include <proto/utility.h>

#include <libraries/ffplugin.h>
#include <libraries/fastforward.h>
#include <fastforward/ff_string.h>

#define MPS_MIME_PS    "video/mpeg-ps"
#define MPS_MIME_ES    "video/mpeg"      /* raw MPEG-1/2 video stream */
#define MPS_SEQ_HEADER   0xB3
#define MPS_ES_CHUNK     16384UL         /* bytes per elementary packet */

#define MPS_PACK_START   0xBA
#define MPS_SYSTEM       0xBB
#define MPS_PROG_END     0xB9
#define MPS_PADDING      0xBE
#define MPS_PRIVATE_1    0xBD
#define MPS_AUDIO_BASE   0xC0
#define MPS_AUDIO_MAX    0xDF
#define MPS_VIDEO_BASE   0xE0
#define MPS_VIDEO_MAX    0xEF

#define MPS_QUEUE_INIT  32768
#define MPS_QUEUE_MAX  (4UL * 1024UL * 1024UL)

/* Configure-time scan of the file head and tail for PTS / mux_rate. */
#define MPS_SCAN_LEN   (128UL * 1024UL)
#define MPS_SEQHDR_MAX 320UL   /* sequence header + quant matrices + ext */
#define MPS_GOP          0xB8

#define MPS_KIND_NONE    0
#define MPS_KIND_AUDIO   1
#define MPS_KIND_VIDEO   2

/* FourCC tags returned via FFT_TrackCodecFourCC for codec matching. */
#define MPS_FOURCC_MPGA  0x6D706761UL  /* 'mpga' */
#define MPS_FOURCC_MPGV  0x6D706776UL  /* 'mpgv' */

struct MpsDemuxPriv {
    UBYTE  *md_Queue;
    ULONG   md_QueueSize;
    ULONG   md_QueueUsed;
    ULONG   md_QueueRead;
    UBYTE   md_AudioStreamId;    /* 0 = unbound */
    UBYTE   md_VideoStreamId;    /* 0 = unbound */
    UBYTE   md_HeaderSeen;
    UBYTE   md_LastKind;         /* last extracted PES kind */
    UWORD   md_LastSize;         /* last extracted PES payload size */
    ULONG   md_TrackFilter;      /* FFT_TrackKind: 0=all 1=audio 2=video */
    UBYTE   md_Elementary;       /* raw video stream, no pack layer */
    UBYTE   md_Synced;           /* first pack header found        */
    UBYTE   md_Scanned;          /* Configure scanned the file     */
    UBYTE   md_HaveBase;         /* md_Base* holds the first PTS   */
    /*
     * Seek / duration. Positions are byte offsets in the file; PTS
     * values are 33 bits (hi bit + low 32) like ts.demux keeps them.
     */
    UBYTE   md_PesHasPts;        /* last extracted PES carried a PTS */
    UBYTE   md_VidTsPending;     /* stamp the next video PES (after seek) */
    UBYTE   md_Pad3[2];
    ULONG   md_PesPtsHi;
    ULONG   md_PesPtsLo;
    ULONG   md_BaseHi;
    ULONG   md_BaseLo;
    ULONG   md_FileSize;         /* 0 = unknown */
    ULONG   md_DataStart;        /* offset of the first pack header */
    ULONG   md_MuxRate;          /* pack mux_rate, units of 50 bytes/s */
    ULONG   md_DurMs;            /* 0 = unknown */
    ULONG   md_SeekPos;          /* FFT_SeekBytePos answer */
    struct FFTime md_Duration;   /* FFTIME_NONE if unknown */
    /*
     * Raw video (md_Elementary) has no PTS: duration and seek
     * timestamps come from GOP time codes. Such files often carry one
     * sequence header only, and mpegvideo.codec forgets it on a
     * discontinuity, so a copy is replayed in front of the first GOP
     * after a seek.
     */
    UBYTE   md_EsResync;         /* after seek: wait for a GOP header */
    UBYTE   md_Pad4;
    UWORD   md_SeqHdrLen;
    ULONG   md_FrNum;            /* frame rate from the sequence header */
    ULONG   md_FrDen;
    struct FFTime md_TcBase;     /* first GOP time code */
    UBYTE   md_SeqHdr[MPS_SEQHDR_MAX];
};

/*
 * MpsConfigure() calls GetTagData() (utility.library), so this plugin
 * must lazy-open utility.library on the first instance just like
 * mpegaudio.demux / cdxl.demux do. The plugin SCOPTIONS sets NOUTILLIB
 * but the proto/utility.h pragmas still resolve through this base.
 * MpsClose() drops the last reference.
 */
struct Library *UtilityBase = NULL;
static UWORD MpsUtilityRefCount = 0;
/* Borrowed from the host (fh_DOSBase) for the Configure-time scan. */
struct DosLibrary *DOSBase = NULL;

static CONST_STRPTR MpsTypes[] = {
    MPS_MIME_PS,
    MPS_MIME_ES,
    NULL
};

const UBYTE version[] =
    "$VER: mpeg.demux 0.1 (FastForward)";

static LONG FF_PLUGIN_ENTRY MpsProbe(struct FFHost *host,
    struct FFProbe *probe);
static struct FFInstance *FF_PLUGIN_ENTRY MpsOpen(struct FFHost *host);
static LONG FF_PLUGIN_ENTRY MpsConfigure(struct FFInstance *inst,
    struct TagItem *tags);
static LONG FF_PLUGIN_ENTRY MpsPush(struct FFInstance *inst,
    struct FFBuffer *buf);
static LONG FF_PLUGIN_ENTRY MpsPull(struct FFInstance *inst,
    struct FFBuffer *buf);
static void FF_PLUGIN_ENTRY MpsClose(struct FFInstance *inst);
static LONG FF_PLUGIN_ENTRY MpsSeek(struct FFInstance *inst,
    const struct FFTime *time, ULONG flags);
static LONG FF_PLUGIN_ENTRY MpsQueryFormat(struct FFInstance *inst,
    struct TagItem *tags);
static LONG FF_PLUGIN_ENTRY MpsQueryDuration(struct FFInstance *inst,
    struct FFTime *duration);

static LONG MpsQueueAppend(struct FFHost *host, struct MpsDemuxPriv *priv,
    const UBYTE *data, ULONG len);
static LONG MpsQueueCompact(struct MpsDemuxPriv *priv);
static LONG MpsConsumePackHeader(struct MpsDemuxPriv *priv);
static LONG MpsConsumeSystemHeader(struct MpsDemuxPriv *priv);
static LONG MpsConsumePadding(struct MpsDemuxPriv *priv);
static LONG MpsExtractPES(struct MpsDemuxPriv *priv, UBYTE *outKind,
    UBYTE **payload, ULONG *payloadLen);

struct FFPlugin MpsDemuxPlugin = {
    FF_PLUGIN_HEADER("org.amigazen.mpeg.demux", FFK_DEMUX,
                     FFC_AUDIO | FFC_VIDEO | FFC_REENTRANT | FFC_SEEK, 0, 1),
    "MPEG-1/2 Program Stream demuxer",
    MpsTypes,
    MpsProbe, MpsOpen, MpsConfigure,
    MpsPush, MpsPull, MpsClose,
    NULL, MpsSeek, MpsQueryFormat, MpsQueryDuration
};

static LONG
MpsQueueAppend(struct FFHost *host, struct MpsDemuxPriv *priv,
    const UBYTE *data, ULONG len)
{
    UBYTE *nb;
    ULONG newSize;
    ULONG free;

    if (host == NULL || priv == NULL || data == NULL || len == 0) {
        return -1;
    }

    free = priv->md_QueueSize - priv->md_QueueUsed;
    if (free < len) {
        newSize = priv->md_QueueSize;
        if (newSize == 0) {
            newSize = MPS_QUEUE_INIT;
        }
        while ((newSize - priv->md_QueueUsed) < len) {
            newSize *= 2;
            if (newSize > MPS_QUEUE_MAX) {
                return -1;
            }
        }
        nb = (UBYTE *)host->fh_Alloc(newSize, MEMF_ANY);
        if (nb == NULL) {
            return -1;
        }
        if (priv->md_Queue != NULL) {
            FFCopyBytes(priv->md_Queue, nb, priv->md_QueueUsed);
            host->fh_Free(priv->md_Queue, priv->md_QueueSize);
        }
        priv->md_Queue = nb;
        priv->md_QueueSize = newSize;
    }

    FFCopyBytes(data, priv->md_Queue + priv->md_QueueUsed, len);
    priv->md_QueueUsed += len;
    return 0;
}

static LONG
MpsQueueCompact(struct MpsDemuxPriv *priv)
{
    ULONG remaining;
    ULONG i;

    if (priv == NULL || priv->md_Queue == NULL) {
        return 0;
    }
    if (priv->md_QueueRead == 0) {
        return 0;
    }
    remaining = priv->md_QueueUsed - priv->md_QueueRead;
    for (i = 0; i < remaining; i++) {
        priv->md_Queue[i] = priv->md_Queue[priv->md_QueueRead + i];
    }
    priv->md_QueueUsed = remaining;
    priv->md_QueueRead = 0;
    return 0;
}

/*
 * MpsConsumePackHeader: skip a 0x000001BA pack header. MPEG-1 layout
 * (12 bytes) and MPEG-2 layout (14 + stuffing bytes) are both
 * supported. The first byte after the start code distinguishes:
 * top two bits 0b01 = MPEG-2, top four bits 0b0010 = MPEG-1.
 */
static LONG
MpsConsumePackHeader(struct MpsDemuxPriv *priv)
{
    UBYTE *p;
    ULONG avail;
    ULONG hdrlen;
    UBYTE stuffing;

    avail = priv->md_QueueUsed - priv->md_QueueRead;
    if (avail < 5) {
        return -1;
    }
    p = priv->md_Queue + priv->md_QueueRead + 4;

    if ((p[0] & 0xC0) == 0x40) {
        /* MPEG-2: 6-byte SCR_base/extension, 3-byte mux rate, then
         * a stuffing-length byte (low 3 bits) and that many stuffing
         * bytes of 0xFF. Total = 4 + 6 + 3 + 1 + stuffing. */
        if (avail < 4 + 6 + 3 + 1) {
            return -1;
        }
        stuffing = p[6 + 3] & 0x07;
        hdrlen = 4 + 6 + 3 + 1 + stuffing;
    } else if ((p[0] & 0xF0) == 0x20) {
        /* MPEG-1: 4-byte SCR + 3-byte mux rate. Total = 4 + 8. */
        hdrlen = 4 + 8;
    } else {
        /* Neither flavour - skip the start code and let the next
         * pass resync on a real start code further along. */
        priv->md_QueueRead += 4;
        return 0;
    }
    if (avail < hdrlen) {
        return -1;
    }
    priv->md_QueueRead += hdrlen;
    return 0;
}

/*
 * MpsConsumeSystemHeader: skip a 0x000001BB system header. Length is
 * the next big-endian U16 after the start code.
 */
static LONG
MpsConsumeSystemHeader(struct MpsDemuxPriv *priv)
{
    UBYTE *p;
    ULONG avail;
    ULONG len;

    avail = priv->md_QueueUsed - priv->md_QueueRead;
    if (avail < 6) {
        return -1;
    }
    p = priv->md_Queue + priv->md_QueueRead;
    len = ((ULONG)p[4] << 8) | (ULONG)p[5];
    if (avail < 6 + len) {
        return -1;
    }
    priv->md_QueueRead += 6 + len;
    return 0;
}

static LONG
MpsConsumePadding(struct MpsDemuxPriv *priv)
{
    UBYTE *p;
    ULONG avail;
    ULONG len;

    avail = priv->md_QueueUsed - priv->md_QueueRead;
    if (avail < 6) {
        return -1;
    }
    p = priv->md_Queue + priv->md_QueueRead;
    len = ((ULONG)p[4] << 8) | (ULONG)p[5];
    if (avail < 6 + len) {
        return -1;
    }
    priv->md_QueueRead += 6 + len;
    return 0;
}

/*
 * MpsPesPts: read the PTS of the PES packet at p (p[0..3] = 00 00 01
 * stream id), MPEG-1 or MPEG-2 header layout. Returns 1 and the 33-bit
 * value (hi bit, low 32 bits) when present; 0 otherwise. The marker
 * bits are checked so a stray start code inside payload data (the
 * tail scan walks raw bytes) is rarely taken for a timestamp.
 */
static LONG
MpsPesPts(const UBYTE *p, ULONG avail, ULONG *hi, ULONG *lo)
{
    const UBYTE *q;
    ULONG n;
    ULONG k;

    if (avail < 6 + 5) {
        return 0;
    }
    q = p + 6;
    n = avail - 6;
    if ((q[0] & 0xC0) == 0x80) {
        if (n < 3 + 5 || (q[1] & 0x80) == 0) {
            return 0;
        }
        q += 3;
    } else {
        k = 0;
        while (k < n && k < 16 && q[k] == 0xFF) {
            k++;
        }
        if (k < n && (q[k] & 0xC0) == 0x40) {
            k += 2;                    /* STD buffer fields */
        }
        if (k + 5 > n) {
            return 0;
        }
        q += k;
    }
    if ((q[0] & 0xE0) != 0x20 || (q[0] & 1) == 0 ||
        (q[2] & 1) == 0 || (q[4] & 1) == 0) {
        return 0;
    }
    *hi = ((ULONG)q[0] >> 3) & 1UL;
    *lo = ((((ULONG)q[0] >> 1) & 3UL) << 30) |
        ((ULONG)q[1] << 22) |
        (((ULONG)q[2] >> 1) << 15) |
        ((ULONG)q[3] << 7) |
        ((ULONG)q[4] >> 1);
    return 1;
}

/*
 * MpsPtsDelta: (hi:lo - bhi:blo) of two 33-bit 90 kHz values, in
 * microseconds. A value before the base clamps to zero. Same 32-bit
 * arithmetic as ts.demux's TsPtsToTime.
 */
static void
MpsPtsDelta(ULONG hi, ULONG lo, ULONG bhi, ULONG blo, struct FFTime *t)
{
    ULONG d;
    ULONG q;
    ULONG r;
    ULONG qh;
    ULONG ql;

    if (hi < bhi || (hi == bhi && lo < blo)) {
        FFTIME_SET_ZERO(t);
        return;
    }
    d = lo - blo;                      /* wraps correctly mod 2^32 */
    q = d / 9UL;
    r = d - q * 9UL;
    qh = q >> 16;
    ql = q & 0xFFFFUL;
    t->ft_Hi = (LONG)((qh * 100UL) >> 16);
    t->ft_Lo = (qh * 100UL) << 16;
    FFTIME_ADD_USEC(t, ql * 100UL + (r * 100UL) / 9UL);
}

/*
 * MpsScanBuf: walk start codes in buf. Records the first pack header
 * (offset + mux_rate) and the first PTS when asked, and raises
 * *maxHi:*maxLo to the largest PTS seen (video PTS run in display
 * order, so the last one in the file is not always the largest).
 */
static void
MpsScanBuf(struct MpsDemuxPriv *priv, const UBYTE *buf, ULONG n,
    ULONG fileOff, UBYTE head, UBYTE *haveMax, ULONG *maxHi, ULONG *maxLo)
{
    ULONG i;
    ULONG hi;
    ULONG lo;
    UBYTE sid;
    UBYTE havePack;

    havePack = (UBYTE)!head;
    for (i = 0; i + 4 <= n; i++) {
        if (buf[i] != 0 || buf[i + 1] != 0 || buf[i + 2] != 1) {
            continue;
        }
        sid = buf[i + 3];
        if (sid == MPS_PACK_START && !havePack) {
            havePack = 1;
            priv->md_DataStart = fileOff + i;
            if (i + 13 <= n) {
                if ((buf[i + 4] & 0xC0) == 0x40) {
                    priv->md_MuxRate = ((ULONG)buf[i + 10] << 14) |
                        ((ULONG)buf[i + 11] << 6) |
                        ((ULONG)buf[i + 12] >> 2);
                } else if ((buf[i + 4] & 0xF0) == 0x20) {
                    priv->md_MuxRate = (((ULONG)buf[i + 9] & 0x7FUL) << 15) |
                        ((ULONG)buf[i + 10] << 7) |
                        ((ULONG)buf[i + 11] >> 1);
                }
            }
            continue;
        }
        if (!havePack || sid < MPS_AUDIO_BASE || sid > MPS_VIDEO_MAX) {
            continue;
        }
        if (!MpsPesPts(buf + i, n - i, &hi, &lo)) {
            continue;
        }
        if (head && !priv->md_HaveBase) {
            priv->md_BaseHi = hi;
            priv->md_BaseLo = lo;
            priv->md_HaveBase = 1;
        }
        if (!*haveMax || hi > *maxHi || (hi == *maxHi && lo > *maxLo)) {
            *maxHi = hi;
            *maxLo = lo;
            *haveMax = 1;
        }
    }
}

/*
 * MpsGopTime: GOP header time code (p = the 4 bytes after 00 00 01 B8)
 * in microseconds, using the sequence header frame rate. Drop-frame
 * counting is ignored (a few ms per minute at 29.97).
 */
static void
MpsGopTime(struct MpsDemuxPriv *priv, struct FFHost *host, const UBYTE *p,
    struct FFTime *out)
{
    ULONG v;
    ULONG secs;
    struct FFTime t;
    struct FFTime f;

    v = ((ULONG)p[0] << 24) | ((ULONG)p[1] << 16) |
        ((ULONG)p[2] << 8) | (ULONG)p[3];
    secs = ((v >> 26) & 31UL) * 3600UL + ((v >> 20) & 63UL) * 60UL +
        ((v >> 13) & 63UL);
    t.ft_Hi = 0;
    t.ft_Lo = secs;
    host->fh_MulDivTime(out, &t, FF_USEC_PER_SEC, 1UL);
    if (priv->md_FrNum != 0) {
        t.ft_Lo = ((v >> 7) & 63UL) * priv->md_FrDen;
        host->fh_MulDivTime(&f, &t, FF_USEC_PER_SEC, priv->md_FrNum);
        FFTIME_ADD(out, out, &f);
    }
}

/*
 * MpsScanEsBuf: raw video. The head pass saves the sequence header
 * and frame rate and the first GOP (time code + offset); every pass
 * updates the last GOP seen.
 */
static void
MpsScanEsBuf(struct MpsDemuxPriv *priv, struct FFHost *host,
    const UBYTE *buf, ULONG n, ULONG fileOff, UBYTE head,
    ULONG *firstOff, ULONG *lastOff, struct FFTime *lastTc)
{
    static const UWORD frNum[9] = { 0, 24000, 24, 25, 30000, 30, 50,
        60000, 60 };
    ULONG i;
    ULONG k;
    UBYTE code;

    for (i = 0; i + 8 <= n; i++) {
        if (buf[i] != 0 || buf[i + 1] != 0 || buf[i + 2] != 1) {
            continue;
        }
        if (head && buf[i + 3] == MPS_SEQ_HEADER && priv->md_FrNum == 0) {
            code = (UBYTE)(buf[i + 7] & 0x0F);
            if (code >= 1 && code <= 8) {
                priv->md_FrNum = frNum[code];
                priv->md_FrDen = (frNum[code] > 1000) ? 1001UL : 1UL;
            }
            /* Header + quant matrices + extensions, up to the GOP. */
            for (k = i + 4; k + 4 <= n && k - i < MPS_SEQHDR_MAX; k++) {
                if (buf[k] == 0 && buf[k + 1] == 0 && buf[k + 2] == 1 &&
                    (buf[k + 3] == MPS_GOP || buf[k + 3] == 0)) {
                    break;
                }
            }
            if (k + 4 <= n && k - i < MPS_SEQHDR_MAX) {
                FFCopyBytes(buf + i, priv->md_SeqHdr, k - i);
                priv->md_SeqHdrLen = (UWORD)(k - i);
            }
            continue;
        }
        if (buf[i + 3] != MPS_GOP || priv->md_FrNum == 0) {
            continue;
        }
        if (head && !priv->md_HaveBase) {
            MpsGopTime(priv, host, buf + i + 4, &priv->md_TcBase);
            priv->md_HaveBase = 1;
            *firstOff = fileOff + i;
        }
        MpsGopTime(priv, host, buf + i + 4, lastTc);
        *lastOff = fileOff + i;
    }
}

/*
 * MpsScanFile: the demuxer is push-fed and never sees the whole file,
 * so read the head and tail once at Configure (the probe path asks for
 * the duration before anything plays) to learn the first and last PTS,
 * the data start and the file size. Duration = last - first PTS, or
 * size / mux_rate when the stream carries no usable PTS.
 */
static void
MpsScanFile(struct MpsDemuxPriv *priv, struct FFHost *host,
    CONST_STRPTR path)
{
    BPTR fh;
    UBYTE *buf;
    LONG n;
    LONG size;
    ULONG off;
    UBYTE haveMax;
    ULONG maxHi;
    ULONG maxLo;
    ULONG firstOff;
    ULONG lastOff;
    struct FFTime lastTc;
    struct FFTime t;

    FFTIME_SET_NONE(&priv->md_Duration);
    firstOff = 0;
    lastOff = 0;
    FFTIME_SET_ZERO(&lastTc);
    if (path == NULL || DOSBase == NULL) {
        return;
    }
    buf = (UBYTE *)host->fh_Alloc(MPS_SCAN_LEN, MEMF_ANY);
    if (buf == NULL) {
        return;
    }
    fh = Open((STRPTR)path, MODE_OLDFILE);
    if (fh == 0) {
        host->fh_Free(buf, MPS_SCAN_LEN);
        return;
    }
    haveMax = 0;
    maxHi = 0;
    maxLo = 0;
    Seek(fh, 0, OFFSET_END);
    size = Seek(fh, 0, OFFSET_BEGINNING);
    priv->md_FileSize = (size > 0) ? (ULONG)size : 0UL;
    n = Read(fh, buf, (LONG)MPS_SCAN_LEN);
    if (n > 0 && priv->md_Elementary) {
        MpsScanEsBuf(priv, host, buf, (ULONG)n, 0UL, 1,
            &firstOff, &lastOff, &lastTc);
    } else if (n > 0) {
        MpsScanBuf(priv, buf, (ULONG)n, 0UL, 1, &haveMax, &maxHi, &maxLo);
    }
    if (priv->md_FileSize > MPS_SCAN_LEN) {
        off = priv->md_FileSize - MPS_SCAN_LEN;
        if (Seek(fh, (LONG)off, OFFSET_BEGINNING) != -1) {
            n = Read(fh, buf, (LONG)MPS_SCAN_LEN);
            if (n > 0 && priv->md_Elementary) {
                MpsScanEsBuf(priv, host, buf, (ULONG)n, off, 0,
                    &firstOff, &lastOff, &lastTc);
            } else if (n > 0) {
                MpsScanBuf(priv, buf, (ULONG)n, off, 0,
                    &haveMax, &maxHi, &maxLo);
            }
        }
    }
    Close(fh);
    host->fh_Free(buf, MPS_SCAN_LEN);

    if (priv->md_Elementary && priv->md_HaveBase && lastOff > firstOff &&
        FFTIME_CMP(&lastTc, &priv->md_TcBase) > 0) {
        /*
         * Last GOP time - first, stretched over the bytes after the
         * last GOP (whose length is unknown) in proportion.
         */
        FFTIME_SUB(&t, &lastTc, &priv->md_TcBase);
        host->fh_MulDivTime(&priv->md_Duration, &t,
            priv->md_FileSize - firstOff, lastOff - firstOff);
    }
    if (!priv->md_Elementary && priv->md_HaveBase && haveMax) {
        MpsPtsDelta(maxHi, maxLo, priv->md_BaseHi, priv->md_BaseLo,
            &priv->md_Duration);
    }
    if (!priv->md_Elementary &&
        (FFTIME_IS_NONE(&priv->md_Duration) ||
         FFTIME_IS_ZERO(&priv->md_Duration)) &&
        priv->md_MuxRate != 0 && priv->md_FileSize > priv->md_DataStart) {
        /* bytes / (mux_rate * 50) s = bytes * 20000 / mux_rate us */
        t.ft_Hi = 0;
        t.ft_Lo = priv->md_FileSize - priv->md_DataStart;
        host->fh_MulDivTime(&priv->md_Duration, &t, 20000UL,
            priv->md_MuxRate);
    }
    if (FFTIME_IS_ZERO(&priv->md_Duration)) {
        FFTIME_SET_NONE(&priv->md_Duration);
    }
    if (!FFTIME_IS_NONE(&priv->md_Duration)) {
        host->fh_MulDivTime(&t, &priv->md_Duration, 1UL, 1000UL);
        priv->md_DurMs = (t.ft_Hi != 0) ? 0xFFFFFFFFUL : t.ft_Lo;
    }
}

/*
 * MpsExtractPES: locate the next non-pack / non-padding start code
 * and, if it is a complete PES packet for a stream we care about,
 * return a pointer + length to the elementary payload. Returns 0 if
 * a packet was extracted, -1 if more bytes are required, -2 on
 * permanent end-of-stream (PROG_END seen).
 *
 * Skipped headers (pack, system, padding) advance the read pointer
 * but do not produce output, so the caller can loop on -1 only when
 * out of input bytes.
 */
static LONG
MpsExtractPES(struct MpsDemuxPriv *priv, UBYTE *outKind,
    UBYTE **payload, ULONG *payloadLen)
{
    UBYTE *p;
    UBYTE *q;
    ULONG i;
    ULONG end;
    ULONG avail;
    ULONG packetLen;
    ULONG headerSkip;
    ULONG c;
    UBYTE stream;
    UBYTE flags;

    /*
     * Discard everything before the first pack header: a wrapped stream
     * (QuickTime 'MPEG' track) carries container atoms first, whose
     * bytes could otherwise be misread as PES start codes.
     */
    if (priv->md_Synced == 0) {
        end = priv->md_QueueUsed;
        for (i = priv->md_QueueRead; i + 4 <= end; i++) {
            if (priv->md_Queue[i] == 0 && priv->md_Queue[i + 1] == 0 &&
                priv->md_Queue[i + 2] == 1 &&
                priv->md_Queue[i + 3] == MPS_PACK_START) {
                break;
            }
        }
        if (i + 4 > end) {
            priv->md_QueueRead = (end >= 3) ? end - 3 : end;
            return -1;
        }
        priv->md_QueueRead = i;
        priv->md_Synced = 1;
    }

    while (1) {
        avail = priv->md_QueueUsed - priv->md_QueueRead;
        if (avail < 4) {
            return -1;
        }

        p = priv->md_Queue + priv->md_QueueRead;
        end = priv->md_QueueUsed;

        /* Resync on a 00 00 01 prefix. */
        if (!(p[0] == 0 && p[1] == 0 && p[2] == 1)) {
            for (i = priv->md_QueueRead; i + 4 <= end; i++) {
                if (priv->md_Queue[i] == 0 &&
                    priv->md_Queue[i + 1] == 0 &&
                    priv->md_Queue[i + 2] == 1) {
                    break;
                }
            }
            if (i + 4 > end) {
                priv->md_QueueRead = (end >= 3) ? end - 3 : end;
                return -1;
            }
            priv->md_QueueRead = i;
            continue;
        }

        stream = p[3];
        if (stream == MPS_PROG_END) {
            priv->md_QueueRead += 4;
            return -2;
        }
        if (stream == MPS_PACK_START) {
            if (MpsConsumePackHeader(priv) < 0) {
                return -1;
            }
            continue;
        }
        if (stream == MPS_SYSTEM) {
            if (MpsConsumeSystemHeader(priv) < 0) {
                return -1;
            }
            continue;
        }
        if (stream == MPS_PADDING) {
            if (MpsConsumePadding(priv) < 0) {
                return -1;
            }
            continue;
        }

        /* Treat everything else as a PES packet header. */
        if (avail < 6) {
            return -1;
        }
        packetLen = ((ULONG)p[4] << 8) | (ULONG)p[5];
        if (packetLen == 0 || avail < 6 + packetLen) {
            return -1;
        }

        q = p + 6;
        headerSkip = 0;

        /* MPEG-1 PES skips stuffing bytes (0xFF), then optional
         * STD buffer scale/size, then PTS/DTS. MPEG-2 PES has a
         * fixed 3-byte header (flags + length). The two are
         * distinguished by the top two bits of q[0]: 0b10 means
         * MPEG-2, otherwise MPEG-1. */
        if ((q[0] & 0xC0) == 0x80) {
            /* MPEG-2 PES: q[2] is the additional-data length. */
            if (packetLen < 3) {
                priv->md_QueueRead += 6 + packetLen;
                continue;
            }
            flags = q[1];
            (void)flags;
            headerSkip = 3 + (ULONG)q[2];
        } else {
            /* MPEG-1 PES: skip stuffing 0xFF bytes (max 16). */
            c = 0;
            while (headerSkip < packetLen && q[headerSkip] == 0xFF &&
                   c < 16) {
                headerSkip++;
                c++;
            }
            if (headerSkip < packetLen && (q[headerSkip] & 0xC0) == 0x40) {
                /* STD buffer info: 2 bytes. */
                headerSkip += 2;
            }
            if (headerSkip < packetLen) {
                if ((q[headerSkip] & 0xF0) == 0x20) {
                    /* PTS only: 5 bytes. */
                    headerSkip += 5;
                } else if ((q[headerSkip] & 0xF0) == 0x30) {
                    /* PTS + DTS: 10 bytes. */
                    headerSkip += 10;
                } else if (q[headerSkip] == 0x0F) {
                    /* No timestamps marker: 1 byte. */
                    headerSkip += 1;
                }
            }
        }

        if (headerSkip > packetLen) {
            priv->md_QueueRead += 6 + packetLen;
            continue;
        }
        priv->md_PesHasPts = (UBYTE)MpsPesPts(p, 6 + packetLen,
            &priv->md_PesPtsHi, &priv->md_PesPtsLo);

        /* Stream filter: bind the first audio (0xC0..0xDF) and the
         * first video (0xE0..0xEF) we see, drop everything else. */
        if (stream >= MPS_AUDIO_BASE && stream <= MPS_AUDIO_MAX) {
            if (priv->md_AudioStreamId == 0) {
                priv->md_AudioStreamId = stream;
            }
            if (stream != priv->md_AudioStreamId) {
                priv->md_QueueRead += 6 + packetLen;
                continue;
            }
            *outKind = MPS_KIND_AUDIO;
        } else if (stream >= MPS_VIDEO_BASE && stream <= MPS_VIDEO_MAX) {
            if (priv->md_VideoStreamId == 0) {
                priv->md_VideoStreamId = stream;
            }
            if (stream != priv->md_VideoStreamId) {
                priv->md_QueueRead += 6 + packetLen;
                continue;
            }
            *outKind = MPS_KIND_VIDEO;
        } else {
            /* Private streams, padding edge cases, etc.: drop. */
            priv->md_QueueRead += 6 + packetLen;
            continue;
        }

        *payload = q + headerSkip;
        *payloadLen = packetLen - headerSkip;
        priv->md_QueueRead += 6 + packetLen;
        return 0;
    }
}

static LONG FF_PLUGIN_ENTRY
MpsProbe(struct FFHost *host, struct FFProbe *probe)
{
    const UBYTE *p;
    ULONG i;

    (void)host;

    if (probe == NULL || probe->fp_Header == NULL || probe->fp_HeaderLen < 4) {
        return 0;
    }
    p = (const UBYTE *)probe->fp_Header;

    /*
     * A raw MPEG-1/2 video stream starts with a sequence header
     * (00 00 01 B3); check the size/rate fields are sane so a random
     * file that happens to start with that code is not claimed.
     */
    if (probe->fp_HeaderLen >= 12 && p[0] == 0 && p[1] == 0 &&
        p[2] == 1 && p[3] == MPS_SEQ_HEADER) {
        ULONG w;
        ULONG h;

        w = ((ULONG)p[4] << 4) | ((ULONG)p[5] >> 4);
        h = (((ULONG)p[5] & 0x0F) << 8) | (ULONG)p[6];
        if (w >= 16 && w <= 4096 && h >= 16 && h <= 4096 &&
            (p[7] & 0x0F) >= 1 && (p[7] & 0x0F) <= 8) {
            probe->fp_Mime = (STRPTR)MPS_MIME_ES;
            return 70;
        }
    }

    /*
     * QuickTime wrapper around a multiplexed MPEG-1 system stream: the
     * media handler subtype is 'MPEG' (component 'mhlr'). mov.demux
     * cannot split such a track, so claim the file above its score;
     * the pack layer is found by syncing to the first pack header.
     */
    if (probe->fp_HeaderLen >= 16) {
        ULONG id;

        id = ((ULONG)p[4] << 24) | ((ULONG)p[5] << 16) |
             ((ULONG)p[6] << 8) | (ULONG)p[7];
        if (id == 0x6D6F6F76UL || id == 0x66747970UL) {   /* moov, ftyp */
            for (i = 8; i + 8 <= probe->fp_HeaderLen; i++) {
                if (p[i] == 'm' && p[i + 1] == 'h' && p[i + 2] == 'l' &&
                    p[i + 3] == 'r' && p[i + 4] == 'M' && p[i + 5] == 'P' &&
                    p[i + 6] == 'E' && p[i + 7] == 'G') {
                    probe->fp_Mime = (STRPTR)MPS_MIME_PS;
                    return 110;
                }
            }
        }
    }

    /* Look for a pack-start code in the first 1 KiB. */
    for (i = 0; i + 4 <= probe->fp_HeaderLen && i < 1024; i++) {
        if (p[i] == 0 && p[i + 1] == 0 && p[i + 2] == 1 &&
            p[i + 3] == MPS_PACK_START) {
            probe->fp_Mime = (STRPTR)MPS_MIME_PS;
            return 75;
        }
    }
    return 0;
}

static struct FFInstance *FF_PLUGIN_ENTRY
MpsOpen(struct FFHost *host)
{
    struct FFInstance *in;
    struct MpsDemuxPriv *priv;

    if (host == NULL) {
        return NULL;
    }

    /*
     * Lazy-open utility.library on the first instance. MpsConfigure
     * calls GetTagData() through the proto/utility.h pragmas, which
     * jump through this UtilityBase. utility.library is V37+ ROM so
     * a failure here is treated as fatal.
     */
    if (DOSBase == NULL) {
        DOSBase = (struct DosLibrary *)host->fh_DOSBase;
    }
    if (MpsUtilityRefCount == 0) {
        UtilityBase = (struct Library *)host->fh_OpenLibrary(
            (CONST_STRPTR)"utility.library", 37);
        if (UtilityBase == NULL) {
            return NULL;
        }
    }

    in = (struct FFInstance *)host->fh_Alloc(sizeof(struct FFInstance),
        MEMF_CLEAR | MEMF_ANY);
    if (in == NULL) {
        if (MpsUtilityRefCount == 0 && UtilityBase != NULL) {
            host->fh_CloseLibrary((APTR)UtilityBase);
            UtilityBase = NULL;
        }
        return NULL;
    }

    priv = (struct MpsDemuxPriv *)host->fh_Alloc(sizeof(struct MpsDemuxPriv),
        MEMF_CLEAR | MEMF_ANY);
    if (priv == NULL) {
        host->fh_Free(in, sizeof(struct FFInstance));
        if (MpsUtilityRefCount == 0 && UtilityBase != NULL) {
            host->fh_CloseLibrary((APTR)UtilityBase);
            UtilityBase = NULL;
        }
        return NULL;
    }

    in->fi_Plugin = &MpsDemuxPlugin;
    in->fi_Host = host;
    in->fi_Private = priv;

    MpsUtilityRefCount++;
    return in;
}

static LONG FF_PLUGIN_ENTRY
MpsConfigure(struct FFInstance *inst, struct TagItem *tags)
{
    struct MpsDemuxPriv *priv;
    ULONG *outfourcc;
    struct FFCodecSetup *outsetup;
    ULONG codec_fourcc;

    if (inst == NULL || inst->fi_Private == NULL) {
        return -1;
    }
    priv = (struct MpsDemuxPriv *)inst->fi_Private;
    priv->md_TrackFilter = GetTagData(FFT_TrackKind, 0UL, tags);
    {
        CONST_STRPTR mime;

        mime = (CONST_STRPTR)GetTagData(FFT_Mime, 0UL, tags);
        priv->md_Elementary = (UBYTE)(mime != NULL &&
            FFStrEqual(mime, (CONST_STRPTR)MPS_MIME_ES));
    }
    /* PTS (program stream) or GOP time codes (raw video). */
    if (!priv->md_Scanned) {
        priv->md_Scanned = 1;
        MpsScanFile(priv, inst->fi_Host,
            (CONST_STRPTR)GetTagData(FFT_Path, 0UL, tags));
    }

    /*
     * Tell ff_pipeline.c which codec to bind on this branch. Audio
     * PES payloads go to mpegaudio.codec ('mpga'); video elementary
     * streams go to mpegvideo.codec ('mpgv').
     */
    if (priv->md_TrackFilter == 2) {
        codec_fourcc = MPS_FOURCC_MPGV;
    } else if (priv->md_TrackFilter == 1) {
        codec_fourcc = MPS_FOURCC_MPGA;
    } else {
        codec_fourcc = MPS_FOURCC_MPGV;
    }

    outfourcc = (ULONG *)GetTagData(FFT_TrackCodecFourCC, 0UL, tags);
    if (outfourcc != NULL) {
        *outfourcc = codec_fourcc;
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
        outsetup->cs_CodecFourCC = codec_fourcc;
        outsetup->cs_CodecTag = codec_fourcc;
    }
    return 0;
}

static LONG FF_PLUGIN_ENTRY
MpsPush(struct FFInstance *inst, struct FFBuffer *buf)
{
    struct MpsDemuxPriv *priv;
    struct FFHost *host;

    if (inst == NULL || inst->fi_Private == NULL || buf == NULL) {
        return -1;
    }
    priv = (struct MpsDemuxPriv *)inst->fi_Private;
    host = inst->fi_Host;

    if (buf->fb_Data != NULL && buf->fb_Size > 0) {
        if (MpsQueueAppend(host, priv,
                (const UBYTE *)buf->fb_Data, buf->fb_Size) != 0) {
            return -1;
        }
    }
    return 0;
}

static LONG FF_PLUGIN_ENTRY
MpsPull(struct FFInstance *inst, struct FFBuffer *buf)
{
    struct MpsDemuxPriv *priv;
    UBYTE kind;
    UBYTE *payload;
    ULONG payloadLen;
    LONG rc;

    if (inst == NULL || inst->fi_Private == NULL || buf == NULL) {
        return -1;
    }
    priv = (struct MpsDemuxPriv *)inst->fi_Private;

    payload = NULL;
    payloadLen = 0;
    kind = MPS_KIND_NONE;

    if (priv->md_Elementary && priv->md_EsResync &&
        priv->md_TrackFilter != 1) {
        /*
         * First packet after a seek: drop bytes up to the next GOP
         * header, then send the saved sequence header (the codec reset
         * on the discontinuity) stamped with the GOP's time code
         * relative to the first, so the codec's frame clock resumes
         * at the right media time.
         */
        UBYTE *q;
        ULONG i;
        ULONG end;

        q = priv->md_Queue;
        end = priv->md_QueueUsed;
        for (i = priv->md_QueueRead; i + 8 <= end; i++) {
            if (q[i] == 0 && q[i + 1] == 0 && q[i + 2] == 1 &&
                q[i + 3] == MPS_GOP) {
                break;
            }
        }
        if (i + 8 > end) {
            if (end >= priv->md_QueueRead + 7) {
                priv->md_QueueRead = end - 7;
            }
            buf->fb_Size = 0;
            return 0;
        }
        priv->md_QueueRead = i;
        if (buf->fb_Data == NULL || buf->fb_Size < (ULONG)priv->md_SeqHdrLen) {
            buf->fb_Flags |= FFBF_ERROR;
            return -1;
        }
        priv->md_EsResync = 0;
        priv->md_VidTsPending = 0;
        MpsGopTime(priv, inst->fi_Host, q + i + 4, &buf->fb_Timestamp);
        if (FFTIME_CMP(&buf->fb_Timestamp, &priv->md_TcBase) > 0) {
            FFTIME_SUB(&buf->fb_Timestamp, &buf->fb_Timestamp,
                &priv->md_TcBase);
        } else {
            FFTIME_SET_ZERO(&buf->fb_Timestamp);
        }
        if (priv->md_SeqHdrLen > 0) {
            FFCopyBytes(priv->md_SeqHdr, buf->fb_Data,
                (ULONG)priv->md_SeqHdrLen);
            buf->fb_Size = priv->md_SeqHdrLen;
            buf->fb_Type = FFBT_PACKET;
            buf->fb_Flags = 0;
            buf->fb_Stream = 0;
            buf->fb_Video.vf_Width = 0;
            buf->fb_Video.vf_Height = 0;
            buf->fb_Video.vf_PixelFormat = FFVF_NONE;
            buf->fb_Video.vf_FrameRateNum = 0;
            buf->fb_Video.vf_FrameRateDen = 0;
            return 0;
        }
        priv->md_VidTsPending = 1;     /* stamp the GOP chunk instead */
    }
    if (priv->md_Elementary) {
        /*
         * Raw video stream: hand over the bytes as they come, in
         * chunks. mpegvideo.codec reassembles whole pictures itself,
         * so packet boundaries need not match picture boundaries.
         */
        payloadLen = priv->md_QueueUsed - priv->md_QueueRead;
        if (payloadLen > MPS_ES_CHUNK) {
            payloadLen = MPS_ES_CHUNK;
        }
        if (priv->md_TrackFilter == 1 || payloadLen == 0) {
            buf->fb_Size = 0;
            return 0;
        }
        if (buf->fb_Data == NULL || buf->fb_Size < payloadLen) {
            buf->fb_Flags |= FFBF_ERROR;
            return -1;
        }
        FFCopyBytes(priv->md_Queue + priv->md_QueueRead, buf->fb_Data,
            payloadLen);
        priv->md_QueueRead += payloadLen;
        buf->fb_Size = payloadLen;
        buf->fb_Type = FFBT_PACKET;
        buf->fb_Flags = 0;
        buf->fb_Stream = 0;
        if (priv->md_VidTsPending) {
            priv->md_VidTsPending = 0; /* keep the GOP stamp set above */
        } else {
            FFTIME_SET_NONE(&buf->fb_Timestamp);
        }
        buf->fb_Video.vf_Width = 0;
        buf->fb_Video.vf_Height = 0;
        buf->fb_Video.vf_PixelFormat = FFVF_NONE;
        buf->fb_Video.vf_FrameRateNum = 0;
        buf->fb_Video.vf_FrameRateDen = 0;
        if (priv->md_QueueRead > (priv->md_QueueSize / 2)) {
            MpsQueueCompact(priv);
        }
        return 0;
    }

    rc = MpsExtractPES(priv, &kind, &payload, &payloadLen);
    if (rc == -2) {
        buf->fb_Size = 0;
        buf->fb_Flags |= FFBF_EOF;
        return 0;
    }
    if (rc < 0 || payload == NULL || payloadLen == 0) {
        buf->fb_Size = 0;
        return 0;
    }

    if (buf->fb_Data == NULL || buf->fb_Size < payloadLen) {
        buf->fb_Flags |= FFBF_ERROR;
        return -1;
    }

    /*
     * Honour FFT_TrackKind from Configure: audio branch (1) drops
     * video PES packets and vice versa.
     */
    if (priv->md_TrackFilter == 1 && kind != MPS_KIND_AUDIO) {
        return MpsPull(inst, buf);
    }
    if (priv->md_TrackFilter == 2 && kind != MPS_KIND_VIDEO) {
        return MpsPull(inst, buf);
    }

    FFCopyBytes(payload, buf->fb_Data, payloadLen);
    buf->fb_Size = payloadLen;
    buf->fb_Type = FFBT_PACKET;
    buf->fb_Flags = 0;
    buf->fb_Stream = (kind == MPS_KIND_VIDEO) ? 0 : 1;
    /*
     * Timestamps: PTS relative to the file's first PTS, so they stay
     * absolute media time after a seek. Video gets one only on the
     * first PES after a seek: mpegvideo.codec takes its clock base
     * from the first stamped packet and counts frames from there (a
     * PES need not start on a picture, so stamping each would be
     * wrong).
     */
    FFTIME_SET_NONE(&buf->fb_Timestamp);
    if (priv->md_PesHasPts &&
        (kind == MPS_KIND_AUDIO || priv->md_VidTsPending)) {
        if (!priv->md_HaveBase) {
            priv->md_BaseHi = priv->md_PesPtsHi;
            priv->md_BaseLo = priv->md_PesPtsLo;
            priv->md_HaveBase = 1;
        }
        MpsPtsDelta(priv->md_PesPtsHi, priv->md_PesPtsLo,
            priv->md_BaseHi, priv->md_BaseLo, &buf->fb_Timestamp);
        if (kind == MPS_KIND_VIDEO) {
            priv->md_VidTsPending = 0;
        }
    }
    priv->md_LastKind = kind;
    priv->md_LastSize = (UWORD)payloadLen;

    if (kind == MPS_KIND_VIDEO) {
        buf->fb_Video.vf_Width = 0;
        buf->fb_Video.vf_Height = 0;
        buf->fb_Video.vf_PixelFormat = FFVF_NONE;
        buf->fb_Video.vf_FrameRateNum = 25;
        buf->fb_Video.vf_FrameRateDen = 1;
    } else {
        buf->fb_Audio.af_SampleRate = 44100;
        buf->fb_Audio.af_Channels = 2;
        buf->fb_Audio.af_Format = FFAF_S16BE;
        buf->fb_Audio.af_Bits = 16;
    }

    if (priv->md_QueueRead > (priv->md_QueueSize / 2)) {
        MpsQueueCompact(priv);
    }
    return 0;
}

/*
 * Push-fed: reset the parser and ask the engine to byte-seek the
 * source (FFSEEK_RC_SOURCE, then FFT_SeekBytePos via QueryFormat).
 * Time 0 maps to byte 0 (the replay path also rewinds the source
 * itself and ignores the result). Other targets are placed
 * proportionally between the first pack header and the end of the
 * file using the scanned duration; the parser resyncs on the next
 * pack header from there.
 */
static LONG FF_PLUGIN_ENTRY
MpsSeek(struct FFInstance *inst, const struct FFTime *time, ULONG flags)
{
    struct MpsDemuxPriv *priv;
    struct FFHost *host;
    struct FFTime t;
    struct FFTime b;
    ULONG ms;
    ULONG span;

    (void)flags;
    if (inst == NULL || inst->fi_Private == NULL || time == NULL) {
        return -1;
    }
    priv = (struct MpsDemuxPriv *)inst->fi_Private;
    host = inst->fi_Host;
    if (FFTIME_IS_ZERO(time) || FFTIME_IS_NEG(time)) {
        priv->md_SeekPos = 0;
        priv->md_VidTsPending = 0;
        priv->md_EsResync = 0;
    } else {
        if (priv->md_DurMs == 0 ||
            priv->md_FileSize <= priv->md_DataStart) {
            return -1;
        }
        host->fh_MulDivTime(&t, time, 1UL, 1000UL);
        ms = (t.ft_Hi != 0) ? 0xFFFFFFFFUL : t.ft_Lo;
        if (ms > priv->md_DurMs) {
            ms = priv->md_DurMs;
        }
        span = priv->md_FileSize - priv->md_DataStart;
        t.ft_Hi = 0;
        t.ft_Lo = ms;
        host->fh_MulDivTime(&b, &t, span, priv->md_DurMs);
        priv->md_SeekPos = priv->md_DataStart +
            ((b.ft_Hi != 0 || b.ft_Lo > span) ? span : b.ft_Lo);
        priv->md_VidTsPending = 1;
        priv->md_EsResync = priv->md_Elementary;
    }
    priv->md_QueueUsed = 0;
    priv->md_QueueRead = 0;
    priv->md_HeaderSeen = 0;
    priv->md_Synced = 0;
    priv->md_PesHasPts = 0;
    return FFSEEK_RC_SOURCE;
}

/* Duration from the Configure-time scan (see MpsScanFile). */
static LONG FF_PLUGIN_ENTRY
MpsQueryDuration(struct FFInstance *inst, struct FFTime *duration)
{
    struct MpsDemuxPriv *priv;

    if (inst == NULL || inst->fi_Private == NULL || duration == NULL) {
        return -1;
    }
    priv = (struct MpsDemuxPriv *)inst->fi_Private;
    if (!priv->md_Scanned || FFTIME_IS_NONE(&priv->md_Duration)) {
        return -1;
    }
    FFTIME_COPY(duration, &priv->md_Duration);
    return 0;
}

static void FF_PLUGIN_ENTRY
MpsClose(struct FFInstance *inst)
{
    struct FFHost *host;
    struct MpsDemuxPriv *priv;

    if (inst == NULL) {
        return;
    }
    host = inst->fi_Host;
    priv = (struct MpsDemuxPriv *)inst->fi_Private;

    if (priv != NULL) {
        if (priv->md_Queue != NULL) {
            host->fh_Free(priv->md_Queue, priv->md_QueueSize);
            priv->md_Queue = NULL;
        }
        host->fh_Free(priv, sizeof(struct MpsDemuxPriv));
    }
    host->fh_Free(inst, sizeof(struct FFInstance));

    /*
     * Pair the lazy-open in MpsOpen: the last surviving instance
     * releases utility.library so plugin unload does not leak a
     * library reference.
     */
    if (MpsUtilityRefCount > 0) {
        MpsUtilityRefCount--;
        if (MpsUtilityRefCount == 0 && UtilityBase != NULL) {
            host->fh_CloseLibrary((APTR)UtilityBase);
            UtilityBase = NULL;
        }
    }
}

/*
 * Stream enumeration (ABI v1). Streams are discovered while data flows,
 * so the layout is fixed: stream 0 = video, stream 1 = audio. Packets
 * carry the same index in fb_Stream.
 */
static LONG FF_PLUGIN_ENTRY
MpsQueryFormat(struct FFInstance *inst, struct TagItem *tags)
{
    struct TagItem *iter;
    struct TagItem *t;
    ULONG *p;
    ULONG stream;
    UBYTE elementary;

    if (inst == NULL || inst->fi_Private == NULL) {
        return -1;
    }
    if (tags == NULL) {
        return 0;
    }
    elementary = ((struct MpsDemuxPriv *)inst->fi_Private)->md_Elementary;
    stream = 0;
    iter = tags;
    while ((t = NextTagItem(&iter)) != NULL) {
        if (t->ti_Tag == FFT_StreamIndex) {
            stream = t->ti_Data;
            continue;
        }
        p = (ULONG *)t->ti_Data;
        if (p == NULL) {
            continue;
        }
        switch (t->ti_Tag) {
        case FFT_StreamCount:
            *p = elementary ? 1UL : 2UL;
            break;
        case FFT_StreamKind:
            if (stream < 2UL) {
                *p = (stream == 0) ? (ULONG)FFTK_VIDEO : (ULONG)FFTK_AUDIO;
            }
            break;
        case FFT_StreamFourCC:
            if (stream < 2UL) {
                *p = (stream == 0) ? MPS_FOURCC_MPGV : MPS_FOURCC_MPGA;
            }
            break;
        case FFT_SeekBytePos:
            *p = ((struct MpsDemuxPriv *)inst->fi_Private)->md_SeekPos;
            break;
        default:
            break;
        }
    }
    return 0;
}
