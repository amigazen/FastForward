/*
 * SPDX-License-Identifier: BSD-2-Clause
 * SPDX-FileCopyrightText: Copyright 2026 amigazen project
 */

/*
 * rtg_conv.h - rtg.sink's pixel converter (rtg_conv.c)
 *
 * One frame in, one block of RTG pixels out: sampled to the output size
 * and converted to the screen's pixel format (rtg_kabi.h). Plain C89,
 * no library calls, no allocation: SAS/C builds it into the native
 * rtg.sink, and Source/wasm/rtg/rtg_kernel.c includes the same file for
 * the Wasm build (RTG_CONV_WASM), so both builds produce the same
 * bytes.
 */

#ifndef RTG_CONV_H
#define RTG_CONV_H

#ifdef RTG_CONV_WASM
typedef unsigned char  UBYTE;
typedef unsigned short UWORD;
typedef unsigned long  ULONG;   /* 32 bits on wasm32 */
typedef long           LONG;
typedef short          BOOL;
#ifndef TRUE
#define TRUE  1
#define FALSE 0
#endif
#ifndef NULL
#define NULL ((void *)0)
#endif
#else
#include <exec/types.h>
#endif

#include "rtg_kabi.h"

struct RtgConv {
    ULONG        rc_Format;     /* RTK_FMT_* */
    ULONG        rc_SrcW;
    ULONG        rc_SrcH;
    ULONG        rc_OutW;
    ULONG        rc_OutH;
    ULONG        rc_Pix;        /* RTK_PIX_* */
    ULONG        rc_Modulo;     /* dst bytes from one row to the next */
    const UBYTE *rc_Frame;
    ULONG        rc_FrameLen;   /* bytes readable at rc_Frame */
    UBYTE       *rc_Dst;
    ULONG        rc_DstLen;
    const ULONG *rc_Pal;        /* CHUNKY8 -> truecolour: 256 x 0x00RRGGBB */
    const UBYTE *rc_Map;        /* CHUNKY8 -> LUT8: 256 pens */
    const UBYTE *rc_YuvPen;     /* YUV420P -> LUT8: RTK_LUT_YUV_BYTES */
    const UBYTE *rc_RgbPen;     /* RGB24 -> LUT8: RTK_LUT_RGB_BYTES */
    ULONG       *rc_XMap;       /* scratch, rc_OutW ULONGs */
};

/* Bytes per pixel of an RTK_PIX_* format, 0 for an unknown one. */
ULONG RtgPixBytes(ULONG pix);

/* Convert rc_Frame into rc_Dst. Returns RTK_OK or RTK_ERR_*. */
LONG RtgConvert(struct RtgConv *rc);

#endif /* RTG_CONV_H */
