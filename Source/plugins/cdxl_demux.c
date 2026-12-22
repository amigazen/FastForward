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
 * cdxl_demux.c - Commodore Dynamic Extended Library (CDXL) container.
 *
 * CDXL files are a flat sequence of "PAN" frames. Every frame is self-
 * describing - no global container header, no index table. Each PAN
 * begins with a 32-byte big-endian record describing one displayable
 * frame plus the audio that should play during it:
 *
 *   offset  size  field        meaning
 *   ------  ----  -----------  -----------------------------------------
 *      0     1    Type         1 = PAN_STANDARD (only one we accept)
 *      1     1    Info         PIV_/PIA_/PIF_ flag bitfield
 *      2     4    Size         total frame size including this header
 *      6     4    Back         distance back to previous frame
 *     10     4    Frame        frame sequence number
 *     14     2    XSize        image width  in pixels
 *     16     2    YSize        image height in pixels
 *     18     1    Reserved     zero
 *     19     1    PixelSize    bits per pixel (depth)
 *     20     2    ColorMapSize bytes of colour map data following PAN
 *     22     2    AudioSize    bytes of audio sample data following video
 *     24     8    Reserved     pad
 *
 * Then in order:
 *
 *     colormap  ColorMapSize bytes of big-endian RGB444 entries
 *     video     PLANE_SIZE * PixelSize bytes of planar bitmap data
 *               (16-bit word-aligned row stride per plane)
 *     audio     AudioSize bytes of signed-8 PCM; mono is interleaved
 *               trivially, stereo is planar (L0..Ln, R0..Rn)
 *
 * Where PLANE_SIZE = ((XSize + 15) / 16) * 2 * YSize.
 *
 * This demuxer
 *   - probes by parsing the first PAN header and checking that the
 *     Type / Info / dimensions / depth are within CDXL bounds
 *   - on Configure() walks every PAN once, building a per-frame index
 *     in memory; with audio sample-rate-derived timestamps so video
 *     frames can sync against the audio sink that drives the engine
 *     clock
 *   - on Pull() emits one packet per call: video packets carry the
 *     colour map + planar bitmap as a single payload (cdxl.codec
 *     uses the depth field to peel them apart); audio packets carry
 *     interleaved S8 LR samples (mono is unchanged, stereo is
 *     de-interleaved on the fly from the planar layout the file uses)
 *
 * The plugin honours FFT_TrackKind: filter 1 = audio only, filter 2
 * = video only, filter 0 = audio first then video for each frame.
 * The pipeline opens the demuxer twice (once per kind) when both an
 * audio sink and a video sink are wired, the same model mov.demux
 * uses for QuickTime / MP4.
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

struct DosLibrary *DOSBase = NULL;

#define FF_LOG_COMPONENT "cdxl.demux"
#include <fastforward/ff_log.h>

/* dos.library comes from the host (file I/O). */
#define CDXL_DOS(host) \
    do { \
        if (DOSBase == NULL && (host) != NULL) { \
            DOSBase = (struct DosLibrary *)(host)->fh_DOSBase; \
        } \
    } while (0)

/*
 * SCOPTIONS for the plugins folder enables UTILLIB - SAS/C lowers
 * 32-bit multiplies, divides and modulos (e.g. the timestamp ladder
 * audio_samples * 1000000 / 11025) into utility.library pragmas that
 * read a global UtilityBase. CdxlOpen() lazy-opens utility.library on
 * the first instance, so by the time CdxlConfigure / CdxlScanFile /
 * CdxlPull run the stubs work.
 *
 * IMPORTANT: the probe path runs BEFORE CdxlOpen has opened
 * utility.library. Any UTILLIB stub fired from CdxlProbe / CdxlParsePan
 * would jump through a NULL UtilityBase and hang the machine (this is
 * exactly the failure mode the engine saw before this comment was
 * written - the engine printed "pcm.demux: Probe no match" and then
 * went silent the instant the CDXL demuxer's probe ran). The probe is
 * therefore kept UTILLIB-free: CdxlParsePan does only native ADDs,
 * shifts and 16-bit compares, and CdxlSafeVideoSize() implements its
 * two multiplies as shift-and-add binary multiplications. Do NOT
 * reintroduce ULONG * ULONG or ULONG / ULONG arithmetic into the probe
 * path without first ensuring UtilityBase is live.
 */
struct Library *UtilityBase = NULL;
static UWORD CdxlDemuxUtilityRefCount = 0;

/*
 * Magic numbers for the embedded "CDXL audio" fourcc. The codec side
 * (pcm.codec) lists 'CDX8' as a handled type and converts the raw
 * signed-8 sample stream to S16BE before audio.sink swallows it. Using
 * a private fourcc rather than a generic one keeps QuickTime 'twos'
 * (raw S16BE) and AIFF semantics from leaking into CDXL's behaviour.
 */
#define CDXL_FOURCC_AUDIO  0x43445838UL    /* 'CDX8' */
#define CDXL_FOURCC_VIDEO  0x4344584CUL    /* 'CDXL' */

/* CDXL is fixed at 11025 Hz - the rate the original CD32/CDTV used. */
#define CDXL_AUDIO_RATE    11025UL

/* Flags from PAN.Info. */
#define CDXL_INFO_VIDEO_MASK    0x0F
#define CDXL_INFO_VIDEO_STD     0x00
#define CDXL_INFO_VIDEO_HAM     0x01
#define CDXL_INFO_AUDIO_MASK    0x10
#define CDXL_INFO_AUDIO_STEREO  0x10
#define CDXL_INFO_ORIENT_MASK   0xC0
#define CDXL_INFO_ORIENT_PLANES 0x00
#define CDXL_INFO_ORIENT_PIXELS 0x40

/* PAN header is laid out in big-endian on disk. */
#define CDXL_PAN_HDR_SIZE       32

/* Hard ceiling on indexed frames - 30 minutes at 50 fps. */
#define CDXL_MAX_FRAMES         90000UL

