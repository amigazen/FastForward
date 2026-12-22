/*
 * SPDX-License-Identifier: BSD-2-Clause
 * SPDX-FileCopyrightText: Copyright 2026 amigazen project
 */

/*
 * vsink_render.c - planar.sink's per-frame pixel work in 68k code: the
 * native implementation of vsink_render.h, linked into planar.sink.
 *
 * Frames are converted to pens in vs_Chunky (RGB24 through the engine
 * quantiser, YUV420P through the sink's YUV -> pen table, CHUNKY8
 * through the engine palette remap), then shrunk to fit the off-screen
 * bitmap and converted to planes by the engine's C2P. (RTG screens are
 * rtg.sink's.) This is the code planar_sink.c had inline;
 * vsink_render_warp.c does the same work in one Wasm kernel pass.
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

#include "vsink_priv.h"
#include "vsink_render.h"

/*
 * Shrink the decoded chunky frame in vs_Chunky in place so it fits the
 * offscreen BitMap, preserving the aspect ratio (nearest neighbour).
 * In-place is safe: every destination index y*fw+x is <= its source
 * index sy*w+sx because fw <= w, sy >= y and sx >= x, and rows and
 * pixels are written in increasing order.
 */
static void
VideoSinkFitOffscreen(struct VideoSinkPriv *priv, UWORD *pw, UWORD *ph)
{
    ULONG w;
    ULONG h;
    ULONG maxW;
    ULONG maxH;
    ULONG fw;
    ULONG fh;
    ULONG x;
    ULONG y;
    ULONG xStep;
    ULONG yStep;
    ULONG xPos;
    ULONG yPos;
    UBYTE *src;
    UBYTE *dst;

    w = (ULONG)*pw;
    h = (ULONG)*ph;
    maxW = (ULONG)priv->vs_OffscreenW;
    maxH = (ULONG)priv->vs_OffscreenH;
    if (priv->vs_Chunky == NULL || maxW == 0 || maxH == 0 ||
        (w <= maxW && h <= maxH)) {
        return;
    }
    /* Fit by whichever axis is tighter: compare w/maxW with h/maxH. */
    if (w * maxH >= h * maxW) {
        fw = maxW;
        fh = (h * maxW) / w;
    } else {
        fh = maxH;
        fw = (w * maxH) / h;
    }
    fw &= ~15UL;            /* keep C2P on whole 16-pixel words */
    if (fw == 0 || fh == 0) {
        return;
    }
    /* 16.16 fixed-point steps: two divides per frame, not per pixel. */
    xStep = (w << 16) / fw;
    yStep = (h << 16) / fh;
    yPos = 0;
    for (y = 0; y < fh; y++) {
        src = priv->vs_Chunky + (yPos >> 16) * w;
        dst = priv->vs_Chunky + y * fw;
        xPos = 0;
        for (x = 0; x < fw; x++) {
            dst[x] = src[xPos >> 16];
            xPos += xStep;
        }
        yPos += yStep;
    }
    *pw = (UWORD)fw;
    *ph = (UWORD)fh;
}

static void
VideoSinkRenderRgb24(struct VideoSinkPriv *priv, struct FFHost *host,
    const UBYTE *rgb, UWORD w, UWORD h)
{
    if (priv->vs_Chunky == NULL || host == NULL || rgb == NULL ||
        w == 0 || h == 0 || priv->vs_Quant == NULL ||
        host->fh_QuantFrame == NULL) {
        return;
    }
    host->fh_QuantFrame(host, priv->vs_Quant, rgb, w, h, priv->vs_Chunky);
}

