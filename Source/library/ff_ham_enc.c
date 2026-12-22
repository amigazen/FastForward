/*
 * SPDX-License-Identifier: BSD-2-Clause
 * SPDX-FileCopyrightText: Copyright 2026 amigazen project
 *
 * ff_ham_enc.c - RGB24 to HAM6/HAM8 chunky encoder for ham.sink.
 */

#include <exec/types.h>
#include <exec/memory.h>
#include <proto/exec.h>

#include <fastforward/ff_ham_enc.h>

struct FFHamEncContext {
    UBYTE he_Pad;
};

static ULONG
FFHamFindPaletteIndex(const UBYTE *palette_rgb, ULONG pal_count,
    UBYTE r, UBYTE g, UBYTE b)
{
    ULONG i;
    ULONG best;
    ULONG dist;
    ULONG best_dist;
    LONG dr;
    LONG dg;
    LONG db;

    best = 0;
    best_dist = 0xFFFFFFFFUL;
    if (palette_rgb == NULL || pal_count == 0) {
        return 0;
    }
    for (i = 0; i < pal_count; i++) {
        dr = (LONG)r - (LONG)palette_rgb[i * 3 + 0];
        dg = (LONG)g - (LONG)palette_rgb[i * 3 + 1];
        db = (LONG)b - (LONG)palette_rgb[i * 3 + 2];
        dist = (ULONG)(dr * dr + dg * dg + db * db);
        if (dist < best_dist) {
            best_dist = dist;
            best = i;
        }
    }
    return best;
}

APTR
FFHamEncCreate(void)
{
    struct FFHamEncContext *ctx;

    ctx = (struct FFHamEncContext *)AllocMem(
        sizeof(struct FFHamEncContext), MEMF_CLEAR | MEMF_ANY);
    return (APTR)ctx;
}

void
FFHamEncDispose(APTR ctx)
{
    if (ctx != NULL) {
        FreeMem(ctx, sizeof(struct FFHamEncContext));
    }
}

LONG
FFHamEncodeRgb24(APTR ctx, const UBYTE *rgb24, UWORD w, UWORD h,
    const UBYTE *palette_rgb, ULONG pal_count, UBYTE depth,
    UBYTE *ham_out)
{
    ULONG y;
    ULONG x;
    UBYTE r;
    UBYTE g;
    UBYTE b;
    UBYTE hr;
    UBYTE hg;
    UBYTE hb;
    UBYTE best_r;
    UBYTE best_g;
    UBYTE best_b;
    ULONG idx;
    UBYTE code;
    UBYTE data;
    ULONG err;
    ULONG best_err;
    const UBYTE *src;
    UBYTE *dst;
    UBYTE use_ham6;

    (void)ctx;
    if (rgb24 == NULL || ham_out == NULL || w == 0 || h == 0) {
        return -1;
    }
    use_ham6 = (UBYTE)(depth <= 6U);
    for (y = 0; y < (ULONG)h; y++) {
        src = rgb24 + y * (ULONG)w * 3UL;
        dst = ham_out + y * (ULONG)w;
        if (palette_rgb != NULL && pal_count > 0) {
            r = palette_rgb[0];
            g = palette_rgb[1];
            b = palette_rgb[2];
        } else {
            r = 0;
            g = 0;
            b = 0;
        }
        for (x = 0; x < (ULONG)w; x++) {
            hr = src[x * 3 + 0];
            hg = src[x * 3 + 1];
            hb = src[x * 3 + 2];
            best_err = 0xFFFFFFFFUL;
            code = 0;
            data = 0;
            idx = FFHamFindPaletteIndex(palette_rgb, pal_count, hr, hg, hb);
            if (use_ham6) {
                if (idx < 16UL) {
                    err = 0;
                    best_err = err;
                    code = 0;
                    data = (UBYTE)idx;
                    r = palette_rgb[idx * 3 + 0];
                    g = palette_rgb[idx * 3 + 1];
                    b = palette_rgb[idx * 3 + 2];
                }
                best_r = (UBYTE)(hr >> 4);
                err = (ULONG)((hr - (best_r << 4)) * (hr - (best_r << 4)));
                if (err < best_err) {
                    best_err = err;
                    code = 2;
                    data = best_r;
                    r = (UBYTE)(best_r << 4);
                }
                best_g = (UBYTE)(hg >> 4);
                err = (ULONG)((hg - (best_g << 4)) * (hg - (best_g << 4)));
                if (err < best_err) {
                    best_err = err;
                    code = 3;
                    data = best_g;
                    g = (UBYTE)(best_g << 4);
                }
                best_b = (UBYTE)(hb >> 4);
                err = (ULONG)((hb - (best_b << 4)) * (hb - (best_b << 4)));
                if (err < best_err) {
                    best_err = err;
                    code = 1;
                    data = best_b;
                    b = (UBYTE)(best_b << 4);
                }
                dst[x] = (UBYTE)((code << 4) | (data & 0x0FU));
            } else {
                if (idx < 64UL) {
                    best_err = 0;
                    code = 0;
                    data = (UBYTE)idx;
                    r = palette_rgb[idx * 3 + 0];
                    g = palette_rgb[idx * 3 + 1];
                    b = palette_rgb[idx * 3 + 2];
                }
                best_r = (UBYTE)(hr >> 2);
                err = (ULONG)((hr - (best_r << 2)) * (hr - (best_r << 2)));
                if (err < best_err) {
                    best_err = err;
                    code = 2;
                    data = best_r;
                    r = (UBYTE)(best_r << 2);
                }
                best_g = (UBYTE)(hg >> 2);
                err = (ULONG)((hg - (best_g << 2)) * (hg - (best_g << 2)));
                if (err < best_err) {
                    best_err = err;
                    code = 3;
                    data = best_g;
                    g = (UBYTE)(best_g << 2);
                }
                best_b = (UBYTE)(hb >> 2);
                err = (ULONG)((hb - (best_b << 2)) * (hb - (best_b << 2)));
                if (err < best_err) {
                    best_err = err;
                    code = 1;
                    data = best_b;
                    b = (UBYTE)(best_b << 2);
                }
                dst[x] = (UBYTE)((code << 6) | (data & 0x3FU));
            }
        }
    }
    return 0;
}
