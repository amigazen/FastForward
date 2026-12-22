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
 * msvc_codec.c - Microsoft Video 1 (CRAM / WHAM) video decoder plugin.
 *
 * Native FastForward port. The bitstream format is documented at
 * https://wiki.multimedia.cx/index.php/Microsoft_Video_1 ; this is a
 * clean reimplementation, not a wrapper of any third-party source.
 *
 * Algorithm summary
 *   The encoded frame is a sequence of 4x4-pixel blocks, scanned in
 *   AVI bottom-up order: bitstream block-row 0 is the bottom row of
 *   blocks in the visible image, bitstream pixel-row 0 is the bottom
 *   row of pixels within each block. Each block is described by a
 *   two-byte LE word (byte_a + byte_b * 256):
 *
 *     - Terminator: byte_a == 0 && byte_b == 0 after all blocks are
 *       consumed - decoder stops.
 *
 *     - Skip code: (byte_b & 0xFC) == 0x84. The count of additional
 *       blocks to skip is ((byte_b - 0x84) << 8) + byte_a - 1; pixels
 *       in skipped blocks are left untouched from the previous frame.
 *       The current block itself is also skipped.
 *
 *     - 1-colour block: byte_b >= 0x80. The 16-bit descriptor IS an
 *       RGB555 colour (high bit set distinguishes from 2/8 colour);
 *       all sixteen pixels of the block take that colour.
 *
 *     - 2-colour / 8-colour block: byte_b < 0x80. The descriptor is a
 *       16-bit flag word; one or four pairs of RGB555 colours follow
 *       (4 or 14 extra bytes). The MSB of the first colour selects 8-
 *       colour vs 2-colour mode. Each flag bit selects which of the
 *       two colours of the current 2x2 sub-block to paint.
 *
 * MSVC is an inter-frame codec: skip codes reference the previous
 * decoded frame, so we keep a persistent RGB24 frame buffer in
 * priv->mp_Prev. The output buffer (FFVF_RGB24, top-down) is built
 * fresh each Push from the previous frame's pixels, then overwritten
 * by the blocks decoded from the current packet.
 *
 * Why no FFVF_ARGB32? AMP's original MSVC writes four bytes per pixel
 * with a zero alpha pad. FastForward's planar.sink consumes either
 * FFVF_RGB24 or FFVF_YUV420P, so producing tightly packed RGB24
 * matches the sink without an intermediate conversion. The native
 * 16-bit path of the codec maps cleanly to 24-bit RGB output - RGB555
 * to RGB888 is a per-channel left-shift by 3.
 *
 * 8-bit indexed (palette) MSVC is not supported here. That mode only
 * appears in AVIs with an embedded palette chunk; FastForward does
 * not have an AVI demuxer wired up yet, and the 16-bit path covers
 * the MSVC content we expect to see in the near term. When AVI lands
 * the codec can be extended with the indexed sub-decoder; the
 * descriptor-byte parsing is identical, only the colour primitives
 * change.
 */

#include <exec/types.h>
#include <exec/memory.h>
#include <proto/exec.h>

#include <libraries/ffplugin.h>
#include <libraries/fastforward.h>
#include <fastforward/ff_string.h>

/*
 * SCOPTIONS for the plugins folder sets UTILLIB, so SAS/C lowers any
 * 32-bit multiply / divide we use (frame stride, output buffer sizing,
 * RGB lookup table sizing, ...) into pragma calls against
 * utility.library. Those stubs read a global named UtilityBase, so we
 * lazy-open utility.library on the first instance. Same pattern as
 * ima4_codec.c / svq1_codec.c.
 */
struct Library *UtilityBase = NULL;
static UWORD MsvcUtilityRefCount = 0;

struct MsvcCodecPriv {
    UBYTE                mp_HaveFormat;
    UBYTE                mp_HavePrev;
    UWORD                mp_Pad;
    struct FFVideoFormat mp_In;
    UBYTE               *mp_Prev;        /* previous frame (RGB24, top-down) */
    UBYTE               *mp_Out;         /* current frame  (RGB24, top-down) */
    ULONG                mp_FrameBytes;  /* width * height * 3 */
    ULONG                mp_Width;
    ULONG                mp_Height;
};

