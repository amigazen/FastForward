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
 * mpegaudio_demux.c - MPEG audio elementary-stream frame parser
 *
 * Demuxes raw MPEG audio bitstreams (MP1 / MP2 / MP3) into per-frame
 * packets. Recognises:
 *
 *   - MPEG-1 Layer I / II / III
 *   - MPEG-2 (LSF) Layer I / II / III
 *   - MPEG-2.5 (unofficial extension) Layer I / II / III
 *
 * Because the format is a bare sequence of frames, the demux's job is
 * to (a) sniff for sync, (b) decode a four-byte header to discover
 * each frame's size, and (c) emit that frame as a single packet to
 * the downstream codec. ID3v2 tags at the start of the file (10-byte
 * "ID3" magic + size field) and ID3v1 trailers (last 128 bytes "TAG")
 * are skipped. Free-bitrate streams are not supported; bitrate index
 * 0 frames are dropped (the codec is supposed to compute their length
 * from sync-to-sync distance, but that is rare in practice and adds a
 * second pass we have no need for today).
 *
 * Header layout (32 bits, big-endian over the wire):
 *
 *   bits 31..21  sync word (must equal 0x7FF, all ones)
 *   bits 20..19  version (00=2.5, 01=res, 10=2, 11=1)
 *   bits 18..17  layer (00=res, 01=L3, 10=L2, 11=L1)
 *   bit  16      protection (0=CRC follows, 1=no CRC)
 *   bits 15..12  bitrate index
 *   bits 11..10  sample rate index
 *   bit  9       padding bit
 *   bit  8       private bit
 *   bits 7..6    channel mode (00=stereo, 01=joint, 10=dual, 11=mono)
 *   bits 5..4    mode extension (joint stereo only)
 *   bit  3       copyright
 *   bit  2       original
 *   bits 1..0    emphasis
 *
 * Frame size formulas:
 *
 *   L1     : framesize = (12 * br / sr + pad) * 4
 *   L2/L3 V1: framesize = 144 * br / sr + pad
 *   L3 V2/V2.5: framesize = 72 * br / sr + pad
 *
 * Where br is in bits/sec and sr is in Hz. We work in kbps and Hz so
 * the constants above shift accordingly.
 *
 * No decoder lives here. Frames are forwarded as FFBT_PACKET buffers
 * with the negotiated FFAudioFormat in fb_Audio so the downstream
 * mpega.codec can configure its output without re-reading headers.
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
#define FF_LOG_COMPONENT "mpegaudio.demux"
#include <fastforward/ff_log.h>
#include "ff_tags.h"

#define MPA_MIME_MP3   "audio/mpeg"

/* FourCC tags for mpegaudio.codec matching. */
#define MPA_FOURCC_MPGA  0x6D706761UL  /* 'mpga' */
#define MPA_FOURCC_MP1   0x6D703120UL  /* 'mp1 ' */
#define MPA_FOURCC_MP2   0x6D703220UL  /* 'mp2 ' */
#define MPA_FOURCC_MP3   0x6D703320UL  /* 'mp3 ' */

#define MPA_VER_2_5    0
#define MPA_VER_RES    1
#define MPA_VER_2      2
#define MPA_VER_1      3

#define MPA_LAYER_RES  0
#define MPA_LAYER_3    1
#define MPA_LAYER_2    2
#define MPA_LAYER_1    3

#define MPA_QUEUE_INIT  16384
#define MPA_QUEUE_MAX  (1024UL * 1024UL)
#define MPA_SCAN_LEN   4096UL   /* first-frame + Xing/VBRI scan */
#define MPA_ID3_MAX    65536UL  /* ID3v2 bytes parsed for metadata */

/*
 * 32-bit multiplies and divides in MpaParseHeader (the frame-size
 * formulas) are issued as explicit utility.library calls rather
 * than via the SAS/C UTILLIB inline-stub mechanism. UTILLIB is
 * documented to hard-wire reads of a global UtilityBase symbol
 * inside compiler-emitted code, and on this SDK install the
 * companion cross-conversion library that supplies __UCXM33 /
 * __UCXD33 stub bodies is absent. Calling UMult32 / UDivMod32
 * directly via proto/utility.h pragmas sidesteps both problems
 * and means we link against nothing but the engine itself.
 *
 * Plugin SCOPTIONS therefore sets NOUTILLIB. The MpaOpen() callback
 * still opens utility.library and stores it in the file-scope
 * UtilityBase global so the pragma-generated jumps through that
 * library work. MpaClose() releases it on the last instance.
 */
struct Library *UtilityBase = NULL;
static UWORD MpaUtilityRefCount = 0;
/* Borrowed from the host (fh_DOSBase) for the Configure-time scan. */
struct DosLibrary *DOSBase = NULL;

struct MpaDemuxPriv {
    UBYTE                *mp_Queue;
    ULONG                 mp_QueueSize;
    ULONG                 mp_QueueUsed;
    ULONG                 mp_QueueRead;
    struct FFAudioFormat  mp_Audio;
    UBYTE                 mp_HeaderSeen;
    UBYTE                 mp_Layer;
    UBYTE                 mp_Pad[2];
    /* per-frame parse cache so Pull does not redo the header decode */
    ULONG                 mp_FrameSize;
    UBYTE                 mp_FrameVersion;
    UBYTE                 mp_FrameLayer;
    UWORD                 mp_FramePad;
    ULONG                 mp_CodecFourCC;
    /*
     * Seek / duration, from a Configure-time scan of the file (the
     * demuxer is push-fed and never sees the whole file otherwise).
     */
    UBYTE                 mp_Scanned;
    UBYTE                 mp_Resync;     /* confirm sync after a seek */
    UBYTE                 mp_HaveToc;    /* Xing TOC in mp_Toc */
    UBYTE                 mp_SrcEof;     /* source delivered its last bytes */
    UBYTE                 mp_HaveRef;    /* mp_Ref* hold the stream's header */
    UBYTE                 mp_Ref1;       /* header byte 1 & 0x1E: version, layer */
    UBYTE                 mp_Ref2;       /* header byte 2 & 0x0C: sample rate */
    UBYTE                 mp_Pad3[3];
    ULONG                 mp_FirstFrame; /* offset of the first frame */
    ULONG                 mp_DataEnd;    /* file size minus ID3v1 */
    ULONG                 mp_XingBytes;  /* Xing/VBRI byte count, 0 = none */
    ULONG                 mp_DurMs;      /* 0 = unknown */
    ULONG                 mp_SeekPos;    /* FFT_SeekBytePos answer */
    struct FFTime         mp_Duration;   /* FFTIME_NONE if unknown */
    UBYTE                 mp_Toc[100];
    struct FFTags         mp_Tags;       /* ID3v2 / ID3v1 metadata */
    struct FFTagPic       mp_Pic;        /* ID3v2 APIC / PIC cover art */
};

