/*
 * SPDX-License-Identifier: BSD-2-Clause
 * SPDX-FileCopyrightText: Copyright 2026 amigazen project
 *
 * rpza_dec.c - Apple RPZA decoder (C89 port of CyberAVI DecodeRPZA.c).
 */

#include <exec/types.h>
#include "qt_color.h"
#include "rpza_dec.h"

static ULONG
RpzaReadBE16(const UBYTE *p)
{
    return ((ULONG)p[0] << 8) | (ULONG)p[1];
}

static ULONG
RpzaReadBE24(const UBYTE *p)
{
    return ((ULONG)p[0] << 16) | ((ULONG)p[1] << 8) | (ULONG)p[2];
}

static void
RpzaBlockIncRgb(ULONG *x, ULONG *y, ULONG width,
    UBYTE **im0, UBYTE **im1, UBYTE **im2, UBYTE **im3,
    ULONG block_stride, ULONG row_stride)
{
    *x += 4UL;
    *im0 += block_stride;
    *im1 += block_stride;
    *im2 += block_stride;
    *im3 += block_stride;
    if (*x >= width) {
        *x = 0;
        *y += 4UL;
        *im0 += row_stride;
        *im1 += row_stride;
        *im2 += row_stride;
        *im3 += row_stride;
    }
}

static void
RpzaBlockInc332(ULONG *x, ULONG *y, ULONG width,
    UBYTE **im0, UBYTE **im1, UBYTE **im2, UBYTE **im3,
    ULONG row_stride)
{
    *x += 4UL;
    *im0 += 4UL;
    *im1 += 4UL;
    *im2 += 4UL;
    *im3 += 4UL;
    if (*x >= width) {
        *x = 0;
        *y += 4UL;
        *im0 += row_stride;
        *im1 += row_stride;
        *im2 += row_stride;
        *im3 += row_stride;
    }
}

static void
RpzaFillRgb4(UBYTE *ip, UBYTE r, UBYTE g, UBYTE b)
{
    ip[0] = r; ip[3] = r; ip[6] = r; ip[9] = r;
    ip[1] = g; ip[4] = g; ip[7] = g; ip[10] = g;
    ip[2] = b; ip[5] = b; ip[8] = b; ip[11] = b;
}

static void
RpzaFillRgbMask4(UBYTE *ip, const UBYTE *r, const UBYTE *g,
    const UBYTE *b, ULONG mask)
{
    ULONG idx;

    idx = (mask >> 6) & 0x03UL;
    ip[0] = r[idx]; ip[1] = g[idx]; ip[2] = b[idx];
    idx = (mask >> 4) & 0x03UL;
    ip[3] = r[idx]; ip[4] = g[idx]; ip[5] = b[idx];
    idx = (mask >> 2) & 0x03UL;
    ip[6] = r[idx]; ip[7] = g[idx]; ip[8] = b[idx];
    idx = mask & 0x03UL;
    ip[9] = r[idx]; ip[10] = g[idx]; ip[11] = b[idx];
}

static void
RpzaFill3324(UBYTE *ip0, UBYTE *ip1, UBYTE *ip2, UBYTE *ip3, UBYTE c)
{
    ip0[0] = ip0[1] = ip0[2] = ip0[3] = c;
    ip1[0] = ip1[1] = ip1[2] = ip1[3] = c;
    ip2[0] = ip2[1] = ip2[2] = ip2[3] = c;
    ip3[0] = ip3[1] = ip3[2] = ip3[3] = c;
}

static void
RpzaFill332Mask4(UBYTE *ip, const UBYTE *c, ULONG mask)
{
    ip[0] = c[(mask >> 6) & 0x03UL];
    ip[1] = c[(mask >> 4) & 0x03UL];
    ip[2] = c[(mask >> 2) & 0x03UL];
    ip[3] = c[mask & 0x03UL];
}

