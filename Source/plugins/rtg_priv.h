/*
 * SPDX-License-Identifier: BSD-2-Clause
 * SPDX-FileCopyrightText: Copyright 2026 amigazen project
 */

/*
 * rtg_priv.h - rtg.sink's instance state, shared by rtg_sink.c and the
 * two implementations of its pixel conversion (rtg_render.h):
 * rtg_render.c (native, the rtg.sink build) and rtg_render_warp.c (WARP
 * Wasm kernel, the wasm/rtg.sink build).
 */

#ifndef RTG_PRIV_H
#define RTG_PRIV_H

#include <exec/types.h>
#include <graphics/gfx.h>
#include <graphics/rastport.h>
#include <intuition/intuition.h>

#include <libraries/ffplugin.h>
#include <libraries/fastforward.h>

/*
 * How a converted frame (rs_Out) reaches the window. Chosen in
 * Configure; LOCK drops to WPA (or WPA8 for pens) for good if the
 * off-screen bitmap cannot be allocated or locked.
 */
#define RTG_PATH_NONE   0
#define RTG_PATH_LOCK   1   /* rs_Out in the screen's own pixel format:
                               copied into a locked friend bitmap, then
                               BltBitMapRastPort (the card blits) */
#define RTG_PATH_WPA    2   /* rs_Out ARGB32: cybergraphics
                               WritePixelArray(RECTFMT_ARGB) */
#define RTG_PATH_WPA8   3   /* rs_Out pens, rows padded to 16: graphics
                               WritePixelArray8 (no cybergraphics) */

#define RTG_YUVLUT_BYTES 65536UL
#define RTG_RGBLUT_BYTES 32768UL

struct RtgSinkPriv {
    struct Window    *rs_Window;
    struct RastPort  *rs_RPort;
    struct BitMap    *rs_BitMap;
    LONG              rs_DestX;
    LONG              rs_DestY;
    ULONG             rs_DestWidth;     /* 0: the frame's width */
    ULONG             rs_DestHeight;
    UBYTE             rs_Path;          /* RTG_PATH_* */
    UBYTE             rs_HaveSize;
    UBYTE             rs_Warned;        /* one-off messages given */
    UBYTE             rs_Pad;
    ULONG             rs_Pix;           /* RTK_PIX_* of rs_Out */
    ULONG             rs_ScreenPix;     /* the screen's PIXFMT (LOCK path) */
    ULONG             rs_Depth;         /* the screen bitmap's depth */
    UWORD             rs_Width;         /* frame size */
    UWORD             rs_Height;
    ULONG             rs_FramePeriod;   /* us */
    ULONG             rs_LateRun;       /* consecutive late drops */
    /* Per-stage profile (us, summed over rs_PrfN frames) */
    ULONG             rs_PrfN;
    ULONG             rs_PrfConv;
    ULONG             rs_PrfBlit;
    /*
     * The converted frame: rs_OutH rows of rs_OutModulo bytes, rs_OutW
     * pixels of format rs_Pix each. Fast RAM, grown as needed.
     */
    UBYTE            *rs_Out;
    ULONG             rs_OutBytes;
    ULONG             rs_OutModulo;
    UWORD             rs_OutW;
    UWORD             rs_OutH;
    /* LOCK: the off-screen friend bitmap, grown as needed */
    struct BitMap    *rs_Back;
    UWORD             rs_BackW;
    UWORD             rs_BackH;
    /* WPA8: WritePixelArray8's one-row temporary RastPort */
    struct RastPort   rs_TempRP;
    struct BitMap    *rs_TempBM;
    UWORD             rs_TempWidth;
    UWORD             rs_TempDepth;
    /*
     * Pens (LUT8 output only): the engine's quantise and palette remap
     * contexts for the screen's ColorMap, and the pen tables built from
     * them. rs_LutGen goes up whenever a table is rebuilt.
     */
    APTR              rs_Quant;
    APTR              rs_PalRemap;
    UBYTE            *rs_YuvLut;        /* RTG_YUVLUT_BYTES */
    APTR              rs_YuvLutQuant;
    UBYTE            *rs_RgbLut;        /* RTG_RGBLUT_BYTES */
    APTR              rs_RgbLutQuant;
    ULONG             rs_LutGen;
    /* Chunky 8 frames: colours (truecolour) or pens (LUT8), per frame */
    ULONG             rs_Pal[256];      /* 0x00RRGGBB */
    UBYTE             rs_Map[256];
    UBYTE             rs_Ident[256];    /* 0..255 */
    ULONG             rs_SinkCaps;
    ULONG             rs_PreferredFormat;
    /* The render implementation's own state (rtg_render.h); may be NULL */
    APTR              rs_Render;
};

#endif /* RTG_PRIV_H */
