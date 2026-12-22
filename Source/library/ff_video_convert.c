/*
 * SPDX-License-Identifier: BSD-2-Clause
 * SPDX-FileCopyrightText: Copyright 2026 amigazen project
 *
 * ff_video_convert.c - engine RGB quantise and palette remap helpers.
 */

#include <exec/types.h>
#include <exec/memory.h>
#include <proto/exec.h>
#include <proto/graphics.h>
#include <proto/utility.h>

#include <graphics/gfx.h>

struct GfxBase *GfxBase = NULL;

#include <libraries/ffplugin.h>
#include <fastforward/ff_video_convert.h>

#define FFVC_CUBE_AXIS_COUNT 6

struct FFQuantContext {
    struct ColorMap *qc_ColorMap;
    UBYTE           *qc_Lut;
    UWORD            qc_CubePens[FFQUANT_CUBE_ENTRIES];
    UBYTE            qc_CubeOwned[FFQUANT_CUBE_ENTRIES];
};

struct FFPalRemapContext {
    struct ColorMap *pr_ColorMap;
    struct ColorMap *pr_PenMap;     /* the map pr_Owned pens came from */
    UBYTE            pr_Map[256];
    UBYTE            pr_Owned[256];  /* pen in pr_Map[i] is ours to release */
    UBYTE            pr_Pal[768];    /* palette pr_Map was built from */
    UWORD            pr_Count;
    UBYTE            pr_Built;
};

/* Give back the shared pens the last Build obtained. */
static void
FFPalRemapRelease(struct FFPalRemapContext *p)
{
    ULONG i;

    for (i = 0; i < 256UL; i++) {
        if (p->pr_Owned[i] != 0) {
            if (p->pr_PenMap != NULL) {
                ReleasePen(p->pr_PenMap, (ULONG)p->pr_Map[i]);
            }
            p->pr_Owned[i] = 0;
        }
    }
    p->pr_Built = 0;
}

static const UBYTE FFVC_CubeAxis[FFVC_CUBE_AXIS_COUNT] = {
    0, 51, 102, 153, 204, 255
};

static ULONG
FFVC_Color32(UBYTE c)
{
    ULONG v;

    v = (ULONG)c;
    return (v << 24) | (v << 16) | (v << 8) | v;
}

static BOOL
FFQuantBuildCube(struct FFQuantContext *ctx)
{
    ULONG pen;
    UWORD ri;
    UWORD gi;
    UWORD bi;
    UWORD cr;
    UWORD cg;
    UWORD cb;
    UWORD cell;
    UWORD lutIndex;

    if (ctx == NULL || ctx->qc_ColorMap == NULL) {
        return FALSE;
    }
    if (ctx->qc_Lut != NULL) {
        return TRUE;
    }
    ctx->qc_Lut = (UBYTE *)AllocMem(FFQUANT_LUT_BYTES, MEMF_ANY);
    if (ctx->qc_Lut == NULL) {
        return FALSE;
    }
    for (cr = 0; cr < FFVC_CUBE_AXIS_COUNT; cr++) {
        for (cg = 0; cg < FFVC_CUBE_AXIS_COUNT; cg++) {
            for (cb = 0; cb < FFVC_CUBE_AXIS_COUNT; cb++) {
                cell = (UWORD)(cr * 36U + cg * 6U + cb);
                pen = ObtainBestPen(ctx->qc_ColorMap,
                    FFVC_Color32(FFVC_CubeAxis[cr]),
                    FFVC_Color32(FFVC_CubeAxis[cg]),
                    FFVC_Color32(FFVC_CubeAxis[cb]),
                    OBP_Precision, PRECISION_IMAGE,
                    OBP_FailIfBad, FALSE,
                    TAG_DONE);
                if (pen == (ULONG)-1L) {
                    ctx->qc_CubePens[cell] = 0;
                    ctx->qc_CubeOwned[cell] = 0;
                } else {
                    ctx->qc_CubePens[cell] = (UWORD)pen;
                    ctx->qc_CubeOwned[cell] = 1;
                }
            }
        }
    }
    for (ri = 0; ri < 32; ri++) {
        cr = (UWORD)((ri * 5U + 15U) / 31U);
        for (gi = 0; gi < 32; gi++) {
            cg = (UWORD)((gi * 5U + 15U) / 31U);
            for (bi = 0; bi < 32; bi++) {
                cb = (UWORD)((bi * 5U + 15U) / 31U);
                cell = (UWORD)(cr * 36U + cg * 6U + cb);
                lutIndex = (UWORD)(ri | (gi << 5) | (bi << 10));
                ctx->qc_Lut[lutIndex] = (UBYTE)ctx->qc_CubePens[cell];
            }
        }
    }
    return TRUE;
}

