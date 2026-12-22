/*
 * SPDX-License-Identifier: BSD-2-Clause
 * SPDX-FileCopyrightText: Copyright 2026 amigazen project
 *
 * qtrle_dec.c - QuickTime RLE decoder (C89 port of CyberAVI DecodeQTRLE.c).
 */

#include <exec/types.h>
#include "qt_color.h"
#include "qtrle_dec.h"

static ULONG
QtrleReadBE16(const UBYTE *p)
{
    return ((ULONG)p[0] << 8) | (ULONG)p[1];
}

static LONG
QtrleParseHeader(const UBYTE **psrc, LONG *lines, ULONG height, LONG *y_out)
{
    const UBYTE *src;
    ULONG d;
    ULONG y;
    ULONG line_count;

    src = *psrc;
    d = QtrleReadBE16(src);
    src += 2;
    if ((d & 0x0008UL) != 0UL) {
        /* start_line, 2 unknown bytes, line_count, 2 unknown bytes */
        y = QtrleReadBE16(src);
        src += 4;
        line_count = QtrleReadBE16(src);
        src += 4;
    } else {
        y = 0;
        line_count = height;
    }
    *psrc = src;
    *lines = (LONG)line_count;
    *y_out = y;
    return 0;
}

LONG
QtrleDecode1(const UBYTE *from, ULONG enc_size, UBYTE *to,
    ULONG width, ULONG height)
{
    const UBYTE *src;
    LONG lines;
    ULONG y;
    LONG y_iter;

    if (from == NULL || to == NULL || width == 0 || height == 0) {
        return -1;
    }
    if (enc_size < 8UL) {
        return 0;   /* QuickTime "no change" frame: keep previous image */
    }
    src = from + 4;
    QtrleParseHeader(&src, &lines, height, &y);
    y_iter = (LONG)y - 1L;
    lines++;
    while (lines > 0) {
        ULONG xskip;
        ULONG cnt;
        UBYTE *iptr;

        xskip = (ULONG)*src++;
        cnt = (ULONG)*src++;
        if (cnt == 0) {
            break;
        }
        if (xskip == 0x80UL && cnt == 0x00UL) {
            lines = 0;
            y_iter++;
        } else if (xskip == 0x80UL && cnt == 0xFFUL) {
            lines--;
            y_iter++;
        } else {
            if ((xskip & 0x80UL) != 0UL) {
                lines--;
                y_iter++;
                xskip &= 0x7FUL;
            }
            iptr = to + (ULONG)y_iter * width + (xskip << 4);
            if (cnt < 0x80UL) {
                while (cnt > 0) {
                    ULONG i;
                    ULONG mask;
                    ULONG d;

                    d = QtrleReadBE16(src);
                    src += 2;
                    mask = 0x8000UL;
                    for (i = 0; i < 16UL; i++) {
                        *iptr++ = (d & mask) ? 0 : 1;
                        mask >>= 1;
                    }
                    cnt--;
                }
            } else {
                ULONG d;
                ULONG i;
                ULONG mask;

                cnt = 0x100UL - cnt;
                d = QtrleReadBE16(src);
                src += 2;
                while (cnt > 0) {
                    mask = 0x8000UL;
                    for (i = 0; i < 16UL; i++) {
                        *iptr++ = (d & mask) ? 0 : 1;
                        mask >>= 1;
                    }
                    cnt--;
                }
            }
        }
    }
    return 0;
}

