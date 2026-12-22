/*
 * SPDX-License-Identifier: BSD-2-Clause
 * SPDX-FileCopyrightText: Copyright 2026 amigazen project
 */

/*
 * rtg_render_warp.c - rtg.sink's pixel conversion as a WARP Wasm kernel:
 * the implementation of rtg_render.h linked into the Wasm build,
 * wasm/rtg.sink. rtg_render.c is the native one.
 *
 * The kernel (Source/wasm/rtg/rtg_kernel.c, embedded by
 * plugins/ff_rtg_wasm.s; contract plugins/rtg_kabi.h) is rtg_conv.c
 * compiled for wasm32, so it writes the bytes the native build writes.
 * Each frame is one asynchronous call (WAF_ASYNC + WaitForWasm): the
 * frame is mapped read-only and rs_Out in place, and the host converts
 * while the sink's process sleeps. The pen tables (LUT8 screens only)
 * are sent with rtk_set_lut when they change; each sink instance has
 * its own Wasm context.
 */

#include <exec/types.h>
#include <exec/memory.h>

#include <libraries/ffplugin.h>
#include <libraries/fastforward.h>
#include <libraries/warp.h>

#include "rtg_priv.h"
#include "rtg_render.h"
#include "rtg_kabi.h"
#include "ff_warp.h"

/* ff_rtg_wasm.s: the kernel image, in a code hunk */
extern UBYTE FF_WARP_FAR FFRtgWasmImage[];
extern ULONG FF_WARP_FAR FFRtgWasmBytes;

/* Exports, in the order of RtgFuncNames */
#define RW_SET_LUT      0
#define RW_RENDER       1

static CONST_STRPTR RtgFuncNames[] = {
    (CONST_STRPTR)"rtk_set_lut",
    (CONST_STRPTR)"rtk_render",
    NULL
};

static struct FFWarpKernel RtgKernel = {
    (CONST_STRPTR)"rtg", NULL, 0, RtgFuncNames
};

struct RtgWarp {
    struct FFWarpCtx rw_Warp;
    UBYTE            rw_Par[RTK_PARAMS];
    ULONG            rw_YuvGen;     /* rs_LutGen the kernel's YUV table is from */
    ULONG            rw_RgbGen;
    UBYTE            rw_YuvSent;
    UBYTE            rw_RgbSent;
    UBYTE            rw_Pad[2];
    ULONG            rw_KernelErrors;
};

static void
RtgPut32(UBYTE *p, ULONG v)
{
    p[0] = (UBYTE)(v >> 24);
    p[1] = (UBYTE)(v >> 16);
    p[2] = (UBYTE)(v >> 8);
    p[3] = (UBYTE)v;
}

BOOL
RtgRenderOpen(struct RtgSinkPriv *priv, struct FFHost *host)
{
    struct RtgWarp *rw;

    if (priv == NULL || host == NULL) {
        return FALSE;
    }
    rw = (struct RtgWarp *)host->fh_Alloc(sizeof(struct RtgWarp),
        MEMF_CLEAR | MEMF_ANY);
    if (rw == NULL) {
        return FALSE;
    }
    RtgKernel.wk_Image = (APTR)FFRtgWasmImage;
    RtgKernel.wk_Size = FFRtgWasmBytes;
    /* The kernel's memory is static (~170 KB): the default cap will do */
    if (!FFWarpOpen(&rw->rw_Warp, &RtgKernel, NULL, host,
            (CONST_STRPTR)"rtg.sink")) {
        host->fh_Free(rw, sizeof(struct RtgWarp));
        return FALSE;
    }
    priv->rs_Render = (APTR)rw;
    return TRUE;
}

void
RtgRenderClose(struct RtgSinkPriv *priv, struct FFHost *host)
{
    struct RtgWarp *rw;

    if (priv == NULL || host == NULL || priv->rs_Render == NULL) {
        return;
    }
    rw = (struct RtgWarp *)priv->rs_Render;
    FFWarpClose(&rw->rw_Warp);
    host->fh_Free(rw, sizeof(struct RtgWarp));
    priv->rs_Render = NULL;
}

/* Hand a pen table to the kernel (a short synchronous call). */
static BOOL
RtgSendLut(struct RtgWarp *rw, ULONG which, UBYTE *lut, ULONG len)
{
    struct WasmArgs wa;

    FFWarpArgs(&rw->rw_Warp, &wa, RW_SET_LUT);
    wa.wa_Args[0] = which;
    wa.wa_Args[2] = len;
    FFWarpBuf(&wa, 0, (APTR)lut, len, WAB_IN, 1);
    if (FFWarpCall(&rw->rw_Warp, &wa) != WAERR_SUCCESS) {
        return FALSE;
    }
    return (BOOL)((LONG)wa.wa_Result[0] == RTK_OK);
}