static CONST_STRPTR MsvcTypes[] = {
    "MSVC",
    "msvc",
    "CRAM",
    "cram",
    "WHAM",
    "wham",
    NULL
};

const UBYTE version[] = "$VER: msvc.codec 0.1 (FastForward)";

static LONG FF_PLUGIN_ENTRY MsvcProbe(struct FFHost *host,
    struct FFProbe *probe);
static struct FFInstance *FF_PLUGIN_ENTRY MsvcOpen(struct FFHost *host);
static LONG FF_PLUGIN_ENTRY MsvcPush(struct FFInstance *inst,
    struct FFBuffer *buf);
static LONG FF_PLUGIN_ENTRY MsvcPull(struct FFInstance *inst,
    struct FFBuffer *buf);
static void FF_PLUGIN_ENTRY MsvcClose(struct FFInstance *inst);

static LONG MsvcEnsureBuffers(struct MsvcCodecPriv *priv,
    struct FFHost *host, ULONG width, ULONG height);
static void MsvcFreeBuffers(struct MsvcCodecPriv *priv, struct FFHost *host);
static void MsvcRgb555ToRgb888(UWORD c, UBYTE *r, UBYTE *g, UBYTE *b);
static void MsvcWritePixel(UBYTE *frame, ULONG x, ULONG y, ULONG width,
    UBYTE r, UBYTE g, UBYTE b);
static LONG MsvcDecodePacket(struct MsvcCodecPriv *priv, const UBYTE *enc,
    ULONG enclen);

struct FFPlugin MsvcCodecPlugin = {
    FF_PLUGIN_HEADER("org.amigazen.msvc.codec", FFK_CODEC,
                     FFC_VIDEO | FFC_REENTRANT, 0, 1),
    "Microsoft Video 1 (CRAM/WHAM) decoder",
    MsvcTypes,
    MsvcProbe, MsvcOpen, NULL,
    MsvcPush, MsvcPull, MsvcClose,
    NULL, NULL, NULL, NULL
};

static LONG FF_PLUGIN_ENTRY
MsvcProbe(struct FFHost *host, struct FFProbe *probe)
{
    (void)host;
    (void)probe;
    return 10;
}

static struct FFInstance *FF_PLUGIN_ENTRY
MsvcOpen(struct FFHost *host)
{
    struct FFInstance *in;
    struct MsvcCodecPriv *priv;

    if (host == NULL) {
        return NULL;
    }

    if (MsvcUtilityRefCount == 0) {
        UtilityBase = (struct Library *)host->fh_OpenLibrary(
            (CONST_STRPTR)"utility.library", 37);
        if (UtilityBase == NULL) {
            return NULL;
        }
    }

    priv = (struct MsvcCodecPriv *)host->fh_Alloc(
        sizeof(struct MsvcCodecPriv), MEMF_CLEAR | MEMF_ANY);
    if (priv == NULL) {
        if (MsvcUtilityRefCount == 0 && UtilityBase != NULL) {
            host->fh_CloseLibrary((APTR)UtilityBase);
            UtilityBase = NULL;
        }
        return NULL;
    }

    in = (struct FFInstance *)host->fh_Alloc(sizeof(struct FFInstance),
        MEMF_CLEAR | MEMF_ANY);
    if (in == NULL) {
        host->fh_Free(priv, sizeof(struct MsvcCodecPriv));
        if (MsvcUtilityRefCount == 0 && UtilityBase != NULL) {
            host->fh_CloseLibrary((APTR)UtilityBase);
            UtilityBase = NULL;
        }
        return NULL;
    }

    in->fi_Host = host;
    in->fi_Plugin = &MsvcCodecPlugin;
    in->fi_Private = priv;
    MsvcUtilityRefCount++;
    return in;
}