static CONST_STRPTR MpaTypes[] = {
    MPA_MIME_MP3,
    NULL
};

const UBYTE version[] =
    "$VER: mpegaudio.demux 0.1 (FastForward)";

/* MPEG audio bitrate / samplerate tables. Index 0 = free, 15 = bad. */
static const UWORD MpaBitrateV1[3][16] = {
    /* L1 */ { 0, 32, 64, 96,128,160,192,224,256,288,320,352,384,416,448,0 },
    /* L2 */ { 0, 32, 48, 56, 64, 80, 96,112,128,160,192,224,256,320,384,0 },
    /* L3 */ { 0, 32, 40, 48, 56, 64, 80, 96,112,128,160,192,224,256,320,0 }
};

static const UWORD MpaBitrateV2[3][16] = {
    /* L1 */ { 0, 32, 48, 56, 64, 80, 96,112,128,144,160,176,192,224,256,0 },
    /* L2 */ { 0,  8, 16, 24, 32, 40, 48, 56, 64, 80, 96,112,128,144,160,0 },
    /* L3 */ { 0,  8, 16, 24, 32, 40, 48, 56, 64, 80, 96,112,128,144,160,0 }
};

static const UWORD MpaSampleRate[4][4] = {
    /* V2.5 */ { 11025, 12000,  8000, 0 },
    /* res  */ {     0,     0,     0, 0 },
    /* V2   */ { 22050, 24000, 16000, 0 },
    /* V1   */ { 44100, 48000, 32000, 0 }
};

static LONG FF_PLUGIN_ENTRY MpaProbe(struct FFHost *host,
    struct FFProbe *probe);
static struct FFInstance *FF_PLUGIN_ENTRY MpaOpen(struct FFHost *host);
static LONG FF_PLUGIN_ENTRY MpaConfigure(struct FFInstance *inst,
    struct TagItem *tags);
static LONG FF_PLUGIN_ENTRY MpaPush(struct FFInstance *inst,
    struct FFBuffer *buf);
static LONG FF_PLUGIN_ENTRY MpaPull(struct FFInstance *inst,
    struct FFBuffer *buf);
static void FF_PLUGIN_ENTRY MpaClose(struct FFInstance *inst);
static LONG FF_PLUGIN_ENTRY MpaQueryFormat(struct FFInstance *inst,
    struct TagItem *tags);
static LONG FF_PLUGIN_ENTRY MpaQueryDuration(struct FFInstance *inst,
    struct FFTime *duration);
static LONG FF_PLUGIN_ENTRY MpaSeek(struct FFInstance *inst,
    const struct FFTime *time, ULONG flags);

static LONG MpaParseHeader(const UBYTE *p, ULONG *frameSize,
    UBYTE *version, UBYTE *layer, ULONG *rate, ULONG *channels);
static LONG MpaValidateHeader(const UBYTE *p);
static LONG MpaQueueAppend(struct FFHost *host, struct MpaDemuxPriv *priv,
    const UBYTE *data, ULONG len);
static LONG MpaQueueCompact(struct MpaDemuxPriv *priv);
static LONG MpaSkipID3(struct MpaDemuxPriv *priv);
static LONG MpaFindSync(struct MpaDemuxPriv *priv, ULONG *syncOffset);

struct FFPlugin MpaDemuxPlugin = {
    FF_PLUGIN_HEADER("org.amigazen.mpegaudio.demux", FFK_DEMUX,
                     FFC_AUDIO | FFC_REENTRANT | FFC_SEEK, 0, 1),
    "MPEG audio elementary-stream demuxer (MP1/MP2/MP3)",
    MpaTypes,
    MpaProbe, MpaOpen, MpaConfigure,
    MpaPush, MpaPull, MpaClose,
    NULL, MpaSeek, MpaQueryFormat, MpaQueryDuration
};

/*
 * MpaValidateHeader: probe-safe header validation.
 *
 * Returns 0 if the 4-byte buffer looks like a real MPEG audio frame
 * header, -1 otherwise. Pure bit-tests + table lookups, NO calls to
 * utility.library. The caller (typically MpaProbe) gets to decide
 * "this stream is MP3" without depending on the lazy-opened
 * UtilityBase that only goes live in MpaOpen.
 *
 * If your only goal is "should this plugin claim this file?", use
 * this function. If you also need the frame size in bytes (e.g. to
 * step the sync-finder forward in Pull), call MpaParseHeader instead.
 *
 * NB: Plugins MUST NOT call utility.library functions from a probe
 * callback. UtilityBase is only opened in MpaOpen, and a probe runs
 * before any Open. JSR-ing through a NULL UtilityBase locks the
 * system. The 0xFF bytes scattered through any random binary - CDXL
 * bitmaps, ILBM body chunks, plain JPEGs - will absolutely make a
 * naive "scan for sync, call full parser" probe fire on the wrong
 * file and hit that NULL JSR. See PLUGIN_GUIDE.md section 4.3.3.
 */
static LONG
MpaValidateHeader(const UBYTE *p)
{
    UBYTE ver;
    UBYTE lay;
    UBYTE br_idx;
    UBYTE sr_idx;
    UWORD br;
    ULONG sr;

    if (p == NULL) {
        return -1;
    }
    if (p[0] != 0xFF) {
        return -1;
    }
    if ((p[1] & 0xE0) != 0xE0) {
        return -1;
    }

    ver = (UBYTE)((p[1] >> 3) & 0x03);
    lay = (UBYTE)((p[1] >> 1) & 0x03);
    if (ver == MPA_VER_RES) {
        return -1;
    }
    if (lay == MPA_LAYER_RES) {
        return -1;
    }

    br_idx = (UBYTE)((p[2] >> 4) & 0x0F);
    sr_idx = (UBYTE)((p[2] >> 2) & 0x03);
    if (br_idx == 0 || br_idx == 15) {
        return -1;
    }
    if (sr_idx == 3) {
        return -1;
    }

    if (ver == MPA_VER_1) {
        br = MpaBitrateV1[3 - lay][br_idx];
    } else {
        br = MpaBitrateV2[3 - lay][br_idx];
    }
    if (br == 0) {
        return -1;
    }
    sr = (ULONG)MpaSampleRate[ver][sr_idx];
    if (sr == 0) {
        return -1;
    }
    return 0;
}