struct CdxlFrameRec {
    ULONG offset;        /* file offset of PAN header start    */
    ULONG size;          /* PAN.Size (entire frame in bytes)   */
    ULONG cmap_size;     /* PAN.ColorMapSize                   */
    ULONG video_size;    /* PLANE_SIZE * PixelSize             */
    ULONG audio_size;    /* PAN.AudioSize                       */
    ULONG audio_offset;  /* offset within frame to audio data   */
    ULONG ts_usec;       /* start timestamp in microseconds     */
};

struct CdxlDemuxPriv {
    BPTR                 file;
    STRPTR               path;
    ULONG                track_filter;     /* 0=both 1=audio 2=video */
    UBYTE                configured;
    UBYTE                is_stereo;        /* PIA_STEREO flag */
    UBYTE                depth;            /* bits per pixel */
    UBYTE                video_type;       /* PIV_STANDARD/HAM       */
    UWORD                width;
    UWORD                height;
    ULONG                frame_count;
    ULONG                frame_pos;        /* next frame to emit */
    UBYTE                audio_pending;    /* filter 0: frame_pos's
                                            * audio still to emit    */
    UBYTE                has_audio;        /* any frame has audio    */
    UBYTE                pad2[2];
    struct CdxlFrameRec *frames;
    /*
     * Stereo audio in CDXL is planar inside each PAN (L0..Ln, R0..Rn).
     * AHI / pcm.codec want interleaved LRLR..., so the demuxer keeps a
     * scratch buffer big enough for the largest audio chunk it has
     * seen and interleaves into it before each Pull. Bytewise scratch:
     * de_buf[2*i] = L[i], de_buf[2*i+1] = R[i].
     */
    UBYTE               *de_buf;
    ULONG                de_buf_cap;
    /* Diagnostic counters. */
    ULONG                pulls_total;
    ULONG                pulls_audio;
    ULONG                pulls_video;
};

const UBYTE version[] = "$VER: cdxl.demux 0.1 (FastForward)";

static CONST_STRPTR CdxlDemuxTypes[] = {
    "video/cdxl",
    "cdxl",
    NULL
};

static LONG FF_PLUGIN_ENTRY CdxlProbe(struct FFHost *host,
    struct FFProbe *probe);
static struct FFInstance *FF_PLUGIN_ENTRY CdxlOpen(struct FFHost *host);
static LONG FF_PLUGIN_ENTRY CdxlConfigure(struct FFInstance *inst,
    struct TagItem *tags);
static LONG FF_PLUGIN_ENTRY CdxlPush(struct FFInstance *inst,
    struct FFBuffer *buf);
static LONG FF_PLUGIN_ENTRY CdxlPull(struct FFInstance *inst,
    struct FFBuffer *buf);
static void FF_PLUGIN_ENTRY CdxlClose(struct FFInstance *inst);
static LONG FF_PLUGIN_ENTRY CdxlSeek(struct FFInstance *inst,
    const struct FFTime *time,
    ULONG flags);
static LONG FF_PLUGIN_ENTRY CdxlQueryFormat(struct FFInstance *inst,
    struct TagItem *tags);
static LONG FF_PLUGIN_ENTRY CdxlQueryDuration(struct FFInstance *inst,
    struct FFTime *duration);

static ULONG CdxlReadBE32(const UBYTE *p);
static UWORD CdxlReadBE16(const UBYTE *p);
static ULONG CdxlRowSize(ULONG width);
static ULONG CdxlSafeVideoSize(UWORD xsize, UWORD ysize, UBYTE depth);
static LONG CdxlReadAt(struct CdxlDemuxPriv *priv, ULONG pos, APTR buf,
    ULONG len);
static LONG CdxlParsePan(const UBYTE *hdr, struct CdxlFrameRec *out,
    UWORD *w_out, UWORD *h_out, UBYTE *depth_out, UBYTE *info_out);
static LONG CdxlScanFile(struct CdxlDemuxPriv *priv, struct FFHost *host);
static LONG CdxlEnsureDeBuf(struct CdxlDemuxPriv *priv,
    struct FFInstance *inst, ULONG bytes);
static LONG CdxlPathHasCdxlExt(CONST_STRPTR path);

struct FFPlugin CdxlDemuxPlugin = {
    FF_PLUGIN_HEADER("org.amigazen.cdxl.demux", FFK_DEMUX,
                     FFC_AUDIO | FFC_VIDEO | FFC_REENTRANT | FFC_SEEK, 0, 1),
    "Commodore Dynamic Extended Library (CDXL)",
    CdxlDemuxTypes,
    CdxlProbe, CdxlOpen, CdxlConfigure,
    CdxlPush, CdxlPull, CdxlClose,
    NULL, CdxlSeek, CdxlQueryFormat, CdxlQueryDuration
};

static ULONG
CdxlReadBE32(const UBYTE *p)
{
    return ((ULONG)p[0] << 24) | ((ULONG)p[1] << 16) |
        ((ULONG)p[2] << 8) | (ULONG)p[3];
}

static UWORD
CdxlReadBE16(const UBYTE *p)
{
    return (UWORD)(((UWORD)p[0] << 8) | (UWORD)p[1]);
}

/*
 * CDXL stores each plane row as a multiple of one 16-bit word - the
 * row stride in bytes is therefore ((width + 15) / 16) * 2. This
 * matches the ROW_SIZE() macro in the reference cdxl.h.
 */
static ULONG
CdxlRowSize(ULONG width)
{
    return ((width + 15UL) / 16UL) * 2UL;
}

/*
 * Compute one CDXL PAN frame's video payload size:
 *
 *   row_stride = ((xsize + 15) / 16) * 2          [max 128 bytes]
 *   plane_size = row_stride * ysize               [max 131072]
 *   video_size = plane_size * depth               [max 1048576]
 *
 * The probe runs before CdxlOpen() has lazy-opened utility.library, so
 * we MUST NOT trigger any of SAS/C's UTILLIB 32-bit math stubs from
 * here - they'd dereference a NULL UtilityBase and hang the machine
 * the moment FFRegistryFindDemux walks the registry. To stay on
 * native 68000 instructions only, the row-stride calculation uses a
 * 16-bit (xsize + 15) >> 4 expression (xsize <= 1024 so 4-bit shift
 * suffices) and the two multiplies are unrolled into shift-and-add
 * binary multiplications. ysize <= 1024 bounds the first loop to 11
 * iterations; depth <= 8 bounds the second to 4. Total bytes fit in
 * 21 bits, well inside ULONG. All operations lower to ADD.L / shift
 * instructions, never to __UMult32 / __UDivMod32.
 */
