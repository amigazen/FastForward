/*
 * SPDX-License-Identifier: BSD-2-Clause
 * SPDX-FileCopyrightText: Copyright 2026 amigazen project
 *
 * qt_color.c - colour conversion helpers shared by QuickTime video cores.
 */

#include <exec/types.h>
#include "qt_color.h"

void
QtColorRgb555(ULONG color, UBYTE *r, UBYTE *g, UBYTE *b)
{
    ULONG r5;
    ULONG g5;
    ULONG b5;

    r5 = (color >> 10) & 0x1FUL;
    g5 = (color >> 5) & 0x1FUL;
    b5 = color & 0x1FUL;
    *r = (UBYTE)((r5 << 3) | (r5 >> 2));
    *g = (UBYTE)((g5 << 3) | (g5 >> 2));
    *b = (UBYTE)((b5 << 3) | (b5 >> 2));
}

void
QtColorAvRgb(ULONG cA, ULONG cB, UBYTE *r4, UBYTE *g4, UBYTE *b4)
{
    ULONG rA5;
    ULONG gA5;
    ULONG bA5;
    ULONG rB5;
    ULONG gB5;
    ULONG bB5;
    ULONG r05;
    ULONG g05;
    ULONG b05;
    ULONG r15;
    ULONG g15;
    ULONG b15;

    rA5 = (cA >> 10) & 0x1FUL;
    gA5 = (cA >> 5) & 0x1FUL;
    bA5 = cA & 0x1FUL;
    rB5 = (cB >> 10) & 0x1FUL;
    gB5 = (cB >> 5) & 0x1FUL;
    bB5 = cB & 0x1FUL;
    r05 = (21UL * rA5 + 11UL * rB5) >> 5;
    r15 = (11UL * rA5 + 21UL * rB5) >> 5;
    g05 = (21UL * gA5 + 11UL * gB5) >> 5;
    g15 = (11UL * gA5 + 21UL * gB5) >> 5;
    b05 = (21UL * bA5 + 11UL * bB5) >> 5;
    b15 = (11UL * bA5 + 21UL * bB5) >> 5;
    r4[0] = (UBYTE)((rB5 << 3) | (rB5 >> 2));
    r4[1] = (UBYTE)((r15 << 3) | (r15 >> 2));
    r4[2] = (UBYTE)((r05 << 3) | (r05 >> 2));
    r4[3] = (UBYTE)((rA5 << 3) | (rA5 >> 2));
    g4[0] = (UBYTE)((gB5 << 3) | (gB5 >> 2));
    g4[1] = (UBYTE)((g15 << 3) | (g15 >> 2));
    g4[2] = (UBYTE)((g05 << 3) | (g05 >> 2));
    g4[3] = (UBYTE)((gA5 << 3) | (gA5 >> 2));
    b4[0] = (UBYTE)((bB5 << 3) | (bB5 >> 2));
    b4[1] = (UBYTE)((b15 << 3) | (b15 >> 2));
    b4[2] = (UBYTE)((b05 << 3) | (b05 >> 2));
    b4[3] = (UBYTE)((bA5 << 3) | (bA5 >> 2));
}

UBYTE
QtColor332From555(ULONG r5, ULONG g5, ULONG b5)
{
    UBYTE r3;
    UBYTE g3;
    UBYTE b2;

    r3 = (UBYTE)(r5 >> 2);
    g3 = (UBYTE)(g5 >> 2);
    b2 = (UBYTE)(b5 >> 3);
    return (UBYTE)((r3 << 5) | (g3 << 2) | b2);
}

void
QtBuild332Palette(UBYTE *rgb888_256x3)
{
    ULONG idx;
    ULONG r5;
    ULONG g5;
    ULONG b5;
    UBYTE r;
    UBYTE g;
    UBYTE b;

    for (idx = 0; idx < 256UL; idx++) {
        r5 = (idx >> 5) & 0x07UL;
        g5 = (idx >> 2) & 0x07UL;
        b5 = idx & 0x03UL;
        r = (UBYTE)((r5 << 5) | (r5 << 2) | (r5 >> 1));
        g = (UBYTE)((g5 << 5) | (g5 << 2) | (g5 >> 1));
        b = (UBYTE)((b5 << 6) | (b5 << 4) | (b5 << 2) | b5);
        rgb888_256x3[idx * 3 + 0] = r;
        rgb888_256x3[idx * 3 + 1] = g;
        rgb888_256x3[idx * 3 + 2] = b;
    }
}