/*
 * Probe-safe helpers: no utility.library (see MpaValidateHeader).
 * MpaSoftDiv is a plain shift-subtract unsigned divide; MpaProbeFrameSize
 * mirrors MpaParseHeader's size formula with shifts instead of UMult32.
 */
static ULONG
MpaSoftDiv(ULONG n, ULONG d)
{
    ULONG q;
    ULONG rem;
    LONG bit;

    q = 0;
    rem = 0;
    for (bit = 31; bit >= 0; bit--) {
        rem = (rem << 1) | ((n >> bit) & 1UL);
        if (rem >= d) {
            rem -= d;
            q |= (1UL << bit);
        }
    }
    return q;
}

static ULONG
MpaProbeFrameSize(const UBYTE *p)
{
    UBYTE ver;
    UBYTE lay;
    UBYTE pad;
    ULONG br;
    ULONG sr;
    ULONG coef;
    ULONG n;

    if (MpaValidateHeader(p) != 0) {
        return 0;
    }
    ver = (UBYTE)((p[1] >> 3) & 0x03);
    lay = (UBYTE)((p[1] >> 1) & 0x03);
    pad = (UBYTE)((p[2] >> 1) & 0x01);
    if (ver == MPA_VER_1) {
        br = (ULONG)MpaBitrateV1[3 - lay][(p[2] >> 4) & 0x0F];
    } else {
        br = (ULONG)MpaBitrateV2[3 - lay][(p[2] >> 4) & 0x0F];
    }
    sr = (ULONG)MpaSampleRate[ver][(p[2] >> 2) & 0x03];
    if (lay == MPA_LAYER_1) {
        coef = 12;
    } else if (lay == MPA_LAYER_3 && ver != MPA_VER_1) {
        coef = 72;
    } else {
        coef = 144;
    }
    /* br * coef * 1000 with shifts only (no 32-bit multiply call). */
    if (coef == 12) {
        n = (br << 3) + (br << 2);
    } else if (coef == 72) {
        n = (br << 6) + (br << 3);
    } else {
        n = (br << 7) + (br << 4);
    }
    n = (n << 10) - (n << 4) - (n << 3);       /* * 1000 */
    n = MpaSoftDiv(n, sr) + (ULONG)pad;
    if (lay == MPA_LAYER_1) {
        n <<= 2;
    }
    return n;
}

/*
 * MpaParseHeader: validate and decode a 4-byte MPEG audio header.
 *
 * Returns 0 on success, -1 on bad sync / reserved fields / free-format
 * frame. On success fills *frameSize, *rate, *channels, *version,
 * *layer with the discovered values.
 *
 * SAFETY: this function calls utility.library helpers (UMult32 /
 * UDivMod32) and therefore MUST NOT be called from probe context -
 * UtilityBase is only live after MpaOpen. Probes use
 * MpaValidateHeader() instead.
 */
static LONG
MpaParseHeader(const UBYTE *p, ULONG *frameSize, UBYTE *version,
    UBYTE *layer, ULONG *rate, ULONG *channels)
{
    UBYTE ver;
    UBYTE lay;
    UBYTE br_idx;
    UBYTE sr_idx;
    UBYTE pad;
    UBYTE chmode;
    UWORD br;
    ULONG sr;
    ULONG fs;

    if (MpaValidateHeader(p) != 0) {
        return -1;
    }

    ver = (UBYTE)((p[1] >> 3) & 0x03);
    lay = (UBYTE)((p[1] >> 1) & 0x03);
    br_idx = (UBYTE)((p[2] >> 4) & 0x0F);
    sr_idx = (UBYTE)((p[2] >> 2) & 0x03);
    pad    = (UBYTE)((p[2] >> 1) & 0x01);
    chmode = (UBYTE)((p[3] >> 6) & 0x03);

    if (ver == MPA_VER_1) {
        br = MpaBitrateV1[3 - lay][br_idx];
    } else {
        br = MpaBitrateV2[3 - lay][br_idx];
    }
    sr = (ULONG)MpaSampleRate[ver][sr_idx];

    /*
     * Layer I uses (12*br/sr + pad) * 4. Layer II is 144*br/sr + pad.
     * Layer III in MPEG-1 is 144*br/sr + pad, but in MPEG-2 / 2.5 it
     * is 72*br/sr + pad because the side-info table is half the size.
     *
     * br is in kbps so multiply by 1000 to get the bits/sec value the
     * formula expects. UMult32 / UDivMod32 are utility.library calls
     * (see proto/utility.h pragmas); they avoid SAS/C's UTILLIB
     * cross-conversion stubs entirely.
     */
    if (lay == MPA_LAYER_1) {
        fs = UMult32((ULONG)br, 12UL);
        fs = UMult32(fs, 1000UL);
        fs = UDivMod32(fs, sr);
        fs = (fs + (ULONG)pad) << 2;
    } else if (lay == MPA_LAYER_2) {
        fs = UMult32((ULONG)br, 144UL);
        fs = UMult32(fs, 1000UL);
        fs = UDivMod32(fs, sr) + (ULONG)pad;
    } else {
        if (ver == MPA_VER_1) {
            fs = UMult32((ULONG)br, 144UL);
        } else {
            fs = UMult32((ULONG)br, 72UL);
        }
        fs = UMult32(fs, 1000UL);
        fs = UDivMod32(fs, sr) + (ULONG)pad;
    }

    if (fs < 4 || fs > 8192) {
        return -1;
    }

    *frameSize = fs;
    *version = ver;
    *layer = lay;
    *rate = sr;
    *channels = (chmode == 3) ? 1UL : 2UL;
    return 0;
}

