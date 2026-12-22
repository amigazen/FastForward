/*
 * SPDX-License-Identifier: BSD-2-Clause
 * SPDX-FileCopyrightText: Copyright 2026 amigazen project
 */

/*
 * vsink_kernel.c - planar.sink's per-pixel work as a WARP Wasm kernel
 *
 * For wasm/planar.sink. The 68k side is plugins/vsink_render_warp.c; the
 * contract is plugins/vsink_kabi.h. One pass per frame: every output
 * pixel is sampled from the decoded frame (I420, RGB24 or chunky 8),
 * mapped to a pen through the table the 68k side built, and written
 * either as a chunky byte or straight into the bitplanes of the sink's
 * off-screen BitMap. No intermediate chunky frame.
 *
 * Bit-exact with the native build:
 *   - pens: VideoSinkRenderYuv420P's LUT index, FFQuantFrame's 15-bit
 *     index, FFPalRemapFrame's table;
 *   - sampling: VideoSinkFitOffscreen's 16.16 steps, VideoSinkWriteChunky8's
 *     crop and x * src / dst stretch;
 *   - planes: ff_c2p.c with StartX 0 and FFC2PF_NO_TRAILING_RMW: bytes
 *     0 .. (w + 7) / 8 - 1 of each row of planes 0 .. depth - 1, the
 *     leftmost pixel in bit 7, the bits after the last pixel 0. Nothing
 *     else in the bitmap is touched.
 *
 * The kernel needs no heap: the tables and a row's sample map live in
 * static data. Each group of 8 pens is built in a register, transposed
 * to 8 plane bytes and stored; nothing goes through a chunky buffer.
 */

#include "warpkernel.h"
#include "vsink_kabi.h"

/* An unaligned 64-bit load. (memcpy would not do: with -ffreestanding
 * clang leaves it a call to the imported memcpy, one host call per 8
 * pixels.) Little-endian, like every Wasm load. */
typedef wk_u64 wk_u64u __attribute__((aligned(1), may_alias));

static wk_u8 YuvLut[VSK_LUT_YUV_BYTES];
static wk_u8 RgbLut[VSK_LUT_RGB_BYTES];
static int HaveYuv;
static int HaveRgb;

/* Frame x for each output x, built once per call */
static wk_u32 XMap[VSK_MAXWIDTH + 1];

WARP_EXPORT(vsk_set_lut)
wk_s32 vsk_set_lut(wk_u32 which, const wk_u8 *data, wk_u32 len)
{
    if (which == VSK_LUT_YUV && data && len >= VSK_LUT_YUV_BYTES) {
        memcpy(YuvLut, data, VSK_LUT_YUV_BYTES);
        HaveYuv = 1;
        return VSK_OK;
    }
    if (which == VSK_LUT_RGB && data && len >= VSK_LUT_RGB_BYTES) {
        memcpy(RgbLut, data, VSK_LUT_RGB_BYTES);
        HaveRgb = 1;
        return VSK_OK;
    }
    return VSK_ERR_ARGS;
}

/* Frame coordinate for output coordinate i (0 <= i < out) */
static wk_u32 Sample(wk_u32 mode, wk_u32 i, wk_u32 src, wk_u32 out,
                     wk_u32 step)
{
    if (mode == VSK_SAMPLE_FIX16)
        return (i * step) >> 16;
    if (mode == VSK_SAMPLE_DIV)
        return (i * src) / out;
    return i;
}

/* Read a frame byte, 0 past the mapped end (odd sizes only; see below) */
static inline wk_u8 Byte(const wk_u8 *f, wk_u32 len, wk_u32 i)
{
    return (i < len) ? f[i] : 0;
}

/* What one output row reads: the frame row(s) for sy */
struct Row {
    const wk_u8 *y;     /* YUV: Y row; RGB24: pixel row; CHUNKY8: index row */
    const wk_u8 *u;
    const wk_u8 *v;
    const wk_u8 *f;     /* YUV unsafe path: the frame and offsets */
    wk_u32 flen, yo, uo, vo;
    const wk_u8 *map;   /* CHUNKY8 */
};

enum { K_YUV, K_YUVSAFE, K_RGB, K_CHUNKY };