APTR
FFQuantCreate(struct TagItem *tags)
{
    struct FFQuantContext *ctx;
    struct ColorMap *cmap;

    ctx = (struct FFQuantContext *)AllocMem(
        sizeof(struct FFQuantContext), MEMF_CLEAR | MEMF_ANY);
    if (ctx == NULL) {
        return NULL;
    }
    cmap = NULL;
    if (tags != NULL) {
        cmap = (struct ColorMap *)GetTagData(FFQUANTT_ColorMap, 0UL, tags);
    }
    ctx->qc_ColorMap = cmap;
    if (cmap != NULL) {
        if (!FFQuantBuildCube(ctx)) {
            FFQuantDispose(ctx);
            return NULL;
        }
    }
    return (APTR)ctx;
}

void
FFQuantDispose(APTR ctx)
{
    struct FFQuantContext *q;
    UWORD i;

    q = (struct FFQuantContext *)ctx;
    if (q == NULL) {
        return;
    }
    if (q->qc_ColorMap != NULL) {
        for (i = 0; i < FFQUANT_CUBE_ENTRIES; i++) {
            if (q->qc_CubeOwned[i] != 0) {
                ReleasePen(q->qc_ColorMap, (ULONG)q->qc_CubePens[i]);
            }
        }
    }
    if (q->qc_Lut != NULL) {
        FreeMem(q->qc_Lut, FFQUANT_LUT_BYTES);
    }
    FreeMem(q, sizeof(struct FFQuantContext));
}

void
FFQuantRgb(APTR ctx, UBYTE r, UBYTE g, UBYTE b, UBYTE *out_pen)
{
    struct FFQuantContext *q;
    UWORD lutIndex;

    q = (struct FFQuantContext *)ctx;
    if (q == NULL || q->qc_Lut == NULL || out_pen == NULL) {
        return;
    }
    lutIndex = (UWORD)((UWORD)(r >> 3) | ((UWORD)(g >> 3) << 5) |
        ((UWORD)(b >> 3) << 10));
    *out_pen = q->qc_Lut[lutIndex];
}

void
FFQuantFrame(APTR ctx, const UBYTE *rgb24, UWORD w, UWORD h,
    UBYTE *chunky_out)
{
    struct FFQuantContext *q;
    const UBYTE *lut;
    const UBYTE *src;
    UBYTE *dst;
    UBYTE *end;

    q = (struct FFQuantContext *)ctx;
    if (q == NULL || q->qc_Lut == NULL || rgb24 == NULL ||
        chunky_out == NULL || w == 0 || h == 0) {
        return;
    }
    /*
     * The frame is contiguous (stride = width), so walk it as one run.
     * The 15-bit LUT lookup is inlined: calling FFQuantRgb() per pixel
     * repeated the NULL checks and a function call for every pixel.
     */
    lut = q->qc_Lut;
    src = rgb24;
    dst = chunky_out;
    end = chunky_out + (ULONG)w * (ULONG)h;
    /* Four pixels per longword store while aligned and room remains. */
    if (((ULONG)dst & 3UL) == 0) {
        ULONG *ld;
        ULONG *lend;

        ld = (ULONG *)dst;
        lend = (ULONG *)(dst + (((ULONG)w * (ULONG)h) & ~3UL));
        while (ld < lend) {
            *ld++ =
                ((ULONG)lut[(UWORD)((UWORD)(src[0] >> 3) |
                    ((UWORD)(src[1] >> 3) << 5) |
                    ((UWORD)(src[2] >> 3) << 10))] << 24) |
                ((ULONG)lut[(UWORD)((UWORD)(src[3] >> 3) |
                    ((UWORD)(src[4] >> 3) << 5) |
                    ((UWORD)(src[5] >> 3) << 10))] << 16) |
                ((ULONG)lut[(UWORD)((UWORD)(src[6] >> 3) |
                    ((UWORD)(src[7] >> 3) << 5) |
                    ((UWORD)(src[8] >> 3) << 10))] << 8) |
                (ULONG)lut[(UWORD)((UWORD)(src[9] >> 3) |
                    ((UWORD)(src[10] >> 3) << 5) |
                    ((UWORD)(src[11] >> 3) << 10))];
            src += 12;
        }
        dst = (UBYTE *)ld;
    }
    while (dst < end) {
        *dst++ = lut[(UWORD)((UWORD)(src[0] >> 3) |
            ((UWORD)(src[1] >> 3) << 5) |
            ((UWORD)(src[2] >> 3) << 10))];
        src += 3;
    }
}