static LONG
MpaQueueAppend(struct FFHost *host, struct MpaDemuxPriv *priv,
    const UBYTE *data, ULONG len)
{
    UBYTE *nb;
    ULONG newSize;
    ULONG free;

    if (host == NULL || priv == NULL || data == NULL || len == 0) {
        return -1;
    }

    free = priv->mp_QueueSize - priv->mp_QueueUsed;
    if (free < len) {
        newSize = priv->mp_QueueSize;
        if (newSize == 0) {
            newSize = MPA_QUEUE_INIT;
        }
        while ((newSize - priv->mp_QueueUsed) < len) {
            newSize *= 2;
            if (newSize > MPA_QUEUE_MAX) {
                return -1;
            }
        }
        nb = (UBYTE *)host->fh_Alloc(newSize, MEMF_ANY);
        if (nb == NULL) {
            return -1;
        }
        if (priv->mp_Queue != NULL) {
            FFCopyBytes(priv->mp_Queue, nb, priv->mp_QueueUsed);
            host->fh_Free(priv->mp_Queue, priv->mp_QueueSize);
        }
        priv->mp_Queue = nb;
        priv->mp_QueueSize = newSize;
    }

    FFCopyBytes(data, priv->mp_Queue + priv->mp_QueueUsed, len);
    priv->mp_QueueUsed += len;
    return 0;
}

/*
 * MpaQueueCompact: shift unread bytes to the start of the queue. Done
 * lazily after Pull consumes a frame so the queue stays small.
 */
static LONG
MpaQueueCompact(struct MpaDemuxPriv *priv)
{
    ULONG remaining;
    ULONG i;

    if (priv == NULL || priv->mp_Queue == NULL) {
        return 0;
    }
    if (priv->mp_QueueRead == 0) {
        return 0;
    }
    remaining = priv->mp_QueueUsed - priv->mp_QueueRead;
    for (i = 0; i < remaining; i++) {
        priv->mp_Queue[i] = priv->mp_Queue[priv->mp_QueueRead + i];
    }
    priv->mp_QueueUsed = remaining;
    priv->mp_QueueRead = 0;
    return 0;
}

/*
 * MpaSkipID3: if the queue starts with an ID3v2 tag ("ID3" + 6 bytes
 * including a 4-byte syncsafe size), skip past it. Returns -1 if the
 * tag is incomplete and we need more data; 0 if no tag or skipped.
 */
static LONG
MpaSkipID3(struct MpaDemuxPriv *priv)
{
    UBYTE *p;
    ULONG size;
    ULONG total;

    if (priv->mp_QueueUsed - priv->mp_QueueRead < 10) {
        return -1;
    }
    p = priv->mp_Queue + priv->mp_QueueRead;
    if (p[0] != 'I' || p[1] != 'D' || p[2] != '3') {
        return 0;
    }
    /*
     * ID3v2 size is 28 bits stored as four 7-bit groups, MSB first,
     * with the high bit of each byte forced to 0 ("syncsafe").
     */
    size = ((ULONG)(p[6] & 0x7F) << 21) |
           ((ULONG)(p[7] & 0x7F) << 14) |
           ((ULONG)(p[8] & 0x7F) <<  7) |
            (ULONG)(p[9] & 0x7F);
    total = 10 + size;
    if (priv->mp_QueueUsed - priv->mp_QueueRead < total) {
        return -1;
    }
    priv->mp_QueueRead += total;
    return 0;
}

/*
 * MpaFindSync: scan from current read pointer for an MPEG audio sync
 * word followed by a header that decodes successfully. Sets
 * *syncOffset to the byte offset of the sync within the queue;
 * caller updates mp_QueueRead to that offset. Returns 0 if found,
 * -1 if no candidate (need more bytes).
 */
static LONG
MpaFindSync(struct MpaDemuxPriv *priv, ULONG *syncOffset)
{
    ULONG i;
    ULONG end;
    UBYTE *q;
    ULONG fs;
    ULONG rate;
    ULONG ch;
    UBYTE ver;
    UBYTE lay;

    if (priv == NULL || priv->mp_Queue == NULL || syncOffset == NULL) {
        return -1;
    }

    q = priv->mp_Queue;
    end = priv->mp_QueueUsed;
    if (end < 4) {
        return -1;
    }
    for (i = priv->mp_QueueRead; i + 4 <= end; i++) {
        if (q[i] != 0xFF) {
            continue;
        }
        if ((q[i + 1] & 0xE0) != 0xE0) {
            continue;
        }
        if (MpaParseHeader(q + i, &fs, &ver, &lay, &rate, &ch) == 0) {
            *syncOffset = i;
            return 0;
        }
    }
    return -1;
}

static ULONG
MpaPathLooksLikeHttpMp3(STRPTR path)
{
    ULONG i;
    ULONG len;

    if (path == NULL) {
        return 0;
    }
    if (path[0] != 'h' || path[1] != 't' || path[2] != 't' ||
        path[3] != 'p') {
        return 0;
    }
    len = FFStrLen(path);
    if (len >= 4 && path[len - 4] == '.' &&
        path[len - 3] == 'm' && path[len - 2] == 'p' &&
        path[len - 1] == '3') {
        return 1;
    }
    for (i = 0; path[i] != '\0'; i++) {
        if (path[i] == '-' && path[i + 1] == 'm' &&
            path[i + 2] == 'p' && path[i + 3] == '3') {
            return 1;
        }
    }
    return 0;
}