static void
VideoSinkRenderYuv420P(struct VideoSinkPriv *priv, struct FFHost *host,
    const UBYTE *planes, UWORD w, UWORD h)
{
    ULONG x;
    ULONG y;
    ULONG cw;
    UBYTE *lut;
    const UBYTE *tab;
    const UBYTE *y0;
    const UBYTE *y1;
    const UBYTE *up;
    const UBYTE *vp;
    UBYTE *d0;
    UBYTE *d1;
    ULONG ysize;
    ULONG uv;

    if (priv->vs_Chunky == NULL || planes == NULL || host == NULL ||
        priv->vs_Quant == NULL || host->fh_QuantRgb == NULL ||
        w == 0 || h == 0) {
        return;
    }

    /* The YUV -> pen table, built once per quant context */
    lut = VideoSinkYuvLut(priv, host);
    if (lut == NULL) {
        return;
    }

    ysize = (ULONG)w * (ULONG)h;
    cw = (ULONG)w >> 1;
    y0 = planes;
    up = planes + ysize;
    vp = up + (ysize >> 2);
    d0 = priv->vs_Chunky;
    for (y = 0; y < (ULONG)h; y += 2) {
        const UBYTE *ur;
        const UBYTE *vr;

        y1 = (y + 1 < (ULONG)h) ? y0 + w : NULL;
        d1 = d0 + w;
        ur = up;
        vr = vp;
        x = 0;
        if (y1 != NULL && (w & 3) == 0 &&
            (((ULONG)d0 | (ULONG)d1) & 3UL) == 0) {
            /*
             * Common case: two rows, four pixels (two chroma samples)
             * per step, written as one longword per row. Big-endian,
             * so the leftmost pixel is the top byte.
             */
            ULONG *l0;
            ULONG *l1;
            const UBYTE *t2;
            ULONG a;
            ULONG c;

            l0 = (ULONG *)d0;
            l1 = (ULONG *)d1;
            for (; x < (ULONG)w; x += 4) {
                tab = lut + (((ULONG)(ur[0] >> 3) << 5) |
                    (ULONG)(vr[0] >> 3));
                t2 = lut + (((ULONG)(ur[1] >> 3) << 5) |
                    (ULONG)(vr[1] >> 3));
                ur += 2;
                vr += 2;
                a = ((ULONG)tab[(ULONG)(y0[x] >> 2) << 10] << 24) |
                    ((ULONG)tab[(ULONG)(y0[x + 1] >> 2) << 10] << 16) |
                    ((ULONG)t2[(ULONG)(y0[x + 2] >> 2) << 10] << 8) |
                    (ULONG)t2[(ULONG)(y0[x + 3] >> 2) << 10];
                c = ((ULONG)tab[(ULONG)(y1[x] >> 2) << 10] << 24) |
                    ((ULONG)tab[(ULONG)(y1[x + 1] >> 2) << 10] << 16) |
                    ((ULONG)t2[(ULONG)(y1[x + 2] >> 2) << 10] << 8) |
                    (ULONG)t2[(ULONG)(y1[x + 3] >> 2) << 10];
                *l0++ = a;
                *l1++ = c;
            }
        }
        for (; x + 1 < (ULONG)w; x += 2) {
            uv = ((ULONG)(*ur++ >> 3) << 5) | (ULONG)(*vr++ >> 3);
            tab = lut + uv;
            d0[x] = tab[(ULONG)(y0[x] >> 2) << 10];
            d0[x + 1] = tab[(ULONG)(y0[x + 1] >> 2) << 10];
            if (y1 != NULL) {
                d1[x] = tab[(ULONG)(y1[x] >> 2) << 10];
                d1[x + 1] = tab[(ULONG)(y1[x + 1] >> 2) << 10];
            }
        }
        if (x < (ULONG)w) {
            /* Odd width: last column shares the previous chroma. */
            uv = ((ULONG)(*ur >> 3) << 5) | (ULONG)(*vr >> 3);
            tab = lut + uv;
            d0[x] = tab[(ULONG)(y0[x] >> 2) << 10];
            if (y1 != NULL) {
                d1[x] = tab[(ULONG)(y1[x] >> 2) << 10];
            }
        }
        y0 += (ULONG)w << 1;
        d0 += (ULONG)w << 1;
        up += cw;
        vp += cw;
    }
}

