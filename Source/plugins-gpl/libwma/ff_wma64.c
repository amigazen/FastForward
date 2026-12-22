/*
 * SPDX-License-Identifier: GPL-2.0-or-later
 * ff_wma64.c - 64-bit helpers for the vendored Rockbox libwma
 * (FF_WMA_NO_INT64; see ff_wma64.h). Not used in any per-sample loop.
 */
#include "ff_wma64.h"

void
ffw_set_s32(ffw64 *r, int32_t v)
{
    r->lo = (uint32_t)v;
    r->hi = (v < 0) ? 0xFFFFFFFFUL : 0UL;
}

void
ffw_set_u32(ffw64 *r, uint32_t v)
{
    r->lo = v;
    r->hi = 0;
}

void
ffw_add(ffw64 *r, const ffw64 *a, const ffw64 *b)
{
    uint32_t lo;

    lo = a->lo + b->lo;
    r->hi = a->hi + b->hi + ((lo < a->lo) ? 1UL : 0UL);
    r->lo = lo;
}

void
ffw_sub(ffw64 *r, const ffw64 *a, const ffw64 *b)
{
    uint32_t lo;

    lo = a->lo - b->lo;
    r->hi = a->hi - b->hi - ((a->lo < b->lo) ? 1UL : 0UL);
    r->lo = lo;
}

void
ffw_shl(ffw64 *r, const ffw64 *a, int n)
{
    if (n == 0) {
        *r = *a;
    } else if (n >= 32) {
        r->hi = a->lo << (n - 32);
        r->lo = 0;
    } else {
        r->hi = (a->hi << n) | (a->lo >> (32 - n));
        r->lo = a->lo << n;
    }
}

void
ffw_shr(ffw64 *r, const ffw64 *a, int n)
{
    if (n == 0) {
        *r = *a;
    } else if (n >= 32) {
        r->lo = a->hi >> (n - 32);
        r->hi = 0;
    } else {
        r->lo = (a->lo >> n) | (a->hi << (32 - n));
        r->hi = a->hi >> n;
    }
}

void
ffw_sar(ffw64 *r, const ffw64 *a, int n)
{
    uint32_t sign;

    sign = (a->hi & 0x80000000UL) ? 0xFFFFFFFFUL : 0UL;
    if (n == 0) {
        *r = *a;
    } else if (n >= 32) {
        r->lo = (n == 32) ? a->hi :
            ((a->hi >> (n - 32)) | (sign << (64 - n)));
        r->hi = sign;
    } else {
        r->lo = (a->lo >> n) | (a->hi << (32 - n));
        r->hi = (a->hi >> n) | (sign << (32 - n));
    }
}

int
ffw_ucmp(const ffw64 *a, const ffw64 *b)
{
    if (a->hi != b->hi) {
        return (a->hi < b->hi) ? -1 : 1;
    }
    if (a->lo != b->lo) {
        return (a->lo < b->lo) ? -1 : 1;
    }
    return 0;
}

int
ffw_is_zero(const ffw64 *a)
{
    return a->hi == 0 && a->lo == 0;
}

void
ffw_umul64(ffw64 *r, const ffw64 *a, uint32_t b)
{
    ffw64 t;

    ffw_umul(a->lo, b, &t);
    /* only the low 32 bits of a->hi * b reach the result */
    t.hi += a->hi * b;
    *r = t;
}

void
ffw_smul64(ffw64 *r, const ffw64 *a, int32_t b)
{
    ffw64 t;

    /* a * sign_extend(b) mod 2^64 */
    ffw_umul(a->lo, (uint32_t)b, &t);
    t.hi += a->hi * (uint32_t)b;
    if (b < 0) {
        t.hi -= a->lo;
    }
    *r = t;
}

void
ffw_udiv(ffw64 *q, const ffw64 *a, const ffw64 *b)
{
    ffw64 rem;
    ffw64 quo;
    uint32_t carry;
    int i;

    rem.hi = 0;
    rem.lo = 0;
    quo.hi = 0;
    quo.lo = 0;
    if (b->hi == 0 && a->hi == 0) {
        quo.lo = a->lo / b->lo;
        *q = quo;
        return;
    }
    for (i = 63; i >= 0; i--) {
        /* rem = rem << 1 | bit i of a */
        carry = rem.hi >> 31;
        rem.hi = (rem.hi << 1) | (rem.lo >> 31);
        rem.lo = (rem.lo << 1) |
            (((i >= 32 ? (a->hi >> (i - 32)) : (a->lo >> i))) & 1UL);
        quo.hi = (quo.hi << 1) | (quo.lo >> 31);
        quo.lo <<= 1;
        if (carry != 0 || ffw_ucmp(&rem, b) >= 0) {
            ffw_sub(&rem, &rem, b);
            quo.lo |= 1UL;
        }
    }
    *q = quo;
}

void
ffw_sdiv(ffw64 *q, const ffw64 *a, const ffw64 *b)
{
    ffw64 ua;
    ffw64 ub;
    ffw64 zero;
    int neg;

    zero.hi = 0;
    zero.lo = 0;
    neg = 0;
    ua = *a;
    ub = *b;
    if (ua.hi & 0x80000000UL) {
        ffw_sub(&ua, &zero, &ua);
        neg ^= 1;
    }
    if (ub.hi & 0x80000000UL) {
        ffw_sub(&ub, &zero, &ub);
        neg ^= 1;
    }
    ffw_udiv(q, &ua, &ub);
    if (neg) {
        ffw_sub(q, &zero, q);
    }
}