/*
 * The pen of output pixel x. kind and direct are constants at every
 * call site, so each row loop below is compiled for one combination.
 */
static inline __attribute__((always_inline))
wk_u32 Pen(int kind, int direct, struct Row r, wk_u32 x)
{
    wk_u32 sx = direct ? x : XMap[x];
    wk_u32 c = sx >> 1;

    if (kind == K_YUV)
        return YuvLut[((wk_u32)(r.y[sx] >> 2) << 10) |
                      ((wk_u32)(r.u[c] >> 3) << 5) | (wk_u32)(r.v[c] >> 3)];
    if (kind == K_YUVSAFE)
        return YuvLut[((wk_u32)(Byte(r.f, r.flen, r.yo + sx) >> 2) << 10) |
                      ((wk_u32)(Byte(r.f, r.flen, r.uo + c) >> 3) << 5) |
                      (wk_u32)(Byte(r.f, r.flen, r.vo + c) >> 3)];
    if (kind == K_RGB) {
        const wk_u8 *p = r.y + sx * 3;
        return RgbLut[(wk_u32)(p[0] >> 3) | ((wk_u32)(p[1] >> 3) << 5) |
                      ((wk_u32)(p[2] >> 3) << 10)];
    }
    return r.map[r.y[sx]];
}

/*
 * Pens x0 .. x0 + 7 as a bit matrix, pixel 0 in the top byte, then
 * transposed: plane p's byte (leftmost pixel in bit 7) is byte p.
 * Pixels at or past outw are 0, as ff_c2p.c's trailing byte without RMW.
 */
static inline __attribute__((always_inline))
wk_u64 Group(int kind, int direct, struct Row r, wk_u32 x0,
             wk_u32 outw)
{
    wk_u64 g = 0;
    wk_u64 t;
    int k;

    if (kind == K_YUV && direct && x0 + 8 <= outw) {
        /* The common case: 8 Y bytes in one load, one chroma pair per
         * two pixels (x0 is even, so pixels 2k and 2k+1 share it) */
        wk_u64 yq = *(const wk_u64u *)(r.y + x0);
        for (k = 0; k < 4; k++) {
            const wk_u8 *tab = YuvLut +
                (((wk_u32)(r.u[(x0 >> 1) + k] >> 3) << 5) |
                 (wk_u32)(r.v[(x0 >> 1) + k] >> 3));
            g = (g << 16) |
                ((wk_u64)tab[((wk_u32)(yq >> (16 * k + 2)) & 63) << 10] << 8) |
                (wk_u64)tab[((wk_u32)(yq >> (16 * k + 10)) & 63) << 10];
        }
    } else if (x0 + 8 <= outw) {
        for (k = 0; k < 8; k++)
            g = (g << 8) | Pen(kind, direct, r, x0 + k);
    } else {
        for (k = 0; k < 8; k++)
            g = (g << 8) | ((x0 + k < outw) ? Pen(kind, direct, r, x0 + k) : 0);
    }
    t = (g ^ (g >> 7)) & 0x00AA00AA00AA00AAULL;
    g = g ^ t ^ (t << 7);
    t = (g ^ (g >> 14)) & 0x0000CCCC0000CCCCULL;
    g = g ^ t ^ (t << 14);
    t = (g ^ (g >> 28)) & 0x00000000F0F0F0F0ULL;
    g = g ^ t ^ (t << 28);
    return g;
}

/* One row into the planes: bytes 0 .. (outw + 7) / 8 - 1 of planes
 * 0 .. depth - 1 (pl[p] is plane p's row). */
