/*
 * ff_xvid_fast.c - FastForward replacements for xvidcore's hottest
 * generic-C block helpers (FastForward code, not part of xvidcore).
 *
 * Host profiling of the decoder (P6040064a.mp4) put transfer8x8_copy,
 * transfer_16to8add, transfer_16to8copy and the half-pel interpolators
 * near the top. The xvidcore C versions work a byte at a time with a
 * multiply per row (j * stride) and branchy clamps. These versions:
 *
 *   - move 4 pixels per longword. The plugin requires a 68020 or
 *     better, which allows unaligned longword access, so motion
 *     compensated sources at odd addresses are fine.
 *   - walk row pointers instead of multiplying.
 *   - clamp through a lookup table.
 *   - average 4 pixels per longword for the half-pel cases
 *     (SIMD-within-a-register), bit-exact with the C reference.
 *
 * xvid.c installs them in place of the _c functions when FF_XVID_GLUE
 * is defined (see FASTFORWARD_CHANGES.md).
 */

#include "portab.h"
#include "ff_xvid_fast.h"

#ifdef __SASC
#define FF_LD32(p)      (*(const uint32_t *)(p))
#define FF_ST32(p, v)   (*(uint32_t *)(p) = (v))
#else
/* Host builds: unaligned-safe and alias-safe. */
#include <string.h>
static uint32_t ff_ld32(const uint8_t *p)
{
    uint32_t v;
    memcpy(&v, p, 4);
    return v;
}
static void ff_st32(uint8_t *p, uint32_t v)
{
    memcpy(p, &v, 4);
}
#define FF_LD32(p)      ff_ld32((const uint8_t *)(p))
#define FF_ST32(p, v)   ff_st32((uint8_t *)(p), (v))
#endif

/*
 * Clamp table for IDCT output (clamped to [-256, 255] by idct_int32)
 * plus a prediction in [0, 255]: indices [-512, 1023] cover both
 * transfer_16to8copy and transfer_16to8add with room to spare.
 */
#define FF_CLIP_OFF 512
static uint8_t ff_clip_tab[FF_CLIP_OFF + 1024];

void
ff_xvid_fast_init(void)
{
    int i;

    for (i = -FF_CLIP_OFF; i < 1024; i++) {
        ff_clip_tab[i + FF_CLIP_OFF] =
            (uint8_t)((i < 0) ? 0 : ((i > 255) ? 255 : i));
    }
}

void
ff_transfer8x8_copy(uint8_t * const dst, const uint8_t * const src,
    const uint32_t stride)
{
    uint8_t *d;
    const uint8_t *s;
    int j;

    d = dst;
    s = src;
    for (j = 0; j < 8; j++) {
        FF_ST32(d, FF_LD32(s));
        FF_ST32(d + 4, FF_LD32(s + 4));
        d += stride;
        s += stride;
    }
}

void
ff_transfer_16to8copy(uint8_t * const dst, const int16_t * const src,
    uint32_t stride)
{
    const uint8_t *c;
    uint8_t *d;
    const int16_t *s;
    int j;

    c = ff_clip_tab + FF_CLIP_OFF;
    d = dst;
    s = src;
    for (j = 0; j < 8; j++) {
        d[0] = c[s[0]];
        d[1] = c[s[1]];
        d[2] = c[s[2]];
        d[3] = c[s[3]];
        d[4] = c[s[4]];
        d[5] = c[s[5]];
        d[6] = c[s[6]];
        d[7] = c[s[7]];
        d += stride;
        s += 8;
    }
}

void
ff_transfer_16to8add(uint8_t * const dst, const int16_t * const src,
    uint32_t stride)
{
    const uint8_t *c;
    uint8_t *d;
    const int16_t *s;
    int j;

    c = ff_clip_tab + FF_CLIP_OFF;
    d = dst;
    s = src;
    for (j = 0; j < 8; j++) {
        d[0] = c[d[0] + s[0]];
        d[1] = c[d[1] + s[1]];
        d[2] = c[d[2] + s[2]];
        d[3] = c[d[3] + s[3]];
        d[4] = c[d[4] + s[4]];
        d[5] = c[d[5] + s[5]];
        d[6] = c[d[6] + s[6]];
        d[7] = c[d[7] + s[7]];
        d += stride;
        s += 8;
    }
}

