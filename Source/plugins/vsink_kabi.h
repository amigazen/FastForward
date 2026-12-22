/*
 * SPDX-License-Identifier: BSD-2-Clause
 * SPDX-FileCopyrightText: Copyright 2026 amigazen project
 */

/*
 * vsink_kabi.h - the contract between vsink_render_warp.c (68k, the
 * wasm/planar.sink build) and the planar.sink Wasm kernel
 * (Source/wasm/vsink/vsink_kernel.c, built into vsink.wasm).
 *
 * Only #defines, so SAS/C and clang both read it. Every multi-byte value
 * in a shared buffer is big-endian (the 68k's order). Pixel bytes, pens
 * and planes need no conversion.
 *
 * One Wasm context per planar.sink instance, so no handle is passed.
 *
 * Exports:
 *
 *   vsk_set_lut(which, data, len)            -> VSK_OK or VSK_ERR_*
 *       which  VSK_LUT_YUV: the sink's YUV -> pen table, 65536 bytes,
 *                  indexed (Y >> 2) << 10 | (U >> 3) << 5 | (V >> 3)
 *              VSK_LUT_RGB: the quantiser's RGB -> pen table, 32768
 *                  bytes, indexed (R >> 3) | (G >> 3) << 5 | (B >> 3) << 10
 *       data   WAB_IN. The kernel keeps a copy until the next set_lut.
 *
 *   vsk_render(par, parlen, frame, framelen, dst, dstlen) -> VSK_OK / VSK_ERR_*
 *       par    WAB_IN, VSK_PARAMS bytes (VSK_P_* below)
 *       frame  WAB_IN, the decoded frame (I420, RGB24 or chunky 8)
 *       dst    WAB_INOUT. Planar: the off-screen BitMap from Planes[0]
 *              on (an interleaved BitMap is one block). Chunky: the
 *              buffer handed to WritePixelArray8. INOUT, not OUT: OUT
 *              would clear the whole bitmap before every frame.
 *
 * One pass: each output pixel is sampled from the frame, mapped to a
 * pen and, for a planar target, written straight into the planes. The
 * results are byte for byte those of the native build (planar_sink.c's
 * conversions + VideoSinkFitOffscreen + ff_c2p.c, or its chunky
 * crop/stretch for WritePixelArray8).
 */

#ifndef VSINK_KABI_H
#define VSINK_KABI_H

/* Results */
#define VSK_OK              0
#define VSK_ERR_ARGS        (-1)    /* bad parameters */
#define VSK_ERR_NOLUT       (-2)    /* the format's table was never set */
#define VSK_ERR_SPACE       (-3)    /* dst too small for the output */

/* vsk_set_lut tables */
#define VSK_LUT_YUV         1
#define VSK_LUT_RGB         2
#define VSK_LUT_YUV_BYTES   65536UL
#define VSK_LUT_RGB_BYTES   32768UL

/* vsk_render parameter block: ULONGs unless noted */
#define VSK_P_FORMAT        0       /* VSK_FMT_* */
#define VSK_P_SRCW          4       /* frame width */
#define VSK_P_SRCH          8       /* frame height */
#define VSK_P_OUTW          12      /* output width */
#define VSK_P_OUTH          16      /* output height */
#define VSK_P_SAMPLE        20      /* VSK_SAMPLE_* */
#define VSK_P_TARGET        24      /* VSK_TGT_* */
#define VSK_P_DEPTH         28      /* planes to write (planar) */
#define VSK_P_MODULO        32      /* dst bytes from one row to the next */
#define VSK_P_PLANES        36      /* 8 ULONGs: plane offsets in dst */
#define VSK_P_MAP           68      /* 256 bytes: chunky 8 index -> pen */
#define VSK_PARAMS          324

/* Frame formats */
#define VSK_FMT_YUV420P     1       /* planar I420, chroma stride w >> 1 */
#define VSK_FMT_RGB24       2
#define VSK_FMT_CHUNKY8     3

/*
 * How output pixel (x, y) picks frame pixel (sx, sy):
 *   DIRECT  sx = x, sy = y (native size, or the top-left crop)
 *   FIX16   sx = (x * xs) >> 16 with xs = (srcw << 16) / outw, same for
 *           y (VideoSinkFitOffscreen's shrink to the off-screen bitmap)
 *   DIV     sx = x * srcw / outw, sy = y * srch / outh (the chunky
 *           nearest-neighbour stretch for WritePixelArray8)
 */
#define VSK_SAMPLE_DIRECT   0
#define VSK_SAMPLE_FIX16    1
#define VSK_SAMPLE_DIV      2

/* Targets */
#define VSK_TGT_CHUNKY      0       /* one pen byte per pixel */
#define VSK_TGT_PLANAR      1       /* DEPTH bitplanes, ff_c2p.c layout */

#define VSK_MAXDEPTH        8
#define VSK_MAXWIDTH        65535UL

#endif /* VSINK_KABI_H */