static inline __attribute__((always_inline))
void RowPlanar(int kind, int direct, struct Row r, wk_u32 outw,
               wk_u32 depth, wk_u8 *const *pl)
{
    wk_u32 nbytes = (outw + 7) >> 3;
    wk_u32 b;
    wk_u8 *p0 = pl[0], *p1 = pl[1], *p2 = pl[2], *p3 = pl[3];
    wk_u8 *p4 = pl[4], *p5 = pl[5], *p6 = pl[6], *p7 = pl[7];

    if (depth == 8) {
        for (b = 0; b < nbytes; b++) {
            wk_u64 g = Group(kind, direct, r, b << 3, outw);
            p0[b] = (wk_u8)g;         p1[b] = (wk_u8)(g >> 8);
            p2[b] = (wk_u8)(g >> 16); p3[b] = (wk_u8)(g >> 24);
            p4[b] = (wk_u8)(g >> 32); p5[b] = (wk_u8)(g >> 40);
            p6[b] = (wk_u8)(g >> 48); p7[b] = (wk_u8)(g >> 56);
        }
        return;
    }
    for (b = 0; b < nbytes; b++) {
        wk_u64 g = Group(kind, direct, r, b << 3, outw);
        switch (depth) {
        case 7: p6[b] = (wk_u8)(g >> 48); /* fall through */
        case 6: p5[b] = (wk_u8)(g >> 40); /* fall through */
        case 5: p4[b] = (wk_u8)(g >> 32); /* fall through */
        case 4: p3[b] = (wk_u8)(g >> 24); /* fall through */
        case 3: p2[b] = (wk_u8)(g >> 16); /* fall through */
        case 2: p1[b] = (wk_u8)(g >> 8);  /* fall through */
        default: p0[b] = (wk_u8)g;
        }
    }
}

static inline __attribute__((always_inline))
void RowChunky(int kind, int direct, struct Row r, wk_u32 outw,
               wk_u8 *d)
{
    wk_u32 x;

    for (x = 0; x < outw; x++)
        d[x] = (wk_u8)Pen(kind, direct, r, x);
}

/* One output row, specialised on the format and on direct sampling */
static void DoRow(int kind, int direct, const struct Row *rp, wk_u32 outw,
                  int planar, wk_u32 depth, wk_u8 *const *pl, wk_u8 *d)
{
    struct Row r = *rp;   /* in locals: plane stores cannot alias it */
#define DO_ROW(K, D) \
    do { \
        if (planar) \
            RowPlanar(K, D, r, outw, depth, pl); \
        else \
            RowChunky(K, D, r, outw, d); \
    } while (0)
    switch (kind * 2 + (direct ? 1 : 0)) {
    case K_YUV * 2:         DO_ROW(K_YUV, 0); break;
    case K_YUV * 2 + 1:     DO_ROW(K_YUV, 1); break;
    case K_YUVSAFE * 2:     DO_ROW(K_YUVSAFE, 0); break;
    case K_YUVSAFE * 2 + 1: DO_ROW(K_YUVSAFE, 1); break;
    case K_RGB * 2:         DO_ROW(K_RGB, 0); break;
    case K_RGB * 2 + 1:     DO_ROW(K_RGB, 1); break;
    case K_CHUNKY * 2:      DO_ROW(K_CHUNKY, 0); break;
    default:                DO_ROW(K_CHUNKY, 1); break;
    }
#undef DO_ROW
}

