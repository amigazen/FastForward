/*
 * SPDX-License-Identifier: BSD-2-Clause
 * SPDX-FileCopyrightText: Copyright 2026 amigazen project
 */

/*
 * rtg_conv.c - rtg.sink's pixel converter
 *
 * Samples a decoded frame to the output size (nearest neighbour, both
 * ways) and writes it in an RTG pixel format: truecolour (15/16/24/32
 * bit, every cybergraphics PIXFMT) from I420 through BT.601, from RGB24
 * as it is, from chunky 8 through its palette; or pens (LUT8) through
 * the sink's pen tables. The rules are in rtg_kabi.h.
 *
 * Built twice from this one file: by SAS/C into the native rtg.sink
 * (rtg_render.c calls RtgConvert), and by clang into the Wasm kernel
 * (Source/wasm/rtg/rtg_kernel.c includes it with RTG_CONV_WASM). So
 * both builds write the same bytes. The code is plain C89 with no
 * library calls; the inner loops have no multiply or divide (the
 * 68000 build would call utility.library for each), only table
 * lookups, adds and shifts, and only byte stores (no alignment or
 * byte-order assumptions).
 */

#include "rtg_conv.h"

/* YUV -> RGB tables (rtg_kabi.h), built on first use */
static UBYTE RtgClip[RTK_CLIP_SIZE];
static LONG  RtgTabY[256];
static LONG  RtgTabRV[256];
static LONG  RtgTabGU[256];
static LONG  RtgTabGV[256];
static LONG  RtgTabBU[256];
static LONG  RtgTabsReady = 0;

static void
RtgInitTabs(void)
{
    LONG i;
    LONG v;

    /*
     * Two instances may get here at once; both write the same values,
     * and RtgTabsReady is set only after every entry is in place.
     */
    if (RtgTabsReady) {
        return;
    }
    for (i = 0; i < RTK_CLIP_SIZE; i++) {
        v = i - RTK_CLIP_BIAS;
        if (v < 0) {
            v = 0;
        } else if (v > 255) {
            v = 255;
        }
        RtgClip[i] = (UBYTE)v;
    }
    for (i = 0; i < 256; i++) {
        RtgTabY[i] = RTK_CY * (i - 16) + (RTK_CLIP_BIAS << 16) + 32768L;
        RtgTabRV[i] = RTK_CRV * (i - 128);
        RtgTabGU[i] = RTK_CGU * (i - 128);
        RtgTabGV[i] = RTK_CGV * (i - 128);
        RtgTabBU[i] = RTK_CBU * (i - 128);
    }
    RtgTabsReady = 1;
}

ULONG
RtgPixBytes(ULONG pix)
{
    return RTK_PIX_BYTES(pix);
}

/* A frame byte, 0 past the readable end (odd I420 sizes only) */
#define RTG_BYTE(f, len, i) ((ULONG)((i) < (len) ? (f)[(i)] : 0))

/*
 * Per-pixel fetches: set r, g, b (truecolour) from frame column sx of
 * the current row.
 */
#define RTG_FETCH_YUV \
    c = sx >> 1; \
    t = RtgTabY[yr[sx]]; \
    u = (ULONG)ur[c]; \
    v = (ULONG)vr[c]; \
    r = (ULONG)RtgClip[(ULONG)(t + RtgTabRV[v]) >> 16]; \
    g = (ULONG)RtgClip[(ULONG)(t - RtgTabGU[u] - RtgTabGV[v]) >> 16]; \
    b = (ULONG)RtgClip[(ULONG)(t + RtgTabBU[u]) >> 16]

#define RTG_FETCH_YUVSAFE \
    c = sx >> 1; \
    t = RtgTabY[f[yo + sx]]; \
    u = RTG_BYTE(f, flen, uo + c); \
    v = RTG_BYTE(f, flen, vo + c); \
    r = (ULONG)RtgClip[(ULONG)(t + RtgTabRV[v]) >> 16]; \
    g = (ULONG)RtgClip[(ULONG)(t - RtgTabGU[u] - RtgTabGV[v]) >> 16]; \
    b = (ULONG)RtgClip[(ULONG)(t + RtgTabBU[u]) >> 16]

#define RTG_FETCH_RGB \
    p = sr + sx + sx + sx; \
    r = (ULONG)p[0]; \
    g = (ULONG)p[1]; \
    b = (ULONG)p[2]

#define RTG_FETCH_PAL \
    c = pal[sr[sx]]; \
    r = (c >> 16) & 255UL; \
    g = (c >> 8) & 255UL; \
    b = c & 255UL

/* Per-pixel stores at d, which then moves on by the pixel size */
#define RTG_STORE_32 \
    d[oR] = (UBYTE)r; d[oG] = (UBYTE)g; d[oB] = (UBYTE)b; d[oA] = 0xFF; \
    d += 4