static LONG FF_PLUGIN_ENTRY
MpaProbe(struct FFHost *host, struct FFProbe *probe)
{
    const UBYTE *p;
    ULONG i;

    (void)host;

    if (probe == NULL) {
        return 0;
    }
    if (probe->fp_Header == NULL || probe->fp_HeaderLen < 4) {
        if (MpaPathLooksLikeHttpMp3(probe->fp_Path)) {
            probe->fp_Mime = (STRPTR)MPA_MIME_MP3;
            return 40;
        }
        return 0;
    }
    p = (const UBYTE *)probe->fp_Header;

    /* ID3v2 prefix dominates a probe and is a strong tell on its own. */
    if (probe->fp_HeaderLen >= 3 && p[0] == 'I' && p[1] == 'D' && p[2] == '3') {
        probe->fp_Mime = (STRPTR)MPA_MIME_MP3;
        return 80;
    }

    /*
     * No ID3 - require a sync that passes the (math-free) header
     * validator within the first KiB of the probe header. This
     * rejects random binary files that happen to have a stray 0xFF
     * byte at offset 0.
     *
     * Crucially we call MpaValidateHeader here, NOT MpaParseHeader,
     * because probes run before MpaOpen and therefore before this
     * plugin opens utility.library. MpaParseHeader's UMult32 /
     * UDivMod32 jumps would JSR through a NULL UtilityBase if
     * called here and lock the system the first time we probed a
     * non-MP3 file with a 0xFF byte in its first 1KiB (CDXL bitmaps
     * trip this on the first frame).
     */
    for (i = 0; i + 4 <= probe->fp_HeaderLen && i < 1024; i++) {
        if (p[i] != 0xFF) {
            continue;
        }
        /*
         * One plausible header is easy to hit by chance in other data
         * (an MPEG-1 video stream was claimed and fed to mpega, which
         * locked up). Require the next frame's header to sit exactly
         * one frame later with the same version and layer. If that
         * frame lies beyond the probe buffer, a lone header is
         * accepted at a lower score.
         */
        if (MpaValidateHeader(p + i) == 0) {
            ULONG fs;
            ULONG nx;

            fs = MpaProbeFrameSize(p + i);
            if (fs < 4 || fs > 8192) {
                continue;
            }
            nx = i + fs;
            if (nx + 4 <= probe->fp_HeaderLen) {
                if (MpaValidateHeader(p + nx) == 0 &&
                    (p[nx + 1] & 0xFE) == (p[i + 1] & 0xFE)) {
                    probe->fp_Mime = (STRPTR)MPA_MIME_MP3;
                    return 60;
                }
                continue;
            }
            probe->fp_Mime = (STRPTR)MPA_MIME_MP3;
            return 30;
        }
    }
    return 0;
}

static struct FFInstance *FF_PLUGIN_ENTRY
MpaOpen(struct FFHost *host)
{
    struct FFInstance *in;
    struct MpaDemuxPriv *priv;

    if (host == NULL) {
        return NULL;
    }

    /*
     * Lazy-open utility.library on the first instance. The MpaParseHeader
     * frame-size formulas call UMult32 / UDivMod32 directly through the
     * proto/utility.h pragmas, which jump through this UtilityBase, so
     * the library must be live before any Pull. utility.library is in
     * the V37 ROM, well below our engine minimum, so a failure here is
     * treated as fatal.
     */
    if (DOSBase == NULL) {
        DOSBase = (struct DosLibrary *)host->fh_DOSBase;
    }
    if (MpaUtilityRefCount == 0) {
        UtilityBase = (struct Library *)host->fh_OpenLibrary(
            (CONST_STRPTR)"utility.library", 37);
        if (UtilityBase == NULL) {
            return NULL;
        }
    }

    in = (struct FFInstance *)host->fh_Alloc(sizeof(struct FFInstance),
        MEMF_CLEAR | MEMF_ANY);
    if (in == NULL) {
        if (MpaUtilityRefCount == 0 && UtilityBase != NULL) {
            host->fh_CloseLibrary((APTR)UtilityBase);
            UtilityBase = NULL;
        }
        return NULL;
    }

    priv = (struct MpaDemuxPriv *)host->fh_Alloc(sizeof(struct MpaDemuxPriv),
        MEMF_CLEAR | MEMF_ANY);
    if (priv == NULL) {
        host->fh_Free(in, sizeof(struct FFInstance));
        if (MpaUtilityRefCount == 0 && UtilityBase != NULL) {
            host->fh_CloseLibrary((APTR)UtilityBase);
            UtilityBase = NULL;
        }
        return NULL;
    }

    in->fi_Plugin = &MpaDemuxPlugin;
    in->fi_Host = host;
    in->fi_Private = priv;

    MpaUtilityRefCount++;
    return in;
}

static ULONG MpaLayerToFourCC(UBYTE layer)
{
    if (layer == MPA_LAYER_1) {
        return MPA_FOURCC_MP1;
    }
    if (layer == MPA_LAYER_2) {
        return MPA_FOURCC_MP2;
    }
    if (layer == MPA_LAYER_3) {
        return MPA_FOURCC_MP3;
    }
    return MPA_FOURCC_MPGA;
}

static ULONG
MpaBE32(const UBYTE *p)
{
    return ((ULONG)p[0] << 24) | ((ULONG)p[1] << 16) |
        ((ULONG)p[2] << 8) | (ULONG)p[3];
}

/*
 * MpaScanFile: find the first frame (after any ID3v2 tag), read a
 * Xing/Info or VBRI header from it, and note an ID3v1 trailer. Gives
 * the duration (frame count * samples per frame / rate, or for CBR
 * data bytes * 8 / bitrate) and what MpaSeek needs to map a time to a
 * byte offset. Runs once at Configure: the probe path queries the
 * duration of a configured instance before anything plays.
 */
/*
 * Read the leading ID3v2 tag (tagend = bytes up to the first frame) into
 * mp_Tags. Only the first MPA_ID3_MAX bytes are parsed so embedded
 * artwork does not cost memory; text frames come first in practice.
 * Leaves the file position undefined (the caller seeks).
 */
static void
MpaReadID3v2(struct MpaDemuxPriv *priv, struct FFHost *host, BPTR fh,
    ULONG tagend)
{
    UBYTE *t;
    ULONG len;

    len = (tagend > MPA_ID3_MAX) ? MPA_ID3_MAX : tagend;
    t = (UBYTE *)host->fh_Alloc(len, MEMF_ANY);
    if (t == NULL) {
        return;
    }
    if (Seek(fh, 0, OFFSET_BEGINNING) != -1 &&
        Read(fh, t, (LONG)len) == (LONG)len) {
        FFTagID3v2(&priv->mp_Tags, t, len);
    }
    host->fh_Free(t, len);
}