/*
 * Allocate / re-allocate the two persistent RGB24 frame buffers when
 * the demuxer announces a fresh width and height. Returns 0 on success,
 * -1 on allocation failure; on failure both buffers are released and
 * mp_FrameBytes is zeroed so the next call retries from scratch.
 */
static LONG
MsvcEnsureBuffers(struct MsvcCodecPriv *priv, struct FFHost *host,
    ULONG width, ULONG height)
{
    ULONG bytes;

    if (width == 0 || height == 0) {
        return -1;
    }
    bytes = width * height * 3UL;
    if (priv->mp_FrameBytes == bytes && priv->mp_Out != NULL &&
        priv->mp_Prev != NULL) {
        return 0;
    }
    MsvcFreeBuffers(priv, host);
    priv->mp_Out = (UBYTE *)host->fh_Alloc(bytes, MEMF_CLEAR | MEMF_ANY);
    if (priv->mp_Out == NULL) {
        return -1;
    }
    priv->mp_Prev = (UBYTE *)host->fh_Alloc(bytes, MEMF_CLEAR | MEMF_ANY);
    if (priv->mp_Prev == NULL) {
        host->fh_Free(priv->mp_Out, bytes);
        priv->mp_Out = NULL;
        return -1;
    }
    priv->mp_FrameBytes = bytes;
    priv->mp_Width = width;
    priv->mp_Height = height;
    priv->mp_HavePrev = 0;
    return 0;
}

static void
MsvcFreeBuffers(struct MsvcCodecPriv *priv, struct FFHost *host)
{
    if (priv->mp_Out != NULL) {
        host->fh_Free(priv->mp_Out, priv->mp_FrameBytes);
        priv->mp_Out = NULL;
    }
    if (priv->mp_Prev != NULL) {
        host->fh_Free(priv->mp_Prev, priv->mp_FrameBytes);
        priv->mp_Prev = NULL;
    }
    priv->mp_FrameBytes = 0;
    priv->mp_HavePrev = 0;
}

/*
 * RGB555 (0gggrrrrrgggggbbbbb when stored little-endian) -> RGB888.
 * The 5-bit channel is replicated only by left-shifting 3 bits, which
 * matches the canonical MSVC implementation; an LSB-fill of the low
 * three bits would be slightly more accurate but visually invisible at
 * playback resolutions.
 */
static void
MsvcRgb555ToRgb888(UWORD c, UBYTE *r, UBYTE *g, UBYTE *b)
{
    *r = (UBYTE)(((c >> 10) & 0x1F) << 3);
    *g = (UBYTE)(((c >> 5) & 0x1F) << 3);
    *b = (UBYTE)((c & 0x1F) << 3);
}

static void
MsvcWritePixel(UBYTE *frame, ULONG x, ULONG y, ULONG width, UBYTE r,
    UBYTE g, UBYTE b)
{
    UBYTE *p;

    p = frame + (y * width + x) * 3UL;
    p[0] = r;
    p[1] = g;
    p[2] = b;
}

/*
 * Decode one packet (one MSVC frame) into priv->mp_Out. Returns 0 on
 * success, -1 on malformed bitstream (insufficient bytes for an
 * announced colour group, etc.). On success priv->mp_Prev is updated
 * to mirror priv->mp_Out so the next frame can resolve skip codes
 * against the freshly decoded reference.
 */