static ULONG
CdxlSafeVideoSize(UWORD xsize, UWORD ysize, UBYTE depth)
{
    ULONG row_stride;
    ULONG plane_size;
    ULONG video_size;
    ULONG addend;
    UWORD ymask;
    UBYTE dmask;

    row_stride = ((ULONG)((UWORD)((xsize + 15U) >> 4))) << 1;

    plane_size = 0;
    addend = row_stride;
    ymask = ysize;
    while (ymask != 0) {
        if ((ymask & 1U) != 0) {
            plane_size += addend;
        }
        addend <<= 1;
        ymask >>= 1;
    }

    video_size = 0;
    addend = plane_size;
    dmask = depth;
    while (dmask != 0) {
        if ((dmask & 1U) != 0) {
            video_size += addend;
        }
        addend <<= 1;
        dmask >>= 1;
    }

    return video_size;
}

static LONG
CdxlReadAt(struct CdxlDemuxPriv *priv, ULONG pos, APTR buf, ULONG len)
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

/*
 * Decode one 32-byte PAN header from raw bytes. Returns 0 on success,
 * -1 if the fields fall outside CDXL bounds. The interesting fields
 * (Size, XSize, YSize, depth, audio/cmap sizes) are validated against
 * a relaxed sanity envelope so the probe path can reject random files
 * (8SVX / AIFF / WAV / PNG / arbitrary text) without false positives.
 */
static LONG
CdxlParsePan(const UBYTE *hdr, struct CdxlFrameRec *out, UWORD *w_out,
    UWORD *h_out, UBYTE *depth_out, UBYTE *info_out)
{
    UBYTE type;
    UBYTE info;
    ULONG size;
    UWORD xsize;
    UWORD ysize;
    UBYTE depth;
    UWORD cmap_size;
    UWORD audio_size;
    ULONG video_size;
    ULONG audio_offset;

    type = hdr[0];
    info = hdr[1];
    size = CdxlReadBE32(hdr + 2);
    xsize = CdxlReadBE16(hdr + 14);
    ysize = CdxlReadBE16(hdr + 16);
    depth = hdr[19];
    cmap_size = CdxlReadBE16(hdr + 20);
    audio_size = CdxlReadBE16(hdr + 22);

    if (type != 1) {
        return -1;
    }
    if ((info & 0x20) != 0) {
        /* PAN bit 5 is reserved-zero in the published spec. */
        return -1;
    }
    if (xsize < 8 || xsize > 1024) {
        return -1;
    }
    if (ysize < 8 || ysize > 1024) {
        return -1;
    }
    if (depth == 0 || depth > 8) {
        return -1;
    }
    if (size < CDXL_PAN_HDR_SIZE) {
        return -1;
    }

    /*
     * Use the UTILLIB-free shift-and-add helper here. CdxlPlaneSize-
     * style ULONG / ULONG and ULONG * ULONG math would lower to SAS/C
     * __UDivMod32 / __UMult32 stubs that read a NULL UtilityBase
     * during probe and crash the system - see the file-header note.
     */
    video_size = CdxlSafeVideoSize(xsize, ysize, depth);
    if (((ULONG)cmap_size + video_size + (ULONG)audio_size +
        CDXL_PAN_HDR_SIZE) != size) {
        /*
         * The header's accounting must add up exactly. A casual byte
         * sequence that happens to set type=1 will almost never have a
         * cmap+image+audio sum that matches Size.
         */
        return -1;
    }
    audio_offset = CDXL_PAN_HDR_SIZE + (ULONG)cmap_size + video_size;

    if (out != NULL) {
        out->size = size;
        out->cmap_size = (ULONG)cmap_size;
        out->video_size = video_size;
        out->audio_size = (ULONG)audio_size;
        out->audio_offset = audio_offset;
    }
    if (w_out != NULL) {
        *w_out = xsize;
    }
    if (h_out != NULL) {
        *h_out = ysize;
    }
    if (depth_out != NULL) {
        *depth_out = depth;
    }
    if (info_out != NULL) {
        *info_out = info;
    }
    return 0;
}

/*
 * Walk the file once, building priv->frames. Returns 0 on success,
 * -1 on I/O error or empty file. The timestamp ladder uses the audio
 * sample count consumed by each frame - that lets video sync to the
 * audio clock at 11025 Hz, no matter whether the file is 25 fps or
 * 50 fps in practice. Frames with audio_size = 0 (rare; usually
 * "static" frames at the start or end of a clip) advance the
 * timestamp by a default 20 ms (one PAL VBlank).
 */