static void
MpaScanFile(struct MpaDemuxPriv *priv, struct FFHost *host,
    CONST_STRPTR path)
{
    BPTR fh;
    UBYTE *buf;
    UBYTE *h;
    UBYTE *x;
    LONG n;
    LONG size;
    ULONG off;
    ULONG i;
    ULONG fs;
    ULONG rate;
    ULONG ch;
    ULONG side;
    ULONG flags;
    ULONG frames;
    ULONG spf;
    ULONG kbps;
    UBYTE ver;
    UBYTE lay;
    UBYTE found;
    UBYTE brIdx;
    struct FFTime t;

    FFTIME_SET_NONE(&priv->mp_Duration);
    brIdx = 0;
    ver = 0;
    lay = 0;
    rate = 0;
    if (path == NULL || DOSBase == NULL) {
        return;
    }
    buf = (UBYTE *)host->fh_Alloc(MPA_SCAN_LEN, MEMF_ANY);
    if (buf == NULL) {
        return;
    }
    fh = Open((STRPTR)path, MODE_OLDFILE);
    if (fh == 0) {
        host->fh_Free(buf, MPA_SCAN_LEN);
        return;
    }
    Seek(fh, 0, OFFSET_END);
    size = Seek(fh, 0, OFFSET_BEGINNING);
    priv->mp_DataEnd = (size > 0) ? (ULONG)size : 0UL;
    found = 0;
    frames = 0;
    off = 0;
    n = Read(fh, buf, 10);
    if (n == 10 && buf[0] == 'I' && buf[1] == 'D' && buf[2] == '3') {
        off = 10UL + (((ULONG)(buf[6] & 0x7F) << 21) |
            ((ULONG)(buf[7] & 0x7F) << 14) |
            ((ULONG)(buf[8] & 0x7F) << 7) | (ULONG)(buf[9] & 0x7F));
        if (buf[5] & 0x10) {
            off += 10;                 /* ID3v2.4 footer */
        }
        MpaReadID3v2(priv, host, fh, off);
        FFTagID3Pic(host, &priv->mp_Pic, fh, 0);
        if (priv->mp_Pic.tp_Buf != NULL) {
            FFPLogDebug(host, "cover art: %s %lu bytes type %lu",
                (ULONG)(priv->mp_Pic.tp_Pic.fp_Mime != NULL ?
                    priv->mp_Pic.tp_Pic.fp_Mime : (STRPTR)"?"),
                priv->mp_Pic.tp_Pic.fp_Size, priv->mp_Pic.tp_Pic.fp_Type);
        }
    }
    n = -1;
    if (Seek(fh, (LONG)off, OFFSET_BEGINNING) != -1) {
        n = Read(fh, buf, (LONG)MPA_SCAN_LEN);
    }
    /* First header whose successor sits one frame later (as MpaProbe). */
    for (i = 0; n > 4 && i + 4 <= (ULONG)n; i++) {
        if (buf[i] != 0xFF ||
            MpaParseHeader(buf + i, &fs, &ver, &lay, &rate, &ch) != 0) {
            continue;
        }
        if (i + fs + 4 <= (ULONG)n &&
            (MpaValidateHeader(buf + i + fs) != 0 ||
             (buf[i + fs + 1] & 0xFE) != (buf[i + 1] & 0xFE))) {
            continue;
        }
        found = 1;
        break;
    }
    if (found) {
        h = buf + i;
        brIdx = (UBYTE)((h[2] >> 4) & 0x0F);
        priv->mp_FirstFrame = off + i;
        if (ver == MPA_VER_1) {
            side = (ch == 1) ? 17UL : 32UL;
        } else {
            side = (ch == 1) ? 9UL : 17UL;
        }
        x = h + 4 + side;
        if (lay == MPA_LAYER_3 && i + 4 + side + 120 <= (ULONG)n &&
            ((x[0] == 'X' && x[1] == 'i' && x[2] == 'n' && x[3] == 'g') ||
             (x[0] == 'I' && x[1] == 'n' && x[2] == 'f' && x[3] == 'o'))) {
            flags = MpaBE32(x + 4);
            x += 8;
            if (flags & 1UL) {
                frames = MpaBE32(x);
                x += 4;
            }
            if (flags & 2UL) {
                priv->mp_XingBytes = MpaBE32(x);
                x += 4;
            }
            if (flags & 4UL) {
                CopyMem((APTR)x, (APTR)priv->mp_Toc, 100);
                priv->mp_HaveToc = 1;
            }
        } else if (i + 4 + 32 + 18 <= (ULONG)n && h[36] == 'V' &&
            h[37] == 'B' && h[38] == 'R' && h[39] == 'I') {
            priv->mp_XingBytes = MpaBE32(h + 36 + 10);
            frames = MpaBE32(h + 36 + 14);
        }
        if (priv->mp_DataEnd >= 128 &&
            Seek(fh, (LONG)(priv->mp_DataEnd - 128), OFFSET_BEGINNING) != -1 &&
            Read(fh, buf, 128) == 128 &&
            buf[0] == 'T' && buf[1] == 'A' && buf[2] == 'G') {
            priv->mp_DataEnd -= 128;
            FFTagID3v1(&priv->mp_Tags, buf);
        }
    }
    Close(fh);
    host->fh_Free(buf, MPA_SCAN_LEN);
    if (!found || priv->mp_DataEnd <= priv->mp_FirstFrame) {
        return;
    }
    if (lay == MPA_LAYER_1) {
        spf = 384;
    } else if (lay == MPA_LAYER_3 && ver != MPA_VER_1) {
        spf = 576;
    } else {
        spf = 1152;
    }
    t.ft_Hi = 0;
    if (frames != 0) {
        t.ft_Lo = frames * spf;
        host->fh_MulDivTime(&priv->mp_Duration, &t, FF_USEC_PER_SEC, rate);
    } else {
        /* CBR: data bytes * 8 / (kbps * 1000) s = bytes * 8000 / kbps us */
        if (ver == MPA_VER_1) {
            kbps = MpaBitrateV1[3 - lay][brIdx];
        } else {
            kbps = MpaBitrateV2[3 - lay][brIdx];
        }
        t.ft_Lo = priv->mp_DataEnd - priv->mp_FirstFrame;
        host->fh_MulDivTime(&priv->mp_Duration, &t, 8000UL, kbps);
    }
    if (FFTIME_IS_ZERO(&priv->mp_Duration)) {
        FFTIME_SET_NONE(&priv->mp_Duration);
        return;
    }
    host->fh_MulDivTime(&t, &priv->mp_Duration, 1UL, 1000UL);
    priv->mp_DurMs = (t.ft_Hi != 0) ? 0xFFFFFFFFUL : t.ft_Lo;
}

