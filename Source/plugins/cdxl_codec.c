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
 * cdxl_codec.c - CDXL video decoder plugin.
 *
 * Receives one FFBT_PACKET per video frame from cdxl.demux. The
 * payload layout, established by the demuxer and matched here, is:
 *
 *     buf->fb_Data[0..fb_Offset-1]   colour map (RGB444 BE16 entries)
 *     buf->fb_Data[fb_Offset..end]   planar bitmap (depth planes)
 *
 * Width / height / depth come in through fb_Video:
 *     vf_Width, vf_Height            image dimensions in pixels
 *     vf_AspectNum                   bits per pixel (depth, 1..8)
 *     vf_AspectDen                   video-type flag (0 = standard
 *                                     LUT, 1 = HAM6/8)
 *     vf_Stride                      bytes per plane row (16-bit
 *                                     word aligned, == 2*ceil(w/16))
 *
 * The decoder
 *   1. converts the source planar bitmap to an 8-bit chunky raster
 *      via per-row bit unpacking (P2C), reusing the chunky buffer
 *      between frames so the cost is dominated by the unpack loop
 *   2. expands the per-frame colour map into a 256-entry RGB888 LUT
 *      (entries beyond the file's colour count are zero-filled and
 *      never referenced)
 *   3. converts the chunky raster to FFVF_RGB24 using one of three
 *      decode paths selected by the demuxer-reported video type
 *      (priv->cc_In.vf_AspectDen, mirroring CDXL_INFO_VIDEO_xxx in
 *      cdxl_demux.c):
 *
 *        vtype = 0 (STANDARD) - each chunky byte is a direct LUT
 *                  index into the per-frame palette
 *        vtype = 1 (HAM)      - HAM6 if depth <= 6, HAM8 otherwise.
 *                  Each chunky byte carries a 2-bit control code in
 *                  the high half (bits 5..4 for HAM6, bits 7..6 for
 *                  HAM8) and a data field in the low half (4 bits
 *                  for HAM6, 6 bits for HAM8). Control 0 selects a
 *                  palette entry; controls 1/2/3 hold the previously
 *                  emitted pixel and replace its blue / red / green
 *                  channel with the data field expanded to 8 bits.
 *                  Each scanline resets its "hold" state to palette
 *                  entry 0 so HAM ripple does not leak across rows.
 *
 *   4. emits the resulting FFVF_RGB24 frame for planar.sink to render
 *
 * Matches the decode path in exampleplayers/cdxl_player/CDXL Player/
 * source/cdxl_decoder.c (cdxl_decode_ham6 / cdxl_decode_ham8) so
 * Amigaball.CDXL and other HAM clips render with correct colours.
 */

#include <exec/types.h>
#include <exec/memory.h>
#include <proto/exec.h>
#include <proto/utility.h>

#include <libraries/ffplugin.h>
#include <libraries/fastforward.h>
#include <fastforward/ff_string.h>

/*
 * SCOPTIONS for the plugins folder enables UTILLIB - SAS/C lowers
 * 32-bit multiplies used in row / plane offset math into pragma calls
 * against utility.library. utility.library is in V37 ROM; the plugin
 * opens it lazily and refcounts so multiple instances behave.
 */
struct Library *UtilityBase = NULL;
static UWORD CdxlUtilityRefCount = 0;

struct CdxlCodecPriv {
    UBYTE                cc_HaveFormat;
    UBYTE                cc_HavePalette;
    UBYTE                cc_OutputChunky8;
    UBYTE                cc_Pad;
    struct FFVideoFormat cc_In;
    ULONG                cc_DecodeCaps;
    ULONG                cc_PreferredFormat;
    /*
     * cc_Rgb is the persistent RGB24 frame buffer the codec hands to
     * planar.sink. Reusing the buffer across frames avoids the
     * per-frame allocation churn that hurt the Cinepak path early
     * during bring-up.
     */
    UBYTE               *cc_Rgb;
    ULONG                cc_RgbBytes;
    /*
     * cc_Chunky is the scratch chunky buffer the planar -> indexed
     * unpack writes into. Sized to match the source plane stride so
     * the unpacked image lives at one byte per pixel without padding.
     */
    UBYTE               *cc_Chunky;
    ULONG                cc_ChunkyBytes;
    /* RGB888 palette - cc_Palette[i].rgb maps chunky index i. */
    UBYTE                cc_Palette[256 * 3];
};

