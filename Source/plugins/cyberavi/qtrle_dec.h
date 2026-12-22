/*
 * SPDX-License-Identifier: BSD-2-Clause
 * SPDX-FileCopyrightText: Copyright 2026 amigazen project
 *
 * qtrle_dec.h - QuickTime RLE video decoder core (C89 CyberAVI port).
 */

#ifndef QTRLE_DEC_H
#define QTRLE_DEC_H

#include <exec/types.h>

LONG QtrleDecode1(const UBYTE *from, ULONG enc_size, UBYTE *to,
    ULONG width, ULONG height);
LONG QtrleDecode4(const UBYTE *from, ULONG enc_size, UBYTE *to,
    ULONG width, ULONG height);
LONG QtrleDecode8(const UBYTE *from, ULONG enc_size, UBYTE *to,
    ULONG width, ULONG height);
LONG QtrleDecode16Rgb(const UBYTE *from, ULONG enc_size, UBYTE *to,
    ULONG width, ULONG height);

LONG QtrleDecodeDirect(const UBYTE *from, ULONG enc_size, UBYTE *to,
    ULONG width, ULONG height, ULONG depth, ULONG outBpp);

#endif /* QTRLE_DEC_H */