static LONG
MsvcDecodePacket(struct MsvcCodecPriv *priv, const UBYTE *enc, ULONG enclen)
{
    ULONG width;
    ULONG height;
    ULONG blocks_wide;
    ULONG blocks_high;
    ULONG total_blocks;
    ULONG stream_ptr;
    ULONG skip_blocks;
    ULONG br;       /* bitstream block row (0 = bottom of image) */
    ULONG bc;       /* bitstream block column (0 = left) */
    ULONG bx;       /* block top-left x in screen coordinates */
    ULONG by;       /* block top-left y in screen coordinates */
    UBYTE byte_a;
    UBYTE byte_b;
    UWORD desc;
    UWORD flags;
    UWORD c[8];     /* up to 8 colours (4 sub-block colour pairs) */
    ULONG i;
    ULONG sb;       /* sub-block index 0..3 (TL, TR, BL, BR) */
    ULONG sx;       /* pixel x within block 0..3 */
    ULONG sy;       /* pixel y within block 0..3 (top-down screen) */
    ULONG sub_row;
    ULONG sub_col;
    ULONG pair;
    UWORD chosen;
    UBYTE r;
    UBYTE g;
    UBYTE b;

    if (priv == NULL || enc == NULL || enclen == 0) {
        return -1;
    }
    width  = priv->mp_Width;
    height = priv->mp_Height;
    if (width == 0 || height == 0 || priv->mp_Out == NULL ||
        priv->mp_Prev == NULL) {
        return -1;
    }

    /*
     * Start from the previous frame's pixels - any block not touched
     * by this packet (skip codes, or running off the end of the
     * bitstream) inherits its pixels from the prior frame.
     */
    if (priv->mp_HavePrev) {
        FFCopyBytes(priv->mp_Prev, priv->mp_Out, priv->mp_FrameBytes);
    } else {
        FFFillBytes(priv->mp_Out, priv->mp_FrameBytes, 0);
    }

    blocks_wide  = width  / 4UL;
    blocks_high  = height / 4UL;
    total_blocks = blocks_wide * blocks_high;
    stream_ptr   = 0;
    skip_blocks  = 0;

    for (br = 0; br < blocks_high; br++) {
        for (bc = 0; bc < blocks_wide; bc++) {
            if (skip_blocks > 0) {
                skip_blocks--;
                if (total_blocks > 0) {
                    total_blocks--;
                }
                continue;
            }

            if (stream_ptr + 2UL > enclen) {
                goto done;
            }
            byte_a = enc[stream_ptr++];
            byte_b = enc[stream_ptr++];

            if (byte_a == 0 && byte_b == 0 && total_blocks == 0) {
                goto done;
            }

            /*
             * AVI bottom-up to top-down mapping. Block (br=0, bc=0)
             * is bottom-left on the displayed frame; the top-down
             * output puts it at y = height - 4, x = 0.
             */
            bx = bc * 4UL;
            by = (blocks_high - 1UL - br) * 4UL;

            if ((byte_b & 0xFC) == 0x84) {
                ULONG raw;

                /*
                 * Skip-N code. The current block is part of the skip
                 * count - the descriptor byte_b - 0x84 forms the high
                 * 8 bits of the skip count and byte_a the low; the
                 * AMP / Mike Melanson reference subtracts 1 so the
                 * current block consumes one of the skipped blocks.
                 */
                raw = ((ULONG)(byte_b - 0x84) << 8) | (ULONG)byte_a;
                if (raw > 0) {
                    skip_blocks = raw - 1UL;
                } else {
                    skip_blocks = 0;
                }
                if (total_blocks > 0) {
                    total_blocks--;
                }
                continue;
            }

            if (byte_b < 0x80) {
                ULONG ncols;

                /* 2- or 8-colour block. byte_a/byte_b form the flag. */
                flags = (UWORD)(((UWORD)byte_b << 8) | (UWORD)byte_a);

                if (stream_ptr + 4UL > enclen) {
                    return -1;
                }
                c[0] = (UWORD)((enc[stream_ptr + 1] << 8) |
                    enc[stream_ptr + 0]);
                c[1] = (UWORD)((enc[stream_ptr + 3] << 8) |
                    enc[stream_ptr + 2]);
                stream_ptr += 4;

                if (c[0] & 0x8000) {
                    /* 8-colour: 6 more LE16 colours follow. */
                    if (stream_ptr + 12UL > enclen) {
                        return -1;
                    }
                    for (i = 0; i < 6; i++) {
                        c[2 + i] = (UWORD)(
                            (enc[stream_ptr + 1] << 8) |
                            enc[stream_ptr + 0]);
                        stream_ptr += 2;
                    }
                    ncols = 8;
                } else {
                    ncols = 2;
                }

                /*
                 * Flag bit layout (LSB consumed first):
                 *
                 *   bit  0..1 -> 2x2 sub-block index 0 (bottom-left),
                 *                pixels (sub_row=0, sub_col=0..1)
                 *   bit  2..3 -> sub-block index 1 (bottom-right),
                 *                pixels (sub_row=0, sub_col=2..3)
                 *   bit  4..5 -> sub-block 0, sub_row=1
                 *   bit  6..7 -> sub-block 1, sub_row=1
                 *   bit  8..9 -> sub-block 2 (top-left), sub_row=2
                 *   bit 10..11 -> sub-block 3 (top-right), sub_row=2
                 *   bit 12..13 -> sub-block 2, sub_row=3
                 *   bit 14..15 -> sub-block 3, sub_row=3
                 *
                 * Translation: for screen pixel (sx, sy) with sy
                 * counted top-down inside the block (0=top, 3=bottom),
                 * the corresponding AMP-orientation row is (3 - sy),
                 * the sub-block index is (sub_row_amp / 2) * 2 +
                 * (sx / 2), and the bit offset inside the 16-bit flag
                 * word is sub_row_amp * 4 + (sx & 2) + (sx & 1).
                 *
                 * For 2-colour blocks the same flag layout selects
                 * between c[0] and c[1] for every pixel; ncols == 2.
                 *
                 * For 8-colour blocks the colour pair index is:
                 *   pair 0 = c[0], c[1]  -> sub-block (bot-left)
                 *   pair 1 = c[2], c[3]  -> sub-block (bot-right)
                 *   pair 2 = c[4], c[5]  -> sub-block (top-left)
                 *   pair 3 = c[6], c[7]  -> sub-block (top-right)
                 * The pair index is (sub_row_amp / 2) * 2 + (sx / 2).
                 */
                for (sy = 0; sy < 4; sy++) {
                    ULONG sub_row_amp;

                    sub_row_amp = 3UL - sy;
                    sub_row = sub_row_amp / 2UL;
                    for (sx = 0; sx < 4; sx++) {
                        ULONG bit_index;

                        sub_col = sx / 2UL;
                        sb = sub_row * 2UL + sub_col;
                        bit_index = sub_row_amp * 4UL + sx;
                        if (ncols == 8) {
                            pair = sb;
                        } else {
                            pair = 0;
                        }
                        if ((flags >> bit_index) & 1) {
                            chosen = c[pair * 2UL + 0UL];
                        } else {
                            chosen = c[pair * 2UL + 1UL];
                        }
                        MsvcRgb555ToRgb888(chosen, &r, &g, &b);
                        MsvcWritePixel(priv->mp_Out, bx + sx, by + sy,
                            width, r, g, b);
                    }
                }
            } else {
                /*
                 * 1-colour block. The descriptor word itself is the
                 * RGB555 colour - the high-bit-set form that
                 * distinguishes it from a flag word.
                 */
                desc = (UWORD)(((UWORD)byte_b << 8) | (UWORD)byte_a);
                MsvcRgb555ToRgb888(desc, &r, &g, &b);
                for (sy = 0; sy < 4; sy++) {
                    for (sx = 0; sx < 4; sx++) {
                        MsvcWritePixel(priv->mp_Out, bx + sx, by + sy,
                            width, r, g, b);
                    }
                }
            }

            if (total_blocks > 0) {
                total_blocks--;
            }
        }
    }

done:
    /*
     * Mirror the freshly decoded frame into mp_Prev so subsequent
     * skip codes resolve against the right reference. Even if we
     * exited early (truncated bitstream) the partial result is
     * preserved as the new previous-frame baseline; that matches the
     * AMP / xine MSVC reference behaviour - producing a stuck frame
     * is preferable to flashing back to all-black on a single bad
     * packet.
     */
    FFCopyBytes(priv->mp_Out, priv->mp_Prev, priv->mp_FrameBytes);
    priv->mp_HavePrev = 1;
    return 0;
}