static CONST_STRPTR CdxlTypes[] = {
    "CDXL",
    "cdxl",
    NULL
};

const UBYTE version[] = "$VER: cdxl.codec 0.1 (FastForward)";

static LONG FF_PLUGIN_ENTRY CdxlCodecProbe(struct FFHost *host,
    struct FFProbe *probe);
static struct FFInstance *FF_PLUGIN_ENTRY CdxlCodecOpen(struct FFHost *host);
static LONG FF_PLUGIN_ENTRY CdxlCodecConfigure(struct FFInstance *inst,
    struct TagItem *tags);
static LONG FF_PLUGIN_ENTRY CdxlCodecPush(struct FFInstance *inst,
    struct FFBuffer *buf);
static LONG FF_PLUGIN_ENTRY CdxlCodecPull(struct FFInstance *inst,
    struct FFBuffer *buf);
static void FF_PLUGIN_ENTRY CdxlCodecClose(struct FFInstance *inst);

static LONG CdxlCodecEnsureBuffers(struct CdxlCodecPriv *priv,
    struct FFHost *host, ULONG width, ULONG height);
static void CdxlCodecFreeBuffers(struct CdxlCodecPriv *priv,
    struct FFHost *host);
static void CdxlCodecBuildPalette(struct CdxlCodecPriv *priv,
    const UBYTE *cmap, ULONG cmap_bytes);
static void CdxlCodecPlanarToChunky(struct CdxlCodecPriv *priv,
    const UBYTE *planar, ULONG width, ULONG height, ULONG depth,
    ULONG stride);
static void CdxlCodecChunkyToRgb24(struct CdxlCodecPriv *priv,
    ULONG width, ULONG height);
static void CdxlCodecHam6ToRgb24(struct CdxlCodecPriv *priv,
    ULONG width, ULONG height);
static void CdxlCodecHam8ToRgb24(struct CdxlCodecPriv *priv,
    ULONG width, ULONG height);

/*
 * vf_AspectDen values written by cdxl.demux. Kept literal here so
 * cdxl_codec.c does not have to pull cdxl_demux.c's private header,
 * but the values MUST stay in lockstep with CDXL_INFO_VIDEO_STD /
 * CDXL_INFO_VIDEO_HAM in cdxl_demux.c.
 */
#define CDXL_CODEC_VIDEO_STD    0U
#define CDXL_CODEC_VIDEO_HAM    1U

struct FFPlugin CdxlCodecPlugin = {
    FF_PLUGIN_HEADER("org.amigazen.cdxl.codec", FFK_CODEC,
                     FFC_VIDEO | FFC_REENTRANT, 0, 1),
    "CDXL planar video decoder",
    CdxlTypes,
    CdxlCodecProbe, CdxlCodecOpen, CdxlCodecConfigure,
    CdxlCodecPush, CdxlCodecPull, CdxlCodecClose,
    NULL, NULL, NULL, NULL
};

static LONG FF_PLUGIN_ENTRY
CdxlCodecProbe(struct FFHost *host, struct FFProbe *probe)
{
    (void)host;
    (void)probe;
    return 10;
}