LONG
QtrleDecode4(const UBYTE *from, ULONG enc_size, UBYTE *to,
    ULONG width, ULONG height)
{
    const UBYTE *src;
    LONG lines;
    ULONG y;

    if (from == NULL || to == NULL || width == 0 || height == 0) {
        return -1;
    }
    if (enc_size < 8UL) {
        return 0;   /* QuickTime "no change" frame: keep previous image */
    }
    src = from + 4;
    QtrleParseHeader(&src, &lines, height, &y);
    while (lines > 0) {
        ULONG xskip;
        ULONG cnt;
        UBYTE *iptr;

        xskip = (ULONG)*src++;
        if (xskip == 0) {
            break;
        }
        cnt = (ULONG)*src++;
        iptr = to + y * width + (xskip << 2);
        while (cnt != 0xFFUL) {
            if (cnt == 0x00UL) {
                xskip = (ULONG)*src++;
                iptr += xskip << 2;
            } else if (cnt < 0x80UL) {
                cnt *= 4UL;
                while (cnt > 0) {
                    *iptr++ = *src++;
                    cnt--;
                }
            } else {
                UBYTE d;

                cnt = 0x100UL - cnt;
                d = *src++;
                while (cnt > 0) {
                    *iptr++ = d;
                    cnt--;
                }
            }
            cnt = (ULONG)*src++;
        }
        y++;
        lines--;
    }
    return 0;
}

LONG
QtrleDecode8(const UBYTE *from, ULONG enc_size, UBYTE *to,
    ULONG width, ULONG height)
{
    const UBYTE *src;
    LONG lines;
    ULONG y;

    if (from == NULL || to == NULL || width == 0 || height == 0) {
        return -1;
    }
    if (enc_size < 8UL) {
        return 0;   /* QuickTime "no change" frame: keep previous image */
    }
    src = from + 4;
    QtrleParseHeader(&src, &lines, height, &y);
    while (lines > 0) {
        ULONG xskip;
        ULONG cnt;
        UBYTE *iptr;

        xskip = (ULONG)*src++;
        if (xskip == 0) {
            break;
        }
        cnt = (ULONG)*src++;
        iptr = to + y * width + ((xskip - 1UL) << 2);
        while (cnt != 0xFFUL) {
            if (cnt == 0x00UL) {
                xskip = (ULONG)*src++;
                iptr += (xskip - 1UL) << 2;
            } else if (cnt < 0x80UL) {
                cnt *= 4UL;
                while (cnt > 0) {
                    *iptr++ = *src++;
                    cnt--;
                }
            } else {
                UBYTE d1;
                UBYTE d2;
                UBYTE d3;
                UBYTE d4;

                cnt = 0x100UL - cnt;
                d1 = src[0];
                d2 = src[1];
                d3 = src[2];
                d4 = src[3];
                src += 4;
                while (cnt > 0) {
                    iptr[0] = d1;
                    iptr[1] = d2;
                    iptr[2] = d3;
                    iptr[3] = d4;
                    iptr += 4;
                    cnt--;
                }
            }
            cnt = (ULONG)*src++;
        }
        y++;
        lines--;
    }
    return 0;
}

LONG
QtrleDecode16Rgb(const UBYTE *from, ULONG enc_size, UBYTE *to,
    ULONG width, ULONG height)
{
    const UBYTE *src;
    LONG lines;
    ULONG y;

    if (from == NULL || to == NULL || width == 0 || height == 0) {
        return -1;
    }
    if (enc_size < 8UL) {
        return 0;   /* QuickTime "no change" frame: keep previous image */
    }
    src = from + 4;
    QtrleParseHeader(&src, &lines, height, &y);
    while (lines > 0) {
        ULONG xskip;
        ULONG cnt;
        UBYTE *iptr;

        xskip = (ULONG)*src++;
        if (xskip == 0) {
            break;
        }
        cnt = (ULONG)*src++;
        iptr = to + (y * width + xskip - 1UL) * 3UL;
        while (cnt != 0xFFUL) {
            if (cnt == 0x00UL) {
                xskip = (ULONG)*src++;
                iptr += (xskip - 1UL) * 3UL;
            } else if (cnt < 0x80UL) {
                while (cnt > 0) {
                    ULONG d;
                    UBYTE r;
                    UBYTE g;
                    UBYTE b;

                    d = QtrleReadBE16(src);
                    src += 2;
                    QtColorRgb555(d, &r, &g, &b);
                    iptr[0] = r;
                    iptr[1] = g;
                    iptr[2] = b;
                    iptr += 3;
                    cnt--;
                }
            } else {
                ULONG d;
                UBYTE r;
                UBYTE g;
                UBYTE b;

                cnt = 0x100UL - cnt;
                d = QtrleReadBE16(src);
                src += 2;
                QtColorRgb555(d, &r, &g, &b);
                while (cnt > 0) {
                    iptr[0] = r;
                    iptr[1] = g;
                    iptr[2] = b;
                    iptr += 3;
                    cnt--;
                }
            }
            cnt = (ULONG)*src++;
        }
        y++;
        lines--;
    }
    return 0;
}