/*
 * Per-byte averages of two packed longwords:
 *   up   = (a + b + 1) >> 1  (rounding == 0)
 *   down = (a + b) >> 1      (rounding == 1)
 */
#define FF_AVG_UP(a, b)   (((a) | (b)) - ((((a) ^ (b)) & 0xFEFEFEFEUL) >> 1))
#define FF_AVG_DN(a, b)   (((a) & (b)) + ((((a) ^ (b)) & 0xFEFEFEFEUL) >> 1))

void
ff_interpolate8x8_halfpel_h(uint8_t * const dst, const uint8_t * const src,
    const uint32_t stride, const uint32_t rounding)
{
    uint8_t *d;
    const uint8_t *s;
    uint32_t a;
    uint32_t b;
    int j;

    d = dst;
    s = src;
    if (rounding) {
        for (j = 0; j < 8; j++) {
            a = FF_LD32(s);
            b = FF_LD32(s + 1);
            FF_ST32(d, FF_AVG_DN(a, b));
            a = FF_LD32(s + 4);
            b = FF_LD32(s + 5);
            FF_ST32(d + 4, FF_AVG_DN(a, b));
            d += stride;
            s += stride;
        }
    } else {
        for (j = 0; j < 8; j++) {
            a = FF_LD32(s);
            b = FF_LD32(s + 1);
            FF_ST32(d, FF_AVG_UP(a, b));
            a = FF_LD32(s + 4);
            b = FF_LD32(s + 5);
            FF_ST32(d + 4, FF_AVG_UP(a, b));
            d += stride;
            s += stride;
        }
    }
}

void
ff_interpolate8x8_halfpel_v(uint8_t * const dst, const uint8_t * const src,
    const uint32_t stride, const uint32_t rounding)
{
    uint8_t *d;
    const uint8_t *s;
    uint32_t a0;
    uint32_t a1;
    uint32_t b0;
    uint32_t b1;
    int j;

    d = dst;
    s = src;
    a0 = FF_LD32(s);
    a1 = FF_LD32(s + 4);
    if (rounding) {
        for (j = 0; j < 8; j++) {
            s += stride;
            b0 = FF_LD32(s);
            b1 = FF_LD32(s + 4);
            FF_ST32(d, FF_AVG_DN(a0, b0));
            FF_ST32(d + 4, FF_AVG_DN(a1, b1));
            a0 = b0;
            a1 = b1;
            d += stride;
        }
    } else {
        for (j = 0; j < 8; j++) {
            s += stride;
            b0 = FF_LD32(s);
            b1 = FF_LD32(s + 4);
            FF_ST32(d, FF_AVG_UP(a0, b0));
            FF_ST32(d + 4, FF_AVG_UP(a1, b1));
            a0 = b0;
            a1 = b1;
            d += stride;
        }
    }
}

void
ff_interpolate8x8_halfpel_hv(uint8_t * const dst, const uint8_t * const src,
    const uint32_t stride, const uint32_t rounding)
{
    uint8_t *d;
    const uint8_t *s0;
    const uint8_t *s1;
    uint32_t r;
    int j;
    int i;
    int h0;
    int h1;
    int n0;
    int n1;

    /*
     * Sum each horizontal pair once and reuse it for the row below:
     * 9 rows of pair sums instead of 16 per output row pair.
     */
    r = rounding ? 1U : 2U;
    d = dst;
    s0 = src;
    for (j = 0; j < 8; j++) {
        s1 = s0 + stride;
        h0 = s0[0] + s1[0];
        for (i = 0; i < 8; i++) {
            n0 = s0[i + 1];
            n1 = s1[i + 1];
            h1 = n0 + n1;
            d[i] = (uint8_t)((uint32_t)(h0 + h1 + r) >> 2);
            h0 = h1;
        }
        d += stride;
        s0 = s1;
    }
}

/*
 * Sparse-aware version of idct_int32() (dct/idct.c), bit-exact with
 * it. Profiling showed most coded blocks are very sparse: in
 * P6040064a.mp4, 81% have coefficients only in row 0, and in
 * rtrace2.mov half are DC-only. The specialisations below compute the
 * same arithmetic as idct_int32 with the known-zero inputs folded
 * out:
 *
 *   DC only        every output = clip((DC*8 + 32) >> 6)
 *   row 0 only     row transform of row 0, then each column is
 *                  clip((r[i] + 32) >> 6) (the column shortcut)
 *   rows 0-3 only  rows 4-7 skip the row pass, and the column pass
 *                  drops the row 4-7 terms (X1 = X2 = X5 = X6 = 0)
 *   otherwise      the full idct_int32 algorithm
 */
