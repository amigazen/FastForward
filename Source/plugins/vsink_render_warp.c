/*
 * SPDX-License-Identifier: BSD-2-Clause
 * SPDX-FileCopyrightText: Copyright 2026 amigazen project
 */

/*
 * vsink_render_warp.c - planar.sink's per-frame pixel work as a WARP Wasm
 * kernel: the implementation of vsink_render.h linked into the Wasm
 * build, wasm/planar.sink. vsink_render.c is the native one.
 *
 * The kernel (Source/wasm/vsink/vsink_kernel.c, embedded by
 * plugins/ff_vsink_wasm.s; contract plugins/vsink_kabi.h) does in one
 * pass what the native build does in three: convert the frame to pens,
 * shrink it to the off-screen bitmap, and C2P it. It writes the planes
 * straight into the sink's interleaved off-screen BitMap, mapped as one
 * WAB_INOUT block. (RTG screens are rtg.sink's.) The call is asynchronous (WAF_ASYNC +
 * WaitForWasm): the host renders while the sink's process sleeps.
 *
 * The 68k side keeps everything else: screen, palette and pens (the
 * quantise and remap contexts), the pen tables, timing, BitMapScale to
 * the requested viewport, and the blit. The tables are built here as
 * the native build builds them and handed to the kernel with vsk_set_lut
 * whenever they change; each sink instance has its own Wasm context.
 *
 * The output is byte for byte the native build's. Where the frame
 * cannot be mapped the way the kernel needs (an off-screen bitmap that
 * is not interleaved, or none), the kernel writes chunky pens and the
 * engine's C2P converts them, as in the native build.
 */

#include <exec/types.h>
#include <exec/memory.h>
#include <proto/exec.h>
#include <proto/graphics.h>

#include <graphics/gfx.h>
#include <graphics/rastport.h>

#include <libraries/ffplugin.h>
#include <libraries/fastforward.h>
#include <fastforward/ff_c2p.h>
#include <libraries/warp.h>

#include "vsink_priv.h"
#include "vsink_render.h"
#include "vsink_kabi.h"
#include "ff_warp.h"

/* ff_vsink_wasm.s: the kernel image, in a code hunk */
extern UBYTE FF_WARP_FAR FFVsinkWasmImage[];
extern ULONG FF_WARP_FAR FFVsinkWasmBytes;

/* Exports, in the order of VsinkFuncNames */
#define VW_SET_LUT      0
#define VW_RENDER       1

static CONST_STRPTR VsinkFuncNames[] = {
    (CONST_STRPTR)"vsk_set_lut",
    (CONST_STRPTR)"vsk_render",
    NULL
};

static struct FFWarpKernel VsinkKernel = {
    (CONST_STRPTR)"vsink", NULL, 0, VsinkFuncNames
};

struct VSinkWarp {
    struct FFWarpCtx vw_Warp;
    UBYTE            vw_Par[VSK_PARAMS];
    UBYTE            vw_Ident[256];     /* 0..255, to read a remap table */
    UBYTE           *vw_RgbLut;         /* VSK_LUT_RGB_BYTES, from vs_Quant */
    APTR             vw_RgbLutQuant;    /* the quant context it came from */
    UBYTE            vw_YuvSent;        /* the kernel has vs_YuvLut */
    UBYTE            vw_RgbSent;        /* the kernel has vw_RgbLut */
    UBYTE            vw_Pad[2];
    ULONG            vw_KernelErrors;
};

static void
VSinkPut32(UBYTE *p, ULONG v)
{
    p[0] = (UBYTE)(v >> 24);
    p[1] = (UBYTE)(v >> 16);
    p[2] = (UBYTE)(v >> 8);
    p[3] = (UBYTE)v;
}

