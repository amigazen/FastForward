/*
 * SPDX-License-Identifier: BSD-2-Clause
 * SPDX-FileCopyrightText: Copyright 2026 amigazen project
 *
 * smc_dec.c - Apple SMC decoder (C89 port of CyberAVI DecodeSMC.c).
 */

#include <exec/types.h>
#include "smc_dec.h"

static ULONG
SmcReadBE24(const UBYTE *p)
{
    return ((ULONG)p[0] << 16) | ((ULONG)p[1] << 8) | (ULONG)p[2];
}

static ULONG
SmcReadBE16(const UBYTE *p)
{
    return ((ULONG)p[0] << 8) | (ULONG)p[1];
}

static void
SmcBlockInc(ULONG *x, ULONG *y, ULONG width)
{
    *x += 4UL;
    if (*x >= width) {
        *x = 0;
        *y += 4UL;
    }
}

static void
SmcO2I(UBYTE *ip, const UBYTE *op, ULONG row_inc)
{
    ULONG row;

    for (row = 0; row < 4UL; row++) {
        ip[0] = op[0]; ip[1] = op[1]; ip[2] = op[2]; ip[3] = op[3];
        ip += row_inc;
        op += row_inc;
    }
}

static void
SmcC1(UBYTE *ip, UBYTE c, ULONG row_inc)
{
    ULONG row;

    for (row = 0; row < 4UL; row++) {
        ip[0] = c; ip[1] = c; ip[2] = c; ip[3] = c;
        ip += row_inc;
    }
}

static void
SmcC2(UBYTE *ip, UBYTE c0, UBYTE c1, ULONG mask, ULONG row_inc)
{
    ip[0] = (mask & 0x80UL) ? c1 : c0;
    ip[1] = (mask & 0x40UL) ? c1 : c0;
    ip[2] = (mask & 0x20UL) ? c1 : c0;
    ip[3] = (mask & 0x10UL) ? c1 : c0;
    ip += row_inc;
    ip[0] = (mask & 0x08UL) ? c1 : c0;
    ip[1] = (mask & 0x04UL) ? c1 : c0;
    ip[2] = (mask & 0x02UL) ? c1 : c0;
    ip[3] = (mask & 0x01UL) ? c1 : c0;
}

static void
SmcC4(UBYTE *ip, const UBYTE *c, ULONG maskA, ULONG maskB, ULONG row_inc)
{
    ip[0] = c[(maskA >> 6) & 0x03UL];
    ip[1] = c[(maskA >> 4) & 0x03UL];
    ip[2] = c[(maskA >> 2) & 0x03UL];
    ip[3] = c[maskA & 0x03UL];
    ip += row_inc;
    ip[0] = c[(maskB >> 6) & 0x03UL];
    ip[1] = c[(maskB >> 4) & 0x03UL];
    ip[2] = c[(maskB >> 2) & 0x03UL];
    ip[3] = c[maskB & 0x03UL];
}

static void
SmcC8(UBYTE *ip, const UBYTE *c, ULONG mask, ULONG row_inc)
{
    ip[0] = c[(mask >> 21) & 0x07UL];
    ip[1] = c[(mask >> 18) & 0x07UL];
    ip[2] = c[(mask >> 15) & 0x07UL];
    ip[3] = c[(mask >> 12) & 0x07UL];
    ip += row_inc;
    ip[0] = c[(mask >> 9) & 0x07UL];
    ip[1] = c[(mask >> 6) & 0x07UL];
    ip[2] = c[(mask >> 3) & 0x07UL];
    ip[3] = c[mask & 0x07UL];
}

static void
SmcC16(UBYTE *ip, const UBYTE *dp)
{
    ip[0] = dp[0];
    ip[1] = dp[1];
    ip[2] = dp[2];
    ip[3] = dp[3];
}

void
SmcInit(struct SmcState *st)
{
    if (st == NULL) {
        return;
    }
    st->ss_Smc8Cnt = 0;
    st->ss_SmcACnt = 0;
    st->ss_SmcCCnt = 0;
}