#define FF_W1 2841
#define FF_W2 2676
#define FF_W3 2408
#define FF_W5 1609
#define FF_W6 1108
#define FF_W7 565

static short
ff_iclp(long v)
{
    return (short)((v < -256) ? -256 : ((v > 255) ? 255 : v));
}

static void
ff_idct_row(short *blk)
{
    long X0, X1, X2, X3, X4, X5, X6, X7, X8;

    if (!((X1 = (long)blk[4] << 11) | (X2 = blk[6]) | (X3 = blk[2]) |
          (X4 = blk[1]) | (X5 = blk[7]) | (X6 = blk[5]) | (X7 = blk[3]))) {
        blk[0] = blk[1] = blk[2] = blk[3] = blk[4] = blk[5] = blk[6] =
            blk[7] = (short)(blk[0] << 3);
        return;
    }
    X0 = ((long)blk[0] << 11) + 128;

    X8 = FF_W7 * (X4 + X5);
    X4 = X8 + (FF_W1 - FF_W7) * X4;
    X5 = X8 - (FF_W1 + FF_W7) * X5;
    X8 = FF_W3 * (X6 + X7);
    X6 = X8 - (FF_W3 - FF_W5) * X6;
    X7 = X8 - (FF_W3 + FF_W5) * X7;

    X8 = X0 + X1;
    X0 -= X1;
    X1 = FF_W6 * (X3 + X2);
    X2 = X1 - (FF_W2 + FF_W6) * X2;
    X3 = X1 + (FF_W2 - FF_W6) * X3;
    X1 = X4 + X6;
    X4 -= X6;
    X6 = X5 + X7;
    X5 -= X7;

    X7 = X8 + X3;
    X8 -= X3;
    X3 = X0 + X2;
    X0 -= X2;
    X2 = (181 * (X4 + X5) + 128) >> 8;
    X4 = (181 * (X4 - X5) + 128) >> 8;

    blk[0] = (short)((X7 + X1) >> 8);
    blk[1] = (short)((X3 + X2) >> 8);
    blk[2] = (short)((X0 + X4) >> 8);
    blk[3] = (short)((X8 + X6) >> 8);
    blk[4] = (short)((X8 - X6) >> 8);
    blk[5] = (short)((X0 - X4) >> 8);
    blk[6] = (short)((X3 - X2) >> 8);
    blk[7] = (short)((X7 - X1) >> 8);
}