BOOL
VSinkRenderOpen(struct VideoSinkPriv *priv, struct FFHost *host)
{
    struct VSinkWarp *vw;
    ULONG i;

    if (priv == NULL || host == NULL) {
        return FALSE;
    }
    vw = (struct VSinkWarp *)host->fh_Alloc(sizeof(struct VSinkWarp),
        MEMF_CLEAR | MEMF_ANY);
    if (vw == NULL) {
        return FALSE;
    }
    for (i = 0; i < 256UL; i++) {
        vw->vw_Ident[i] = (UBYTE)i;
    }
    VsinkKernel.wk_Image = (APTR)FFVsinkWasmImage;
    VsinkKernel.wk_Size = FFVsinkWasmBytes;
    /* The kernel's memory is static (~170 KB): the default cap will do */
    if (!FFWarpOpen(&vw->vw_Warp, &VsinkKernel, NULL, host,
            (CONST_STRPTR)"planar.sink")) {
        host->fh_Free(vw, sizeof(struct VSinkWarp));
        return FALSE;
    }
    priv->vs_Render = (APTR)vw;
    return TRUE;
}

void
VSinkRenderClose(struct VideoSinkPriv *priv, struct FFHost *host)
{
    struct VSinkWarp *vw;

    if (priv == NULL || host == NULL || priv->vs_Render == NULL) {
        return;
    }
    vw = (struct VSinkWarp *)priv->vs_Render;
    FFWarpClose(&vw->vw_Warp);
    if (vw->vw_RgbLut != NULL) {
        host->fh_Free(vw->vw_RgbLut, VSK_LUT_RGB_BYTES);
    }
    host->fh_Free(vw, sizeof(struct VSinkWarp));
    priv->vs_Render = NULL;
}

/* Hand a pen table to the kernel (a short synchronous call). */
static BOOL
VSinkSendLut(struct VSinkWarp *vw, ULONG which, UBYTE *lut, ULONG len)
{
    struct WasmArgs wa;

    FFWarpArgs(&vw->vw_Warp, &wa, VW_SET_LUT);
    wa.wa_Args[0] = which;
    wa.wa_Args[2] = len;
    FFWarpBuf(&wa, 0, (APTR)lut, len, WAB_IN, 1);
    if (FFWarpCall(&vw->vw_Warp, &wa) != WAERR_SUCCESS) {
        return FALSE;
    }
    return (BOOL)((LONG)wa.wa_Result[0] == VSK_OK);
}

/*
 * Make sure the kernel has the pen table for fmt, and for CHUNKY8 put
 * the remap table into the parameter block. FALSE: no table (the native
 * build would leave vs_Chunky as it was), so nothing is rendered.
 */
static BOOL
VSinkPrepareFormat(struct VideoSinkPriv *priv, struct FFHost *host,
    struct VSinkWarp *vw, struct FFBuffer *buf, ULONG fmt)
{
    UBYTE *lut;
    UBYTE *map;
    BOOL rebuilt;
    ULONG i;
    const struct FFVideoPalette *pal;