static struct FFInstance *FF_PLUGIN_ENTRY
CdxlCodecOpen(struct FFHost *host)
{
    struct FFInstance *in;
    struct CdxlCodecPriv *priv;

    if (host == NULL) {
        return NULL;
    }

    if (CdxlUtilityRefCount == 0) {
        UtilityBase = (struct Library *)host->fh_OpenLibrary(
            (CONST_STRPTR)"utility.library", 37);
        if (UtilityBase == NULL) {
            return NULL;
        }
    }
    priv = (struct CdxlCodecPriv *)host->fh_Alloc(
        sizeof(struct CdxlCodecPriv), MEMF_CLEAR | MEMF_ANY);
    if (priv == NULL) {
        if (CdxlUtilityRefCount == 0 && UtilityBase != NULL) {
            host->fh_CloseLibrary((APTR)UtilityBase);
            UtilityBase = NULL;
        }
        return NULL;
    }
    in = (struct FFInstance *)host->fh_Alloc(sizeof(struct FFInstance),
        MEMF_CLEAR | MEMF_ANY);
    if (in == NULL) {
        host->fh_Free(priv, sizeof(struct CdxlCodecPriv));
        if (CdxlUtilityRefCount == 0 && UtilityBase != NULL) {
            host->fh_CloseLibrary((APTR)UtilityBase);
            UtilityBase = NULL;
        }
        return NULL;
    }
    in->fi_Host = host;
    in->fi_Plugin = &CdxlCodecPlugin;
    in->fi_Private = priv;
    CdxlUtilityRefCount++;
    return in;
}

static LONG FF_PLUGIN_ENTRY
CdxlCodecConfigure(struct FFInstance *inst, struct TagItem *tags)
{
    struct CdxlCodecPriv *priv;
    ULONG caps;
    ULONG pref;

    if (inst == NULL || inst->fi_Private == NULL) {
        return -1;
    }
    priv = (struct CdxlCodecPriv *)inst->fi_Private;
    caps = GetTagData(FFT_DecodeVideoCaps, FFVCF_RGB24, tags);
    pref = GetTagData(FFT_DecodePreferredFormat, FFVF_RGB24, tags);
    priv->cc_DecodeCaps = caps;
    priv->cc_PreferredFormat = pref;
    /*
     * Standard LUT-indexed CDXL can skip the RGB24 expand when the sink
     * negotiated FFVF_CHUNKY8. HAM stays on RGB24 until ham.sink exists.
     */
    if ((caps & FFVCF_CHUNKY8) != 0 && pref == FFVF_CHUNKY8) {
        priv->cc_OutputChunky8 = 1;
    } else {
        priv->cc_OutputChunky8 = 0;
    }
    return 0;
}

static LONG
CdxlCodecEnsureBuffers(struct CdxlCodecPriv *priv, struct FFHost *host,
    ULONG width, ULONG height)
{
    ULONG rgb_bytes;
    ULONG chunky_bytes;

    if (width == 0 || height == 0) {
        return -1;
    }
    rgb_bytes = width * height * 3UL;
    chunky_bytes = width * height;

    if (priv->cc_Rgb != NULL && priv->cc_RgbBytes == rgb_bytes &&
        priv->cc_Chunky != NULL && priv->cc_ChunkyBytes == chunky_bytes) {
        return 0;
    }
    CdxlCodecFreeBuffers(priv, host);
    priv->cc_Rgb = (UBYTE *)host->fh_Alloc(rgb_bytes, MEMF_CLEAR | MEMF_ANY);
    if (priv->cc_Rgb == NULL) {
        return -1;
    }
    priv->cc_Chunky = (UBYTE *)host->fh_Alloc(chunky_bytes,
        MEMF_CLEAR | MEMF_ANY);
    if (priv->cc_Chunky == NULL) {
        host->fh_Free(priv->cc_Rgb, rgb_bytes);
        priv->cc_Rgb = NULL;
        return -1;
    }
    priv->cc_RgbBytes = rgb_bytes;
    priv->cc_ChunkyBytes = chunky_bytes;
    return 0;
}

static void
CdxlCodecFreeBuffers(struct CdxlCodecPriv *priv, struct FFHost *host)
{
    if (priv->cc_Rgb != NULL) {
        host->fh_Free(priv->cc_Rgb, priv->cc_RgbBytes);
        priv->cc_Rgb = NULL;
    }
    if (priv->cc_Chunky != NULL) {
        host->fh_Free(priv->cc_Chunky, priv->cc_ChunkyBytes);
        priv->cc_Chunky = NULL;
    }
    priv->cc_RgbBytes = 0;
    priv->cc_ChunkyBytes = 0;
}