LONG
SmcDecode(const UBYTE *from, ULONG enc_size, UBYTE *to,
    ULONG width, ULONG height, struct SmcState *st)
{
    LONG len;
    ULONG x;
    ULONG y;
    ULONG row_inc;
    const UBYTE *src;

    if (from == NULL || to == NULL || st == NULL || width == 0 ||
        height == 0 || enc_size < 5UL) {
        return -1;
    }
    src = from + 1;
    len = (LONG)SmcReadBE24(src);
    len -= 4;
    src += 3;
    x = 0;
    y = 0;
    row_inc = width;
    while (len > 0) {
        ULONG code;
        ULONG hi_code;
        ULONG cnt;
        ULONG i;
        const ULONG *c;

        code = (ULONG)*src++;
        hi_code = code & 0xF0UL;
        code = (code & 0x0FUL) + 1UL;
        len--;
        switch (hi_code) {
        case 0x00:
        case 0x10:
            if (hi_code == 0x10UL) {
                cnt = (ULONG)*src++;
                cnt++;
                len--;
            } else {
                cnt = code;
            }
            while (cnt > 0) {
                SmcBlockInc(&x, &y, width);
                cnt--;
            }
            break;
        case 0x20:
        case 0x30:
            {
                ULONG tx;
                ULONG ty;
                UBYTE *op;

                if (hi_code == 0x30UL) {
                    cnt = (ULONG)*src++;
                    cnt++;
                    len--;
                } else {
                    cnt = code;
                }
                if (x == 0) {
                    ty = y - 4UL;
                    tx = width - 4UL;
                } else {
                    ty = y;
                    tx = x - 4UL;
                }
                op = to + ty * width + tx;
                while (cnt > 0) {
                    UBYTE *iptr;

                    iptr = to + y * width + x;
                    SmcO2I(iptr, op, row_inc);
                    SmcBlockInc(&x, &y, width);
                    cnt--;
                }
            }
            break;
        case 0x40:
        case 0x50:
            {
                ULONG cnt1;
                LONG mtx;
                LONG mty;

                if (hi_code == 0x50UL) {
                    cnt1 = (ULONG)*src++;
                    cnt1++;
                    len--;
                } else {
                    cnt1 = code;
                }
                mtx = (LONG)x - 8L;
                mty = (LONG)y;
                if (mtx < 0) {
                    mtx += (LONG)width;
                    mty -= 4L;
                }
                while (cnt1 > 0) {
                    ULONG tx;
                    ULONG ty;

                    cnt = 2;
                    tx = (ULONG)mtx;
                    ty = (ULONG)mty;
                    while (cnt > 0) {
                        UBYTE *iptr;
                        UBYTE *optr;

                        iptr = to + y * width + x;
                        optr = to + ty * width + tx;
                        SmcO2I(iptr, optr, row_inc);
                        SmcBlockInc(&x, &y, width);
                        SmcBlockInc(&tx, &ty, width);
                        cnt--;
                    }
                    cnt1--;
                }
            }
            break;
        case 0x60:
        case 0x70:
            {
                UBYTE ct;

                if (hi_code == 0x70UL) {
                    cnt = (ULONG)*src++;
                    cnt++;
                    len--;
                } else {
                    cnt = code;
                }
                ct = *src++;
                len--;
                while (cnt > 0) {
                    UBYTE *iptr;

                    iptr = to + y * width + x;
                    SmcC1(iptr, ct, row_inc);
                    SmcBlockInc(&x, &y, width);
                    cnt--;
                }
            }
            break;
        case 0x80:
        case 0x90:
            if (hi_code == 0x80UL) {
                c = &st->ss_Smc8[st->ss_Smc8Cnt << 1];
                st->ss_Smc8Cnt++;
                if (st->ss_Smc8Cnt == SMC_MAX_CNT) {
                    st->ss_Smc8Cnt = 0;
                }
                for (i = 0; i < 2UL; i++) {
                    ((UBYTE *)c)[i] = *src++;
                }
                len -= 2;
            } else {
                c = &st->ss_Smc8[((ULONG)*src++) << 1];
                len--;
            }
            cnt = code;
            while (cnt > 0) {
                ULONG mask0;
                ULONG mask1;
                UBYTE *iptr;
                UBYTE cbuf[2];

                cbuf[0] = ((const UBYTE *)c)[0];
                cbuf[1] = ((const UBYTE *)c)[1];
                iptr = to + y * width + x;
                mask0 = (ULONG)src[0];
                mask1 = (ULONG)src[1];
                src += 2;
                len -= 2;
                SmcC2(iptr, cbuf[0], cbuf[1], mask0, row_inc);
                iptr += row_inc;
                SmcC2(iptr, cbuf[0], cbuf[1], mask1, row_inc);
                SmcBlockInc(&x, &y, width);
                cnt--;
            }
            break;
        case 0xA0:
        case 0xB0:
            if (hi_code == 0xA0UL) {
                c = &st->ss_SmcA[st->ss_SmcACnt << 2];
                st->ss_SmcACnt++;
                if (st->ss_SmcACnt == SMC_MAX_CNT) {
                    st->ss_SmcACnt = 0;
                }
                for (i = 0; i < 4UL; i++) {
                    ((UBYTE *)c)[i] = *src++;
                }
                len -= 4;
            } else {
                c = &st->ss_SmcA[((ULONG)*src++) << 2];
                len--;
            }
            cnt = code;
            while (cnt > 0) {
                ULONG mask0;
                ULONG mask1;
                ULONG mask2;
                ULONG mask3;
                UBYTE *iptr;
                UBYTE cbuf[4];

                cbuf[0] = ((const UBYTE *)c)[0];
                cbuf[1] = ((const UBYTE *)c)[1];
                cbuf[2] = ((const UBYTE *)c)[2];
                cbuf[3] = ((const UBYTE *)c)[3];
                iptr = to + y * width + x;
                mask0 = (ULONG)src[0];
                mask1 = (ULONG)src[1];
                mask2 = (ULONG)src[2];
                mask3 = (ULONG)src[3];
                src += 4;
                len -= 4;
                SmcC4(iptr, cbuf, mask0, mask1, row_inc);
                iptr += row_inc;
                SmcC4(iptr, cbuf, mask2, mask3, row_inc);
                SmcBlockInc(&x, &y, width);
                cnt--;
            }
            break;
        case 0xC0:
        case 0xD0:
            if (hi_code == 0xC0UL) {
                c = &st->ss_SmcC[st->ss_SmcCCnt << 3];
                st->ss_SmcCCnt++;
                if (st->ss_SmcCCnt == SMC_MAX_CNT) {
                    st->ss_SmcCCnt = 0;
                }
                for (i = 0; i < 8UL; i++) {
                    ((UBYTE *)c)[i] = *src++;
                }
                len -= 8;
            } else {
                c = &st->ss_SmcC[((ULONG)*src++) << 3];
                len--;
            }
            cnt = code;
            while (cnt > 0) {
                ULONG t;
                ULONG m_bits0;
                ULONG m_bits1;
                UBYTE *iptr;
                UBYTE cbuf[8];

                for (i = 0; i < 8UL; i++) {
                    cbuf[i] = ((const UBYTE *)c)[i];
                }
                iptr = to + y * width + x;
                t = SmcReadBE16(src);
                m_bits0 = (t & 0xFFF0UL) << 8;
                m_bits1 = (t & 0x000FUL) << 8;
                src += 2;
                t = SmcReadBE16(src);
                m_bits0 |= (t & 0xFFF0UL) >> 4;
                m_bits1 |= (t & 0x000FUL) << 4;
                src += 2;
                t = SmcReadBE16(src);
                m_bits1 |= (t & 0xFFF0UL) << 8;
                m_bits1 |= (t & 0x000FUL);
                src += 2;
                len -= 6;
                SmcC8(iptr, cbuf, m_bits0, row_inc);
                iptr += row_inc;
                SmcC8(iptr, cbuf, m_bits1, row_inc);
                SmcBlockInc(&x, &y, width);
                cnt--;
            }
            break;
        case 0xE0:
            cnt = code;
            while (cnt > 0) {
                UBYTE *iptr;

                iptr = to + y * width + x;
                SmcC16(iptr, src); iptr += row_inc; src += 4;
                SmcC16(iptr, src); iptr += row_inc; src += 4;
                SmcC16(iptr, src); iptr += row_inc; src += 4;
                SmcC16(iptr, src); src += 4;
                len -= 16;
                SmcBlockInc(&x, &y, width);
                cnt--;
            }
            break;
        default:
            break;
        }
    }
    (void)height;
    (void)enc_size;
    return 0;
}