static LONG FF_PLUGIN_ENTRY
MsvcPush(struct FFInstance *inst, struct FFBuffer *buf)
{
    struct MsvcCodecPriv *priv;
    struct FFHost *host;
    ULONG w;
    ULONG h;

    if (inst == NULL || inst->fi_Private == NULL || buf == NULL) {
        return -1;
    }
    priv = (struct MsvcCodecPriv *)inst->fi_Private;
    host = inst->fi_Host;

    if (buf->fb_Type == FFBT_PACKET) {
        /*
         * CopyMem instead of struct assignment: plugins do not link
         * sc.lib, so SAS/C's small-structure copy helpers are not
         * available. See svq1_codec.c / mov_demux.c for the same
         * pattern.
         */
        CopyMem((APTR)&buf->fb_Video, (APTR)&priv->mp_In,
            sizeof(struct FFVideoFormat));
        priv->mp_HaveFormat = 1;
    }

    w = priv->mp_In.vf_Width;
    h = priv->mp_In.vf_Height;
    if (w == 0 || h == 0) {
        w = buf->fb_Video.vf_Width;
        h = buf->fb_Video.vf_Height;
    }
    if (w == 0 || h == 0) {
        return -1;
    }
    /*
     * The codec only supports MSVC-style 4x4 block dimensions. Trim
     * non-multiples of four downward - matches AMP behaviour - so a
     * 322x242 stream still decodes its 320x240 visible area without
     * tripping the inner-loop bounds.
     */
    w &= ~3UL;
    h &= ~3UL;
    if (w == 0 || h == 0) {
        return -1;
    }

    if (MsvcEnsureBuffers(priv, host, w, h) != 0) {
        return -1;
    }

    if (MsvcDecodePacket(priv, (const UBYTE *)buf->fb_Data,
        buf->fb_Size) != 0) {
        return -1;
    }

    return 0;
}

