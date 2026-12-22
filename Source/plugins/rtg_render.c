/*
 * SPDX-License-Identifier: BSD-2-Clause
 * SPDX-FileCopyrightText: Copyright 2026 amigazen project
 */

/*
 * rtg_render.c - rtg.sink's pixel conversion in 68k code: the native
 * implementation of rtg_render.h, linked into rtg.sink with rtg_conv.o.
 * rtg_render_warp.c runs the same rtg_conv.c as a Wasm kernel.
 */

#include <exec/types.h>
#include <exec/memory.h>

#include <libraries/ffplugin.h>
#include <libraries/fastforward.h>

#include "rtg_priv.h"
#include "rtg_render.h"
#include "rtg_conv.h"

/* The column map scratch rtg_conv.c needs, grown with the output width */
struct RtgNative {
    ULONG *rn_XMap;
    ULONG  rn_XMapLen;      /* entries */
};

BOOL
RtgRenderOpen(struct RtgSinkPriv *priv, struct FFHost *host)
{
    struct RtgNative *rn;

    if (priv == NULL || host == NULL) {
        return FALSE;
    }
    rn = (struct RtgNative *)host->fh_Alloc(sizeof(struct RtgNative),
        MEMF_CLEAR | MEMF_ANY);
    if (rn == NULL) {
        return FALSE;
    }
    priv->rs_Render = (APTR)rn;
    return TRUE;
}

void
RtgRenderClose(struct RtgSinkPriv *priv, struct FFHost *host)
{
    struct RtgNative *rn;

    if (priv == NULL || host == NULL || priv->rs_Render == NULL) {
        return;
    }
    rn = (struct RtgNative *)priv->rs_Render;
    if (rn->rn_XMap != NULL) {
        host->fh_Free(rn->rn_XMap, rn->rn_XMapLen * sizeof(ULONG));
    }
    host->fh_Free(rn, sizeof(struct RtgNative));
    priv->rs_Render = NULL;
}

LONG
RtgRenderFrame(struct RtgSinkPriv *priv, struct FFHost *host,
    struct FFBuffer *buf, ULONG fmt, ULONG framelen)
{
    struct RtgNative *rn;
    struct RtgConv rc;
    ULONG outw;

    rn = (struct RtgNative *)priv->rs_Render;
    if (rn == NULL || priv->rs_Out == NULL || buf->fb_Data == NULL) {
        return -100;
    }
    outw = (ULONG)priv->rs_OutW;
    if (rn->rn_XMap == NULL || rn->rn_XMapLen < outw) {
        if (rn->rn_XMap != NULL) {
            host->fh_Free(rn->rn_XMap, rn->rn_XMapLen * sizeof(ULONG));
            rn->rn_XMapLen = 0;
        }
        rn->rn_XMap = (ULONG *)host->fh_Alloc(outw * sizeof(ULONG),
            MEMF_ANY);
        if (rn->rn_XMap == NULL) {
            return -100;
        }
        rn->rn_XMapLen = outw;
    }
    rc.rc_Format = fmt;
    rc.rc_SrcW = (ULONG)priv->rs_Width;
    rc.rc_SrcH = (ULONG)priv->rs_Height;
    rc.rc_OutW = outw;
    rc.rc_OutH = (ULONG)priv->rs_OutH;
    rc.rc_Pix = priv->rs_Pix;
    rc.rc_Modulo = priv->rs_OutModulo;
    rc.rc_Frame = (const UBYTE *)buf->fb_Data;
    rc.rc_FrameLen = framelen;
    rc.rc_Dst = priv->rs_Out;
    rc.rc_DstLen = priv->rs_OutBytes;
    rc.rc_Pal = priv->rs_Pal;
    rc.rc_Map = priv->rs_Map;
    rc.rc_YuvPen = priv->rs_YuvLut;
    rc.rc_RgbPen = priv->rs_RgbLut;
    rc.rc_XMap = rn->rn_XMap;
    return RtgConvert(&rc);
}