#define RTG_STORE_24 \
    d[oR] = (UBYTE)r; d[oG] = (UBYTE)g; d[oB] = (UBYTE)b; \
    d += 3

#define RTG_STORE_16 \
    c = ((r >> rl) << rs) | ((g >> gl) << gs) | ((b >> bl) << bs); \
    d[oH] = (UBYTE)(c >> 8); d[oL] = (UBYTE)c; \
    d += 2

#define RTG_ROW(FETCH, STORE) \
    for (x = 0; x < outw; x++) { \
        sx = xm[x]; \
        FETCH; \
        STORE; \
    }

#define RTG_ROWS(FETCH) \
    if (bpp == 4) { \
        RTG_ROW(FETCH, RTG_STORE_32) \
    } else if (bpp == 3) { \
        RTG_ROW(FETCH, RTG_STORE_24) \
    } else { \
        RTG_ROW(FETCH, RTG_STORE_16) \
    }

LONG
RtgConvert(struct RtgConv *rc)
{
    ULONG w;
    ULONG h;
    ULONG outw;
    ULONG outh;
    ULONG pix;
    ULONG bpp;
    ULONG modulo;
    ULONG flen;
    ULONG ysize;
    ULONG cw;
    ULONG x;
    ULONG y;
    ULONG sx;
    ULONG sy;
    ULONG q;
    ULONG rem;
    ULONG yrem;
    ULONG yo;
    ULONG uo;
    ULONG vo;
    ULONG c;
    ULONG u;
    ULONG v;
    ULONG r;
    ULONG g;
    ULONG b;
    ULONG oR;
    ULONG oG;
    ULONG oB;
    ULONG oA;
    ULONG oH;
    ULONG oL;
    ULONG rl;
    ULONG rs;
    ULONG gl;
    ULONG gs;
    ULONG bl;
    ULONG bs;
    LONG t;
    BOOL safe;
    const UBYTE *f;
    const UBYTE *yr;
    const UBYTE *ur;
    const UBYTE *vr;
    const UBYTE *sr;
    const UBYTE *p;
    const ULONG *pal;
    const UBYTE *lut;
    ULONG *xm;
    UBYTE *drow;
    UBYTE *d;

    if (rc == NULL || rc->rc_Frame == NULL || rc->rc_Dst == NULL ||
        rc->rc_XMap == NULL) {
        return RTK_ERR_ARGS;
    }
    w = rc->rc_SrcW;
    h = rc->rc_SrcH;
    outw = rc->rc_OutW;
    outh = rc->rc_OutH;
    pix = rc->rc_Pix;
    modulo = rc->rc_Modulo;
    f = rc->rc_Frame;
    flen = rc->rc_FrameLen;
    xm = rc->rc_XMap;
    if (w == 0 || h == 0 || outw == 0 || outh == 0 ||
        w > RTK_MAXDIM || h > RTK_MAXDIM ||
        outw > RTK_MAXDIM || outh > RTK_MAXDIM) {
        return RTK_ERR_ARGS;
    }
    bpp = RtgPixBytes(pix);
    if (bpp == 0) {
        return RTK_ERR_ARGS;
    }

    /* The frame must hold every pixel the sampling can reach */
    ysize = w * h;
    cw = w >> 1;
    safe = TRUE;
    if (rc->rc_Format == RTK_FMT_YUV420P) {
        /*
         * Y must be complete. The chroma of odd sizes reaches past the
         * planes (as in planar.sink); such reads give 0 past the end.
         */
        if (flen < ysize) {
            return RTK_ERR_ARGS;
        }
        safe = (BOOL)(ysize + (ysize >> 2) + ((h - 1) >> 1) * cw +
            ((w - 1) >> 1) < flen);
        if (pix == RTK_PIX_LUT8 && rc->rc_YuvPen == NULL) {
            return RTK_ERR_NOLUT;
        }
    } else if (rc->rc_Format == RTK_FMT_RGB24) {
        if (flen / 3UL < ysize) {
            return RTK_ERR_ARGS;
        }
        if (pix == RTK_PIX_LUT8 && rc->rc_RgbPen == NULL) {
            return RTK_ERR_NOLUT;
        }
    } else if (rc->rc_Format == RTK_FMT_CHUNKY8) {
        if (flen < ysize) {
            return RTK_ERR_ARGS;
        }
        if ((pix == RTK_PIX_LUT8 && rc->rc_Map == NULL) ||
            (pix != RTK_PIX_LUT8 && rc->rc_Pal == NULL)) {
            return RTK_ERR_ARGS;
        }
    } else {
        return RTK_ERR_ARGS;
    }

    /* The output must fit dst */
    if (modulo < outw * bpp ||
        rc->rc_DstLen < (outh - 1UL) * modulo + outw * bpp) {
        return RTK_ERR_SPACE;
    }

    RtgInitTabs();

    /* Frame column of each output column: x * w / outw, by steps */
    q = 0;
    rem = 0;
    for (x = 0; x < outw; x++) {
        xm[x] = q;
        rem += w;
        while (rem >= outw) {
            rem -= outw;
            q++;
        }
    }

    /* The packing of the output format */
    oR = 0; oG = 1; oB = 2; oA = 3; oH = 0; oL = 1;
    rl = 3; rs = 11; gl = 2; gs = 5; bl = 3; bs = 0;
    switch (pix) {
    case RTK_PIX_ARGB32:
        oA = 0; oR = 1; oG = 2; oB = 3;
        break;
    case RTK_PIX_BGRA32:
        oB = 0; oG = 1; oR = 2; oA = 3;
        break;
    case RTK_PIX_BGR24:
        oB = 0; oG = 1; oR = 2;
        break;
    case RTK_PIX_RGB15:
    case RTK_PIX_RGB15PC:
        rs = 10; gl = 3;
        break;
    case RTK_PIX_BGR15:
    case RTK_PIX_BGR15PC:
        bs = 10; gl = 3; rs = 0;
        break;
    case RTK_PIX_BGR16:
    case RTK_PIX_BGR16PC:
        bs = 11; rs = 0;
        break;
    default:
        /* RGBA32, RGB24, RGB16, RGB16PC, LUT8: the defaults above */
        break;
    }
    if (pix == RTK_PIX_RGB15PC || pix == RTK_PIX_BGR15PC ||
        pix == RTK_PIX_RGB16PC || pix == RTK_PIX_BGR16PC) {
        oH = 1;
        oL = 0;
    }

    pal = rc->rc_Pal;
    sy = 0;
    yrem = 0;
    drow = rc->rc_Dst;
    for (y = 0; y < outh; y++) {
        d = drow;
        yo = sy * w;
        uo = 0;
        vo = 0;
        yr = f + yo;
        ur = f;
        vr = f;
        sr = f + yo;
        if (rc->rc_Format == RTK_FMT_YUV420P) {
            uo = ysize + (sy >> 1) * cw;
            vo = ysize + (ysize >> 2) + (sy >> 1) * cw;
            if (safe) {
                ur = f + uo;
                vr = f + vo;
            }
        } else if (rc->rc_Format == RTK_FMT_RGB24) {
            sr = f + yo + yo + yo;
        }

        if (pix == RTK_PIX_LUT8) {
            if (rc->rc_Format == RTK_FMT_YUV420P) {
                lut = rc->rc_YuvPen;
                if (safe) {
                    for (x = 0; x < outw; x++) {
                        sx = xm[x];
                        c = sx >> 1;
                        d[x] = lut[((ULONG)(yr[sx] >> 2) << 10) |
                            ((ULONG)(ur[c] >> 3) << 5) |
                            (ULONG)(vr[c] >> 3)];
                    }
                } else {
                    for (x = 0; x < outw; x++) {
                        sx = xm[x];
                        c = sx >> 1;
                        d[x] = lut[((ULONG)(yr[sx] >> 2) << 10) |
                            ((RTG_BYTE(f, flen, uo + c) >> 3) << 5) |
                            (RTG_BYTE(f, flen, vo + c) >> 3)];
                    }
                }
            } else if (rc->rc_Format == RTK_FMT_RGB24) {
                lut = rc->rc_RgbPen;
                for (x = 0; x < outw; x++) {
                    sx = xm[x];
                    p = sr + sx + sx + sx;
                    d[x] = lut[(ULONG)(p[0] >> 3) |
                        ((ULONG)(p[1] >> 3) << 5) |
                        ((ULONG)(p[2] >> 3) << 10)];
                }
            } else {
                lut = rc->rc_Map;
                for (x = 0; x < outw; x++) {
                    d[x] = lut[sr[xm[x]]];
                }
            }
        } else if (rc->rc_Format == RTK_FMT_YUV420P) {
            if (safe) {
                RTG_ROWS(RTG_FETCH_YUV)
            } else {
                RTG_ROWS(RTG_FETCH_YUVSAFE)
            }
        } else if (rc->rc_Format == RTK_FMT_RGB24) {
            RTG_ROWS(RTG_FETCH_RGB)
        } else {
            RTG_ROWS(RTG_FETCH_PAL)
        }

        drow += modulo;
        yrem += h;
        while (yrem >= outh) {
            yrem -= outh;
            sy++;
        }
    }
    return RTK_OK;
}