static LONG
CdxlScanFile(struct CdxlDemuxPriv *priv, struct FFHost *host)
{
    UBYTE hdr[CDXL_PAN_HDR_SIZE];
    ULONG pos;
    ULONG count;
    ULONG audio_acc_samples;
    UWORD w;
    UWORD h;
    UBYTE depth;
    UBYTE info;
    UBYTE first_depth;
    UWORD first_w;
    UWORD first_h;
    UBYTE first_info;
    struct CdxlFrameRec rec;
    struct FileInfoBlock *fib;
    ULONG filesize;
    LONG seekrc;

    if (priv == NULL || priv->file == 0) {
        return -1;
    }

    filesize = 0;
    fib = (struct FileInfoBlock *)AllocDosObject(DOS_FIB, NULL);
    if (fib != NULL) {
        if (ExamineFH(priv->file, fib)) {
            filesize = (ULONG)fib->fib_Size;
        }
        FreeDosObject(DOS_FIB, fib);
    }
    if (filesize == 0) {
        Seek(priv->file, 0, OFFSET_END);
        seekrc = Seek(priv->file, 0, OFFSET_BEGINNING);
        if (seekrc >= 0) {
            filesize = (ULONG)seekrc;
        }
    } else {
        Seek(priv->file, 0, OFFSET_BEGINNING);
    }
    if (filesize < CDXL_PAN_HDR_SIZE) {
        FFPLogError(host, "scan: file too small size=%lu", filesize);
        return -1;
    }

    /* Pass 1: count frames. */
    pos = 0;
    count = 0;
    first_depth = 0;
    first_w = 0;
    first_h = 0;
    first_info = 0;
    while (pos + CDXL_PAN_HDR_SIZE <= filesize) {
        if (CdxlReadAt(priv, pos, hdr, CDXL_PAN_HDR_SIZE) != 0) {
            break;
        }
        if (CdxlParsePan(hdr, &rec, &w, &h, &depth, &info) != 0) {
            break;
        }
        if (pos + rec.size > filesize) {
            break;
        }
        if (count == 0) {
            first_depth = depth;
            first_w = w;
            first_h = h;
            first_info = info;
        }
        count++;
        if (count >= CDXL_MAX_FRAMES) {
            FFPLogWarn(host, "scan: frame cap hit max=%lu, rest ignored",
                (ULONG)CDXL_MAX_FRAMES);
            break;
        }
        pos += rec.size;
    }
    if (count == 0) {
        FFPLogError(host, "scan: no PAN frames found");
        return -1;
    }

    priv->frames = (struct CdxlFrameRec *)AllocMem(
        sizeof(struct CdxlFrameRec) * count, MEMF_CLEAR | MEMF_ANY);
    if (priv->frames == NULL) {
        FFPLogError(host, "scan: index alloc failed count=%lu", count);
        return -1;
    }

    /* Pass 2: build the index. */
    pos = 0;
    audio_acc_samples = 0;
    count = 0;
    while (pos + CDXL_PAN_HDR_SIZE <= filesize) {
        ULONG samples_this_frame;

        if (CdxlReadAt(priv, pos, hdr, CDXL_PAN_HDR_SIZE) != 0) {
            break;
        }
        if (CdxlParsePan(hdr, &rec, &w, &h, &depth, &info) != 0) {
            break;
        }
        if (pos + rec.size > filesize) {
            break;
        }
        {
            /*
             * 32-bit-safe samples@11025Hz -> microseconds. The naive
             * (samples * 1000000) / 11025 overflows after ~4290
             * samples (under half a second). Factoring:
             *
             *   1000000 / 11025 = (2^6 * 5^6) / (3^2 * 5^2 * 7^2)
             *                   = 40000 / 441
             *
             * So microseconds = full_seconds * 1000000 +
             *   (partial * 40000) / 441, where partial < 11025. The
             * inner product partial * 40000 peaks at 11024 * 40000
             * = 4.41e8 - safely inside 32-bit range. Limit holds for
             * clips up to ~71 minutes (full_seconds * 1000000 starts
             * overflowing past 4294 seconds), well beyond the
             * 30-minute CDXL_MAX_FRAMES horizon.
             */
            ULONG full_seconds;
            ULONG partial;

            full_seconds = audio_acc_samples / CDXL_AUDIO_RATE;
            partial = audio_acc_samples % CDXL_AUDIO_RATE;
            rec.ts_usec = full_seconds * 1000000UL +
                (partial * 40000UL) / 441UL;
        }
        rec.offset = pos;
        /*
         * Hand-rolled struct copy. SAS/C lowers
         *   priv->frames[count] = rec;
         * to a call to its __CXAMEMCPY helper which lives in
         * sc.lib. LoadSeg plugins link with SC SD ND and no LIB:,
         * so sc.lib is not on the linker path - the build fails
         * with "Undefined symbols: __CXAMEMCPY". Exec's CopyMem
         * is always available via <proto/exec.h> pragmas and
         * does the byte-exact copy we want. Mirrors the same
         * idiom in mov.demux (buf->fb_Video <- tr->video) and
         * cdxl.codec (buf->fb_Video <- priv->cc_In).
         */
        CopyMem((APTR)&rec, (APTR)&priv->frames[count],
            sizeof(struct CdxlFrameRec));
        count++;
        /*
         * Audio sample count consumed by this frame. CDXL stereo is
         * planar (L+R), so AudioSize is the sum of both channels - the
         * number of samples-per-channel is AudioSize/2 for stereo and
         * AudioSize for mono. Falling back to 20ms (220 samples at
         * 11025 Hz) for audio-less frames keeps the clock advancing.
         */
        if (rec.audio_size > 0) {
            priv->has_audio = 1;
            if ((first_info & CDXL_INFO_AUDIO_MASK)
                == CDXL_INFO_AUDIO_STEREO) {
                samples_this_frame = rec.audio_size / 2UL;
            } else {
                samples_this_frame = rec.audio_size;
            }
        } else {
            samples_this_frame = 220UL;
        }
        audio_acc_samples += samples_this_frame;
        if (count >= CDXL_MAX_FRAMES) {
            break;
        }
        pos += rec.size;
    }

    priv->frame_count = count;
    priv->frame_pos = 0;
    priv->audio_pending = 0;
    priv->depth = first_depth;
    priv->width = first_w;
    priv->height = first_h;
    priv->is_stereo = (UBYTE)(((first_info & CDXL_INFO_AUDIO_MASK) ==
        CDXL_INFO_AUDIO_STEREO) ? 1 : 0);
    priv->video_type = (UBYTE)(first_info & CDXL_INFO_VIDEO_MASK);
    FFPLogDebug(host, "scan frames=%lu w=%lu h=%lu depth=%lu stereo=%lu"
        " vtype=%lu", count, (ULONG)first_w, (ULONG)first_h,
        (ULONG)first_depth, (ULONG)priv->is_stereo,
        (ULONG)priv->video_type);
    return 0;
}

static LONG
CdxlEnsureDeBuf(struct CdxlDemuxPriv *priv, struct FFInstance *inst,
    ULONG bytes)
{
    if (bytes == 0) {
        return 0;
    }
    if (priv->de_buf != NULL && priv->de_buf_cap >= bytes) {
        return 0;
    }
    if (priv->de_buf != NULL) {
        inst->fi_Host->fh_Free(priv->de_buf, priv->de_buf_cap);
        priv->de_buf = NULL;
        priv->de_buf_cap = 0;
    }
    priv->de_buf = (UBYTE *)inst->fi_Host->fh_Alloc(bytes, MEMF_ANY);
    if (priv->de_buf == NULL) {
        return -1;
    }
    priv->de_buf_cap = bytes;
    return 0;
}