    if (fmt == VSK_FMT_YUV420P) {
        if (priv->vs_Quant == NULL || host->fh_QuantRgb == NULL) {
            return FALSE;
        }
        /* VideoSinkYuvLut rebuilds the table exactly in this case */
        rebuilt = (BOOL)(priv->vs_YuvLut == NULL ||
            priv->vs_YuvLutQuant != priv->vs_Quant);
        lut = VideoSinkYuvLut(priv, host);
        if (lut == NULL) {
            return FALSE;
        }
        if (rebuilt || !vw->vw_YuvSent) {
            vw->vw_YuvSent = (UBYTE)VSinkSendLut(vw, VSK_LUT_YUV, lut,
                VSK_LUT_YUV_BYTES);
        }
        return (BOOL)vw->vw_YuvSent;
    }
    if (fmt == VSK_FMT_RGB24) {
        if (priv->vs_Quant == NULL || host->fh_QuantRgb == NULL) {
            return FALSE;
        }
        if (vw->vw_RgbLut == NULL) {
            vw->vw_RgbLut = (UBYTE *)host->fh_Alloc(VSK_LUT_RGB_BYTES,
                MEMF_ANY);
            if (vw->vw_RgbLut == NULL) {
                return FALSE;
            }
            vw->vw_RgbLutQuant = NULL;
        }
        if (vw->vw_RgbLutQuant != priv->vs_Quant) {
            /*
             * FFQuantFrame looks every pixel up in the quantiser's own
             * 15-bit table; FFQuantRgb reads the same table, so asking
             * it for one colour per cell copies the table.
             */
            lut = vw->vw_RgbLut;
            for (i = 0; i < VSK_LUT_RGB_BYTES; i++) {
                host->fh_QuantRgb(host, priv->vs_Quant,
                    (UBYTE)((i & 31UL) << 3),
                    (UBYTE)(((i >> 5) & 31UL) << 3),
                    (UBYTE)(((i >> 10) & 31UL) << 3), lut + i);
            }
            vw->vw_RgbLutQuant = priv->vs_Quant;
            vw->vw_RgbSent = 0;
        }
        if (!vw->vw_RgbSent) {
            vw->vw_RgbSent = (UBYTE)VSinkSendLut(vw, VSK_LUT_RGB,
                vw->vw_RgbLut, VSK_LUT_RGB_BYTES);
        }
        return (BOOL)vw->vw_RgbSent;
    }
    /*
     * CHUNKY8: as VideoSinkRenderChunky8, remap through the engine when
     * the frame has a palette, else pass the indices through. The remap
     * is a 256-entry table lookup, so remapping 0..255 reads the table.
     */
    map = vw->vw_Par + VSK_P_MAP;
    pal = &buf->fb_Palette;
    if (pal->vp_Data != NULL && pal->vp_EntryCount > 0 &&
        priv->vs_PalRemap != NULL && host->fh_PalRemapBuild != NULL &&
        host->fh_PalRemapFrame != NULL &&
        host->fh_PalRemapBuild(host, priv->vs_PalRemap,
            (const UBYTE *)pal->vp_Data, pal->vp_EntryCount, NULL) == 0) {
        host->fh_PalRemapFrame(host, priv->vs_PalRemap, vw->vw_Ident,
            256UL, map);
    } else {
        for (i = 0; i < 256UL; i++) {
            map[i] = (UBYTE)i;
        }
    }
    return TRUE;
}

/*
 * Run vsk_render: frame -> dst (dstlen bytes). The parameter block is
 * filled in except for the target fields set here.
 */
static BOOL
VSinkKernelRender(struct VSinkWarp *vw, struct FFBuffer *buf,
    ULONG framelen, UBYTE *dst, ULONG dstlen)
{
    struct WasmArgs wa;
    ULONG args[2];
    LONG r;

    FFWarpArgs(&vw->vw_Warp, &wa, VW_RENDER);
    wa.wa_Args[1] = VSK_PARAMS;
    wa.wa_Args[3] = framelen;
    wa.wa_Args[5] = dstlen;
    FFWarpBuf(&wa, 0, (APTR)vw->vw_Par, VSK_PARAMS, WAB_IN, 0);
    FFWarpBuf(&wa, 1, buf->fb_Data, framelen, WAB_IN, 2);
    /* INOUT, not OUT: OUT would clear the whole bitmap first */
    FFWarpBuf(&wa, 2, (APTR)dst, dstlen, WAB_INOUT, 4);
    if (FFWarpCallAsync(&vw->vw_Warp, &wa) != WAERR_SUCCESS) {
        return FALSE;   /* logged by ff_warp.c */
    }
    r = (LONG)wa.wa_Result[0];
    if (r != VSK_OK) {
        vw->vw_KernelErrors++;
        if (vw->vw_KernelErrors <= 4) {
            args[0] = (ULONG)r;
            args[1] = 0;
            FFWarpLog(&vw->vw_Warp, FFLOG_ERROR, (CONST_STRPTR)
                "the Wasm kernel refused a frame (%ld)",
                (APTR)args);
        }
        return FALSE;
    }
    return TRUE;
}