LONG
RtgRenderFrame(struct RtgSinkPriv *priv, struct FFHost *host,
    struct FFBuffer *buf, ULONG fmt, ULONG framelen)
{
    struct RtgWarp *rw;
    struct WasmArgs wa;
    ULONG args[2];
    ULONG i;
    LONG r;

    (void)host;
    rw = (struct RtgWarp *)priv->rs_Render;
    if (rw == NULL || priv->rs_Out == NULL || buf->fb_Data == NULL) {
        return -100;
    }

    /* Pens: the kernel needs the table this format reads */
    if (priv->rs_Pix == RTK_PIX_LUT8) {
        if (fmt == RTK_FMT_YUV420P && priv->rs_YuvLut != NULL &&
            (!rw->rw_YuvSent || rw->rw_YuvGen != priv->rs_LutGen)) {
            rw->rw_YuvSent = (UBYTE)RtgSendLut(rw, RTK_LUT_YUV,
                priv->rs_YuvLut, RTK_LUT_YUV_BYTES);
            rw->rw_YuvGen = priv->rs_LutGen;
        }
        if (fmt == RTK_FMT_RGB24 && priv->rs_RgbLut != NULL &&
            (!rw->rw_RgbSent || rw->rw_RgbGen != priv->rs_LutGen)) {
            rw->rw_RgbSent = (UBYTE)RtgSendLut(rw, RTK_LUT_RGB,
                priv->rs_RgbLut, RTK_LUT_RGB_BYTES);
            rw->rw_RgbGen = priv->rs_LutGen;
        }
    }

    RtgPut32(rw->rw_Par + RTK_P_FORMAT, fmt);
    RtgPut32(rw->rw_Par + RTK_P_SRCW, (ULONG)priv->rs_Width);
    RtgPut32(rw->rw_Par + RTK_P_SRCH, (ULONG)priv->rs_Height);
    RtgPut32(rw->rw_Par + RTK_P_OUTW, (ULONG)priv->rs_OutW);
    RtgPut32(rw->rw_Par + RTK_P_OUTH, (ULONG)priv->rs_OutH);
    RtgPut32(rw->rw_Par + RTK_P_PIX, priv->rs_Pix);
    RtgPut32(rw->rw_Par + RTK_P_MODULO, priv->rs_OutModulo);
    RtgPut32(rw->rw_Par + RTK_P_RESERVED, 0UL);
    if (fmt == RTK_FMT_CHUNKY8) {
        if (priv->rs_Pix == RTK_PIX_LUT8) {
            for (i = 0; i < 256UL; i++) {
                rw->rw_Par[RTK_P_MAP + i] = priv->rs_Map[i];
            }
        } else {
            for (i = 0; i < 256UL; i++) {
                RtgPut32(rw->rw_Par + RTK_P_PAL + i * 4UL, priv->rs_Pal[i]);
            }
        }
    }

    FFWarpArgs(&rw->rw_Warp, &wa, RW_RENDER);
    wa.wa_Args[1] = RTK_PARAMS;
    wa.wa_Args[3] = framelen;
    wa.wa_Args[5] = priv->rs_OutBytes;
    FFWarpBuf(&wa, 0, (APTR)rw->rw_Par, RTK_PARAMS, WAB_IN, 0);
    FFWarpBuf(&wa, 1, buf->fb_Data, framelen, WAB_IN, 2);
    /* INOUT, not OUT: OUT would clear the whole buffer first */
    FFWarpBuf(&wa, 2, (APTR)priv->rs_Out, priv->rs_OutBytes, WAB_INOUT, 4);
    if (FFWarpCallAsync(&rw->rw_Warp, &wa) != WAERR_SUCCESS) {
        return -100;    /* logged by ff_warp.c */
    }
    r = (LONG)wa.wa_Result[0];
    if (r != RTK_OK) {
        rw->rw_KernelErrors++;
        if (rw->rw_KernelErrors <= 4) {
            args[0] = (ULONG)r;
            args[1] = 0;
            FFWarpLog(&rw->rw_Warp, FFLOG_ERROR, (CONST_STRPTR)
                "the Wasm kernel refused a frame (%ld)",
                (APTR)args);
        }
    }
    return r;
}