/*
 * Return non-zero if the path ends in a case-insensitive ".cdxl"
 * extension. We cannot call FFStrEqualNoCase here because that helper
 * expands to a utility.library Stricmp() under FF_USE_UTILITY, and
 * plugins MUST NOT define FF_USE_UTILITY (they don't own a
 * UtilityBase - see PLUGIN_GUIDE.md section 4.4). A four-byte inline
 * fold is enough for a single fixed extension.
 *
 * All locals declared up front to stay C89 / SAS/C clean.
 */
static LONG
CdxlPathHasCdxlExt(CONST_STRPTR path)
{
    CONST_STRPTR p;
    CONST_STRPTR dot;
    CONST_STRPTR ext;
    UBYTE c0;
    UBYTE c1;
    UBYTE c2;
    UBYTE c3;

    if (path == NULL) {
        return 0;
    }

    dot = NULL;
    p = path;
    while (*p != '\0') {
        if (*p == '.') {
            dot = p;
        } else if (*p == '/' || *p == ':') {
            dot = NULL;
        }
        p++;
    }
    if (dot == NULL) {
        return 0;
    }

    ext = dot + 1;
    c0 = (UBYTE)ext[0];
    if (c0 == 0) {
        return 0;
    }
    c1 = (UBYTE)ext[1];
    if (c1 == 0) {
        return 0;
    }
    c2 = (UBYTE)ext[2];
    if (c2 == 0) {
        return 0;
    }
    c3 = (UBYTE)ext[3];
    if (c3 == 0 || ext[4] != 0) {
        return 0;
    }

    if (c0 >= 'A' && c0 <= 'Z') c0 = (UBYTE)(c0 + 32);
    if (c1 >= 'A' && c1 <= 'Z') c1 = (UBYTE)(c1 + 32);
    if (c2 >= 'A' && c2 <= 'Z') c2 = (UBYTE)(c2 + 32);
    if (c3 >= 'A' && c3 <= 'Z') c3 = (UBYTE)(c3 + 32);

    if (c0 == 'c' && c1 == 'd' && c2 == 'x' && c3 == 'l') {
        return 1;
    }
    return 0;
}

static LONG FF_PLUGIN_ENTRY
CdxlProbe(struct FFHost *host, struct FFProbe *probe)
{
    const UBYTE *hdr;
    struct CdxlFrameRec rec;
    UWORD w;
    UWORD h;
    UBYTE depth;
    UBYTE info;

    (void)host;
    if (probe == NULL || probe->fp_Header == NULL ||
        probe->fp_HeaderLen < CDXL_PAN_HDR_SIZE) {
        return 0;
    }

    CDXL_DOS(host);

    hdr = (const UBYTE *)probe->fp_Header;
    if (CdxlParsePan(hdr, &rec, &w, &h, &depth, &info) != 0) {
        return 0;
    }

    /*
     * The header check above is strong - CdxlParsePan only accepts a
     * PAN whose cmap+image+audio sums match Size exactly, so a chance
     * collision on type=1 plus the right sums is implausible. We score
     * 70 for header-only matches and 95 when the path also ends in
     * ".cdxl" so we win contested probes against any future demuxer
     * that happens to weakly recognise the first 32 bytes.
     *
     * Plugin owns its MIME label - we stamp fp_Mime before returning
     * so the FFProbe API and any media-browser style caller knows what
     * we matched without a second pass. Mirrors how a
     * datatypes.library descriptor leaves dtn_Name set after a
     * successful ObtainDataType().
     */
    probe->fp_Mime = (STRPTR)FF_MIME_CDXL;

    if (CdxlPathHasCdxlExt((CONST_STRPTR)probe->fp_Path)) {
        FF_PTRACE((host, "Probe match (ext) -> 95"));
        return 95;
    }
    FF_PTRACE((host, "Probe match (header) -> 70"));
    return 70;
}

static struct FFInstance *FF_PLUGIN_ENTRY
CdxlOpen(struct FFHost *host)
{
    struct FFInstance *in;
    struct CdxlDemuxPriv *priv;

    if (host == NULL) {
        return NULL;
    }
    CDXL_DOS(host);

    if (CdxlDemuxUtilityRefCount == 0) {
        UtilityBase = (struct Library *)host->fh_OpenLibrary(
            (CONST_STRPTR)"utility.library", 37);
        if (UtilityBase == NULL) {
            return NULL;
        }
    }

    priv = (struct CdxlDemuxPriv *)host->fh_Alloc(
        sizeof(struct CdxlDemuxPriv), MEMF_CLEAR | MEMF_ANY);
    if (priv == NULL) {
        if (CdxlDemuxUtilityRefCount == 0 && UtilityBase != NULL) {
            host->fh_CloseLibrary((APTR)UtilityBase);
            UtilityBase = NULL;
        }
        return NULL;
    }
    in = (struct FFInstance *)host->fh_Alloc(sizeof(struct FFInstance),
        MEMF_CLEAR | MEMF_ANY);
    if (in == NULL) {
        host->fh_Free(priv, sizeof(struct CdxlDemuxPriv));
        if (CdxlDemuxUtilityRefCount == 0 && UtilityBase != NULL) {
            host->fh_CloseLibrary((APTR)UtilityBase);
            UtilityBase = NULL;
        }
        return NULL;
    }
    in->fi_Host = host;
    in->fi_Plugin = &CdxlDemuxPlugin;
    in->fi_Private = priv;
    CdxlDemuxUtilityRefCount++;
    FF_PTRACE((host, "Open inst=%lx", (ULONG)in));
    return in;
}