/*
 * Expand a CDXL RGB444 colour map into the codec's 256-entry RGB888
 * lookup table. Each in-file entry is a 16-bit big-endian word laid
 * out as 0RGB - the high nibble is always zero, the next three
 * nibbles carry red / green / blue. Replicating each nibble (n -> n
 * | n<<4) gives the standard 4-bit-to-8-bit expansion used by every
 * Amiga IFF / CDXL tool. Unused trailing slots stay zero so an
 * out-of-range index decodes to black rather than to stale data.
 */
static void
CdxlCodecBuildPalette(struct CdxlCodecPriv *priv, const UBYTE *cmap,
    ULONG cmap_bytes)
{
    ULONG i;
    ULONG entries;
    UWORD c;
    UBYTE r;
    UBYTE g;
    UBYTE b;

    FFFillBytes((APTR)priv->cc_Palette, sizeof(priv->cc_Palette), 0);
    entries = cmap_bytes / 2UL;
    if (entries > 256) {
        entries = 256;
    }
    for (i = 0; i < entries; i++) {
        c = (UWORD)(((UWORD)cmap[i * 2] << 8) | (UWORD)cmap[i * 2 + 1]);
        r = (UBYTE)(((c >> 8) & 0x0F) * 0x11);
        g = (UBYTE)(((c >> 4) & 0x0F) * 0x11);
        b = (UBYTE)((c & 0x0F) * 0x11);
        priv->cc_Palette[i * 3 + 0] = r;
        priv->cc_Palette[i * 3 + 1] = g;
        priv->cc_Palette[i * 3 + 2] = b;
    }
    priv->cc_HavePalette = 1;
}

/*
 * Pure-C planar -> chunky unpack. For depth = 1..8 we read one byte
 * (8 pixels' worth of bits) from each plane at the same position,
 * then build the chunky index for each pixel by sampling the
 * corresponding bit from each plane byte. The 68000 path here is the
 * baseline; an asm or blitter-driven variant could be slotted in
 * later behind the same function signature without forcing the
 * outer Pull logic to change.
 *
 * Source layout: depth contiguous planes, each plane stride bytes,
 * height rows; plane i lives at planar + i * stride * height.
 * Destination layout: one byte per pixel, top-down, no padding.
 */
static void
CdxlCodecPlanarToChunky(struct CdxlCodecPriv *priv, const UBYTE *planar,
    ULONG width, ULONG height, ULONG depth, ULONG stride)
{
    ULONG plane_size;
    ULONG y;
    ULONG x;
    ULONG p;
    ULONG col_byte;
    ULONG bit_within;
    UBYTE plane_bytes[8];
    UBYTE idx;
    UBYTE *dst;

    plane_size = stride * height;
    for (y = 0; y < height; y++) {
        dst = priv->cc_Chunky + y * width;
        for (x = 0; x < width; x += 8) {
            col_byte = x / 8UL;
            /* Cache one byte per plane covering the next 8 pixels. */
            for (p = 0; p < depth; p++) {
                plane_bytes[p] = planar[p * plane_size + y * stride +
                    col_byte];
            }
            for (bit_within = 0; bit_within < 8; bit_within++) {
                ULONG mask;
                ULONG xpos;

                xpos = x + bit_within;
                if (xpos >= width) {
                    break;
                }
                mask = (ULONG)(0x80UL >> bit_within);
                idx = 0;
                for (p = 0; p < depth; p++) {
                    if (plane_bytes[p] & mask) {
                        idx = (UBYTE)(idx | (1U << p));
                    }
                }
                dst[xpos] = idx;
            }
        }
    }
}

/*
 * Per-pixel LUT lookup writing FFVF_RGB24 (R, G, B with no alpha
 * pad). Keeping this and the planar -> chunky step distinct means a
 * future optimisation can swap the unpack for an asm version without
 * disturbing the LUT walk, or skip the LUT entirely when the engine
 * grows native FFVF_PLANAR support in planar.sink.
 */
