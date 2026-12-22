/*
 * SPDX-License-Identifier: BSD-2-Clause
 * SPDX-FileCopyrightText: Copyright 2026 amigazen project
 *
 * fpadpcm_dec.c - FP_ADPCM (FlowerPower / MT_ADPCM) decode core
 *
 * Public Domain decode algorithm (Tobias Seiler / "MastaTabs", after
 * Christian "FlowerPower" Buchner); see fpadpcm_dec.h and
 * examples7/ADPCM/MT_ADPCM/ADPCM_Decrunch.c. Adapted here to AmigaOS
 * exec types, declaration-at-block-top C89 style and a streaming
 * signature that threads the predictor state through joinCode so the
 * stream can be decoded packet by packet.
 *
 * Each 3-byte input group encodes 24/bits samples (12 for 2-bit, 8 for
 * 3-bit, 6 for 4-bit). The decoded samples are signed 8-bit, centred on
 * zero, ready to be promoted to 16-bit by the caller.
 */

#include <exec/types.h>

#include "fpadpcm_dec.h"

/*
 * Per-step magnitude scaling, indexed [bits-2][code & magnitude-mask].
 * Values are 16-bit so the delta * matrix product stays inside 32 bits
 * (max delta 0xffff * max entry 0x6607 < 0x80000000).
 */
static const UWORD FPADPCMMatrix[3][8] = {
    { 0x3800, 0x5600, 0, 0, 0, 0, 0, 0 },
    { 0x399A, 0x3A9F, 0x4D14, 0x6607, 0, 0, 0, 0 },
    { 0x3556, 0x3556, 0x399A, 0x3A9F, 0x4200, 0x4D14, 0x6607, 0x6607 }
};

/* Low-bit masks: FPADPCMBitMask[n] keeps the low n bits. */
static const UBYTE FPADPCMBitMask[9] = {
    0, 0x01, 0x03, 0x07, 0x0F, 0x1F, 0x3F, 0x7F, 0xFF
};

ULONG
FPADPCMSampleCount(UBYTE bits, ULONG length)
{
    if (bits < 2 || bits > 4) {
        return 0;
    }
    return (length / 3UL) * (24UL / (ULONG)bits);
}

ULONG
FPADPCMDecompress(UBYTE bits, const UBYTE *source, ULONG length,
    UBYTE *dest, ULONG joinCode)
{
    WORD estMax;
    UWORD delta;
    ULONG groups;
    UBYTE magMask;
    UBYTE signBit;

    if (bits < 2 || bits > 4 || source == NULL || dest == NULL) {
        return joinCode;
    }

    estMax = (WORD)(joinCode & 0xFFFFUL);
    delta = (UWORD)((joinCode >> 16) & 0xFFFFUL);
    if (delta == 0) {
        delta = 5;
    }

    magMask = FPADPCMBitMask[bits - 1];
    signBit = (UBYTE)(1U << (bits - 1));
    groups = length / 3UL;

    while (groups-- != 0) {
        UBYTE sampleCount;
        ULONG temp;

        sampleCount = (UBYTE)(24U / bits);
        temp = ((ULONG)source[0] << 16) |
               ((ULONG)source[1] << 8) |
               (ULONG)source[2];
        source += 3;

        while (sampleCount-- != 0) {
            WORD newEstMax;
            UBYTE shifter;
            UBYTE code;
            UBYTE mag;
            ULONG scaled;

            shifter = (UBYTE)(temp >> ((ULONG)sampleCount * bits));
            mag = (UBYTE)(shifter & magMask);

            /*
             * Seed the estimate with HALF the *current* delta before any
             * escape override - the original cruncher computes this with
             * the incoming delta, then (for 4-bit code 0) drops delta to
             * the floor, which only affects the scaling below.
             */
            newEstMax = (WORD)(delta >> 1);

            /*
             * 4-bit stream uses code 0 as an explicit "reset delta to
             * the floor" escape; mirror the original cruncher exactly.
             */
            if (bits == 4 && (shifter & 0x0F) == 0) {
                delta = 4;
            }

            code = mag;
            while (code-- != 0) {
                newEstMax = (WORD)(newEstMax + delta);
            }

            scaled = (ULONG)delta * (ULONG)FPADPCMMatrix[bits - 2][mag];

            if (shifter & signBit) {
                newEstMax = (WORD)(-newEstMax);
            }
            estMax = (WORD)((estMax + newEstMax) & 0xFFFF);

            delta = (UWORD)(((LONG)(scaled + 8192UL)) >> 14);
            if (delta < 5) {
                delta = 5;
            }

            newEstMax = (WORD)(estMax >> 6);
            if (newEstMax > 127) {
                *dest++ = (UBYTE)127;
            } else if (newEstMax < -128) {
                *dest++ = (UBYTE)(-128);
            } else {
                *dest++ = (UBYTE)newEstMax;
            }
        }
    }

    return ((ULONG)delta << 16) | ((ULONG)estMax & 0xFFFFUL);
}