/* Column pass; half != 0 means rows 4-7 are known to be zero. */
static void
ff_idct_col(short *blk, int half)
{
    long X0, X1, X2, X3, X4, X5, X6, X7, X8;

    if (half) {
        X1 = 0;
        X2 = 0;
        X5 = 0;
        X6 = 0;
        X3 = blk[8 * 2];
        X4 = blk[8 * 1];
        X7 = blk[8 * 3];
        if (!(X3 | X4 | X7)) {
            short v = ff_iclp(((long)blk[0] + 32) >> 6);
            blk[8 * 0] = blk[8 * 1] = blk[8 * 2] = blk[8 * 3] =
                blk[8 * 4] = blk[8 * 5] = blk[8 * 6] = blk[8 * 7] = v;
            return;
        }
        X0 = ((long)blk[0] << 8) + 8192;

        X8 = FF_W7 * X4 + 4;
        X4 = (X8 + (FF_W1 - FF_W7) * X4) >> 3;
        X5 = X8 >> 3;
        X8 = FF_W3 * X7 + 4;
        X6 = X8 >> 3;
        X7 = (X8 - (FF_W3 + FF_W5) * X7) >> 3;

        X8 = X0;
        X1 = FF_W6 * X3 + 4;
        X2 = X1 >> 3;
        X3 = (X1 + (FF_W2 - FF_W6) * X3) >> 3;
    } else {
        if (!((X1 = (long)blk[8 * 4] << 8) | (X2 = blk[8 * 6]) |
              (X3 = blk[8 * 2]) | (X4 = blk[8 * 1]) | (X5 = blk[8 * 7]) |
              (X6 = blk[8 * 5]) | (X7 = blk[8 * 3]))) {
            short v = ff_iclp(((long)blk[0] + 32) >> 6);
            blk[8 * 0] = blk[8 * 1] = blk[8 * 2] = blk[8 * 3] =
                blk[8 * 4] = blk[8 * 5] = blk[8 * 6] = blk[8 * 7] = v;
            return;
        }
        X0 = ((long)blk[0] << 8) + 8192;

        X8 = FF_W7 * (X4 + X5) + 4;
        X4 = (X8 + (FF_W1 - FF_W7) * X4) >> 3;
        X5 = (X8 - (FF_W1 + FF_W7) * X5) >> 3;
        X8 = FF_W3 * (X6 + X7) + 4;
        X6 = (X8 - (FF_W3 - FF_W5) * X6) >> 3;
        X7 = (X8 - (FF_W3 + FF_W5) * X7) >> 3;

        X8 = X0 + X1;
        X0 -= X1;
        X1 = FF_W6 * (X3 + X2) + 4;
        X2 = (X1 - (FF_W2 + FF_W6) * X2) >> 3;
        X3 = (X1 + (FF_W2 - FF_W6) * X3) >> 3;
    }
    X1 = X4 + X6;
    X4 -= X6;
    X6 = X5 + X7;
    X5 -= X7;

    X7 = X8 + X3;
    X8 -= X3;
    X3 = X0 + X2;
    X0 -= X2;
    X2 = (181 * (X4 + X5) + 128) >> 8;
    X4 = (181 * (X4 - X5) + 128) >> 8;

    blk[8 * 0] = ff_iclp((X7 + X1) >> 14);
    blk[8 * 1] = ff_iclp((X3 + X2) >> 14);
    blk[8 * 2] = ff_iclp((X0 + X4) >> 14);
    blk[8 * 3] = ff_iclp((X8 + X6) >> 14);
    blk[8 * 4] = ff_iclp((X8 - X6) >> 14);
    blk[8 * 5] = ff_iclp((X0 - X4) >> 14);
    blk[8 * 6] = ff_iclp((X3 - X2) >> 14);
    blk[8 * 7] = ff_iclp((X7 - X1) >> 14);
}

/* Non-zero test of one 8-coefficient row: four longword ORs. */
static uint32_t
ff_row_nz(const short *r)
{
    return FF_LD32(r) | FF_LD32(r + 2) | FF_LD32(r + 4) | FF_LD32(r + 6);
}

void
ff_idct(short *const block)
{
    int i;
    int rows;
    short v;
    uint32_t *l;
    uint32_t pair;

    /* rows = 1 + index of the last row holding a non-zero coefficient */
    rows = 8;
    while (rows > 1 && ff_row_nz(block + (rows - 1) * 8) == 0) {
        rows--;
    }

    if (rows == 1) {
        if ((block[1] | block[2] | block[3] | block[4] | block[5] |
             block[6] | block[7]) == 0) {
            /* DC only. */
            v = ff_iclp((((long)block[0] << 3) + 32) >> 6);
            pair = ((uint32_t)(uint16_t)v << 16) | (uint32_t)(uint16_t)v;
            l = (uint32_t *)block;
            for (i = 0; i < 32; i += 4) {
                l[i] = pair;
                l[i + 1] = pair;
                l[i + 2] = pair;
                l[i + 3] = pair;
            }
            return;
        }
        ff_idct_row(block);
        for (i = 0; i < 8; i++) {
            v = ff_iclp(((long)block[i] + 32) >> 6);
            block[8 * 1 + i] = block[8 * 2 + i] = block[8 * 3 + i] =
                block[8 * 4 + i] = block[8 * 5 + i] = block[8 * 6 + i] =
                block[8 * 7 + i] = v;
            block[i] = v;
        }
        return;
    }

    for (i = 0; i < rows; i++) {
        ff_idct_row(block + 8 * i);
    }
    /* Rows >= rows were all zero and stay zero (as idct_int32 leaves them). */
    for (i = 0; i < 8; i++) {
        ff_idct_col(block + i, rows <= 4);
    }
}