LONG
RpzaDecodeRgb(const UBYTE *from, ULONG enc_size, UBYTE *to,
    ULONG width, ULONG height)
{
    ULONG code;
    UBYTE *im0;
    UBYTE *im1;
    UBYTE *im2;
    UBYTE *im3;
    ULONG row_inc;
    LONG len;
    ULONG x;
    ULONG y;
    const UBYTE *src;

    if (from == NULL || to == NULL || enc_size < 5UL || width == 0 ||
        height == 0) {
        return -1;
    }
    src = from + 1;
    len = (LONG)RpzaReadBE24(src);
    if ((ULONG)len != enc_size) {
        return -1;
    }
    src += 3;
    len -= 4;
    row_inc = width * 3UL;
    im0 = to;
    im1 = im0 + row_inc;
    im2 = im1 + row_inc;
    im3 = im2 + row_inc;
    row_inc = width * 9UL;
    x = 0;
    y = 0;
    while (len > 0) {
        code = (ULONG)*src++;
        len--;
        if (code >= 0xA0UL && code <= 0xBFUL) {
            ULONG color;
            ULONG skip;
            UBYTE r;
            UBYTE g;
            UBYTE b;

            color = RpzaReadBE16(src);
            src += 2;
            len -= 2;
            skip = code - 0x9FUL;
            QtColorRgb555(color, &r, &g, &b);
            while (skip > 0) {
                RpzaFillRgb4(im0, r, g, b);
                RpzaFillRgb4(im1, r, g, b);
                RpzaFillRgb4(im2, r, g, b);
                RpzaFillRgb4(im3, r, g, b);
                RpzaBlockIncRgb(&x, &y, width, &im0, &im1, &im2, &im3,
                    12UL, row_inc);
                skip--;
            }
        } else if (code >= 0x80UL && code <= 0x9FUL) {
            ULONG skip;

            skip = code - 0x7FUL;
            while (skip > 0) {
                RpzaBlockIncRgb(&x, &y, width, &im0, &im1, &im2, &im3,
                    12UL, row_inc);
                skip--;
            }
        } else if (code < 0x80UL || (code >= 0xC0UL && code <= 0xDFUL)) {
            ULONG cA;
            ULONG cB;

            if (code >= 0xC0UL) {
                cA = RpzaReadBE16(src);
                src += 2;
                len -= 4;
            } else {
                cA = (code << 8) | (ULONG)*src++;
                len -= 3;
            }
            cB = RpzaReadBE16(src);
            src += 2;
            if (code < 0x80UL && (cB & 0x8000UL) == 0UL) {
                ULONG i;
                ULONG d;
                UBYTE r[16];
                UBYTE g[16];
                UBYTE b[16];

                QtColorRgb555(cA, &r[0], &g[0], &b[0]);
                QtColorRgb555(cB, &r[1], &g[1], &b[1]);
                for (i = 2; i < 16UL; i++) {
                    d = RpzaReadBE16(src);
                    src += 2;
                    QtColorRgb555(d, &r[i], &g[i], &b[i]);
                }
                len -= 28;
                for (i = 0; i < 4UL; i++) {
                    ULONG j;
                    UBYTE *ip;

                    ip = (i == 0) ? im0 : (i == 1) ? im1 :
                        (i == 2) ? im2 : im3;
                    for (j = 0; j < 4UL; j++) {
                        ULONG k;

                        k = i * 4UL + j;
                        ip[j * 3 + 0] = r[k];
                        ip[j * 3 + 1] = g[k];
                        ip[j * 3 + 2] = b[k];
                    }
                }
                RpzaBlockIncRgb(&x, &y, width, &im0, &im1, &im2, &im3,
                    12UL, row_inc);
            } else {
                ULONG m_cnt;
                UBYTE r[4];
                UBYTE g[4];
                UBYTE b[4];

                if (code < 0x80UL) {
                    m_cnt = 1UL;
                } else {
                    m_cnt = code - 0xBFUL;
                }
                QtColorAvRgb(cA, cB, r, g, b);
                while (m_cnt > 0) {
                    ULONG mask;

                    mask = (ULONG)src[0];
                    RpzaFillRgbMask4(im0, r, g, b, mask);
                    mask = (ULONG)src[1];
                    RpzaFillRgbMask4(im1, r, g, b, mask);
                    mask = (ULONG)src[2];
                    RpzaFillRgbMask4(im2, r, g, b, mask);
                    mask = (ULONG)src[3];
                    RpzaFillRgbMask4(im3, r, g, b, mask);
                    RpzaBlockIncRgb(&x, &y, width, &im0, &im1, &im2, &im3,
                        12UL, row_inc);
                    src += 4;
                    len -= 4;
                    m_cnt--;
                }
            }
        }
    }
    return 0;
}

