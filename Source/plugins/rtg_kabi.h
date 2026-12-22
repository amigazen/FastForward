/*
 * SPDX-License-Identifier: BSD-2-Clause
 * SPDX-FileCopyrightText: Copyright 2026 amigazen project
 */

/*
 * rtg_kabi.h - the contract of rtg.sink's pixel converter
 *
 * rtg_conv.c converts one decoded frame (I420, RGB24 or chunky 8) to an
 * RTG pixel format, scaled to the output size. The native rtg.sink
 * calls it directly (rtg_render.c); the Wasm build (wasm/rtg.sink)
 * runs the same source as a WARP kernel (Source/wasm/rtg/rtg_kernel.c,
 * built into rtg.wasm), driven by rtg_render_warp.c through the exports
 * below.
 *
 * Only #defines, so SAS/C and clang both read it. Every multi-byte value
 * in a shared buffer is big-endian (the 68k's order).
 *
 * One Wasm context per rtg.sink instance, so no handle is passed.
 *
 * Exports:
 *
 *   rtk_set_lut(which, data, len)            -> RTK_OK or RTK_ERR_*
 *       which  RTK_LUT_YUV: the sink's YUV -> pen table, 65536 bytes,
 *                  indexed (Y >> 2) << 10 | (U >> 3) << 5 | (V >> 3)
 *              RTK_LUT_RGB: the quantiser's RGB -> pen table, 32768
 *                  bytes, indexed (R >> 3) | (G >> 3) << 5 | (B >> 3) << 10
 *              Only RTK_PIX_LUT8 output uses them.
 *       data   WAB_IN. The kernel keeps a copy until the next set_lut.
 *
 *   rtk_render(par, parlen, frame, framelen, dst, dstlen) -> RTK_OK / RTK_ERR_*
 *       par    WAB_IN, RTK_PARAMS bytes (RTK_P_* below)
 *       frame  WAB_IN, the decoded frame
 *       dst    WAB_INOUT, OUTH rows of MODULO bytes; each row's first
 *              OUTW * bytes-per-pixel bytes are written, nothing else.
 */

#ifndef RTG_KABI_H
#define RTG_KABI_H

/* Results */
#define RTK_OK              0
#define RTK_ERR_ARGS        (-1)    /* bad parameters, or a short frame */
#define RTK_ERR_NOLUT       (-2)    /* LUT8 output without its pen table */
#define RTK_ERR_SPACE       (-3)    /* dst too small for the output */

/* rtk_set_lut tables */
#define RTK_LUT_YUV         1
#define RTK_LUT_RGB         2
#define RTK_LUT_YUV_BYTES   65536UL
#define RTK_LUT_RGB_BYTES   32768UL

/* Frame formats */
#define RTK_FMT_YUV420P     1       /* planar I420: Y, then U at w * h and
                                       V at w * h + w * h / 4, chroma
                                       stride w >> 1 (as planar.sink) */
#define RTK_FMT_RGB24       2
#define RTK_FMT_CHUNKY8     3

/*
 * Output pixel formats: the cybergraphics PIXFMT_* numbers, so the
 * screen's GetCyberMapAttr(CYBRMATTR_PIXFMT) is used as it is. Byte
 * order in memory, most significant bit first:
 *
 *   LUT8     pen
 *   RGB15    0rrrrrgg gggbbbbb     RGB15PC  gggbbbbb 0rrrrrgg
 *   BGR15    0bbbbbgg gggrrrrr     BGR15PC  gggrrrrr 0bbbbbgg
 *   RGB16    rrrrrggg gggbbbbb     RGB16PC  gggbbbbb rrrrrggg
 *   BGR16    bbbbbggg gggrrrrr     BGR16PC  gggrrrrr bbbbbggg
 *   RGB24    r g b                 BGR24    b g r
 *   ARGB32   ff r g b              BGRA32   b g r ff     RGBA32  r g b ff
 *
 * 5- and 6-bit channels are the top bits of the 8-bit value.
 */
#define RTK_PIX_LUT8        0
#define RTK_PIX_RGB15       1
#define RTK_PIX_BGR15       2
#define RTK_PIX_RGB15PC     3
#define RTK_PIX_BGR15PC     4
#define RTK_PIX_RGB16       5
#define RTK_PIX_BGR16       6
#define RTK_PIX_RGB16PC     7
#define RTK_PIX_BGR16PC     8
#define RTK_PIX_RGB24       9
#define RTK_PIX_BGR24       10
#define RTK_PIX_ARGB32      11
#define RTK_PIX_BGRA32      12
#define RTK_PIX_RGBA32      13
#define RTK_PIX_COUNT       14

/* Bytes per pixel of an RTK_PIX_* format, 0 for an unknown one */
#define RTK_PIX_BYTES(p) \
    ((p) == RTK_PIX_LUT8 ? 1UL : \
     (p) <= RTK_PIX_BGR16PC ? 2UL : \
     (p) <= RTK_PIX_BGR24 ? 3UL : \
     (p) <= RTK_PIX_RGBA32 ? 4UL : 0UL)

/* rtk_render parameter block: ULONGs unless noted */
#define RTK_P_FORMAT        0       /* RTK_FMT_* */
#define RTK_P_SRCW          4       /* frame width */
#define RTK_P_SRCH          8       /* frame height */
#define RTK_P_OUTW          12      /* output width */
#define RTK_P_OUTH          16      /* output height */
#define RTK_P_PIX           20      /* RTK_PIX_* */
#define RTK_P_MODULO        24      /* dst bytes from one row to the next */
#define RTK_P_RESERVED      28      /* 0 */
#define RTK_P_PAL           32      /* 256 ULONGs 0x00RRGGBB: chunky 8
                                       colours for truecolour output */
#define RTK_P_MAP           1056    /* 256 bytes: chunky 8 index -> pen,
                                       for LUT8 output */
#define RTK_PARAMS          1312

/* Largest frame or output width / height */
#define RTK_MAXDIM          8192UL

/*
 * Sampling, nearest neighbour, both ways: output pixel (x, y) shows
 * frame pixel (x * srcw / outw, y * srch / outh), rounded down. Equal
 * sizes copy 1:1.
 *
 * YUV -> RGB (truecolour output): ITU-R BT.601, studio range, 16.16
 * fixed point:
 *
 *   t = CY * (Y - 16) + (CLIP_BIAS << 16) + 32768
 *   R = clip((t + CRV * (V - 128)) >> 16)
 *   G = clip((t - CGU * (U - 128) - CGV * (V - 128)) >> 16)
 *   B = clip((t + CBU * (U - 128)) >> 16)
 *
 * where clip(i) = i - CLIP_BIAS limited to 0..255. The bias keeps every
 * sum positive, so the shifts need no signed arithmetic.
 */
#define RTK_CY              76309L
#define RTK_CRV             104597L
#define RTK_CGU             25675L
#define RTK_CGV             53279L
#define RTK_CBU             132201L
#define RTK_CLIP_BIAS       384L
#define RTK_CLIP_SIZE       1024L

#endif /* RTG_KABI_H */