static LONG FF_PLUGIN_ENTRY
MsvcPull(struct FFInstance *inst, struct FFBuffer *buf)
{
    struct MsvcCodecPriv *priv;

    if (inst == NULL || inst->fi_Private == NULL || buf == NULL) {
        return -1;
    }
    priv = (struct MsvcCodecPriv *)inst->fi_Private;

    if (priv->mp_Out == NULL || priv->mp_FrameBytes == 0) {
        return -1;
    }
    if (priv->mp_FrameBytes > buf->fb_Size) {
        return -1;
    }
    FFCopyBytes(priv->mp_Out, buf->fb_Data, priv->mp_FrameBytes);
    buf->fb_Size = priv->mp_FrameBytes;
    buf->fb_Type = FFBT_VIDEO;
    buf->fb_Flags = 0;
    CopyMem((APTR)&priv->mp_In, (APTR)&buf->fb_Video,
        sizeof(struct FFVideoFormat));
    buf->fb_Video.vf_Width = priv->mp_Width;
    buf->fb_Video.vf_Height = priv->mp_Height;
    buf->fb_Video.vf_PixelFormat = FFVF_RGB24;
    buf->fb_Video.vf_Stride = priv->mp_Width * 3UL;
    return 0;
}

static void FF_PLUGIN_ENTRY
MsvcClose(struct FFInstance *inst)
{
    struct MsvcCodecPriv *priv;
    struct FFHost *host;

    if (inst == NULL || inst->fi_Private == NULL) {
        return;
    }
    host = inst->fi_Host;
    priv = (struct MsvcCodecPriv *)inst->fi_Private;

    MsvcFreeBuffers(priv, host);

    host->fh_Free(priv, sizeof(struct MsvcCodecPriv));
    host->fh_Free(inst, sizeof(struct FFInstance));

    if (host != NULL && MsvcUtilityRefCount > 0) {
        MsvcUtilityRefCount--;
        if (MsvcUtilityRefCount == 0 && UtilityBase != NULL) {
            host->fh_CloseLibrary((APTR)UtilityBase);
            UtilityBase = NULL;
        }
    }
}