static void
CdxlCodecChunkyToRgb24(struct CdxlCodecPriv *priv, ULONG width,
    ULONG height)
{
    ULONG y;
    ULONG x;
    UBYTE idx;
    UBYTE *dst;
    const UBYTE *pal;
    const UBYTE *src;

    pal = priv->cc_Palette;
    for (y = 0; y < height; y++) {
        src = priv->cc_Chunky + y * width;
        dst = priv->cc_Rgb + y * width * 3UL;
        for (x = 0; x < width; x++) {
            idx = src[x];
            dst[x * 3 + 0] = pal[idx * 3 + 0];
            dst[x * 3 + 1] = pal[idx * 3 + 1];
            dst[x * 3 + 2] = pal[idx * 3 + 2];
        }
    }
}

/*
 * HAM6 chunky -> RGB24. Each chunky byte holds a 2-bit control code
 * in bits 5..4 and 4 bits of data in bits 3..0:
 *
 *   code 0  - use the data field as a palette index (0..15)
 *   code 1  - hold previous pixel, replace blue  channel
 *   code 2  - hold previous pixel, replace red   channel
 *   code 3  - hold previous pixel, replace green channel
 *
 * The 4-bit replacement value is expanded to 8 bits by nibble
 * replication (n -> (n << 4) | n) so it matches the 4-bit -> 8-bit
 * palette expansion done in CdxlCodecBuildPalette - holding a colour
 * and immediately overwriting one channel with the same nibble value
 * has to produce the same 8-bit byte as a direct palette lookup of
 * the same colour, otherwise per-channel rewrites would visibly
 * shift the held pixel even when nothing was meant to change.
 *
 * The "previous pixel" state is reset at the start of each scanline
 * to the first palette entry. CDXL HAM streams traditionally treat
 * row left edges as a border-colour reset, and resetting here
 * matches cdxl_decode_ham6 in the reference player.
 */
static void
CdxlCodecHam6ToRgb24(struct CdxlCodecPriv *priv, ULONG width,
    ULONG height)
{
    ULONG y;
    ULONG x;
    const UBYTE *src;
    UBYTE *dst;
    const UBYTE *pal;
    UBYTE r;
    UBYTE g;
    UBYTE b;
    UBYTE val;
    UBYTE code;
    UBYTE idx;
    UBYTE expanded;

    pal = priv->cc_Palette;
    for (y = 0; y < height; y++) {
        src = priv->cc_Chunky + y * width;
        dst = priv->cc_Rgb + y * width * 3UL;
        r = pal[0];
        g = pal[1];
        b = pal[2];
        for (x = 0; x < width; x++) {
            val = src[x];
            code = (UBYTE)((val >> 4) & 0x03U);
            idx = (UBYTE)(val & 0x0FU);
            if (code == 0U) {
                r = pal[idx * 3 + 0];
                g = pal[idx * 3 + 1];
                b = pal[idx * 3 + 2];
            } else {
                expanded = (UBYTE)((idx << 4) | idx);
                if (code == 1U) {
                    b = expanded;
                } else if (code == 2U) {
                    r = expanded;
                } else {
                    g = expanded;
                }
            }
            dst[x * 3 + 0] = r;
            dst[x * 3 + 1] = g;
            dst[x * 3 + 2] = b;
        }
    }
}

/*
 * HAM8 chunky -> RGB24. Same idea as HAM6 but with the split moved
 * up two bits: control code lives in bits 7..6, data in bits 5..0.
 * Code 0 indexes the palette directly with the 6-bit data field
 * (0..63). Codes 1..3 hold the previous pixel and replace one
 * channel; the 6-bit replacement value is expanded to 8 bits by
 * left-shifting by 2 (low two bits left at zero), which matches the
 * common Amiga / reference-player HAM8 expansion. A more accurate
 * expansion that replicates the high bits into the low two would be
 * <<2 | >>4, but every HAM8 player in circulation uses the simple
 * shift, so matching the reference avoids visible mismatches when
 * the same clip is compared against another player.
 */
