/*
 * SPDX-License-Identifier: BSD-2-Clause
 * SPDX-FileCopyrightText: Copyright 2026 amigazen project
 *
 * qt_color.h - QuickTime 5:5:5 RGB and 3:3:2 helpers for CyberAVI
 * decoder cores (RPZA / SMC / QTRLE C89 ports).
 */

#ifndef QT_COLOR_H
#define QT_COLOR_H

#include <exec/types.h>

void QtColorRgb555(ULONG color, UBYTE *r, UBYTE *g, UBYTE *b);
void QtColorAvRgb(ULONG cA, ULONG cB, UBYTE *r4, UBYTE *g4, UBYTE *b4);
UBYTE QtColor332From555(ULONG r5, ULONG g5, ULONG b5);
void QtBuild332Palette(UBYTE *rgb888_256x3);

#endif /* QT_COLOR_H */