static void
VideoSinkRenderChunky8(struct VideoSinkPriv *priv, struct FFHost *host,
    const UBYTE *chunky, const struct FFVideoPalette *pal, UWORD w, UWORD h)
{
    ULONG pixels;
    const UBYTE *rgbpal;
    ULONG count;

    if (priv->vs_Chunky == NULL || chunky == NULL || host == NULL ||
        w == 0 || h == 0) {
        return;
    }
    pixels = (ULONG)w * (ULONG)h;
    if (pal != NULL && pal->vp_Data != NULL && pal->vp_EntryCount > 0 &&
        priv->vs_PalRemap != NULL && host->fh_PalRemapBuild != NULL &&
        host->fh_PalRemapFrame != NULL) {
        rgbpal = (const UBYTE *)pal->vp_Data;
        count = pal->vp_EntryCount;
        if (host->fh_PalRemapBuild(host, priv->vs_PalRemap, rgbpal,
                count, NULL) == 0) {
            host->fh_PalRemapFrame(host, priv->vs_PalRemap, chunky,
                pixels, priv->vs_Chunky);
        } else {
            CopyMem((APTR)chunky, (APTR)priv->vs_Chunky, pixels);
        }
    } else {
        CopyMem((APTR)chunky, (APTR)priv->vs_Chunky, pixels);
    }
}

BOOL
VSinkRenderOpen(struct VideoSinkPriv *priv, struct FFHost *host)
{
    (void)priv;
    (void)host;
    return TRUE;
}

void
VSinkRenderClose(struct VideoSinkPriv *priv, struct FFHost *host)
{
    (void)priv;
    (void)host;
}

LONG
VSinkRenderFrame(struct FFInstance *inst, struct VideoSinkPriv *priv,
    struct FFBuffer *buf, UWORD *pw, UWORD *ph, struct FFTime *prfMark)
{
    struct FFHost *host;
    UWORD w;
    UWORD h;

    host = inst->fi_Host;
    w = *pw;
    h = *ph;
    if (buf->fb_Video.vf_PixelFormat == FFVF_RGB24) {
        VideoSinkRenderRgb24(priv, host, (const UBYTE *)buf->fb_Data, w, h);
    } else if (buf->fb_Video.vf_PixelFormat == FFVF_YUV420P) {
        VideoSinkRenderYuv420P(priv, host, (const UBYTE *)buf->fb_Data, w, h);
    } else if (buf->fb_Video.vf_PixelFormat == FFVF_CHUNKY8) {
        VideoSinkRenderChunky8(priv, host, (const UBYTE *)buf->fb_Data,
            &buf->fb_Palette, w, h);
    } else {
        return 1;
    }
    priv->vs_PrfConv += VideoSinkLap(inst, host, prfMark);
    if (priv->vs_UseC2P && priv->vs_C2P != NULL && host->fh_C2PRender != NULL) {
        struct FFC2PRequest req;

        /*
         * The offscreen BitMap and C2P context are sized once in
         * Configure (640x480). A larger frame (720x486 QuickTime) was
         * rejected by C2PRender with OUT_OF_RANGE and the stale
         * offscreen was blitted instead, so the viewport just flickered.
         * Shrink such frames to fit, keeping the aspect ratio.
         */
        VideoSinkFitOffscreen(priv, &w, &h);

        req.cr_Chunky = priv->vs_Chunky;
        req.cr_StartX = 0;
        req.cr_StartY = 0;
        req.cr_Width = w;
        req.cr_Height = h;
        req.cr_SrcModulo = 0;
        req.cr_Pad = 0;
        req.cr_Flags = FFC2PF_NO_TRAILING_RMW | FFC2PF_NO_LEADING_RMW;
        if (host->fh_C2PRender(host, priv->vs_C2P, &req) != 0) {
            /* Nothing was converted: do not blit the stale bitmap. */
            return 1;
        }
        priv->vs_PrfC2P += VideoSinkLap(inst, host, prfMark);
    }
    *pw = w;
    *ph = h;
    return 0;
}