static void
CdxlCodecHam8ToRgb24(struct CdxlCodecPriv *priv, ULONG width,
    ULONG height)
{
    ULONG y;
    ULONG x;
    const UBYTE *src;
    UBYTE *dst;
    const UBYTE *pal;
    UBYTE r;
    UBYTE g;
    UBYTE b;
    UBYTE val;
    UBYTE code;
    UBYTE idx;
    UBYTE expanded;

    pal = priv->cc_Palette;
    for (y = 0; y < height; y++) {
        src = priv->cc_Chunky + y * width;
        dst = priv->cc_Rgb + y * width * 3UL;
        r = pal[0];
        g = pal[1];
        b = pal[2];
        for (x = 0; x < width; x++) {
            val = src[x];
            code = (UBYTE)((val >> 6) & 0x03U);
            idx = (UBYTE)(val & 0x3FU);
            if (code == 0U) {
                r = pal[idx * 3 + 0];
                g = pal[idx * 3 + 1];
                b = pal[idx * 3 + 2];
            } else {
                expanded = (UBYTE)(idx << 2);
                if (code == 1U) {
                    b = expanded;
                } else if (code == 2U) {
                    r = expanded;
                } else {
                    g = expanded;
                }
            }
            dst[x * 3 + 0] = r;
            dst[x * 3 + 1] = g;
            dst[x * 3 + 2] = b;
        }
    }
}

static LONG FF_PLUGIN_ENTRY
CdxlCodecPush(struct FFInstance *inst, struct FFBuffer *buf)
{
    struct CdxlCodecPriv *priv;
    struct FFHost *host;
    ULONG width;
    ULONG height;
    ULONG depth;
    ULONG stride;
    ULONG cmap_size;
    ULONG vtype;
    const UBYTE *payload;
    const UBYTE *cmap;
    const UBYTE *planar;
    ULONG planar_bytes;

    if (inst == NULL || inst->fi_Private == NULL || buf == NULL) {
        return -1;
    }
    priv = (struct CdxlCodecPriv *)inst->fi_Private;
    host = inst->fi_Host;

    if (buf->fb_Type == FFBT_PACKET) {
        CopyMem((APTR)&buf->fb_Video, (APTR)&priv->cc_In,
            sizeof(struct FFVideoFormat));
        priv->cc_HaveFormat = 1;
    }
    width = priv->cc_In.vf_Width;
    height = priv->cc_In.vf_Height;
    depth = priv->cc_In.vf_AspectNum;
    stride = priv->cc_In.vf_Stride;
    vtype = priv->cc_In.vf_AspectDen;
    cmap_size = buf->fb_Offset;
    /*
     * Defensive defaults - a missing or zero stride means use the
     * conventional 16-bit word aligned CDXL stride. cdxl.demux
     * always sets these explicitly, but a future demuxer that
     * forwards CDXL packets without going through cdxl.demux must
     * not be able to crash this codec.
     */
    if (stride == 0) {
        stride = ((width + 15UL) / 16UL) * 2UL;
    }
    if (width == 0 || height == 0 || depth == 0 || depth > 8) {
        return -1;
    }
    if (cmap_size + (stride * height * depth) > buf->fb_Size) {
        return -1;
    }
    if (CdxlCodecEnsureBuffers(priv, host, width, height) != 0) {
        return -1;
    }

    payload = (const UBYTE *)buf->fb_Data;
    cmap = payload;
    planar = payload + cmap_size;
    planar_bytes = stride * height * depth;
    (void)planar_bytes;

    CdxlCodecBuildPalette(priv, cmap, cmap_size);
    CdxlCodecPlanarToChunky(priv, planar, width, height, depth, stride);
    /*
     * Dispatch on the demuxer-reported video type. HAM6 vs HAM8 is
     * selected by depth: 5- or 6-plane HAM clips are HAM6 (2 control
     * bits + 4 data bits), 7- and 8-plane HAM clips are HAM8 (2
     * control bits + 6 data bits). Anything else falls through to
     * the plain LUT path so a malformed vtype byte cannot mis-decode
     * a standard-LUT clip; a non-zero vtype that is not HAM (no such
     * value is defined today) is treated as standard rather than
     * silently routed to the HAM decoder.
     */
    if (vtype == (ULONG)CDXL_CODEC_VIDEO_HAM) {
        priv->cc_OutputChunky8 = 0;
        if (depth <= 6UL) {
            CdxlCodecHam6ToRgb24(priv, width, height);
        } else {
            CdxlCodecHam8ToRgb24(priv, width, height);
        }
    } else if (priv->cc_OutputChunky8 != 0) {
        /*
         * Chunky indices are already in cc_Chunky after planar unpack;
         * Pull will attach cc_Palette instead of walking the LUT into
         * cc_Rgb.
         */
    } else {
        CdxlCodecChunkyToRgb24(priv, width, height);
    }
    return 0;
}