static void
VSinkSetTarget(struct VSinkWarp *vw, UWORD outW, UWORD outH, ULONG sample,
    ULONG target, ULONG depth, ULONG modulo)
{
    VSinkPut32(vw->vw_Par + VSK_P_OUTW, (ULONG)outW);
    VSinkPut32(vw->vw_Par + VSK_P_OUTH, (ULONG)outH);
    VSinkPut32(vw->vw_Par + VSK_P_SAMPLE, sample);
    VSinkPut32(vw->vw_Par + VSK_P_TARGET, target);
    VSinkPut32(vw->vw_Par + VSK_P_DEPTH, depth);
    VSinkPut32(vw->vw_Par + VSK_P_MODULO, modulo);
}

/*
 * Can the kernel write bm's planes as one mapped block? Every plane
 * row must lie inside the first BytesPerRow bytes of its bitmap row,
 * which is what an interleaved BitMap looks like. Fills the plane
 * offsets into the parameter block and returns the block's length.
 */
static ULONG
VSinkPlanarSpan(struct VSinkWarp *vw, struct BitMap *bm, UWORD outW,
    UWORD outH)
{
    ULONG depth;
    ULONG nbytes;
    ULONG bpr;
    ULONG off;
    ULONG maxoff;
    ULONG p;
    UBYTE *base;

    depth = (ULONG)bm->Depth;
    bpr = (ULONG)bm->BytesPerRow;
    nbytes = ((ULONG)outW + 7UL) >> 3;
    base = (UBYTE *)bm->Planes[0];
    if (depth == 0 || depth > (ULONG)VSK_MAXDEPTH || base == NULL ||
        nbytes > bpr || (ULONG)outH > (ULONG)bm->Rows) {
        return 0;
    }
    maxoff = 0;
    for (p = 0; p < 8UL; p++) {
        off = 0;
        if (p < depth) {
            if ((UBYTE *)bm->Planes[p] < base) {
                return 0;
            }
            off = (ULONG)((UBYTE *)bm->Planes[p] - base);
            if (off > bpr - nbytes) {
                return 0;
            }
            if (off > maxoff) {
                maxoff = off;
            }
        }
        VSinkPut32(vw->vw_Par + VSK_P_PLANES + p * 4UL, off);
    }
    return ((ULONG)outH - 1UL) * bpr + maxoff + nbytes;
}

LONG
VSinkRenderFrame(struct FFInstance *inst, struct VideoSinkPriv *priv,
    struct FFBuffer *buf, UWORD *pw, UWORD *ph, struct FFTime *prfMark)
{
    struct FFHost *host;
    struct VSinkWarp *vw;
    struct BitMap *bm;
    struct FFC2PRequest req;
    UWORD w;
    UWORD h;
    UWORD outW;
    UWORD outH;
    ULONG fmt;
    ULONG framelen;
    ULONG need;
    ULONG sample;
    ULONG span;
    ULONG maxW;
    ULONG maxH;
    ULONG fw;
    ULONG fh;
    BOOL ready;

    host = inst->fi_Host;
    vw = (struct VSinkWarp *)priv->vs_Render;
    w = *pw;
    h = *ph;
    need = (ULONG)w * (ULONG)h;
    if (buf->fb_Video.vf_PixelFormat == FFVF_RGB24) {
        fmt = VSK_FMT_RGB24;
        need = need * 3UL;
    } else if (buf->fb_Video.vf_PixelFormat == FFVF_YUV420P) {
        fmt = VSK_FMT_YUV420P;
        /* the furthest chroma byte the native loop reads, plus one */
        need = need + (need >> 2) + (((ULONG)h - 1UL) >> 1) *
            ((ULONG)w >> 1) + (((ULONG)w - 1UL) >> 1) + 1UL;
    } else if (buf->fb_Video.vf_PixelFormat == FFVF_CHUNKY8) {
        fmt = VSK_FMT_CHUNKY8;
    } else {
        return 1;
    }
    if (vw == NULL) {
        return 1;
    }
    /* Map what the frame holds, never past the buffer the producer gave */
    framelen = need;
    if (buf->fb_Size != 0 && buf->fb_Size < need) {
        framelen = buf->fb_Size;
    }
    ready = (BOOL)(buf->fb_Data != NULL &&
        VSinkPrepareFormat(priv, host, vw, buf, fmt));
    VSinkPut32(vw->vw_Par + VSK_P_FORMAT, fmt);
    VSinkPut32(vw->vw_Par + VSK_P_SRCW, (ULONG)w);
    VSinkPut32(vw->vw_Par + VSK_P_SRCH, (ULONG)h);

