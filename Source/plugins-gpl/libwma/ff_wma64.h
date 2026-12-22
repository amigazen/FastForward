/*
 * SPDX-License-Identifier: GPL-2.0-or-later
 * ff_wma64.h - 64-bit arithmetic without a 64-bit type, for the
 * vendored Rockbox libwma built with FF_WMA_NO_INT64 (SAS/C 6.58 has
 * no long long).
 *
 * ffw64 is a two's complement 64-bit value as two 32-bit halves; each
 * operation states whether it treats it as signed or unsigned. Products
 * are built from four 16x16->32 partial products (MULU.W on a 68000,
 * cheap on a 68020) and are exact, so every helper gives bit-identical
 * results to the int64_t code it replaces.
 *
 * The hot multiplies (fixmul32, fixmul32b, MULT32/MULT31, used by the
 * IMDCT, windowing and dequantisation) are inline; the rest (division,
 * shifts, square roots) run a few times per block and live in
 * ff_wma64.c.
 */
#ifndef FF_WMA64_H
#define FF_WMA64_H

#include <stdint.h>

typedef struct {
    uint32_t hi;
    uint32_t lo;
} ffw64;

/* r = a * b, unsigned 32x32 -> 64. */
static __inline void
ffw_umul(uint32_t a, uint32_t b, ffw64 *r)
{
    uint32_t ll, lh, hl, hh, mid;

    ll = (uint32_t)(uint16_t)a * (uint16_t)b;
    lh = (uint32_t)(uint16_t)a * (uint16_t)(b >> 16);
    hl = (uint32_t)(uint16_t)(a >> 16) * (uint16_t)b;
    hh = (uint32_t)(uint16_t)(a >> 16) * (uint16_t)(b >> 16);
    mid = (ll >> 16) + (lh & 0xFFFFUL) + (hl & 0xFFFFUL);
    r->lo = (mid << 16) | (ll & 0xFFFFUL);
    r->hi = hh + (lh >> 16) + (hl >> 16) + (mid >> 16);
}

/* r = a * b, signed 32x32 -> 64. */
static __inline void
ffw_smul(int32_t a, int32_t b, ffw64 *r)
{
    ffw_umul((uint32_t)a, (uint32_t)b, r);
    if (a < 0) {
        r->hi -= (uint32_t)b;
    }
    if (b < 0) {
        r->hi -= (uint32_t)a;
    }
}

/* (int32_t)(((int64_t)a * b) >> sh), 1 <= sh <= 32. */
static __inline int32_t
ffw_mulsh(int32_t a, int32_t b, int sh)
{
    ffw64 r;

    ffw_smul(a, b, &r);
    if (sh >= 32) {
        return (int32_t)r.hi;
    }
    return (int32_t)((r.hi << (32 - sh)) | (r.lo >> sh));
}

#ifdef FF_WMA_NO_INT64
/* codeclib_misc.h multiplies (its int64_t versions are compiled out) */
#define INCL_OPTIMIZED_MULT32
#define INCL_OPTIMIZED_MULT31
#define INCL_OPTIMIZED_MULT31_SHIFT15
#define INCL_OPTIMIZED_MULT31_SHIFT16
#define MULT32(x, y)         ffw_mulsh((x), (y), 32)
#define MULT31(x, y)         (ffw_mulsh((x), (y), 32) << 1)
#define MULT31_SHIFT15(x, y) ffw_mulsh((x), (y), 15)
#define MULT31_SHIFT16(x, y) ffw_mulsh((x), (y), 16)
#endif

void ffw_set_s32(ffw64 *r, int32_t v);
void ffw_set_u32(ffw64 *r, uint32_t v);
void ffw_add(ffw64 *r, const ffw64 *a, const ffw64 *b);
void ffw_sub(ffw64 *r, const ffw64 *a, const ffw64 *b);
void ffw_shl(ffw64 *r, const ffw64 *a, int n);    /* 0 <= n < 64 */
void ffw_shr(ffw64 *r, const ffw64 *a, int n);    /* logical */
void ffw_sar(ffw64 *r, const ffw64 *a, int n);    /* arithmetic */
int  ffw_ucmp(const ffw64 *a, const ffw64 *b);    /* -1, 0, 1 */
int  ffw_is_zero(const ffw64 *a);
/* r = a * b mod 2^64, a unsigned 64, b unsigned 32 */
void ffw_umul64(ffw64 *r, const ffw64 *a, uint32_t b);
/* r = a * b mod 2^64, a 64 (two's complement), b signed 32 */
void ffw_smul64(ffw64 *r, const ffw64 *a, int32_t b);
/* q = a / b, unsigned; b != 0 */
void ffw_udiv(ffw64 *q, const ffw64 *a, const ffw64 *b);
/* q = a / b, signed, truncating towards zero; b != 0 */
void ffw_sdiv(ffw64 *q, const ffw64 *a, const ffw64 *b);

#endif
