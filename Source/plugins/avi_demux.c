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
 * avi_demux.c - RIFF / AVI 1.0 container demuxer.
 *
 * AVI files are little-endian RIFF documents whose top-level layout
 * is:
 *
 *   RIFF <size> 'AVI '
 *     LIST <size> 'hdrl'             header list
 *       'avih' <size> ...            main AVI header (frame rate,
 *                                     stream count, dimensions, ...)
 *       LIST <size> 'strl'           one stream list
 *         'strh' <size> ...          stream header (vids/auds,
 *                                     scale/rate, sample size, ...)
 *         'strf' <size> ...          stream format
 *                                     - video: BITMAPINFOHEADER
 *                                       (carries the codec FOURCC
 *                                       in biCompression)
 *                                     - audio: WAVEFORMATEX
 *                                       (wFormatTag, channels,
 *                                       sample rate, bits/sample)
 *         [optional 'strd', 'strn', JUNK]
 *       [more 'strl' blocks per stream]
 *     LIST <size> 'movi'             sample data
 *       'NNxx' <size> ... payload    one packet per video frame
 *                                     ('00dc' = stream 0 compressed,
 *                                     '00db' = stream 0 uncompressed,
 *                                     '01wb' = stream 1 wave bytes)
 *       [more chunks; LIST 'rec '
 *        groupings are flattened]
 *     'idx1' <size>                  legacy 16-byte-per-entry index,
 *                                     present when AVIF_HASINDEX is
 *                                     set in avih.dwFlags
 *
 * All multi-byte integers are little-endian. FOURCCs are still
 * positional 4-byte tags - they keep the file byte order regardless
 * of host endianness, and FFRegistryFindCodecByFourCC matches them
 * by reading the bytes MSB-first out of a ULONG, so this demuxer
 * reads FOURCCs as big-endian to put the bytes in MSB order before
 * handing them to the engine.
 *
 * The demuxer:
 *   - probes the 12 leading bytes for 'RIFF' ... 'AVI '
 *   - on Configure() walks hdrl, capturing per-stream metadata into
 *     FFVideoFormat / FFAudioFormat slots
 *   - finds the movi list and (optionally) the idx1 chunk
 *   - builds a global sample index in file-offset order, either by
 *     decoding idx1 entries (cheap) or by scanning movi chunks
 *     in order (more expensive, used when idx1 is absent or empty)
 *   - on Pull() emits one packet per call, filtered by FFT_TrackKind
 *
 * The engine opens the demuxer twice (one filter=1 audio instance,
 * one filter=2 video instance) when both an audio sink and a video
 * sink are wired, the same pattern mov.demux uses. Each instance
 * keeps its own walking position, so the file Read()s overlap but
 * don't fight.
 *
 * Limits:
 *   AVI_MAX_TRACKS    4   plenty for the single-audio/single-video
 *                          AVIs that dominate the corpus
 *   AVI_MAX_SAMPLES  65536 same as mov.demux; ~22 minutes of 50 fps
 *                          video plus audio interleaved 1:1
 *
 * Files larger than 2 GiB use the OpenDML / AVI 2.0 layered index
 * (AVIX, indx, ix##). This demuxer skips those tables - it can still
 * play the legacy idx1 portion or fall back to scanning movi, just
 * without sub-2 GiB seek support.
 */

#include <exec/types.h>
#include <exec/memory.h>
#include <dos/dos.h>
#include <dos/dosextens.h>
#include <proto/exec.h>
#include <proto/utility.h>
#include <proto/dos.h>

#include <libraries/ffplugin.h>
#include <libraries/fastforward.h>
#include <fastforward/ff_string.h>
#define FF_LOG_COMPONENT "avi.demux"
#include <fastforward/ff_log.h>
#include "ff_tags.h"

struct DosLibrary *DOSBase = NULL;


/*
 * SCOPTIONS for the plugins folder enables UTILLIB so SAS/C can
 * lower 32-bit multiplies / divides used in timestamp scaling to
 * pragma calls into utility.library. Those pragmas read a global
 * named UtilityBase; we lazy-open the library on the first Open()
 * and refcount across instances.
 */
struct Library *UtilityBase = NULL;
static UWORD AviDemuxUtilityRefCount = 0;

#define AVI_MAX_TRACKS    4UL
#define AVI_MAX_SAMPLES   65536UL

/* AVIF_HASINDEX is bit 4 of avih.dwFlags. */
#define AVIF_HASINDEX     0x00000010UL
/* AVIIF_KEYFRAME is bit 4 of an idx1 entry's dwFlags. */
#define AVIIF_KEYFRAME    0x00000010UL
/* AVIIF_LIST marks an idx1 entry that points at a sub-LIST. */
#define AVIIF_LIST        0x00000001UL

struct AviSampleRec {
    ULONG offset;     /* file offset of payload bytes */
    ULONG size;       /* payload byte count            */
    ULONG ticks;      /* frames, or bytes for CBR audio */
    UBYTE track;      /* track index 0..AVI_MAX_TRACKS-1 */
    UBYTE is_video;   /* 1 = vids stream, 0 = auds      */
    UBYTE keyframe;   /* 1 = keyframe (always 1 for audio) */
    UBYTE pad;
};

struct AviTrack {
    UBYTE                is_video;
    UBYTE                used;
    UBYTE                stream_index;  /* AVI stream number (0..n) */
    UBYTE                pad;
    ULONG                fourcc;        /* codec id; BE-ordered      */
    ULONG                dwScale;
    ULONG                dwRate;
    ULONG                dwSampleSize;  /* 0 -> sample-indexed       */
    ULONG                dwLength;
    /*
     * Reduced timestamp fraction: ts_usec = (idx*ts_num)/ts_den.
     * The reduction keeps both num and den under 2^16 in almost all
     * practical cases (PCM at 44100/2/16, video at 25 fps, ...), so
     * the multiply in AviScaleTicks stays within 32-bit range.
     */
    ULONG                ts_num;
    ULONG                ts_den;
    ULONG                sample_count;  /* filled during indexing    */
    ULONG                byte_count;    /* PCM byte accumulator      */
    struct FFAudioFormat audio;
    struct FFVideoFormat video;
    struct FFCodecSetup  setup;
};

struct AviDemuxPriv {
    struct FFHost         *host;   /* the instance's host (logging) */
    STRPTR                 path;
    BPTR                   file;
    ULONG                  filesize;
    ULONG                  movi_start;   /* file offset of first
                                          * chunk inside movi LIST   */
    ULONG                  movi_end;
    ULONG                  idx1_offset;
    ULONG                  idx1_length;
    ULONG                  total_frames; /* avih.dwTotalFrames       */
    struct FFTime          duration;
    struct AviTrack        tracks[AVI_MAX_TRACKS];
    ULONG                  track_count;
    struct AviSampleRec   *index;
    ULONG                  index_count;
    ULONG                  index_alloc_bytes;  /* exact AllocMem size */
    ULONG                  index_pos;
    /*
     * Per-track first index slot to emit after a Seek. The index is
     * one interleaved list, so after repositioning index_pos at the
     * earliest track's start, records of a track that sit before
     * that track's own start (e.g. video frames before the target
     * keyframe) must be skipped. All zero = no seek pending.
     */
    ULONG                  seek_start[AVI_MAX_TRACKS];
    ULONG                  track_filter;  /* 0=all 1=audio 2=video    */
    UBYTE                  configured;
    UBYTE                  next_avi_stream;  /* AVI stream # ctr */
    UBYTE                  pad[2];
    /* Diagnostic counters. */
    ULONG                  pulls_total;
    ULONG                  pulls_audio;
    ULONG                  pulls_video;
    struct FFTags          tags;         /* LIST INFO metadata        */
};

const UBYTE version[] = "$VER: avi.demux 0.1 (FastForward)";

static CONST_STRPTR AviTypes[] = {
    "video/avi",
    "video/x-msvideo",
    "avi",
    NULL
};

static LONG FF_PLUGIN_ENTRY AviProbe(struct FFHost *host,
    struct FFProbe *probe);
static struct FFInstance *FF_PLUGIN_ENTRY AviOpen(struct FFHost *host);
static LONG FF_PLUGIN_ENTRY AviConfigure(struct FFInstance *inst,
    struct TagItem *tags);
static LONG FF_PLUGIN_ENTRY AviPush(struct FFInstance *inst,
    struct FFBuffer *buf);
static LONG FF_PLUGIN_ENTRY AviPull(struct FFInstance *inst,
    struct FFBuffer *buf);
static void FF_PLUGIN_ENTRY AviClose(struct FFInstance *inst);

static ULONG AviReadLE32(const UBYTE *p);
static UWORD AviReadLE16(const UBYTE *p);
static ULONG AviReadBE32(const UBYTE *p);
static LONG AviMatch4(const UBYTE *p, const char *t);
static LONG AviReadFile(struct AviDemuxPriv *priv, ULONG pos,
    APTR buf, ULONG len);
static ULONG AviGcd(ULONG a, ULONG b);
static void AviReduce(ULONG *num, ULONG *den);
static void AviTicksToTime(struct FFHost *host, ULONG ticks, ULONG ts_num,
    ULONG ts_den, struct FFTime *out);
static LONG AviParseAvih(struct AviDemuxPriv *priv, const UBYTE *body,
    ULONG bodylen);
static LONG AviParseStrh(struct AviTrack *tr, const UBYTE *body,
    ULONG bodylen);
static LONG AviParseStrfVideo(struct AviTrack *tr, const UBYTE *body,
    ULONG bodylen);
static LONG AviParseStrfAudio(struct AviTrack *tr, const UBYTE *body,
    ULONG bodylen);
static LONG AviParseHdrl(struct AviDemuxPriv *priv, const UBYTE *body,
    ULONG bodylen);
static LONG AviWalkTop(struct AviDemuxPriv *priv);
static void AviFinaliseTrackTimebase(struct AviTrack *tr);
static LONG AviBuildIndexFromIdx1(struct AviDemuxPriv *priv);
static LONG AviBuildIndexFromMovi(struct AviDemuxPriv *priv);
static LONG AviChunkIdToTrack(struct AviDemuxPriv *priv,
    const UBYTE *ckid, UBYTE *is_video_out);
static void AviStampSample(struct AviDemuxPriv *priv,
    struct AviSampleRec *rec, ULONG payload_size);
static LONG FF_PLUGIN_ENTRY AviSeek(struct FFInstance *inst,
    const struct FFTime *time, ULONG flags);
static LONG FF_PLUGIN_ENTRY AviQueryFormat(struct FFInstance *inst,
    struct TagItem *tags);
static LONG FF_PLUGIN_ENTRY AviQueryDuration(struct FFInstance *inst,
    struct FFTime *duration);

struct FFPlugin AviDemuxPlugin = {
    FF_PLUGIN_HEADER("org.amigazen.avi.demux", FFK_DEMUX,
                     FFC_AUDIO | FFC_VIDEO | FFC_REENTRANT | FFC_SEEK, 0, 1),
    "AVI / RIFF demuxer",
    AviTypes,
    AviProbe, AviOpen, AviConfigure,
    AviPush, AviPull, AviClose,
    NULL, AviSeek, AviQueryFormat, AviQueryDuration
};

/* ------------------------------------------------------------------ */
/* Endian helpers - AVI is LE on disk, FOURCCs are positional bytes.   */
/* ------------------------------------------------------------------ */

static ULONG
AviReadLE32(const UBYTE *p)
{
    return (ULONG)p[0] | ((ULONG)p[1] << 8) |
        ((ULONG)p[2] << 16) | ((ULONG)p[3] << 24);
}

static UWORD
AviReadLE16(const UBYTE *p)
{
    return (UWORD)((UWORD)p[0] | ((UWORD)p[1] << 8));
}

static ULONG
AviReadBE32(const UBYTE *p)
{
    return ((ULONG)p[0] << 24) | ((ULONG)p[1] << 16) |
        ((ULONG)p[2] << 8) | (ULONG)p[3];
}

/*
 * Match 4 bytes against a literal C string. Returns 1 on match, 0
 * otherwise. The literal is a normal NUL-terminated string but only
 * its first 4 bytes are compared - lets us write
 * AviMatch4(p, "RIFF") without temporary buffers.
 */
static LONG
AviMatch4(const UBYTE *p, const char *t)
{
    if (p == NULL || t == NULL) {
        return 0;
    }
    if (p[0] != (UBYTE)t[0]) return 0;
    if (p[1] != (UBYTE)t[1]) return 0;
    if (p[2] != (UBYTE)t[2]) return 0;
    if (p[3] != (UBYTE)t[3]) return 0;
    return 1;
}

static LONG
AviReadFile(struct AviDemuxPriv *priv, ULONG pos, APTR buf, ULONG len)
{
    LONG n;

    if (priv == NULL || priv->file == 0 || buf == NULL || len == 0) {
        return -1;
    }
    if (Seek(priv->file, (LONG)pos, OFFSET_BEGINNING) < 0) {
        return -1;
    }
    n = Read(priv->file, buf, (LONG)len);
    if (n < 0 || (ULONG)n != len) {
        return -1;
    }
    return 0;
}

/* ------------------------------------------------------------------ */
/* Timestamp scaling.                                                  */
/* ------------------------------------------------------------------ */

static ULONG
AviGcd(ULONG a, ULONG b)
{
    ULONG t;

    while (b != 0) {
        t = a % b;
        a = b;
        b = t;
    }
    return a;
}

/*
 * Reduce (*num / *den) by their greatest common divisor. Plugins
 * carry per-track ts_num / ts_den fractions in this reduced form so
 * the inner multiply in AviScaleTicks (rem * ts_num) stays inside
 * 32-bit range across the practical sample-rate / frame-rate set.
 */
static void
AviReduce(ULONG *num, ULONG *den)
{
    ULONG g;

    if (num == NULL || den == NULL || *den == 0) {
        return;
    }
    g = AviGcd(*num, *den);
    if (g > 1) {
        *num = *num / g;
        *den = *den / g;
    }
}

/*
 * ticks * ts_num / ts_den microseconds as an FFTime, via the host's
 * 96-bit MulDiv: no wrap past ~71 minutes, no lost remainder.
 */
static void
AviTicksToTime(struct FFHost *host, ULONG ticks, ULONG ts_num, ULONG ts_den,
    struct FFTime *out)
{
    struct FFTime t;

    if (ts_den == 0 || host == NULL || host->fh_MulDivTime == NULL) {
        FFTIME_SET_NONE(out);
        return;
    }
    FFTIME_SET_USEC(&t, ticks);
    host->fh_MulDivTime(out, &t, ts_num, ts_den);
}

/* ------------------------------------------------------------------ */
/* Header parsing.                                                     */
/* ------------------------------------------------------------------ */

/*
 * Parse the 'avih' main AVI header. Only the fields we actually
 * consume are read; the rest of the body is ignored. The reference
 * layout of the leading 28 bytes is:
 *
 *   0  dwMicroSecPerFrame   (LE32)  default video frame period
 *   4  dwMaxBytesPerSec     (LE32)
 *   8  dwPaddingGranularity (LE32)
 *  12  dwFlags              (LE32)  AVIF_HASINDEX bit
 *  16  dwTotalFrames        (LE32)
 *  20  dwInitialFrames      (LE32)
 *  24  dwStreams            (LE32)
 */
static LONG
AviParseAvih(struct AviDemuxPriv *priv, const UBYTE *body, ULONG bodylen)
{
    if (bodylen < 28) {
        return -1;
    }
    priv->total_frames = AviReadLE32(body + 16);
    /*
     * dwFlags / AVIF_HASINDEX is not strictly required - if idx1 is
     * absent we fall back to scanning movi - but it's a useful trace
     * datum when triaging files.
     */
    return 0;
}

/*
 * Parse 'strh'. Captures the stream type ('vids' / 'auds'), the
 * codec FOURCC, scale / rate, and the sample size. Length / start
 * are stored for completeness. Layout:
 *
 *   0  fccType              (FOURCC, BE-ordered)
 *   4  fccHandler           (FOURCC)
 *   8  dwFlags              (LE32)
 *  12  wPriority            (LE16)
 *  14  wLanguage            (LE16)
 *  16  dwInitialFrames      (LE32)
 *  20  dwScale              (LE32)
 *  24  dwRate               (LE32)
 *  28  dwStart              (LE32)
 *  32  dwLength             (LE32)
 *  36  dwSuggestedBufferSize(LE32)
 *  40  dwQuality            (LE32)
 *  44  dwSampleSize         (LE32)
 *  48  rcFrame (left, top, right, bottom; 4*LE16)
 */
static LONG
AviParseStrh(struct AviTrack *tr, const UBYTE *body, ULONG bodylen)
{
    if (bodylen < 48) {
        return -1;
    }
    if (AviMatch4(body, "vids")) {
        tr->is_video = 1;
    } else if (AviMatch4(body, "auds")) {
        tr->is_video = 0;
    } else {
        /* Unsupported stream type (txts, mids, ...). */
        return -1;
    }
    tr->fourcc = AviReadBE32(body + 4);
    tr->dwScale = AviReadLE32(body + 20);
    tr->dwRate = AviReadLE32(body + 24);
    tr->dwLength = AviReadLE32(body + 32);
    tr->dwSampleSize = AviReadLE32(body + 44);
    if (tr->dwScale == 0) {
        tr->dwScale = 1;
    }
    return 0;
}

/*
 * Parse a video 'strf' (BITMAPINFOHEADER). Layout (LE):
 *
 *   0  biSize          (LE32)
 *   4  biWidth         (LE32, signed)
 *   8  biHeight        (LE32, signed; positive = bottom-up DIB)
 *  12  biPlanes        (LE16)
 *  14  biBitCount      (LE16)
 *  16  biCompression   (FOURCC; "DIB " or 0 = uncompressed)
 *  20  biSizeImage     (LE32)
 *  24  biXPelsPerMeter (LE32)
 *  28  biYPelsPerMeter (LE32)
 *  32  biClrUsed       (LE32)
 *  36  biClrImportant  (LE32)
 *
 * biCompression overrides the strh fccHandler in practice -
 * BITMAPINFOHEADER is the authoritative source for the codec id, so
 * we use it. biHeight can be negative (top-down DIB); we store the
 * absolute value in vf_Height and leave the orientation flip to the
 * codec (msvc.codec assumes bottom-up, which matches biHeight > 0).
 */
static LONG
AviParseStrfVideo(struct AviTrack *tr, const UBYTE *body, ULONG bodylen)
{
    LONG height_signed;
    LONG width_signed;
    ULONG comp;
    UWORD bits;

    if (bodylen < 40) {
        return -1;
    }
    width_signed = (LONG)AviReadLE32(body + 4);
    height_signed = (LONG)AviReadLE32(body + 8);
    bits = AviReadLE16(body + 14);
    comp = AviReadBE32(body + 16);

    /*
     * biCompression == 0 ("BI_RGB") on a DIB chunk means raw
     * uncompressed RGB. We don't have a "raw" video codec yet, so
     * fall back to the strh handler in that case - usually still 0
     * but at least keeps the fourcc field deterministic.
     */
    if (comp != 0) {
        tr->fourcc = comp;
    }
    if (width_signed < 0) {
        width_signed = -width_signed;
    }
    if (height_signed < 0) {
        height_signed = -height_signed;
    }
    tr->video.vf_Width = (ULONG)width_signed;
    tr->video.vf_Height = (ULONG)height_signed;
    tr->video.vf_PixelFormat = 0; /* codec decides on output      */
    /*
     * vf_FrameRateNum / vf_FrameRateDen carries dwRate / dwScale -
     * the rate-over-scale form that lets a sink convert to a Hz
     * value via vf_FrameRateNum / vf_FrameRateDen without owning
     * the avih.dwMicroSecPerFrame field.
     */
    tr->video.vf_FrameRateNum = tr->dwRate;
    tr->video.vf_FrameRateDen = tr->dwScale;
    tr->video.vf_AspectNum = (ULONG)bits;   /* private contract */
    tr->video.vf_AspectDen = 0;
    tr->video.vf_Stride = 0;                /* codec computes   */
    tr->setup.cs_CodecFourCC = tr->fourcc;
    tr->setup.cs_CodecTag = tr->fourcc;
    return 0;
}

/*
 * Parse an audio 'strf' (WAVEFORMATEX). Layout (LE):
 *
 *   0  wFormatTag       (LE16; 0x0001 = PCM, 0x0011 = IMA4, ...)
 *   2  nChannels        (LE16)
 *   4  nSamplesPerSec   (LE32)
 *   8  nAvgBytesPerSec  (LE32)
 *  12  nBlockAlign      (LE16)
 *  14  wBitsPerSample   (LE16)
 *  16  cbSize           (LE16; optional extradata length)
 *  ...extradata...
 *
 * The WAVE wFormatTag does not match printable FastForward codec
 * FOURCC strings directly, so non-PCM handlers expose a raw numeric
 * FOURCC of 'WA' plus the little-endian WAVE tag bytes. Codec plugins
 * that need those non-printable tags advertise them as "0xXXXXXXXX"
 * handled types (see FFRegistryFindCodecByFourCC). Existing handlers:
 *   0x0001 -> 'TWOS' alias to pcm.codec via the strh path (PCM is
 *             read directly by pcm.codec as little-endian S16; we
 *             pass wFormatTag through and the codec picks bits/
 *             channels off af_Bits / af_Channels).
 *   other  -> 'WA' + raw tag bytes; codec registry will find a raw
 *             "0xXXXXXXXX" match or the track is left unhandled.
 */
static LONG
AviParseStrfAudio(struct AviTrack *tr, const UBYTE *body, ULONG bodylen)
{
    UWORD format_tag;
    UWORD channels;
    UWORD bits;
    UWORD block_align;
    ULONG sample_rate;
    ULONG fcc;

    if (bodylen < 16) {
        return -1;
    }
    format_tag = AviReadLE16(body + 0);
    channels = AviReadLE16(body + 2);
    sample_rate = AviReadLE32(body + 4);
    block_align = AviReadLE16(body + 12);
    bits = AviReadLE16(body + 14);
    /*
     * WAVE_FORMAT_EXTENSIBLE: the real tag is the first two bytes
     * (LE) of the SubFormat GUID at offset 24 (cbSize >= 22).
     */
    if (format_tag == 0xFFFE && bodylen >= 26) {
        format_tag = AviReadLE16(body + 24);
    }

    tr->audio.af_SampleRate = sample_rate;
    tr->audio.af_Channels = channels;
    tr->audio.af_Bits = bits;
    tr->setup.cs_CodecTag = ((ULONG)'W' << 24) | ((ULONG)'A' << 16) |
        ((ULONG)((format_tag >> 8) & 0xFF) << 8) |
        (ULONG)(format_tag & 0xFF);
    /*
     * Pass the canonical FOURCC down for codec selection in
     * tr->fourcc (ULONG). af_Format is a UWORD enum (FFAF_U8 /
     * FFAF_S16LE / ...) and must NOT carry a fourcc - assigning
     * 0x72617720 ('raw ') or 'WAxx' to a UWORD truncates and
     * triggers SAS/C "constant out of range" warnings.
     *
     * WAVE PCM (wFormatTag == 1) maps to 'raw ' which pcm.codec
     * already lists in its handled types; the bits-specific branch
     * below sets af_Format to the matching PCM enum so pcm.codec
     * picks the right conversion path. Other tags are exposed as
     * raw 'WA' + wFormatTag bytes; af_Format is left at zero and
     * filled in by the matching codec plugin when it produces output.
     */
    if (format_tag == 0x0001 || format_tag == 0x0003 ||
        format_tag == 0x0006 || format_tag == 0x0007) {
        /*
         * PCM / IEEE float / A-law / mu-law keep the raw 'WA' + tag
         * fourcc; pcm.codec lists all four and reads the WAVE rules
         * (8-bit unsigned, wider signed LE, float LE) from it. The
         * old 'raw ' alias was decoded as big-endian by pcm.codec,
         * so 16-bit AVI PCM came out byte-swapped.
         */
        tr->fourcc = 0x57410000UL | (ULONG)format_tag;
        if (format_tag == 0x0006 || format_tag == 0x0007) {
            bits = 8;   /* G.711 is 8-bit whatever the header says */
        }
        tr->audio.af_Bits = (bits == 0) ? 16 : bits;
        if (bits == 16 && format_tag == 0x0001) {
            tr->audio.af_Format = FFAF_S16LE;
        } else if (bits == 8 && format_tag == 0x0001) {
            tr->audio.af_Format = FFAF_U8;
        }
    } else if (format_tag == 0x2000) {
        tr->fourcc = 0x61632D33UL;   /* 'ac-3' -> a52.codec */
    } else if (format_tag == 0x1610) {
        tr->fourcc = 0x61616320UL;   /* 'aac ' (ADTS) -> aac.codec */
    } else if (format_tag == 0x0002 || format_tag == 0x0011) {
        /*
         * Microsoft ADPCM and AVI IMA/DVI ADPCM are block-based; the
         * decoders need nBlockAlign to recover block geometry. Keep the
         * real raw WAVE-tag fourcc instead of a printable alias so codec
         * matching remains exact:
         *   0x57410002 == 'W' 'A' 0x00 0x02 (MS ADPCM)
         *   0x57410011 == 'W' 'A' 0x00 0x11 (AVI IMA/DVI ADPCM)
         *
         * The 0x0011 path is intentionally distinct from QuickTime 'ima4'
         * (ima4.codec): same ADPCM predictor family, different block
         * framing and byte order.
         */
        if (format_tag == 0x0002) {
            tr->fourcc = 0x57410002UL;
        } else {
            tr->fourcc = 0x57410011UL;
        }
        tr->audio.af_BlockAlign = block_align;
        tr->setup.cs_BlockAlign = (ULONG)block_align;
    } else {
        fcc = ((ULONG)'W' << 24) | ((ULONG)'A' << 16) |
            ((ULONG)((format_tag >> 8) & 0xFF) << 8) |
            (ULONG)(format_tag & 0xFF);
        tr->fourcc = fcc;
    }
    tr->setup.cs_CodecFourCC = tr->fourcc;
    return 0;
}

/*
 * Walk hdrl body. The body is the LIST 'hdrl' payload sans the
 * leading 'hdrl' FOURCC, so the first chunk should be 'avih'. Each
 * 'strl' sub-LIST gets one track slot.
 */
static LONG
AviParseHdrl(struct AviDemuxPriv *priv, const UBYTE *body, ULONG bodylen)
{
    ULONG pos = 0;
    ULONG csize;
    struct AviTrack *tr;
    ULONG sub;
    ULONG subend;
    ULONG ssize;
    LONG saw_strh;
    LONG saw_strf;
    UBYTE avi_stream_no;

    while (pos + 8 <= bodylen) {
        csize = AviReadLE32(body + pos + 4);
        if (csize > bodylen - pos - 8) {
            FFPLogWarn(priv->host, "hdrl chunk truncated pos=%lu csize=%lu",
                (ULONG)pos, (ULONG)csize);
            break;
        }
        if (AviMatch4(body + pos, "avih")) {
            (void)AviParseAvih(priv, body + pos + 8, csize);
        } else if (AviMatch4(body + pos, "LIST") &&
            csize >= 4 && AviMatch4(body + pos + 8, "strl")) {
            sub = pos + 12;
            subend = pos + 8 + csize;
            saw_strh = 0;
            saw_strf = 0;

            /*
             * Every strl block bumps the AVI stream counter so that
             * '00dc' / '01wb' chunk ids resolve correctly even when
             * an intermediate strl fails to parse (corrupted strh /
             * strf, unsupported codec, etc.). track_count only
             * advances for successfully parsed tracks.
             */
            avi_stream_no = priv->next_avi_stream;
            priv->next_avi_stream++;
            if (priv->track_count >= AVI_MAX_TRACKS) {
                FFPLogWarn(priv->host, "track cap reached");
                /* still skip past this strl */
            } else {
                tr = &priv->tracks[priv->track_count];
                FFFillBytes((APTR)tr, sizeof(*tr), 0);
                tr->stream_index = avi_stream_no;
                while (sub + 8 <= subend) {
                    ssize = AviReadLE32(body + sub + 4);
                    if (ssize > subend - sub - 8) {
                        break;
                    }
                    if (AviMatch4(body + sub, "strh")) {
                        if (AviParseStrh(tr, body + sub + 8, ssize)
                            == 0) {
                            saw_strh = 1;
                        }
                    } else if (AviMatch4(body + sub, "strf")) {
                        if (saw_strh && tr->is_video) {
                            if (AviParseStrfVideo(tr, body + sub + 8,
                                ssize) == 0) {
                                saw_strf = 1;
                            }
                        } else if (saw_strh) {
                            if (AviParseStrfAudio(tr, body + sub + 8,
                                ssize) == 0) {
                                saw_strf = 1;
                            }
                        }
                    }
                    sub += 8 + ((ssize + 1) & ~1UL);
                }
                if (saw_strh && saw_strf) {
                    AviFinaliseTrackTimebase(tr);
                    tr->used = 1;
                    FFPLogDebug(priv->host, "track %lu kind=%s fourcc=%lx",
                        (ULONG)priv->track_count,
                        (ULONG)(tr->is_video ? (ULONG)"V" : (ULONG)"A"),
                        (ULONG)tr->fourcc);
                    priv->track_count++;
                } else {
                    FFPLogWarn(priv->host, "incomplete strl strh=%lu strf=%lu",
                        (ULONG)saw_strh, (ULONG)saw_strf);
                }
            }
        }
        pos += 8 + ((csize + 1) & ~1UL);
    }
    return 0;
}

/*
 * Finalise the per-track timestamp scaling fraction. For sample-
 * indexed tracks (dwSampleSize == 0) we use (dwScale * 1000000) /
 * dwRate and multiply by sample index. For PCM-style tracks
 * (dwSampleSize > 0) the timestamp is byte-driven, so the fraction
 * is (dwScale * 1000000) / (dwRate * dwSampleSize) and we multiply
 * by the cumulative byte count. The reduced form keeps the runtime
 * multiplies inside 32-bit range across realistic sample counts.
 */
static void
AviFinaliseTrackTimebase(struct AviTrack *tr)
{
    ULONG num;
    ULONG den;
    ULONG mult;
    ULONG g;

    if (tr->dwRate == 0) {
        tr->dwRate = 1;
    }
    if (tr->dwScale == 0) {
        tr->dwScale = 1;
    }
    /*
     * usec per tick = dwScale * 1e6 / (dwRate [* dwSampleSize]).
     * Reduce before multiplying: encoders write scales such as
     * 1000000 / 23976024, and dwScale * 1e6 then wraps 32 bits (every
     * timestamp came out ~1000x too small, so all video was "late").
     */
    num = tr->dwScale;
    den = tr->dwRate;
    AviReduce(&num, &den);
    if (tr->dwSampleSize != 0) {
        g = AviGcd(num, tr->dwSampleSize);
        num /= g;
        while (den > 0xFFFFFFFFUL / (tr->dwSampleSize / g)) {
            num >>= 1;
            den >>= 1;
        }
        den *= tr->dwSampleSize / g;
    }
    mult = 1000000UL;
    g = AviGcd(mult, den);
    mult /= g;
    den /= g;
    /* Still too big: trade precision for range (both halved). */
    while (num > 0xFFFFFFFFUL / mult) {
        num >>= 1;
        den >>= 1;
    }
    num *= mult;
    if (num == 0) {
        num = 1;
    }
    if (den == 0) {
        den = 1;
    }
    AviReduce(&num, &den);
    tr->ts_num = num;
    tr->ts_den = den;
}

/* ------------------------------------------------------------------ */
/* Top-level RIFF walk. Locates hdrl, movi, idx1.                       */
/* ------------------------------------------------------------------ */

static LONG
AviWalkTop(struct AviDemuxPriv *priv)
{
    UBYTE hdr[12];
    UBYTE chunk_hdr[8];
    UBYTE list_kind[4];
    UBYTE *hdrl_body;
    ULONG hdrl_size;
    ULONG pos;
    ULONG csize;
    ULONG type;

    if (priv == NULL || priv->file == 0) {
        return -1;
    }

    if (AviReadFile(priv, 0, hdr, 12) != 0) {
        FFPLogError(priv->host, "top read fail");
        return -1;
    }
    if (!AviMatch4(hdr, "RIFF") || !AviMatch4(hdr + 8, "AVI ")) {
        FFPLogError(priv->host, "not RIFF/AVI");
        return -1;
    }

    pos = 12;
    hdrl_body = NULL;
    hdrl_size = 0;
    while (pos + 8 <= priv->filesize) {
        if (AviReadFile(priv, pos, chunk_hdr, 8) != 0) {
            break;
        }
        csize = AviReadLE32(chunk_hdr + 4);
        if (csize > priv->filesize - pos - 8) {
            FFPLogWarn(priv->host, "top chunk truncated pos=%lu csize=%lu",
                (ULONG)pos, (ULONG)csize);
            break;
        }
        type = AviReadBE32(chunk_hdr);
        if (AviMatch4(chunk_hdr, "LIST")) {
            if (AviReadFile(priv, pos + 8, list_kind, 4) != 0) {
                break;
            }
            if (AviMatch4(list_kind, "hdrl")) {
                hdrl_size = csize - 4;
                hdrl_body = (UBYTE *)AllocMem(hdrl_size, MEMF_ANY);
                if (hdrl_body != NULL) {
                    if (AviReadFile(priv, pos + 12, hdrl_body,
                        hdrl_size) != 0) {
                        FreeMem(hdrl_body, hdrl_size);
                        hdrl_body = NULL;
                        hdrl_size = 0;
                    } else {
                        AviParseHdrl(priv, hdrl_body, hdrl_size);
                    }
                    if (hdrl_body != NULL) {
                        FreeMem(hdrl_body, hdrl_size);
                        hdrl_body = NULL;
                    }
                }
            } else if (AviMatch4(list_kind, "INFO") && csize > 4) {
                hdrl_size = csize - 4;
                if (hdrl_size > 16384UL) {
                    hdrl_size = 16384UL;
                }
                hdrl_body = (UBYTE *)AllocMem(hdrl_size, MEMF_ANY);
                if (hdrl_body != NULL) {
                    if (AviReadFile(priv, pos + 12, hdrl_body,
                        hdrl_size) == 0) {
                        FFTagRiffInfo(&priv->tags, hdrl_body, hdrl_size);
                    }
                    FreeMem(hdrl_body, hdrl_size);
                    hdrl_body = NULL;
                }
            } else if (AviMatch4(list_kind, "movi")) {
                priv->movi_start = pos + 12;
                priv->movi_end = pos + 8 + csize;
                FF_PTRACE((priv->host, "movi at %lu..%lu",
                    (ULONG)priv->movi_start, (ULONG)priv->movi_end));
                /* Walk past movi to find idx1 if present. */
            }
        } else if (AviMatch4(chunk_hdr, "idx1")) {
            priv->idx1_offset = pos + 8;
            priv->idx1_length = csize;
            FF_PTRACE((priv->host, "idx1 at %lu len=%lu",
                (ULONG)priv->idx1_offset, (ULONG)priv->idx1_length));
        }
        pos += 8 + ((csize + 1) & ~1UL);
        (void)type;
    }

    if (priv->track_count == 0) {
        FFPLogError(priv->host, "no tracks parsed");
        return -1;
    }
    if (priv->movi_start == 0) {
        FFPLogError(priv->host, "no movi list");
        return -1;
    }
    return 0;
}

/* ------------------------------------------------------------------ */
/* Sample indexing.                                                    */
/* ------------------------------------------------------------------ */

/*
 * Resolve an idx1 / movi chunk id ('NNxx') to a (track, is_video)
 * pair. Returns the track index in 0..AVI_MAX_TRACKS-1 on success,
 * -1 if the chunk id doesn't correspond to a known track or known
 * payload type. AVI tools store the stream index as two ASCII
 * digits in the FIRST two bytes of the FOURCC (so '00dc' means
 * stream 0, '01wb' means stream 1, ...).
 */
static LONG
AviChunkIdToTrack(struct AviDemuxPriv *priv, const UBYTE *ckid,
    UBYTE *is_video_out)
{
    LONG stream;
    UBYTE c0;
    UBYTE c1;
    UBYTE t0;
    UBYTE t1;
    ULONG i;

    if (ckid == NULL || priv == NULL) {
        return -1;
    }
    c0 = ckid[0];
    c1 = ckid[1];
    t0 = ckid[2];
    t1 = ckid[3];
    if (c0 < '0' || c0 > '9' || c1 < '0' || c1 > '9') {
        return -1;
    }
    stream = (LONG)((c0 - '0') * 10 + (c1 - '0'));
    if (stream < 0 || (ULONG)stream >= priv->track_count) {
        return -1;
    }
    if (t0 == 'd' && (t1 == 'b' || t1 == 'c')) {
        if (!priv->tracks[stream].is_video) {
            return -1;
        }
        if (is_video_out != NULL) {
            *is_video_out = 1;
        }
    } else if (t0 == 'w' && t1 == 'b') {
        if (priv->tracks[stream].is_video) {
            return -1;
        }
        if (is_video_out != NULL) {
            *is_video_out = 0;
        }
    } else {
        return -1;
    }
    /*
     * Translate the AVI stream number embedded in the chunk id to
     * an index into priv->tracks. The mapping is non-trivial when
     * a strl block earlier in hdrl failed to parse - track_count
     * counts only the successful ones, while stream_index records
     * the original AVI stream number for each kept track.
     */
    for (i = 0; i < priv->track_count; i++) {
        if (priv->tracks[i].used &&
            (LONG)priv->tracks[i].stream_index == stream) {
            return (LONG)i;
        }
    }
    return -1;
}

/*
 * Apply the timestamp to one sample record. For sample-indexed
 * tracks (dwSampleSize == 0) the timestamp comes from the running
 * sample_count. For PCM-style tracks the timestamp is derived from
 * the running byte_count and the sample size is rolled into
 * AviFinaliseTrackTimebase already, so the same AviScaleTicks call
 * works.
 */
static void
AviStampSample(struct AviDemuxPriv *priv, struct AviSampleRec *rec,
    ULONG payload_size)
{
    struct AviTrack *tr;
    ULONG ticks;

    tr = &priv->tracks[rec->track];
    if (tr->dwSampleSize == 0) {
        ticks = tr->sample_count;
    } else {
        ticks = tr->byte_count;
    }
    rec->ticks = ticks;
    if (tr->dwSampleSize != 0) {
        tr->byte_count += payload_size;
    }
    tr->sample_count++;
}

/*
 * Build the sample index by walking idx1. The idx1 entries are
 * 16 bytes each:
 *
 *   0  ckid       (4 bytes, positional)
 *   4  dwFlags    (LE32)
 *   8  dwOffset   (LE32; either relative to movi start or to file)
 *  12  dwSize     (LE32)
 *
 * The "either" qualifier is the historic AVI ambiguity: some
 * encoders make dwOffset absolute (relative to file start), others
 * make it relative to the movi LIST contents (start of the first
 * chunk after the LIST type code). We disambiguate by reading the
 * 8-byte chunk header at the offset implied by each candidate base
 * and picking the one that matches the entry's ckid + dwSize.
 */
static LONG
AviBuildIndexFromIdx1(struct AviDemuxPriv *priv)
{
    UBYTE *idx;
    ULONG nentries;
    ULONG i;
    ULONG base_choice;
    UBYTE probe[8];
    struct AviSampleRec *rec;
    ULONG count;
    UBYTE *e;
    ULONG flags;
    ULONG off;
    ULONG sz;
    LONG track;
    UBYTE is_video;

    if (priv->idx1_offset == 0 || priv->idx1_length < 16) {
        return -1;
    }
    nentries = priv->idx1_length / 16;
    if (nentries == 0) {
        return -1;
    }
    if (nentries > AVI_MAX_SAMPLES) {
        FFPLogWarn(priv->host, "idx1 truncated %lu -> %lu", (ULONG)nentries,
            (ULONG)AVI_MAX_SAMPLES);
        nentries = AVI_MAX_SAMPLES;
    }
    idx = (UBYTE *)AllocMem(priv->idx1_length, MEMF_ANY);
    if (idx == NULL) {
        return -1;
    }
    if (AviReadFile(priv, priv->idx1_offset, idx, priv->idx1_length)
        != 0) {
        FreeMem(idx, priv->idx1_length);
        return -1;
    }

    /*
     * Pick the offset base by probing the first usable entry.
     * "Usable" = a real 4cc with a non-zero size; entries with the
     * AVIIF_LIST flag point at a LIST grouping and don't reflect a
     * raw sample chunk, so we skip them while sniffing the base.
     */
    base_choice = 0;
    for (i = 0; i < nentries; i++) {
        e = idx + i * 16;
        flags = AviReadLE32(e + 4);
        off = AviReadLE32(e + 8);
        sz = AviReadLE32(e + 12);

        if ((flags & AVIIF_LIST) != 0 || sz == 0) {
            continue;
        }
        /*
         * Candidate 1: offset is relative to movi_start - 4
         * (start of the LIST's 4-char tag). This is what most
         * AVI files use and matches what FFmpeg / VirtualDub
         * write. The chunk header lives at offset + base - 4.
         *
         * Candidate 2: offset is absolute, chunk header at offset.
         */
        if (priv->movi_start >= 4 &&
            AviReadFile(priv, priv->movi_start - 4 + off, probe, 8)
            == 0 &&
            probe[0] == e[0] && probe[1] == e[1] &&
            probe[2] == e[2] && probe[3] == e[3] &&
            AviReadLE32(probe + 4) == sz) {
            base_choice = priv->movi_start - 4;
            break;
        }
        if (AviReadFile(priv, off, probe, 8) == 0 &&
            probe[0] == e[0] && probe[1] == e[1] &&
            probe[2] == e[2] && probe[3] == e[3] &&
            AviReadLE32(probe + 4) == sz) {
            base_choice = 0;
            break;
        }
    }
    FF_PTRACE((priv->host, "idx1 base=%lu", (ULONG)base_choice));

    priv->index_alloc_bytes = sizeof(struct AviSampleRec) * nentries;
    priv->index = (struct AviSampleRec *)AllocMem(
        priv->index_alloc_bytes, MEMF_CLEAR | MEMF_ANY);
    if (priv->index == NULL) {
        priv->index_alloc_bytes = 0;
        FreeMem(idx, priv->idx1_length);
        return -1;
    }

    count = 0;
    for (i = 0; i < nentries; i++) {
        e = idx + i * 16;
        flags = AviReadLE32(e + 4);
        off = AviReadLE32(e + 8);
        sz = AviReadLE32(e + 12);

        if ((flags & AVIIF_LIST) != 0) {
            continue;
        }
        if (sz == 0) {
            continue;
        }
        track = AviChunkIdToTrack(priv, e, &is_video);
        if (track < 0) {
            continue;
        }
        rec = &priv->index[count];
        rec->offset = base_choice + off + 8; /* skip 8-byte chunk hdr */
        rec->size = sz;
        rec->track = (UBYTE)track;
        rec->is_video = is_video;
        rec->keyframe = (UBYTE)(((flags & AVIIF_KEYFRAME) != 0) ? 1 : 0);
        AviStampSample(priv, rec, sz);
        count++;
        if (count >= AVI_MAX_SAMPLES) {
            break;
        }
    }
    priv->index_count = count;
    FreeMem(idx, priv->idx1_length);

    FFPLogDebug(priv->host, "idx1 indexed %lu samples", (ULONG)count);
    if (count == 0) {
        FreeMem(priv->index, priv->index_alloc_bytes);
        priv->index = NULL;
        priv->index_alloc_bytes = 0;
        return -1;
    }
    return 0;
}

/*
 * Fallback: walk the movi LIST chunk-by-chunk to build the sample
 * index when idx1 is absent or unusable. Slower (one Seek + Read
 * per chunk header) but works on AVI files with broken indices.
 * LIST 'rec ' groupings are flattened on the fly so the resulting
 * index stays in file-offset order.
 */
static LONG
AviBuildIndexFromMovi(struct AviDemuxPriv *priv)
{
    ULONG pos;
    UBYTE hdr[8];
    UBYTE list_kind[4];
    ULONG csize;
    ULONG count;
    struct AviSampleRec *rec;
    LONG track;
    UBYTE is_video;

    if (priv->movi_start == 0 || priv->movi_end <= priv->movi_start) {
        return -1;
    }

    priv->index_alloc_bytes = sizeof(struct AviSampleRec) *
        AVI_MAX_SAMPLES;
    priv->index = (struct AviSampleRec *)AllocMem(
        priv->index_alloc_bytes, MEMF_CLEAR | MEMF_ANY);
    if (priv->index == NULL) {
        priv->index_alloc_bytes = 0;
        return -1;
    }

    pos = priv->movi_start;
    count = 0;
    while (pos + 8 <= priv->movi_end) {
        if (AviReadFile(priv, pos, hdr, 8) != 0) {
            break;
        }
        csize = AviReadLE32(hdr + 4);
        if (csize > priv->movi_end - pos - 8) {
            FFPLogWarn(priv->host, "movi chunk truncated pos=%lu csize=%lu",
                (ULONG)pos, (ULONG)csize);
            break;
        }
        if (AviMatch4(hdr, "LIST")) {
            /* descend into LIST 'rec ' groupings */
            if (csize >= 4 &&
                AviReadFile(priv, pos + 8, list_kind, 4) == 0 &&
                AviMatch4(list_kind, "rec ")) {
                pos += 12;
                continue;
            }
            pos += 8 + ((csize + 1) & ~1UL);
            continue;
        }
        track = AviChunkIdToTrack(priv, hdr, &is_video);
        if (track >= 0 && csize > 0 && count < AVI_MAX_SAMPLES) {
            rec = &priv->index[count];
            rec->offset = pos + 8;
            rec->size = csize;
            rec->track = (UBYTE)track;
            rec->is_video = is_video;
            rec->keyframe = 1; /* movi walk - assume all keyframes  */
            AviStampSample(priv, rec, csize);
            count++;
        }
        pos += 8 + ((csize + 1) & ~1UL);
    }
    priv->index_count = count;
    FFPLogDebug(priv->host, "movi scan indexed %lu samples", (ULONG)count);
    if (count == 0) {
        FreeMem(priv->index, priv->index_alloc_bytes);
        priv->index = NULL;
        priv->index_alloc_bytes = 0;
        return -1;
    }
    return 0;
}

/* ------------------------------------------------------------------ */
/* Plugin entry points.                                                */
/* ------------------------------------------------------------------ */

static LONG FF_PLUGIN_ENTRY
AviProbe(struct FFHost *host, struct FFProbe *probe)
{
    const UBYTE *hdr;

    (void)host;
    if (probe == NULL || probe->fp_Header == NULL ||
        probe->fp_HeaderLen < 12) {
        return 0;
    }
    if (DOSBase == NULL && host != NULL) {
        DOSBase = (struct DosLibrary *)host->fh_DOSBase;
    }
    hdr = (const UBYTE *)probe->fp_Header;
    if (!AviMatch4(hdr, "RIFF")) {
        return 0;
    }
    if (!AviMatch4(hdr + 8, "AVI ")) {
        return 0;
    }
    /*
     * Stamp our MIME so callers (FFProbe API, generic media
     * browsers) can read what we matched - the datatypes-style
     * contract is that the recogniser names the format itself.
     */
    probe->fp_Mime = (STRPTR)FF_MIME_AVI;
    FF_PTRACE((host, "Probe match -> 95"));
    return 95;
}

static struct FFInstance *FF_PLUGIN_ENTRY
AviOpen(struct FFHost *host)
{
    struct FFInstance *in;
    struct AviDemuxPriv *priv;

    if (host == NULL) {
        return NULL;
    }
    if (DOSBase == NULL) {
        DOSBase = (struct DosLibrary *)host->fh_DOSBase;
    }

    if (AviDemuxUtilityRefCount == 0) {
        UtilityBase = (struct Library *)host->fh_OpenLibrary(
            (CONST_STRPTR)"utility.library", 37);
        if (UtilityBase == NULL) {
            return NULL;
        }
    }
    priv = (struct AviDemuxPriv *)host->fh_Alloc(
        sizeof(struct AviDemuxPriv), MEMF_CLEAR | MEMF_ANY);
    if (priv == NULL) {
        if (AviDemuxUtilityRefCount == 0 && UtilityBase != NULL) {
            host->fh_CloseLibrary((APTR)UtilityBase);
            UtilityBase = NULL;
        }
        return NULL;
    }
    in = (struct FFInstance *)host->fh_Alloc(sizeof(struct FFInstance),
        MEMF_CLEAR | MEMF_ANY);
    if (in == NULL) {
        host->fh_Free(priv, sizeof(struct AviDemuxPriv));
        if (AviDemuxUtilityRefCount == 0 && UtilityBase != NULL) {
            host->fh_CloseLibrary((APTR)UtilityBase);
            UtilityBase = NULL;
        }
        return NULL;
    }
    priv->host = host;
    in->fi_Host = host;
    in->fi_Plugin = &AviDemuxPlugin;
    in->fi_Private = priv;
    AviDemuxUtilityRefCount++;
    return in;
}

static LONG FF_PLUGIN_ENTRY
AviConfigure(struct FFInstance *inst, struct TagItem *tags)
{
    struct AviDemuxPriv *priv;
    STRPTR path;
    BPTR fh;
    struct FileInfoBlock *fib;
    LONG seekrc;
    ULONG *outfourcc;
    struct FFCodecSetup *outsetup;
    ULONG ti;
    struct AviTrack *tr;
    LONG indexed;
    struct FFTime end;

    if (inst == NULL || inst->fi_Private == NULL) {
        return -1;
    }
    if (DOSBase == NULL && inst->fi_Host != NULL) {
        DOSBase = (struct DosLibrary *)inst->fi_Host->fh_DOSBase;
    }
    priv = (struct AviDemuxPriv *)inst->fi_Private;
    path = (STRPTR)GetTagData(FFT_Path, 0UL, tags);
    priv->track_filter = GetTagData(FFT_TrackKind, 0UL, tags);
    if (path == NULL) {
        FFPLogError(inst->fi_Host, "Configure no path");
        return -1;
    }

    if (priv->path != NULL) {
        FreeMem(priv->path, FFStrLen(priv->path) + 1);
    }
    priv->path = (STRPTR)AllocMem(FFStrLen(path) + 1, MEMF_ANY);
    if (priv->path == NULL) {
        return -1;
    }
    FFStrCopy(priv->path, path);
    if (priv->file != 0) {
        Close(priv->file);
        priv->file = 0;
    }
    fh = Open(path, MODE_OLDFILE);
    if (fh == 0) {
        FFPLogError(inst->fi_Host, "Configure Open failed err=%ld",
            (ULONG)(IoErr()));
        return -1;
    }
    priv->file = fh;
    FFPLogDebug(inst->fi_Host, "Configure path='%s' filter=%lu", (ULONG)path,
        (ULONG)priv->track_filter);

    /*
     * Determine the file size. Same dance mov.demux uses: ExamineFH
     * first (the AmigaOS-supported path), then fall back to the
     * Seek(END) / Seek(BEGINNING) trick - the SECOND Seek returns
     * the previous position which is the file length.
     */
    priv->filesize = 0;
    fib = (struct FileInfoBlock *)AllocDosObject(DOS_FIB, NULL);
    if (fib != NULL) {
        if (ExamineFH(fh, fib)) {
            priv->filesize = (ULONG)fib->fib_Size;
        }
        FreeDosObject(DOS_FIB, fib);
    }
    if (priv->filesize == 0) {
        Seek(fh, 0, OFFSET_END);
        seekrc = Seek(fh, 0, OFFSET_BEGINNING);
        if (seekrc >= 0) {
            priv->filesize = (ULONG)seekrc;
        }
    } else {
        Seek(fh, 0, OFFSET_BEGINNING);
    }
    FF_PTRACE((inst->fi_Host, "filesize=%lu", (ULONG)priv->filesize));
    if (priv->filesize < 64) {
        return -1;
    }

    if (AviWalkTop(priv) != 0) {
        return -1;
    }

    indexed = -1;
    if (priv->idx1_offset != 0 && priv->idx1_length >= 16) {
        indexed = AviBuildIndexFromIdx1(priv);
    }
    if (indexed != 0) {
        FFPLogDebug(inst->fi_Host, "idx1 missing/unusable; walking movi");
        indexed = AviBuildIndexFromMovi(priv);
    }
    if (indexed != 0 || priv->index_count == 0) {
        FFPLogError(inst->fi_Host, "no samples indexed");
        return -1;
    }

    /*
     * Estimate the clip duration as the largest per-track end
     * timestamp. Useful for FFMT_Duration; PullEOF still drives the
     * pipeline shutdown via FFBF_EOF so this is informational.
     */
    FFTIME_SET_ZERO(&priv->duration);
    for (ti = 0; ti < priv->track_count; ti++) {
        tr = &priv->tracks[ti];
        if (tr->sample_count == 0) {
            continue;
        }
        AviTicksToTime(inst->fi_Host,
            (tr->dwSampleSize == 0) ? tr->sample_count : tr->byte_count,
            tr->ts_num, tr->ts_den, &end);
        if (!FFTIME_IS_NONE(&end) && FFTIME_CMP(&end, &priv->duration) > 0) {
            FFTIME_COPY(&priv->duration, &end);
        }
    }
    FFPLogDebug(inst->fi_Host, "duration=%lu:%lu us",
        (ULONG)priv->duration.ft_Hi, (ULONG)priv->duration.ft_Lo);

    priv->index_pos = 0;
    priv->configured = 1;

    outfourcc = (ULONG *)GetTagData(FFT_TrackCodecFourCC, 0UL, tags);
    outsetup = (struct FFCodecSetup *)GetTagData(FFT_TrackCodecSetup,
        0UL, tags);
    if (outfourcc != NULL) {
        *outfourcc = 0;
    }
    if (outsetup != NULL) {
        outsetup->cs_CodecFourCC = 0;
        outsetup->cs_CodecTag = 0;
        outsetup->cs_BlockAlign = 0;
        outsetup->cs_ExtraData = NULL;
        outsetup->cs_ExtraDataLen = 0;
        outsetup->cs_Flags = 0;
    }
    if (outfourcc != NULL || outsetup != NULL) {
        for (ti = 0; ti < priv->track_count; ti++) {
            tr = &priv->tracks[ti];
            if (!tr->used) {
                continue;
            }
            if (priv->track_filter == 1 && tr->is_video) {
                continue;
            }
            if (priv->track_filter == 2 && !tr->is_video) {
                continue;
            }
            if (outfourcc != NULL) {
                *outfourcc = tr->fourcc;
            }
            if (outsetup != NULL) {
                CopyMem((APTR)&tr->setup, (APTR)outsetup,
                    sizeof(struct FFCodecSetup));
            }
            break;
        }
    }
    if (outfourcc != NULL) {
        FFPLogDebug(inst->fi_Host, "outfourcc=%lx filter=%lu",
            (ULONG)(*outfourcc), (ULONG)priv->track_filter);
    }
    return 0;
}

static LONG FF_PLUGIN_ENTRY
AviPush(struct FFInstance *inst, struct FFBuffer *buf)
{
    /* See mov.demux: file.source's bytes are ignored; we read direct. */
    (void)inst;
    (void)buf;
    return 0;
}

static LONG FF_PLUGIN_ENTRY
AviPull(struct FFInstance *inst, struct FFBuffer *buf)
{
    struct AviDemuxPriv *priv;
    struct AviSampleRec *rec;
    struct AviTrack *tr;
    ULONG filter;
    static ULONG AviPullSkippedBig = 0;

    if (inst == NULL || inst->fi_Private == NULL || buf == NULL) {
        return -1;
    }
    priv = (struct AviDemuxPriv *)inst->fi_Private;
    if (!priv->configured || priv->index == NULL) {
        return -1;
    }
    filter = priv->track_filter;

    while (priv->index_pos < priv->index_count) {
        rec = &priv->index[priv->index_pos];
        priv->index_pos++;
        if (priv->index_pos - 1 < priv->seek_start[rec->track]) {
            continue;
        }
        if (filter == 1 && rec->is_video) {
            continue;
        }
        if (filter == 2 && !rec->is_video) {
            continue;
        }
        if (rec->size == 0 || rec->size > buf->fb_Size) {
            if (rec->size > buf->fb_Size) {
                AviPullSkippedBig++;
                if (AviPullSkippedBig <= 4) {
                    FFPLogWarn(inst->fi_Host,
                        "Pull skip-big size=%lu buf=%lu filter=%lu",
                        (ULONG)rec->size, (ULONG)buf->fb_Size, (ULONG)filter);
                }
            }
            continue;
        }
        if (AviReadFile(priv, rec->offset, buf->fb_Data, rec->size)
            != 0) {
            FFPLogError(inst->fi_Host, "Pull read fail off=%lu size=%lu",
                (ULONG)rec->offset, (ULONG)rec->size);
            return -1;
        }
        buf->fb_Size = rec->size;
        buf->fb_Type = FFBT_PACKET;
        buf->fb_Stream = (UWORD)rec->track;
        buf->fb_Flags = (rec->keyframe ? FFBF_KEYFRAME : 0);
        tr = &priv->tracks[rec->track];
        AviTicksToTime(inst->fi_Host, rec->ticks, tr->ts_num, tr->ts_den,
            &buf->fb_Timestamp);
        FFTIME_SET_ZERO(&buf->fb_Duration);
        CopyMem((APTR)&tr->setup, (APTR)&buf->fb_CodecSetup,
            sizeof(struct FFCodecSetup));
        if (rec->is_video) {
            CopyMem((APTR)&tr->video, (APTR)&buf->fb_Video,
                sizeof(struct FFVideoFormat));
            priv->pulls_video++;
        } else {
            CopyMem((APTR)&tr->audio, (APTR)&buf->fb_Audio,
                sizeof(struct FFAudioFormat));
            priv->pulls_audio++;
        }
        priv->pulls_total++;
        if (priv->pulls_total <= 3 ||
            (priv->pulls_total & 0x3FF) == 0) {
            FF_PTRACE((inst->fi_Host, "Pull n=%lu size=%lu ticks=%lu",
                (ULONG)priv->pulls_total, (ULONG)rec->size,
                (ULONG)rec->ticks));
        }
        return 0;
    }

    FFPLogDebug(inst->fi_Host, "Pull EOF filter=%lu total=%lu", (ULONG)filter,
        (ULONG)priv->pulls_total);
    buf->fb_Flags = FFBF_EOF;
    buf->fb_Size = 0;
    return 0;
}

static void FF_PLUGIN_ENTRY
AviClose(struct FFInstance *inst)
{
    struct AviDemuxPriv *priv;
    struct FFHost *host;

    if (inst == NULL || inst->fi_Private == NULL) {
        return;
    }
    host = inst->fi_Host;
    priv = (struct AviDemuxPriv *)inst->fi_Private;

    FFPLogDebug(inst->fi_Host, "Close pulls a=%lu v=%lu tot=%lu",
        (ULONG)priv->pulls_audio, (ULONG)priv->pulls_video,
        (ULONG)priv->pulls_total);

    if (priv->file != 0) {
        Close(priv->file);
        priv->file = 0;
    }
    if (priv->path != NULL) {
        FreeMem(priv->path, FFStrLen(priv->path) + 1);
    }
    if (priv->index != NULL && priv->index_alloc_bytes != 0) {
        /*
         * index_alloc_bytes records the exact AllocMem byte count
         * used by whichever path populated priv->index (idx1 or
         * movi-scan). AmigaDOS FreeMem requires the original size,
         * not a ceiling - getting this wrong corrupts the system
         * free-chunk list and explodes the next AllocMem call from
         * an unrelated task.
         */
        FreeMem(priv->index, priv->index_alloc_bytes);
    }
    host->fh_Free(priv, sizeof(struct AviDemuxPriv));
    host->fh_Free(inst, sizeof(struct FFInstance));

    if (host != NULL && AviDemuxUtilityRefCount > 0) {
        AviDemuxUtilityRefCount--;
        if (AviDemuxUtilityRefCount == 0 && UtilityBase != NULL) {
            host->fh_CloseLibrary((APTR)UtilityBase);
            UtilityBase = NULL;
        }
    }
}

/*
 * Report the total movie duration in microseconds. AviParseAvih has
 * already converted dwTotalFrames * dwMicroSecPerFrame into
 * priv->duration_usec when it parsed the avih chunk - this hook is a
 * straight read-back. The library uses it from FFMovieOpen to seed the
 * tape-deck slider range with a real number instead of 0.
 */
static LONG FF_PLUGIN_ENTRY
AviQueryDuration(struct FFInstance *inst, struct FFTime *duration)
{
    struct AviDemuxPriv *priv;

    if (inst == NULL || duration == NULL) {
        return -1;
    }
    priv = (struct AviDemuxPriv *)inst->fi_Private;
    if (priv == NULL || !priv->configured) {
        return -1;
    }
    FFTIME_COPY(duration, &priv->duration);
    return 0;
}

/*
 * Surface the first video track's pixel dimensions via the FFT_Width /
 * FFT_Height out-pointer tags. AviParseStrfVideo recorded these as
 * tr->video.vf_Width / vf_Height when it walked the BITMAPINFOHEADER
 * for that track; we just copy them through. The MVP exposes one
 * frame size to callers - the first FFTK_VIDEO track - which matches
 * what the playback graph actually decodes.
 */
static LONG FF_PLUGIN_ENTRY
AviQueryFormat(struct FFInstance *inst, struct TagItem *tags)
{
    struct AviDemuxPriv *priv;
    struct AviTrack *vt;
    struct AviTrack *st;
    struct TagItem *iter;
    struct TagItem *t;
    ULONG *p;
    ULONG i;

    if (inst == NULL || inst->fi_Private == NULL) {
        return -1;
    }
    priv = (struct AviDemuxPriv *)inst->fi_Private;
    if (!priv->configured) {
        return -1;
    }
    if (tags == NULL) {
        return 0;
    }

    vt = NULL;
    for (i = 0; i < priv->track_count; i++) {
        if (priv->tracks[i].is_video) {
            vt = &priv->tracks[i];
            break;
        }
    }
    st = (priv->track_count > 0) ? &priv->tracks[0] : NULL;

    iter = tags;
    while ((t = NextTagItem(&iter)) != NULL) {
        if (t->ti_Tag == FFT_StreamIndex) {
            st = (t->ti_Data < priv->track_count) ?
                &priv->tracks[t->ti_Data] : NULL;
            continue;
        }
        p = (ULONG *)t->ti_Data;
        if (p == NULL) {
            continue;
        }
        switch (t->ti_Tag) {
        case FFT_Width:
            if (vt != NULL) {
                *p = (ULONG)vt->video.vf_Width;
            }
            break;
        case FFT_Height:
            if (vt != NULL) {
                *p = (ULONG)vt->video.vf_Height;
            }
            break;
        case FFT_StreamCount:
            *p = priv->track_count;
            break;
        case FFT_StreamKind:
            if (st != NULL) {
                *p = st->is_video ? (ULONG)FFTK_VIDEO : (ULONG)FFTK_AUDIO;
            }
            break;
        case FFT_StreamFourCC:
            if (st != NULL) {
                *p = st->fourcc;
            }
            break;
        case FFT_StreamCodecSetup:
            if (st != NULL) {
                CopyMem((APTR)&st->setup, (APTR)p,
                    sizeof(struct FFCodecSetup));
            }
            break;
        case FFT_StreamAudioFormat:
            if (st != NULL && !st->is_video) {
                CopyMem((APTR)&st->audio, (APTR)p,
                    sizeof(struct FFAudioFormat));
            }
            break;
        case FFT_StreamVideoFormat:
            if (st != NULL && st->is_video) {
                CopyMem((APTR)&st->video, (APTR)p,
                    sizeof(struct FFVideoFormat));
            }
            break;
        default:
            FFTagQuery(&priv->tags, t);
            break;
        }
    }
    return 0;
}

/*
 * Seek to the video keyframe at or before the target. The index is a
 * single interleaved list walked by index_pos, so we pick a start slot
 * per track (video: that keyframe; other tracks: the last record whose
 * time is <= the keyframe time) and resume at the smallest of them;
 * Pull skips each track's records before its own start slot. With no
 * video track the target itself is the anchor. Both instances (audio
 * and video filter) compute the same anchor, so they stay in step.
 */
static LONG FF_PLUGIN_ENTRY
AviSeek(struct FFInstance *inst, const struct FFTime *time, ULONG flags)
{
    struct AviDemuxPriv *priv;
    struct AviSampleRec *rec;
    struct AviTrack *tr;
    struct FFTime anchor;
    struct FFTime t;
    ULONG i;
    ULONG pos;
    ULONG start[AVI_MAX_TRACKS];
    UBYTE found[AVI_MAX_TRACKS];
    LONG vtrack;

    (void)flags;
    if (inst == NULL || inst->fi_Private == NULL || time == NULL) {
        return -1;
    }
    priv = (struct AviDemuxPriv *)inst->fi_Private;
    for (i = 0; i < AVI_MAX_TRACKS; i++) {
        priv->seek_start[i] = 0;
        start[i] = 0;
        found[i] = 0;
    }
    if (FFTIME_IS_NONE(time) || FFTIME_IS_NEG(time) ||
        FFTIME_IS_ZERO(time) || priv->index == NULL) {
        priv->index_pos = 0;
        return 0;
    }

    /* Anchor: the last video keyframe at/before the target. */
    vtrack = -1;
    for (i = 0; i < priv->track_count; i++) {
        if (priv->tracks[i].is_video) {
            vtrack = (LONG)i;
            break;
        }
    }
    FFTIME_COPY(&anchor, time);
    if (vtrack >= 0) {
        tr = &priv->tracks[vtrack];
        FFTIME_SET_ZERO(&anchor);
        for (pos = 0; pos < priv->index_count; pos++) {
            rec = &priv->index[pos];
            if ((LONG)rec->track != vtrack || !rec->keyframe) {
                continue;
            }
            AviTicksToTime(inst->fi_Host, rec->ticks, tr->ts_num,
                tr->ts_den, &t);
            if (FFTIME_IS_NONE(&t) || FFTIME_CMP(&t, time) > 0) {
                break;
            }
            FFTIME_COPY(&anchor, &t);
            start[vtrack] = pos;
            found[vtrack] = 1;
        }
        if (!found[vtrack]) {
            priv->index_pos = 0;
            return 0;
        }
    }

    /* Other tracks: last record at/before the anchor. */
    for (pos = 0; pos < priv->index_count; pos++) {
        rec = &priv->index[pos];
        if ((LONG)rec->track == vtrack || rec->track >= AVI_MAX_TRACKS) {
            continue;
        }
        tr = &priv->tracks[rec->track];
        AviTicksToTime(inst->fi_Host, rec->ticks, tr->ts_num,
            tr->ts_den, &t);
        if (FFTIME_IS_NONE(&t) || FFTIME_CMP(&t, &anchor) > 0) {
            continue;
        }
        start[rec->track] = pos;
        found[rec->track] = 1;
    }

    pos = priv->index_count;
    for (i = 0; i < AVI_MAX_TRACKS; i++) {
        if (found[i]) {
            priv->seek_start[i] = start[i];
            if (start[i] < pos) {
                pos = start[i];
            }
        }
    }
    priv->index_pos = (pos == priv->index_count) ? 0 : pos;
    FFPLogDebug(inst->fi_Host, "Seek anchor=%lu us pos=%lu",
        (ULONG)(FFTIME_USEC_SAT(&anchor)), (ULONG)priv->index_pos);
    return 0;
}