static LONG FF_PLUGIN_ENTRY
MpaConfigure(struct FFInstance *inst, struct TagItem *tags)
{
    struct MpaDemuxPriv *priv;
    ULONG *outfourcc;
    struct FFCodecSetup *outsetup;
    ULONG codec_fourcc;

    if (inst == NULL || inst->fi_Private == NULL) {
        return -1;
    }
    priv = (struct MpaDemuxPriv *)inst->fi_Private;
    if (!priv->mp_Scanned) {
        priv->mp_Scanned = 1;
        MpaScanFile(priv, inst->fi_Host,
            (CONST_STRPTR)GetTagData(FFT_Path, 0UL, tags));
    }

    /*
     * Layer is discovered on the first Pull(); until then report the
     * generic 'mpga' tag so mpegaudio.codec can open. After the first
     * frame is parsed mp_CodecFourCC is updated to mp1/mp2/mp3.
     */
    if (priv->mp_HeaderSeen != 0) {
        codec_fourcc = priv->mp_CodecFourCC;
    } else {
        codec_fourcc = MPA_FOURCC_MPGA;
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
    (void)tags;
    return 0;
}

static LONG FF_PLUGIN_ENTRY
MpaPush(struct FFInstance *inst, struct FFBuffer *buf)
{
    struct MpaDemuxPriv *priv;
    struct FFHost *host;

    if (inst == NULL || inst->fi_Private == NULL || buf == NULL) {
        return -1;
    }
    priv = (struct MpaDemuxPriv *)inst->fi_Private;
    host = inst->fi_Host;

    if (buf->fb_Data != NULL && buf->fb_Size > 0) {
        if (MpaQueueAppend(host, priv,
                (const UBYTE *)buf->fb_Data, buf->fb_Size) != 0) {
            return -1;
        }
    }
    if ((buf->fb_Flags & FFBF_EOF) != 0) {
        priv->mp_SrcEof = 1;
    }
    return 0;
}

static LONG FF_PLUGIN_ENTRY
MpaPull(struct FFInstance *inst, struct FFBuffer *buf)
{
    struct MpaDemuxPriv *priv;
    ULONG syncOff;
    ULONG fs;
    ULONG rate;
    ULONG ch;
    UBYTE ver;
    UBYTE lay;
    UBYTE *src;

    if (inst == NULL || inst->fi_Private == NULL || buf == NULL) {
        return -1;
    }
    priv = (struct MpaDemuxPriv *)inst->fi_Private;

    /* Drop any leading ID3v2 once we have its full size. */
    if (priv->mp_HeaderSeen == 0) {
        if (MpaSkipID3(priv) < 0) {
            buf->fb_Size = 0;
            return 0;
        }
    }

    /*
     * Find the next frame header. A false sync (0xFFE pattern inside
     * tag data or cover art) skips one byte and searches again. This
     * used to recurse once per skipped byte, which overflows the
     * Process stack on any sizeable run of non-audio data.
     */
    for (;;) {
        if (MpaFindSync(priv, &syncOff) < 0) {
            buf->fb_Size = 0;
            return 0;
        }
        priv->mp_QueueRead = syncOff;
        if (MpaParseHeader(priv->mp_Queue + priv->mp_QueueRead, &fs,
                &ver, &lay, &rate, &ch) == 0) {
            /*
             * After a seek the data starts mid-frame, where a lone
             * 0xFFE pattern is easy to hit. A false header handed to
             * the codec becomes mpega's stream header (wrong bitrate
             * and side info: loud, distorted audio), so a candidate
             * must match the stream's version, layer and sample rate
             * and be followed by another such header one frame on.
             * Wait for those bytes rather than guess, unless the file
             * has ended.
             */
            if (!priv->mp_Resync) {
                break;
            }
            src = priv->mp_Queue + priv->mp_QueueRead;
            if (!priv->mp_HaveRef ||
                ((src[1] & 0x1E) == priv->mp_Ref1 &&
                 (src[2] & 0x0C) == priv->mp_Ref2)) {
                if (priv->mp_QueueUsed - priv->mp_QueueRead < fs + 4) {
                    if (!priv->mp_SrcEof) {
                        buf->fb_Size = 0;
                        return 0;
                    }
                    priv->mp_Resync = 0;
                    break;
                }
                if (MpaValidateHeader(src + fs) == 0 &&
                    (src[fs + 1] & 0x1E) == (src[1] & 0x1E) &&
                    (src[fs + 2] & 0x0C) == (src[2] & 0x0C)) {
                    priv->mp_Resync = 0;
                    break;
                }
            }
        }
        priv->mp_QueueRead++;
    }

    /* Need the whole frame in the queue before emitting it. */
    if (priv->mp_QueueUsed - priv->mp_QueueRead < fs) {
        buf->fb_Size = 0;
        return 0;
    }

    if (priv->mp_HeaderSeen == 0) {
        priv->mp_Audio.af_SampleRate = rate;
        priv->mp_Audio.af_Channels = (UWORD)ch;
        priv->mp_Audio.af_Format = FFAF_S16BE;
        priv->mp_Audio.af_Bits = 16;
        priv->mp_Audio.af_Pad = 0;
        priv->mp_Layer = lay;
        priv->mp_CodecFourCC = MpaLayerToFourCC(lay);
        priv->mp_HeaderSeen = 1;
        if (!priv->mp_HaveRef) {
            src = priv->mp_Queue + priv->mp_QueueRead;
            priv->mp_Ref1 = (UBYTE)(src[1] & 0x1E);
            priv->mp_Ref2 = (UBYTE)(src[2] & 0x0C);
            priv->mp_HaveRef = 1;
        }
    }

    /*
     * Copy the frame into the output buffer. Engine-allocated buffer
     * sizes are negotiated up front; if the caller passed too small a
     * buffer we report 0 and rely on the pipeline to retry with a
     * bigger one.
     */
    if (buf->fb_Data == NULL || buf->fb_Size < fs) {
        buf->fb_Size = 0;
        buf->fb_Flags |= FFBF_ERROR;
        return -1;
    }

    src = priv->mp_Queue + priv->mp_QueueRead;
    FFCopyBytes(src, buf->fb_Data, fs);
    buf->fb_Size = fs;
    buf->fb_Type = FFBT_PACKET;
    CopyMem((APTR)&priv->mp_Audio, (APTR)&buf->fb_Audio,
        sizeof(struct FFAudioFormat));
    buf->fb_Flags = 0;

    priv->mp_QueueRead += fs;
    if (priv->mp_QueueRead > (priv->mp_QueueSize / 2)) {
        MpaQueueCompact(priv);
    }
    return 0;
}

/*
 * Push-fed: drop queued bytes, compute where the target lies in the
 * file and return FFSEEK_RC_SOURCE; the engine reads FFT_SeekBytePos
 * through MpaQueryFormat and byte-seeks the source there. Time 0 is
 * byte 0 (the replay path rewinds the source itself as well, and the
 * ID3v2 skip runs again). Otherwise the Xing TOC gives the position
 * for VBR files; without one it is proportional (exact for CBR).
 */
static LONG FF_PLUGIN_ENTRY
MpaSeek(struct FFInstance *inst, const struct FFTime *time, ULONG flags)
{
    struct MpaDemuxPriv *priv;
    struct FFHost *host;
    struct FFTime t;
    struct FFTime b;
    ULONG ms;
    ULONG span;
    ULONG pct;
    ULONG idx;
    LONG fa;
    LONG fb;
    LONG fx;

    (void)flags;
    if (inst == NULL || inst->fi_Private == NULL || time == NULL) {
        return -1;
    }
    priv = (struct MpaDemuxPriv *)inst->fi_Private;
    host = inst->fi_Host;
    if (FFTIME_IS_ZERO(time) || FFTIME_IS_NEG(time)) {
        priv->mp_SeekPos = 0;
        priv->mp_Resync = 0;
    } else {
        if (priv->mp_DurMs == 0) {
            return -1;
        }
        host->fh_MulDivTime(&t, time, 1UL, 1000UL);
        ms = (t.ft_Hi != 0) ? 0xFFFFFFFFUL : t.ft_Lo;
        if (ms > priv->mp_DurMs) {
            ms = priv->mp_DurMs;
        }
        span = priv->mp_DataEnd - priv->mp_FirstFrame;
        t.ft_Hi = 0;
        t.ft_Lo = ms;
        if (priv->mp_HaveToc) {
            /* Percent of duration in 1/256ths, interpolated in the TOC. */
            host->fh_MulDivTime(&b, &t, 25600UL, priv->mp_DurMs);
            pct = (b.ft_Hi != 0 || b.ft_Lo > 25599UL) ? 25599UL : b.ft_Lo;
            idx = pct >> 8;
            fa = (LONG)priv->mp_Toc[idx];
            fb = (idx < 99) ? (LONG)priv->mp_Toc[idx + 1] : 256L;
            fx = fa * 256L + (fb - fa) * (LONG)(pct & 255UL);
            if (fx < 0) {
                fx = 0;
            }
            t.ft_Lo = (priv->mp_XingBytes != 0) ? priv->mp_XingBytes : span;
            host->fh_MulDivTime(&b, &t, (ULONG)fx, 65536UL);
        } else {
            host->fh_MulDivTime(&b, &t, span, priv->mp_DurMs);
        }
        if (b.ft_Hi != 0 || b.ft_Lo > span) {
            b.ft_Lo = span;
        }
        priv->mp_SeekPos = priv->mp_FirstFrame + b.ft_Lo;
        priv->mp_Resync = 1;
    }
    priv->mp_QueueUsed = 0;
    priv->mp_QueueRead = 0;
    priv->mp_HeaderSeen = 0;
    priv->mp_SrcEof = 0;
    return FFSEEK_RC_SOURCE;
}

/* Only FFT_SeekBytePos: stream enumeration falls back to the default. */
static LONG FF_PLUGIN_ENTRY
MpaQueryFormat(struct FFInstance *inst, struct TagItem *tags)
{
    struct TagItem *iter;
    struct TagItem *t;

    if (inst == NULL || inst->fi_Private == NULL) {
        return -1;
    }
    iter = tags;
    while ((t = NextTagItem(&iter)) != NULL) {
        if (t->ti_Tag == FFT_SeekBytePos && t->ti_Data != 0) {
            *(ULONG *)t->ti_Data =
                ((struct MpaDemuxPriv *)inst->fi_Private)->mp_SeekPos;
        } else if (!FFTagPicQuery(
                       &((struct MpaDemuxPriv *)inst->fi_Private)->mp_Pic,
                       t)) {
            FFTagQuery(&((struct MpaDemuxPriv *)inst->fi_Private)->mp_Tags,
                t);
        }
    }
    return 0;
}

/* Duration from the Configure-time scan (see MpaScanFile). */
static LONG FF_PLUGIN_ENTRY
MpaQueryDuration(struct FFInstance *inst, struct FFTime *duration)
{
    struct MpaDemuxPriv *priv;

    if (inst == NULL || inst->fi_Private == NULL || duration == NULL) {
        return -1;
    }
    priv = (struct MpaDemuxPriv *)inst->fi_Private;
    if (!priv->mp_Scanned || FFTIME_IS_NONE(&priv->mp_Duration)) {
        return -1;
    }
    FFTIME_COPY(duration, &priv->mp_Duration);
    return 0;
}

static void FF_PLUGIN_ENTRY
MpaClose(struct FFInstance *inst)
{
    struct FFHost *host;
    struct MpaDemuxPriv *priv;

    if (inst == NULL) {
        return;
    }
    host = inst->fi_Host;
    priv = (struct MpaDemuxPriv *)inst->fi_Private;

    if (priv != NULL) {
        if (priv->mp_Queue != NULL) {
            host->fh_Free(priv->mp_Queue, priv->mp_QueueSize);
            priv->mp_Queue = NULL;
        }
        FFTagPicFree(host, &priv->mp_Pic);
        host->fh_Free(priv, sizeof(struct MpaDemuxPriv));
    }
    host->fh_Free(inst, sizeof(struct FFInstance));

    /*
     * Pair the lazy-open in MpaOpen: the last surviving instance
     * releases utility.library so plugin unload does not leak a
     * library reference. UtilityBase is set to NULL afterwards so
     * any later inline-math call fails loudly rather than chasing
     * a stale pointer.
     */
    if (MpaUtilityRefCount > 0) {
        MpaUtilityRefCount--;
        if (MpaUtilityRefCount == 0 && UtilityBase != NULL) {
            host->fh_CloseLibrary((APTR)UtilityBase);
            UtilityBase = NULL;
        }
    }
}