static LONG FF_PLUGIN_ENTRY
CdxlConfigure(struct FFInstance *inst, struct TagItem *tags)
{
    struct CdxlDemuxPriv *priv;
    STRPTR path;
    BPTR fh;
    ULONG *outfourcc;
    struct FFCodecSetup *outsetup;
    ULONG codec_fourcc;

    if (inst == NULL || inst->fi_Private == NULL) {
        return -1;
    }
    CDXL_DOS(inst->fi_Host);
    priv = (struct CdxlDemuxPriv *)inst->fi_Private;
    path = (STRPTR)GetTagData(FFT_Path, 0UL, tags);
    priv->track_filter = GetTagData(FFT_TrackKind, 0UL, tags);
    if (path == NULL) {
        FFPLogError(inst->fi_Host, "Configure: no FFT_Path");
        return -1;
    }

    if (priv->path != NULL) {
        FreeMem(priv->path, FFStrLen(priv->path) + 1);
    }
    priv->path = (STRPTR)AllocMem(FFStrLen(path) + 1, MEMF_ANY);
    if (priv->path == NULL) {
        FFPLogError(inst->fi_Host, "Configure: path alloc failed");
        return -1;
    }
    FFStrCopy(priv->path, path);
    if (priv->file != 0) {
        Close(priv->file);
        priv->file = 0;
    }
    fh = Open(path, MODE_OLDFILE);
    if (fh == 0) {
        FFPLogError(inst->fi_Host, "Configure: Open('%s') failed IoErr=%ld",
            (ULONG)path, IoErr());
        return -1;
    }
    priv->file = fh;
    FFPLogDebug(inst->fi_Host, "Configure path='%s' filter=%lu",
        (ULONG)path, priv->track_filter);

    if (CdxlScanFile(priv, inst->fi_Host) != 0) {
        FFPLogError(inst->fi_Host, "Configure: scan failed");
        return -1;
    }
    priv->configured = 1;

    /*
     * Report the per-track fourcc so ff_pipeline.c can match an
     * appropriate codec. For audio we use 'CDX8' (signed 8 in a CDXL
     * container) - pcm.codec lists that in its handled types and
     * converts to S16BE on Pull. For video we use 'CDXL' which the
     * cdxl.codec is registered for.
     */
    if (priv->track_filter == 2) {
        codec_fourcc = CDXL_FOURCC_VIDEO;
    } else if (priv->track_filter == 1) {
        codec_fourcc = CDXL_FOURCC_AUDIO;
    } else {
        codec_fourcc = CDXL_FOURCC_VIDEO;
    }
    outfourcc = (ULONG *)GetTagData(FFT_TrackCodecFourCC, 0UL, tags);
    if (outfourcc != NULL) {
        *outfourcc = codec_fourcc;
        FF_PTRACE((inst->fi_Host, "Configure outfourcc=%lx filter=%lu",
            *outfourcc, priv->track_filter));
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
CdxlPush(struct FFInstance *inst, struct FFBuffer *buf)
{
    /*
     * cdxl.demux reads the file directly from CdxlConfigure / CdxlPull
     * (same model mov.demux uses); the file.source feeding bytes into
     * this Push is ignored, mirroring how QuickTime / AVI demuxers
     * behave in FastForward.
     */
    (void)inst;
    (void)buf;
    return 0;
}

static LONG FF_PLUGIN_ENTRY
CdxlPull(struct FFInstance *inst, struct FFBuffer *buf)
{
    struct CdxlDemuxPriv *priv;
    struct CdxlFrameRec *rec;
    ULONG want;
    ULONG i;
    ULONG half;
    ULONG audio_off;
    UBYTE *audio_in;
    UBYTE *audio_dst;

    if (inst == NULL || inst->fi_Private == NULL || buf == NULL) {
        return -1;
    }
    priv = (struct CdxlDemuxPriv *)inst->fi_Private;
    if (!priv->configured || priv->frames == NULL) {
        return -1;
    }

    while (priv->frame_pos < priv->frame_count) {
        rec = &priv->frames[priv->frame_pos];

        /*
         * Track filter: 1 = audio, 2 = video. Frames lacking audio
         * data fall through the audio filter (no point emitting a
         * zero-byte audio packet that the codec would drop anyway).
         */
        /*
         * Filter 0 (all streams, ABI v1): each frame yields its video
         * packet (fb_Stream 0) then its audio packet (fb_Stream 1).
         */
        if (priv->track_filter == 1 || priv->audio_pending) {
            priv->audio_pending = 0;
            if (rec->audio_size == 0) {
                priv->frame_pos++;
                continue;
            }
            audio_off = rec->offset + rec->audio_offset;
            want = rec->audio_size;
            if (priv->is_stereo) {
                /*
                 * Planar -> interleaved. The CDXL stereo layout is
                 * audio_size bytes total, half left then half right.
                 * pcm.codec / audio.sink expect interleaved LR. Read
                 * into the scratch buffer, then interleave into
                 * buf->fb_Data; if buf is too small for the
                 * interleaved version we still emit a partial frame -
                 * audio.sink truncates the same way for short tails.
                 */
                if (want > buf->fb_Size) {
                    want = buf->fb_Size & ~1UL;
                }
                if (CdxlEnsureDeBuf(priv, inst, want) != 0) {
                    return -1;
                }
                if (CdxlReadAt(priv, audio_off, priv->de_buf, want)
                    != 0) {
                    return -1;
                }
                half = want / 2UL;
                audio_in = priv->de_buf;
                audio_dst = (UBYTE *)buf->fb_Data;
                for (i = 0; i < half; i++) {
                    audio_dst[i * 2 + 0] = audio_in[i];
                    audio_dst[i * 2 + 1] = audio_in[i + half];
                }
                buf->fb_Size = half * 2UL;
                buf->fb_Audio.af_Channels = 2;
            } else {
                if (want > buf->fb_Size) {
                    want = buf->fb_Size;
                }
                if (CdxlReadAt(priv, audio_off, buf->fb_Data, want)
                    != 0) {
                    return -1;
                }
                buf->fb_Size = want;
                buf->fb_Audio.af_Channels = 1;
            }
            buf->fb_Type = FFBT_PACKET;
            buf->fb_Flags = 0;
            buf->fb_Stream = 1;
            FFTIME_SET_USEC(&buf->fb_Timestamp, rec->ts_usec);
            FFTIME_SET_ZERO(&buf->fb_Duration);
            buf->fb_Audio.af_SampleRate = CDXL_AUDIO_RATE;
            buf->fb_Audio.af_Format = FFAF_S8;
            buf->fb_Audio.af_Bits = 8;
            priv->frame_pos++;
            priv->pulls_total++;
            priv->pulls_audio++;
            FF_PTRACE((inst->fi_Host, "Pull audio n=%lu size=%lu ts=%lu",
                priv->pulls_audio, buf->fb_Size, rec->ts_usec));
            return 0;
        }

        /*
         * Default (filter 0 or 2): emit a video packet. Payload is
         * [colormap][planar bitmap]; the codec uses depth + cmap_size
         * (passed via fb_Offset) to peel them apart.
         */
        want = rec->cmap_size + rec->video_size;
        if (want > buf->fb_Size) {
            FFPLogWarn(inst->fi_Host, "frame too big, skipped"
                " want=%lu buf=%lu pos=%lu", want, buf->fb_Size,
                priv->frame_pos);
            priv->frame_pos++;
            continue;
        }
        if (CdxlReadAt(priv, rec->offset + CDXL_PAN_HDR_SIZE,
            buf->fb_Data, want) != 0) {
            FFPLogError(inst->fi_Host, "frame read failed pos=%lu",
                priv->frame_pos);
            return -1;
        }
        buf->fb_Size = want;
        buf->fb_Type = FFBT_PACKET;
        buf->fb_Flags = FFBF_KEYFRAME;
        FFTIME_SET_USEC(&buf->fb_Timestamp, rec->ts_usec);
        FFTIME_SET_ZERO(&buf->fb_Duration);
        /*
         * Re-purpose fb_Offset to carry the colormap byte count to the
         * codec. cdxl.codec interprets fb_Offset bytes of payload as
         * the RGB444 colour map and the remainder as planar bitmap
         * data; the depth bits-per-pixel value is conveyed through
         * fb_Video.vf_AspectNum (numerator) so the codec needs no
         * out-of-band metadata channel.
         */
        buf->fb_Offset = rec->cmap_size;
        buf->fb_Video.vf_Width = priv->width;
        buf->fb_Video.vf_Height = priv->height;
        buf->fb_Video.vf_PixelFormat = FFVF_PLANAR;
        buf->fb_Video.vf_FrameRateNum = CDXL_AUDIO_RATE;
        buf->fb_Video.vf_FrameRateDen =
            (priv->is_stereo ? rec->audio_size / 2UL : rec->audio_size);
        if (buf->fb_Video.vf_FrameRateDen == 0) {
            buf->fb_Video.vf_FrameRateDen = 220UL; /* default 50 fps */
        }
        buf->fb_Video.vf_Stride = CdxlRowSize((ULONG)priv->width);
        buf->fb_Video.vf_AspectNum = (ULONG)priv->depth;
        buf->fb_Video.vf_AspectDen = (ULONG)priv->video_type;
        buf->fb_Stream = 0;
        if (priv->track_filter == 0 && rec->audio_size != 0) {
            priv->audio_pending = 1;    /* same frame's audio next */
        } else {
            priv->frame_pos++;
        }
        priv->pulls_total++;
        priv->pulls_video++;
        FF_PTRACE((inst->fi_Host, "Pull video n=%lu size=%lu ts=%lu",
            priv->pulls_video, buf->fb_Size, rec->ts_usec));
        return 0;
    }

    FFPLogDebug(inst->fi_Host, "EOF filter=%lu total=%lu",
        priv->track_filter, priv->pulls_total);
    buf->fb_Flags = FFBF_EOF;
    buf->fb_Size = 0;
    return 0;
}

static void FF_PLUGIN_ENTRY
CdxlClose(struct FFInstance *inst)
{
    struct CdxlDemuxPriv *priv;
    struct FFHost *host;

    if (inst == NULL || inst->fi_Private == NULL) {
        return;
    }
    host = inst->fi_Host;
    priv = (struct CdxlDemuxPriv *)inst->fi_Private;

    FFPLogDebug(host, "Close pulls a=%lu v=%lu tot=%lu",
        priv->pulls_audio, priv->pulls_video, priv->pulls_total);

    if (priv->file != 0) {
        Close(priv->file);
        priv->file = 0;
    }
    if (priv->path != NULL) {
        FreeMem(priv->path, FFStrLen(priv->path) + 1);
    }
    if (priv->frames != NULL) {
        FreeMem(priv->frames,
            sizeof(struct CdxlFrameRec) * priv->frame_count);
    }
    if (priv->de_buf != NULL) {
        host->fh_Free(priv->de_buf, priv->de_buf_cap);
    }
    host->fh_Free(priv, sizeof(struct CdxlDemuxPriv));
    host->fh_Free(inst, sizeof(struct FFInstance));

    if (host != NULL && CdxlDemuxUtilityRefCount > 0) {
        CdxlDemuxUtilityRefCount--;
        if (CdxlDemuxUtilityRefCount == 0 && UtilityBase != NULL) {
            host->fh_CloseLibrary((APTR)UtilityBase);
            UtilityBase = NULL;
        }
    }
}

/*
 * Seek to the frame whose start timestamp is closest to (and no later
 * than) the requested time in microseconds. Implemented as a linear
 * walk because CDXL_MAX_FRAMES caps the index at 90000 entries and
 * the seek path runs once per user gesture - a binary search would
 * save log2(N) ~17 iterations of two 32-bit compares each, not enough
 * to justify the extra code path on 68000-class hosts. The walk also
 * doubles as the "rewind on replay" path used by FFMoviePlay when the
 * movie restarts from FFMS_STOPPED / FFMS_FINISHED: passing time = 0
 * lands frame_pos on 0 with no special-casing required.
 *
 * flags is unused for CDXL - all frames are intra-coded keyframes so
 * any seek target is independently decodable. The autodoc reserves
 * the field for FFSEEK_KEYFRAME / FFSEEK_BYTE etc. in future demuxers
 * (mov.demux will need them when it grows P-frame seek support).
 */
static LONG FF_PLUGIN_ENTRY
CdxlSeek(struct FFInstance *inst, const struct FFTime *ftime, ULONG flags)
{
    ULONG time;
    struct CdxlDemuxPriv *priv;
    ULONG i;
    ULONG target;

    (void)flags;

    if (inst == NULL || inst->fi_Private == NULL) {
        return -1;
    }
    priv = (struct CdxlDemuxPriv *)inst->fi_Private;
    if (!priv->configured || priv->frames == NULL ||
        priv->frame_count == 0) {
        return -1;
    }

    /* CDXL clips are bounded by CDXL_MAX_FRAMES (< 71 min): 32-bit is safe. */
    time = (ftime != NULL) ? FFTIME_USEC_SAT(ftime) : 0UL;
    target = 0;
    if (time > 0) {
        target = priv->frame_count - 1;
        for (i = 0; i < priv->frame_count; i++) {
            if (priv->frames[i].ts_usec > time) {
                target = (i == 0) ? 0 : (i - 1);
                break;
            }
        }
    }

    priv->frame_pos = target;
    priv->audio_pending = 0;
    FFPLogDebug(inst->fi_Host, "Seek time=%lu -> frame=%lu/%lu",
        time, priv->frame_pos, priv->frame_count);
    return 0;
}

/*
 * Report total duration in microseconds. Uses the last frame's
 * starting timestamp + a per-frame increment estimated from the
 * file's mean. ff_probe.c calls this once during the heavy probe so
 * fm_Duration reaches the tape-deck control with a real value rather
 * than 0 (which let the slider appear but with a meaningless track).
 *
 * Increment estimate: (last.ts_usec - first.ts_usec) / (count - 1).
 * Single-frame files report 0 since we cannot estimate a period
 * without two samples - the player still treats this as "instant" /
 * untimed which matches the spec's static-image edge case.
 */
static LONG FF_PLUGIN_ENTRY
CdxlQueryDuration(struct FFInstance *inst, struct FFTime *duration)
{
    struct CdxlDemuxPriv *priv;
    ULONG span;
    ULONG step;

    if (inst == NULL || duration == NULL) {
        return -1;
    }
    priv = (struct CdxlDemuxPriv *)inst->fi_Private;
    if (priv == NULL || !priv->configured || priv->frames == NULL ||
        priv->frame_count == 0) {
        return -1;
    }

    if (priv->frame_count == 1) {
        FFTIME_SET_ZERO(duration);
        return 0;
    }

    span = priv->frames[priv->frame_count - 1].ts_usec -
        priv->frames[0].ts_usec;
    step = span / (priv->frame_count - 1);
    FFTIME_SET_USEC(duration, priv->frames[priv->frame_count - 1].ts_usec);
    FFTIME_ADD_USEC(duration, step);
    return 0;
}

/*
 * Report pixel dimensions of the (single) video track recorded during
 * CdxlScanFile. Returned via the FFT_Width / FFT_Height out-pointer
 * tags so callers can pick and choose what they need without paying
 * for unused fields. The library uses this hook in FFMovieOpen to fill
 * movie->fm_Width / fm_Height for GetFFMovieAttrsA(FFMT_Width/Height),
 * which the play harness consults when sizing the Intuition window
 * around video + tape-deck gadget. Returns 0 on success (any subset of
 * tags written) and -1 only when there is no scanned data to report.
 *
 * Width and height come from the first PAN frame in the file (see the
 * CdxlScanFile path); CDXL spec does not permit per-frame resizes so
 * the first-frame value is the canonical dimension. We return them as
 * ULONG via the caller-supplied (ULONG *) ti_Data slot - this matches
 * how FFT_TrackCodecFourCC OUT-pointers behave in CdxlConfigure.
 */
static LONG FF_PLUGIN_ENTRY
CdxlQueryFormat(struct FFInstance *inst, struct TagItem *tags)
{
    struct CdxlDemuxPriv *priv;
    struct TagItem *iter;
    struct TagItem *t;
    ULONG *p;
    ULONG stream;
    ULONG nstreams;
    struct FFAudioFormat *fa;
    struct FFVideoFormat *fv;

    if (inst == NULL || inst->fi_Private == NULL) {
        return -1;
    }
    priv = (struct CdxlDemuxPriv *)inst->fi_Private;
    if (!priv->configured) {
        return -1;
    }
    if (tags == NULL) {
        return 0;
    }
    stream = 0;

    iter = tags;
    while ((t = NextTagItem(&iter)) != NULL) {
        p = (ULONG *)t->ti_Data;
        if (t->ti_Tag == FFT_StreamIndex) {
            stream = t->ti_Data;
            continue;
        }
        if (p == NULL) {
            continue;
        }
        nstreams = priv->has_audio ? 2UL : 1UL;
        switch (t->ti_Tag) {
        case FFT_Width:
            *p = (ULONG)priv->width;
            break;
        case FFT_Height:
            *p = (ULONG)priv->height;
            break;
        case FFT_StreamCount:
            *p = nstreams;
            break;
        case FFT_StreamKind:
            if (stream < nstreams) {
                *p = (stream == 0) ? (ULONG)FFTK_VIDEO : (ULONG)FFTK_AUDIO;
            }
            break;
        case FFT_StreamFourCC:
            if (stream < nstreams) {
                *p = (stream == 0) ? CDXL_FOURCC_VIDEO : CDXL_FOURCC_AUDIO;
            }
            break;
        case FFT_StreamAudioFormat:
            if (stream == 1 && priv->has_audio) {
                fa = (struct FFAudioFormat *)p;
                fa->af_SampleRate = CDXL_AUDIO_RATE;
                fa->af_Channels = priv->is_stereo ? 2 : 1;
                fa->af_Bits = 8;
                fa->af_Format = FFAF_S8;
            }
            break;
        case FFT_StreamVideoFormat:
            if (stream == 0) {
                fv = (struct FFVideoFormat *)p;
                fv->vf_Width = priv->width;
                fv->vf_Height = priv->height;
                fv->vf_PixelFormat = FFVF_PLANAR;
            }
            break;
        default:
            break;
        }
    }
    return 0;
}