static LONG FF_PLUGIN_ENTRY
CdxlCodecPull(struct FFInstance *inst, struct FFBuffer *buf)
{
    struct CdxlCodecPriv *priv;
    ULONG out_bytes;

    if (inst == NULL || inst->fi_Private == NULL || buf == NULL) {
        return -1;
    }
    priv = (struct CdxlCodecPriv *)inst->fi_Private;
    if (priv->cc_OutputChunky8 != 0 && priv->cc_Chunky != NULL &&
        priv->cc_ChunkyBytes > 0) {
        out_bytes = priv->cc_ChunkyBytes;
        if (out_bytes > buf->fb_Size) {
            return -1;
        }
        FFCopyBytes(priv->cc_Chunky, buf->fb_Data, out_bytes);
        buf->fb_Size = out_bytes;
        buf->fb_Type = FFBT_VIDEO;
        buf->fb_Flags = 0;
        CopyMem((APTR)&priv->cc_In, (APTR)&buf->fb_Video,
            sizeof(struct FFVideoFormat));
        buf->fb_Video.vf_PixelFormat = FFVF_CHUNKY8;
        buf->fb_Video.vf_Stride = priv->cc_In.vf_Width;
        buf->fb_Palette.vp_Data = (APTR)priv->cc_Palette;
        buf->fb_Palette.vp_EntryCount = 256UL;
        buf->fb_Palette.vp_Flags = 0;
        return 0;
    }
    if (priv->cc_Rgb == NULL || priv->cc_RgbBytes == 0) {
        return -1;
    }
    if (priv->cc_RgbBytes > buf->fb_Size) {
        return -1;
    }
    FFCopyBytes(priv->cc_Rgb, buf->fb_Data, priv->cc_RgbBytes);
    buf->fb_Size = priv->cc_RgbBytes;
    buf->fb_Type = FFBT_VIDEO;
    buf->fb_Flags = 0;
    CopyMem((APTR)&priv->cc_In, (APTR)&buf->fb_Video,
        sizeof(struct FFVideoFormat));
    buf->fb_Video.vf_PixelFormat = FFVF_RGB24;
    buf->fb_Video.vf_Stride = priv->cc_In.vf_Width * 3UL;
    buf->fb_Palette.vp_Data = NULL;
    buf->fb_Palette.vp_EntryCount = 0;
    buf->fb_Palette.vp_Flags = 0;
    return 0;
}

static void FF_PLUGIN_ENTRY
CdxlCodecClose(struct FFInstance *inst)
{
    struct CdxlCodecPriv *priv;
    struct FFHost *host;

    if (inst == NULL || inst->fi_Private == NULL) {
        return;
    }
    host = inst->fi_Host;
    priv = (struct CdxlCodecPriv *)inst->fi_Private;
    CdxlCodecFreeBuffers(priv, host);
    host->fh_Free(priv, sizeof(struct CdxlCodecPriv));
    host->fh_Free(inst, sizeof(struct FFInstance));
    if (host != NULL && CdxlUtilityRefCount > 0) {
        CdxlUtilityRefCount--;
        if (CdxlUtilityRefCount == 0 && UtilityBase != NULL) {
            host->fh_CloseLibrary((APTR)UtilityBase);
            UtilityBase = NULL;
        }
    }
}