LONG
RpzaDecode332(const UBYTE *from, ULONG enc_size, UBYTE *to,
    ULONG width, ULONG height)
{
    ULONG code;
    UBYTE *im0;
    UBYTE *im1;
    UBYTE *im2;
    UBYTE *im3;
    ULONG row_inc;
    LONG len;
    ULONG x;
    ULONG y;
    const UBYTE *src;

    if (from == NULL || to == NULL || enc_size < 5UL || width == 0 ||
        height == 0) {
        return -1;
    }
    src = from + 1;
    len = (LONG)RpzaReadBE24(src);
    if ((ULONG)len != enc_size) {
        return -1;
    }
    src += 3;
    len -= 4;
    row_inc = width;
    im0 = to;
    im1 = im0 + row_inc;
    im2 = im1 + row_inc;
    im3 = im2 + row_inc;
    row_inc = width * 3UL;
    x = 0;
    y = 0;
    while (len > 0) {
        code = (ULONG)*src++;
        len--;
        if (code >= 0xA0UL && code <= 0xBFUL) {
            ULONG color;
            ULONG skip;
            UBYTE c;

            color = RpzaReadBE16(src);
            src += 2;
            len -= 2;
            skip = code - 0x9FUL;
            c = QtColor332From555((color >> 10) & 0x1FUL,
                (color >> 5) & 0x1FUL, color & 0x1FUL);
            while (skip > 0) {
                RpzaFill3324(im0, im1, im2, im3, c);
                RpzaBlockInc332(&x, &y, width, &im0, &im1, &im2, &im3,
                    row_inc);
                skip--;
            }
        } else if (code >= 0x80UL && code <= 0x9FUL) {
            ULONG skip;

            skip = code - 0x7FUL;
            while (skip > 0) {
                RpzaBlockInc332(&x, &y, width, &im0, &im1, &im2, &im3,
                    row_inc);
                skip--;
            }
        } else if (code < 0x80UL || (code >= 0xC0UL && code <= 0xDFUL)) {
            ULONG cA;
            ULONG cB;

            if (code >= 0xC0UL) {
                cA = RpzaReadBE16(src);
                src += 2;
                len -= 4;
            } else {
                cA = (code << 8) | (ULONG)*src++;
                len -= 3;
            }
            cB = RpzaReadBE16(src);
            src += 2;
            if (code < 0x80UL && (cB & 0x8000UL) == 0UL) {
                ULONG i;
                ULONG d;
                UBYTE c[16];

                c[0] = QtColor332From555((cA >> 10) & 0x1FUL,
                    (cA >> 5) & 0x1FUL, cA & 0x1FUL);
                c[1] = QtColor332From555((cB >> 10) & 0x1FUL,
                    (cB >> 5) & 0x1FUL, cB & 0x1FUL);
                for (i = 2; i < 16UL; i++) {
                    d = RpzaReadBE16(src);
                    src += 2;
                    c[i] = QtColor332From555((d >> 10) & 0x1FUL,
                        (d >> 5) & 0x1FUL, d & 0x1FUL);
                }
                len -= 28;
                for (i = 0; i < 4UL; i++) {
                    ULONG j;
                    UBYTE *ip;

                    ip = (i == 0) ? im0 : (i == 1) ? im1 :
                        (i == 2) ? im2 : im3;
                    for (j = 0; j < 4UL; j++) {
                        ip[j] = c[i * 4UL + j];
                    }
                }
                RpzaBlockInc332(&x, &y, width, &im0, &im1, &im2, &im3,
                    row_inc);
            } else {
                ULONG m_cnt;
                UBYTE c[4];
                ULONG rA5;
                ULONG gA5;
                ULONG bA5;
                ULONG rB5;
                ULONG gB5;
                ULONG bB5;

                if (code < 0x80UL) {
                    m_cnt = 1UL;
                } else {
                    m_cnt = code - 0xBFUL;
                }
                rA5 = (cA >> 10) & 0x1FUL;
                gA5 = (cA >> 5) & 0x1FUL;
                bA5 = cA & 0x1FUL;
                rB5 = (cB >> 10) & 0x1FUL;
                gB5 = (cB >> 5) & 0x1FUL;
                bB5 = cB & 0x1FUL;
                c[0] = QtColor332From555(rB5, gB5, bB5);
                c[1] = QtColor332From555((11UL * rA5 + 21UL * rB5) >> 5,
                    (11UL * gA5 + 21UL * gB5) >> 5,
                    (11UL * bA5 + 21UL * bB5) >> 5);
                c[2] = QtColor332From555((21UL * rA5 + 11UL * rB5) >> 5,
                    (21UL * gA5 + 11UL * gB5) >> 5,
                    (21UL * bA5 + 11UL * bB5) >> 5);
                c[3] = QtColor332From555(rA5, gA5, bA5);
                while (m_cnt > 0) {
                    RpzaFill332Mask4(im0, c, (ULONG)src[0]);
                    RpzaFill332Mask4(im1, c, (ULONG)src[1]);
                    RpzaFill332Mask4(im2, c, (ULONG)src[2]);
                    RpzaFill332Mask4(im3, c, (ULONG)src[3]);
                    RpzaBlockInc332(&x, &y, width, &im0, &im1, &im2, &im3,
                        row_inc);
                    src += 4;
                    len -= 4;
                    m_cnt--;
                }
            }
        }
    }
    return 0;
}