WARP_EXPORT(vsk_render)
wk_s32 vsk_render(const wk_u8 *par, wk_u32 parlen, const wk_u8 *frame,
                  wk_u32 framelen, wk_u8 *dst, wk_u32 dstlen)
{
    wk_u32 fmt, w, h, outw, outh, mode, target, depth, modulo;
    wk_u32 planeoff[VSK_MAXDEPTH];
    wk_u8 *planes[VSK_MAXDEPTH];
    wk_u32 maxoff, need, xstep, ystep, x, y, p;
    int safe, direct, kind;

    if (!par || parlen < VSK_PARAMS || !frame || !dst)
        return VSK_ERR_ARGS;
    fmt = warp_load_be32(par + VSK_P_FORMAT);
    w = warp_load_be32(par + VSK_P_SRCW);
    h = warp_load_be32(par + VSK_P_SRCH);
    outw = warp_load_be32(par + VSK_P_OUTW);
    outh = warp_load_be32(par + VSK_P_OUTH);
    mode = warp_load_be32(par + VSK_P_SAMPLE);
    target = warp_load_be32(par + VSK_P_TARGET);
    depth = warp_load_be32(par + VSK_P_DEPTH);
    modulo = warp_load_be32(par + VSK_P_MODULO);
    if (w == 0 || h == 0 || outw == 0 || outh == 0 ||
        w > VSK_MAXWIDTH || h > VSK_MAXWIDTH ||
        outw > VSK_MAXWIDTH || outh > VSK_MAXWIDTH ||
        mode > VSK_SAMPLE_DIV)
        return VSK_ERR_ARGS;
    if (mode == VSK_SAMPLE_DIRECT && (outw > w || outh > h))
        return VSK_ERR_ARGS;

    /* The frame must hold every pixel the sampling can reach */
    if (fmt == VSK_FMT_YUV420P) {
        if (!HaveYuv)
            return VSK_ERR_NOLUT;
        /* Y must be complete; the chroma reads of odd sizes run past the
         * planes exactly as in the native code, and read 0 past the
         * mapped end (Byte()) instead of whatever follows the buffer. */
        if (framelen < w * h)
            return VSK_ERR_ARGS;
        {
            wk_u32 ysize = w * h;
            wk_u32 cl = ((h - 1) >> 1) * (w >> 1) + ((w - 1) >> 1);
            safe = (ysize + (ysize >> 2) + cl < framelen);
        }
    } else if (fmt == VSK_FMT_RGB24) {
        if (!HaveRgb)
            return VSK_ERR_NOLUT;
        if (framelen / 3 < w * h)
            return VSK_ERR_ARGS;
        safe = 1;
    } else if (fmt == VSK_FMT_CHUNKY8) {
        if (framelen < w * h)
            return VSK_ERR_ARGS;
        safe = 1;
    } else {
        return VSK_ERR_ARGS;
    }

    /* The output must fit dst */
    if (target == VSK_TGT_PLANAR) {
        if (depth == 0 || depth > VSK_MAXDEPTH)
            return VSK_ERR_ARGS;
        maxoff = 0;
        for (p = 0; p < depth; p++) {
            planeoff[p] = warp_load_be32(par + VSK_P_PLANES + p * 4);
            if (planeoff[p] > maxoff)
                maxoff = planeoff[p];
        }
        need = (outh - 1) * modulo + maxoff + ((outw + 7) >> 3);
    } else if (target == VSK_TGT_CHUNKY) {
        if (modulo < outw)
            return VSK_ERR_ARGS;
        need = (outh - 1) * modulo + outw;
    } else {
        return VSK_ERR_ARGS;
    }
    if (dstlen < need)
        return VSK_ERR_SPACE;

    /* (w << 16) / outw as VideoSinkFitOffscreen computes it */
    xstep = (w << 16) / outw;
    ystep = (h << 16) / outh;
    direct = (mode == VSK_SAMPLE_DIRECT);
    if (!direct)
        for (x = 0; x < outw; x++)
            XMap[x] = Sample(mode, x, w, outw, xstep);
    kind = (fmt == VSK_FMT_YUV420P) ? (safe ? K_YUV : K_YUVSAFE) :
           (fmt == VSK_FMT_RGB24) ? K_RGB : K_CHUNKY;
    for (p = 0; p < VSK_MAXDEPTH; p++)
        planes[p] = 0;

    for (y = 0; y < outh; y++) {
        wk_u32 sy = Sample(mode, y, h, outh, ystep);
        struct Row r;

        if (fmt == VSK_FMT_YUV420P) {
            wk_u32 ysize = w * h;
            r.yo = sy * w;
            r.uo = ysize + (sy >> 1) * (w >> 1);
            r.vo = ysize + (ysize >> 2) + (sy >> 1) * (w >> 1);
            r.f = frame;
            r.flen = framelen;
            r.y = frame + r.yo;
            r.u = frame + r.uo;
            r.v = frame + r.vo;
        } else if (fmt == VSK_FMT_RGB24) {
            r.y = frame + sy * w * 3;
        } else {
            r.y = frame + sy * w;
            r.map = par + VSK_P_MAP;
        }
        if (target == VSK_TGT_PLANAR) {
            for (p = 0; p < depth; p++)
                planes[p] = dst + y * modulo + planeoff[p];
            DoRow(kind, direct, &r, outw, 1, depth, planes, 0);
        } else {
            DoRow(kind, direct, &r, outw, 0, 0, planes, dst + y * modulo);
        }
    }
    return VSK_OK;
}
