/*
 * SPDX-License-Identifier: BSD-2-Clause
 * SPDX-FileCopyrightText: Copyright 2026 amigazen project
 */

/*
 * rtg_kernel.c - rtg.sink's pixel conversion as a WARP Wasm kernel
 *
 * For wasm/rtg.sink. The 68k side is plugins/rtg_render_warp.c; the
 * contract is plugins/rtg_kabi.h. The conversion itself is
 * plugins/rtg_conv.c, included here unchanged: the native rtg.sink runs
 * the same C, so both builds write the same bytes.
 *
 * No heap: the pen tables, the chunky 8 palette and the column map live
 * in static data.
 */

#include "warpkernel.h"

#define RTG_CONV_WASM 1
#include "rtg_conv.c"

static UBYTE YuvPen[RTK_LUT_YUV_BYTES];
static UBYTE RgbPen[RTK_LUT_RGB_BYTES];
static int HaveYuv;
static int HaveRgb;
static ULONG Pal[256];
static ULONG XMap[RTK_MAXDIM];

WARP_EXPORT(rtk_set_lut)
wk_s32 rtk_set_lut(wk_u32 which, const wk_u8 *data, wk_u32 len)
{
    if (which == RTK_LUT_YUV && data && len >= RTK_LUT_YUV_BYTES) {
        memcpy(YuvPen, data, RTK_LUT_YUV_BYTES);
        HaveYuv = 1;
        return RTK_OK;
    }
    if (which == RTK_LUT_RGB && data && len >= RTK_LUT_RGB_BYTES) {
        memcpy(RgbPen, data, RTK_LUT_RGB_BYTES);
        HaveRgb = 1;
        return RTK_OK;
    }
    return RTK_ERR_ARGS;
}

WARP_EXPORT(rtk_render)
wk_s32 rtk_render(const wk_u8 *par, wk_u32 parlen, const wk_u8 *frame,
                  wk_u32 framelen, wk_u8 *dst, wk_u32 dstlen)
{
    struct RtgConv rc;
    wk_u32 i;

    if (!par || parlen < RTK_PARAMS)
        return RTK_ERR_ARGS;
    rc.rc_Format = warp_load_be32(par + RTK_P_FORMAT);
    rc.rc_SrcW = warp_load_be32(par + RTK_P_SRCW);
    rc.rc_SrcH = warp_load_be32(par + RTK_P_SRCH);
    rc.rc_OutW = warp_load_be32(par + RTK_P_OUTW);
    rc.rc_OutH = warp_load_be32(par + RTK_P_OUTH);
    rc.rc_Pix = warp_load_be32(par + RTK_P_PIX);
    rc.rc_Modulo = warp_load_be32(par + RTK_P_MODULO);
    rc.rc_Frame = frame;
    rc.rc_FrameLen = framelen;
    rc.rc_Dst = dst;
    rc.rc_DstLen = dstlen;
    rc.rc_Pal = 0;
    rc.rc_Map = 0;
    if (rc.rc_Format == RTK_FMT_CHUNKY8) {
        if (rc.rc_Pix == RTK_PIX_LUT8) {
            rc.rc_Map = par + RTK_P_MAP;
        } else {
            for (i = 0; i < 256; i++)
                Pal[i] = warp_load_be32(par + RTK_P_PAL + i * 4);
            rc.rc_Pal = Pal;
        }
    }
    rc.rc_YuvPen = HaveYuv ? YuvPen : 0;
    rc.rc_RgbPen = HaveRgb ? RgbPen : 0;
    rc.rc_XMap = XMap;
    return (wk_s32)RtgConvert(&rc);
}
