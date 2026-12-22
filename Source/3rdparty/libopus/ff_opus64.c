/*
 * ff_opus64.c - FastForward: 32-bit implementation of the 64-bit
 * products used by the libopus SILK decoder (see ff_opus64.h).
 * Not part of upstream libopus; see FASTFORWARD_CHANGES.md.
 *
 * A 64-bit two's complement value is held as hi (top 32 bits) and
 * lo (bottom 32 bits). The 32x32 product is built from four 16x16
 * partial products of the magnitudes, then negated if needed.
 */
#ifdef HAVE_CONFIG_H
#include "config.h"
#endif

#include "ff_opus64.h"

static void
ff_smull(opus_int32 a, opus_int32 b, opus_uint32 *hi, opus_uint32 *lo)
{
    opus_uint32 ua, ub, ll, lh, hl, hh, mid, mc, l, h;
    int neg;

    neg = 0;
    ua = (opus_uint32)a;
    ub = (opus_uint32)b;
    if (a < 0) {
        ua = 0U - ua;
        neg = 1;
    }
    if (b < 0) {
        ub = 0U - ub;
        neg ^= 1;
    }
    ll = (opus_uint32)(opus_uint16)(ua & 0xFFFFU) * (opus_uint16)(ub & 0xFFFFU);
    lh = (opus_uint32)(opus_uint16)(ua & 0xFFFFU) * (opus_uint16)(ub >> 16);
    hl = (opus_uint32)(opus_uint16)(ua >> 16) * (opus_uint16)(ub & 0xFFFFU);
    hh = (opus_uint32)(opus_uint16)(ua >> 16) * (opus_uint16)(ub >> 16);
    mid = lh + hl;
    mc = (mid < lh) ? 0x10000U : 0U;
    l = ll + (mid << 16);
    h = hh + (mid >> 16) + mc + ((l < ll) ? 1U : 0U);
    if (neg) {
        l = ~l + 1U;
        h = ~h + ((l == 0U) ? 1U : 0U);
    }
    *hi = h;
    *lo = l;
}

opus_int32
ff_silk_smmul(opus_int32 a, opus_int32 b)
{
    opus_uint32 hi, lo;

    ff_smull(a, b, &hi, &lo);
    return (opus_int32)hi;
}

/* Arithmetic shift right of hi:lo by s, 0 <= s <= 63. */
static void
ff_asr64(opus_uint32 *hi, opus_uint32 *lo, int s)
{
    opus_uint32 h, l, sign;

    h = *hi;
    l = *lo;
    sign = (h & 0x80000000U) ? 0xFFFFFFFFU : 0U;
    if (s == 0) {
        return;
    }
    if (s < 32) {
        l = (l >> s) | (h << (32 - s));
        h = (h >> s) | (sign << (32 - s));
    } else {
        l = (s == 32) ? h : ((h >> (s - 32)) | (sign << (64 - s)));
        h = sign;
    }
    *hi = h;
    *lo = l;
}

opus_int32
ff_silk_smull_rshift_round(opus_int32 a, opus_int32 b, int shift, int *fits)
{
    opus_uint32 hi, lo;

    ff_smull(a, b, &hi, &lo);
    /* (((x >> (shift - 1)) + 1) >> 1); equal to upstream's shift == 1
     * special case ((x >> 1) + (x & 1)) for every x. */
    ff_asr64(&hi, &lo, shift - 1);
    lo += 1U;
    if (lo == 0U) {
        hi += 1U;
    }
    ff_asr64(&hi, &lo, 1);
    if (fits != 0) {
        *fits = (hi == ((lo & 0x80000000U) ? 0xFFFFFFFFU : 0U));
    }
    return (opus_int32)lo;
}