    if (!(priv->vs_UseC2P && priv->vs_C2P != NULL &&
            host->fh_C2PRender != NULL)) {
        priv->vs_PrfConv += VideoSinkLap(inst, host, prfMark);
        return 0;
    }

    /*
     * VideoSinkFitOffscreen: a frame larger than the off-screen bitmap
     * is shrunk to fit, keeping the aspect ratio, to a whole number of
     * 16-pixel words.
     */
    outW = w;
    outH = h;
    sample = VSK_SAMPLE_DIRECT;
    maxW = (ULONG)priv->vs_OffscreenW;
    maxH = (ULONG)priv->vs_OffscreenH;
    if (priv->vs_Chunky != NULL && maxW != 0 && maxH != 0 &&
        ((ULONG)w > maxW || (ULONG)h > maxH)) {
        if ((ULONG)w * maxH >= (ULONG)h * maxW) {
            fw = maxW;
            fh = ((ULONG)h * maxW) / (ULONG)w;
        } else {
            fh = maxH;
            fw = ((ULONG)w * maxH) / (ULONG)h;
        }
        fw &= ~15UL;
        if (fw != 0 && fh != 0) {
            outW = (UWORD)fw;
            outH = (UWORD)fh;
            sample = VSK_SAMPLE_FIX16;
        }
    }
    /* The C2P context's limits (Configure: 640 x 480) */
    if ((ULONG)outW > 640UL || (ULONG)outH > 480UL) {
        return 1;
    }

    bm = priv->vs_OffscreenBM;
    span = 0;
    if (bm != NULL) {
        span = VSinkPlanarSpan(vw, bm, outW, outH);
    }
    if (span != 0) {
        /* One pass, straight into the off-screen planes */
        if (ready) {
            VSinkSetTarget(vw, outW, outH, sample, VSK_TGT_PLANAR,
                (ULONG)bm->Depth, (ULONG)bm->BytesPerRow);
            /* the last frame's blit or scale may still read the bitmap */
            WaitBlit();
            (void)VSinkKernelRender(vw, buf, framelen,
                (UBYTE *)bm->Planes[0], span);
        }
        priv->vs_PrfConv += VideoSinkLap(inst, host, prfMark);
    } else {
        /*
         * No off-screen bitmap (C2P writes the window's) or one the
         * kernel cannot map: pens into vs_Chunky, then the engine C2P.
         */
        if (ready && priv->vs_Chunky != NULL) {
            VSinkSetTarget(vw, outW, outH, sample, VSK_TGT_CHUNKY, 0,
                (ULONG)outW);
            (void)VSinkKernelRender(vw, buf, framelen, priv->vs_Chunky,
                (ULONG)outW * (ULONG)outH);
        }
        priv->vs_PrfConv += VideoSinkLap(inst, host, prfMark);
        req.cr_Chunky = priv->vs_Chunky;
        req.cr_StartX = 0;
        req.cr_StartY = 0;
        req.cr_Width = outW;
        req.cr_Height = outH;
        req.cr_SrcModulo = 0;
        req.cr_Pad = 0;
        req.cr_Flags = FFC2PF_NO_TRAILING_RMW | FFC2PF_NO_LEADING_RMW;
        if (host->fh_C2PRender(host, priv->vs_C2P, &req) != 0) {
            return 1;
        }
    }
    priv->vs_PrfC2P += VideoSinkLap(inst, host, prfMark);
    *pw = outW;
    *ph = outH;
    return 0;
}
