/*
** FastForward: 64-bit intermediate arithmetic for compilers without a
** 64-bit integer type (SAS/C 6). Fixed-point FAAD2 multiplies two 32-bit
** values into a 64-bit product and shifts it back down; these helpers
** build that product from 16 x 16 bit partial products, which compile
** to MULU.W / MULS.W on any 68k and need no library support.
**
** Results are bit-identical to the int64_t expressions they replace
** (checked on the host against the native 64-bit build).
**
** This file is part of the FAAD2 port and is distributed under the GPL.
*/

#include "common.h"

#ifdef FF_NO_INT64

/* Unsigned 32 x 32 -> 64: *hi:*lo. */
static void ff_umul64(uint32_t a, uint32_t b, uint32_t *hi, uint32_t *lo)
{
    uint32_t al, ah, bl, bh;
    uint32_t p0, p1, p2, p3;
    uint32_t mid;
    uint32_t carry;

    al = a & 0xFFFFUL;
    ah = a >> 16;
    bl = b & 0xFFFFUL;
    bh = b >> 16;

    p0 = (uint32_t)((uint16_t)al) * (uint16_t)bl;
    p1 = (uint32_t)((uint16_t)al) * (uint16_t)bh;
    p2 = (uint32_t)((uint16_t)ah) * (uint16_t)bl;
    p3 = (uint32_t)((uint16_t)ah) * (uint16_t)bh;

    mid = p1 + p2;
    carry = (mid < p1) ? 0x10000UL : 0UL;      /* overflow of the sum */

    *lo = p0 + (mid << 16);
    *hi = p3 + (mid >> 16) + carry + ((*lo < p0) ? 1UL : 0UL);
}

/* Two's complement negate of hi:lo. */
static void ff_neg64(uint32_t *hi, uint32_t *lo)
{
    *lo = ~*lo + 1UL;
    *hi = ~*hi + ((*lo == 0UL) ? 1UL : 0UL);
}

/* Add a signed 32-bit value to hi:lo. */
static void ff_add64(uint32_t *hi, uint32_t *lo, int32_t v)
{
    uint32_t old;

    old = *lo;
    *lo += (uint32_t)v;
    if (v >= 0) {
        if (*lo < old) {
            (*hi)++;
        }
    } else {
        *hi += 0xFFFFFFFFUL;                   /* sign extension */
        if (*lo < old) {
            (*hi)++;
        }
    }
}

/* Arithmetic shift right of hi:lo by 0..63, low 32 bits returned. */
static int32_t ff_sar64(uint32_t hi, uint32_t lo, int sh)
{
    if (sh == 0) {
        return (int32_t)lo;
    }
    if (sh < 32) {
        return (int32_t)((lo >> sh) | (hi << (32 - sh)));
    }
    if (sh == 32) {
        return (int32_t)hi;
    }
    return (int32_t)hi >> (sh - 32);
}

/*
 * ((int64_t)a * b + round) >> sh, where round is the 32-bit int value
 * the original macros add: (1 << (sh - 1)) evaluated as int.
 */
int32_t ff_mul_shr(int32_t a, int32_t b, int sh)
{
    uint32_t hi, lo;
    int neg;
    uint32_t ua, ub;

    neg = 0;
    ua = (uint32_t)a;
    ub = (uint32_t)b;
    if (a < 0) {
        ua = (uint32_t)0 - ua;
        neg = !neg;
    }
    if (b < 0) {
        ub = (uint32_t)0 - ub;
        neg = !neg;
    }
    ff_umul64(ua, ub, &hi, &lo);
    if (neg) {
        ff_neg64(&hi, &lo);
    }
    if (sh > 0) {
        ff_add64(&hi, &lo, (int32_t)(1L << (sh - 1)));
    }
    return ff_sar64(hi, lo, sh);
}

/*
 * ((int64_t)a << sh) / b, truncating toward zero like C division.
 * Long division of the 64-bit dividend by the 32-bit divisor, one bit
 * at a time (only used on rare paths: PNS energy, SBR/PS ratios).
 */
int32_t ff_shl_div(int32_t a, int sh, int32_t b)
{
    uint32_t hi, lo;
    uint32_t ua, ub;
    uint32_t rem, q;
    int neg;
    int i;

    if (b == 0) {
        return 0;
    }
    neg = 0;
    ua = (uint32_t)a;
    ub = (uint32_t)b;
    if (a < 0) {
        ua = (uint32_t)0 - ua;
        neg = !neg;
    }
    if (b < 0) {
        ub = (uint32_t)0 - ub;
        neg = !neg;
    }
    /* dividend = ua << sh as hi:lo */
    if (sh == 0) {
        hi = 0;
        lo = ua;
    } else if (sh < 32) {
        hi = ua >> (32 - sh);
        lo = ua << sh;
    } else {
        hi = ua << (sh - 32);
        lo = 0;
    }
    rem = 0;
    q = 0;
    for (i = 63; i >= 0; i--) {
        uint32_t bit;
        uint32_t top;

        bit = (i >= 32) ? ((hi >> (i - 32)) & 1UL) : ((lo >> i) & 1UL);
        top = rem >> 31;
        rem = (rem << 1) | bit;
        if (top || rem >= ub) {
            rem -= ub;
            if (i < 32) {
                q |= (1UL << i);
            }
        }
    }
    return neg ? (int32_t)((uint32_t)0 - q) : (int32_t)q;
}

#endif /* FF_NO_INT64 */