APTR
FFPalRemapCreate(struct TagItem *tags)
{
    struct FFPalRemapContext *ctx;
    struct ColorMap *cmap;

    ctx = (struct FFPalRemapContext *)AllocMem(
        sizeof(struct FFPalRemapContext), MEMF_CLEAR | MEMF_ANY);
    if (ctx == NULL) {
        return NULL;
    }
    cmap = NULL;
    if (tags != NULL) {
        cmap = (struct ColorMap *)GetTagData(FFPALREMAPT_ColorMap, 0UL, tags);
    }
    ctx->pr_ColorMap = cmap;
    return (APTR)ctx;
}

void
FFPalRemapDispose(APTR ctx)
{
    struct FFPalRemapContext *p;

    p = (struct FFPalRemapContext *)ctx;
    if (p == NULL) {
        return;
    }
    FFPalRemapRelease(p);
    FreeMem(p, sizeof(struct FFPalRemapContext));
}

LONG
FFPalRemapBuild(APTR ctx, const UBYTE *rgb888, ULONG count,
    APTR colormap)
{
    struct FFPalRemapContext *p;
    struct ColorMap *cmap;
    ULONG i;
    ULONG pen;
    UBYTE r;
    UBYTE g;
    UBYTE b;

    p = (struct FFPalRemapContext *)ctx;
    if (p == NULL || rgb888 == NULL) {
        return -1;
    }
    cmap = (struct ColorMap *)colormap;
    if (cmap == NULL) {
        cmap = p->pr_ColorMap;
    }
    if (cmap == NULL) {
        return -1;
    }
    if (count > 256UL) {
        count = 256UL;
    }
    /*
     * Codecs hand the palette over with every frame. ObtainBestPen()
     * per entry per frame was most of CDXL's render time, and the
     * pens were never released, so each frame leaked a share count
     * on up to 256 pens. Rebuild only when the palette changes.
     */
    if (p->pr_Built != 0 && p->pr_PenMap == cmap &&
        (ULONG)p->pr_Count == count) {
        for (i = 0; i < count * 3UL; i++) {
            if (p->pr_Pal[i] != rgb888[i]) {
                break;
            }
        }
        if (i == count * 3UL) {
            return 0;
        }
    }
    FFPalRemapRelease(p);
    p->pr_PenMap = cmap;
    for (i = 0; i < count; i++) {
        r = rgb888[i * 3 + 0];
        g = rgb888[i * 3 + 1];
        b = rgb888[i * 3 + 2];
        pen = ObtainBestPen(cmap,
            FFVC_Color32(r), FFVC_Color32(g), FFVC_Color32(b),
            OBP_Precision, PRECISION_IMAGE,
            OBP_FailIfBad, FALSE,
            TAG_DONE);
        if (pen == (ULONG)-1L) {
            p->pr_Map[i] = 0;
        } else {
            p->pr_Map[i] = (UBYTE)pen;
            p->pr_Owned[i] = 1;
        }
    }
    for (i = count; i < 256UL; i++) {
        p->pr_Map[i] = 0;
    }
    CopyMem((APTR)rgb888, (APTR)p->pr_Pal, count * 3UL);
    p->pr_Count = (UWORD)count;
    p->pr_Built = 1;
    return 0;
}

void
FFPalRemapFrame(APTR ctx, const UBYTE *chunky_in, ULONG pixels,
    UBYTE *chunky_out)
{
    struct FFPalRemapContext *p;
    ULONG i;
    UBYTE idx;

    p = (struct FFPalRemapContext *)ctx;
    if (p == NULL || p->pr_Built == 0 || chunky_in == NULL ||
        chunky_out == NULL) {
        return;
    }
    for (i = 0; i < pixels; i++) {
        idx = chunky_in[i];
        chunky_out[i] = p->pr_Map[idx];
    }
}