/*
 * Direct-colour QuickTime RLE (16, 24 or 32 bits per pixel), bounds
 * checked against both the packet and the frame. Writes RGB24 (outBpp
 * 3) or RGB332 chunky (outBpp 1, matches QtBuild332Palette). Per line:
 * a skip byte (1-based start column), then codes: 0 = new skip byte,
 * -1 = end of line, n > 0 = n literal pixels, n < 0 = one pixel
 * repeated -n times.
 */
static void
QtrlePut(UBYTE *to, ULONG outBpp, ULONG idx, UBYTE r, UBYTE g, UBYTE b)
{
    if (outBpp == 1UL) {
        to[idx] = (UBYTE)((r & 0xE0) | ((g >> 3) & 0x1C) | (b >> 6));
    } else {
        to += idx * 3UL;
        to[0] = r;
        to[1] = g;
        to[2] = b;
    }
}

LONG
QtrleDecodeDirect(const UBYTE *from, ULONG enc_size, UBYTE *to,
    ULONG width, ULONG height, ULONG depth, ULONG outBpp)
{
    const UBYTE *src;
    const UBYTE *end;
    LONG lines;
    LONG y;
    ULONG bpp;
    ULONG x;
    LONG code;
    ULONG n;
    UBYTE r;
    UBYTE g;
    UBYTE b;

    if (from == NULL || to == NULL || width == 0 || height == 0) {
        return -1;
    }
    if (enc_size < 8UL) {
        return 0;   /* "no change" frame */
    }
    bpp = (depth <= 16UL) ? 2UL : (depth <= 24UL) ? 3UL : 4UL;
    end = from + enc_size;
    src = from + 4;
    QtrleParseHeader(&src, &lines, height, &y);
    while (lines > 0 && src < end) {
        if (y < 0 || (ULONG)y >= height) {
            break;
        }
        x = (ULONG)*src++;
        if (x == 0) {
            break;
        }
        x--;
        for (;;) {
            if (src >= end) {
                return 0;
            }
            code = (LONG)(signed char)*src++;
            if (code == -1) {
                break;
            }
            if (code == 0) {
                if (src >= end) {
                    return 0;
                }
                x += (ULONG)*src++ - 1UL;
                continue;
            }
            n = (code > 0) ? (ULONG)code : (ULONG)(-code);
            if (code < 0) {
                if (src + bpp > end) {
                    return 0;
                }
            } else if (src + bpp * n > end) {
                return 0;
            }
            while (n > 0) {
                if (bpp == 2UL) {
                    QtColorRgb555(QtrleReadBE16(src), &r, &g, &b);
                } else if (bpp == 3UL) {
                    r = src[0];
                    g = src[1];
                    b = src[2];
                } else {
                    r = src[1];
                    g = src[2];
                    b = src[3];
                }
                if (code > 0) {
                    src += bpp;
                }
                if (x < width) {
                    QtrlePut(to, outBpp, (ULONG)y * width + x, r, g, b);
                }
                x++;
                n--;
            }
            if (code < 0) {
                src += bpp;
            }
        }
        y++;
        lines--;
    }
    return 0;
}
