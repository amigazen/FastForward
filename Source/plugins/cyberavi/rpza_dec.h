/*
 * SPDX-License-Identifier: BSD-2-Clause
 * SPDX-FileCopyrightText: Copyright 2026 amigazen project
 *
 * rpza_dec.h - Apple RPZA (Road Pizza) video decoder core.
 * C89 port of CyberAVI DecodeRPZAtoRGB / DecodeRPZAto332.
 */

#ifndef RPZA_DEC_H
#define RPZA_DEC_H

#include <exec/types.h>

LONG RpzaDecodeRgb(const UBYTE *from, ULONG enc_size, UBYTE *to,
    ULONG width, ULONG height);
LONG RpzaDecode332(const UBYTE *from, ULONG enc_size, UBYTE *to,
    ULONG width, ULONG height);

#endif /* RPZA_DEC_H */
