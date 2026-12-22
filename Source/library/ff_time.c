/*
 * SPDX-License-Identifier: BSD-2-Clause
 * SPDX-FileCopyrightText: Copyright 2026 amigazen project
 *
 * Copyright (c) 2026, amigazen project
 * All rights reserved.
 *
 * Redistribution and use in source and binary forms, with or without
 * modification, are permitted provided that the following conditions
 * are met:
 *
 * 1. Redistributions of source code must retain the above copyright
 *    notice, this list of conditions and the following disclaimer.
 *
 * 2. Redistributions in binary form must reproduce the above copyright
 *    notice, this list of conditions and the following disclaimer in
 *    the documentation and/or other materials provided with the
 *    distribution.
 *
 * THIS SOFTWARE IS PROVIDED BY THE COPYRIGHT HOLDERS AND CONTRIBUTORS
 * "AS IS" AND ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT
 * LIMITED TO, THE IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS
 * FOR A PARTICULAR PURPOSE ARE DISCLAIMED. IN NO EVENT SHALL THE
 * COPYRIGHT HOLDER OR CONTRIBUTORS BE LIABLE FOR ANY DIRECT, INDIRECT,
 * INCIDENTAL, SPECIAL, EXEMPLARY, OR CONSEQUENTIAL DAMAGES (INCLUDING,
 * BUT NOT LIMITED TO, PROCUREMENT OF SUBSTITUTE GOODS OR SERVICES;
 * LOSS OF USE, DATA, OR PROFITS; OR BUSINESS INTERRUPTION) HOWEVER
 * CAUSED AND ON ANY THEORY OF LIABILITY, WHETHER IN CONTRACT, STRICT
 * LIABILITY, OR TORT (INCLUDING NEGLIGENCE OR OTHERWISE) ARISING IN
 * ANY WAY OUT OF THE USE OF THIS SOFTWARE, EVEN IF ADVISED OF THE
 * POSSIBILITY OF SUCH DAMAGE.
 */

/*
 * ff_time.c - 64-bit media time arithmetic for a compiler without a
 * 64-bit integer type (SAS/C 6). See struct FFTime in ffplugin.h.
 *
 * FFTimeMulDiv computes dst = src * num / den with a 96-bit intermediate,
 * truncating toward zero and saturating at the FFTime range. It is the
 * single primitive behind every rate conversion in the engine:
 *
 *   samples -> usec   FFTimeMulDiv(&t, &samples, 1000000, rate)
 *   usec -> 90 kHz    FFTimeMulDiv(&t, &usec, 90000, 1000000)
 *   usec -> msec      FFTimeMulDiv(&t, &usec, 1, 1000)
 */

#include <exec/types.h>

#include <libraries/ffplugin.h>
#include <fastforward/ff_internal.h>

static void
FFTimeNegate(LONG *hi, ULONG *lo)
{
    *lo = ~*lo + 1UL;
    *hi = (LONG)~(ULONG)*hi + ((*lo == 0UL) ? 1L : 0L);
}

void
FFTimeMulDiv(struct FFTime *dst, const struct FFTime *src, ULONG num,
    ULONG den)
{
    ULONG a[4];          /* |src| as 16-bit limbs, least significant first */
    ULONG b[2];          /* num as 16-bit limbs                            */
    ULONG p[6];          /* 96-bit product                                 */
    ULONG q[6];          /* 96-bit quotient                                */
    ULONG t;
    ULONG carry;
    ULONG rem;
    ULONG hibit;
    ULONG hi;
    ULONG lo;
    LONG  shi;
    BOOL  neg;
    int   i;
    int   j;
    int   bit;

    if (dst == NULL || src == NULL) {
        return;
    }
    if (den == 0UL || FFTIME_IS_NONE(src)) {
        FFTIME_SET_NONE(dst);
        return;
    }

    shi = src->ft_Hi;
    lo = src->ft_Lo;
    neg = (BOOL)(shi < 0L);
    if (neg) {
        FFTimeNegate(&shi, &lo);
    }
    hi = (ULONG)shi;

    a[0] = lo & 0xFFFFUL;
    a[1] = lo >> 16;
    a[2] = hi & 0xFFFFUL;
    a[3] = hi >> 16;
    b[0] = num & 0xFFFFUL;
    b[1] = num >> 16;

    for (i = 0; i < 6; i++) {
        p[i] = 0UL;
        q[i] = 0UL;
    }
    for (i = 0; i < 4; i++) {
        carry = 0UL;
        for (j = 0; j < 2; j++) {
            t = a[i] * b[j] + p[i + j] + carry;
            p[i + j] = t & 0xFFFFUL;
            carry = t >> 16;
        }
        p[i + 2] = carry;
    }

    if (den <= 0xFFFFUL) {
        /* rem < den < 2^16, so (rem << 16 | limb) fits 32 bits. */
        rem = 0UL;
        for (i = 5; i >= 0; i--) {
            t = (rem << 16) | p[i];
            q[i] = t / den;
            rem = t % den;
        }
    } else {
        /* Restoring binary long division, 96 steps. */
        rem = 0UL;
        for (bit = 95; bit >= 0; bit--) {
            hibit = rem >> 31;
            rem = (rem << 1) | ((p[bit >> 4] >> (bit & 15)) & 1UL);
            if (hibit != 0UL || rem >= den) {
                rem -= den;
                q[bit >> 4] |= 1UL << (bit & 15);
            }
        }
    }

    if (q[5] != 0UL || q[4] != 0UL || (q[3] & 0x8000UL) != 0UL) {
        hi = 0x7FFFFFFFUL;           /* saturate */
        lo = 0xFFFFFFFFUL;
    } else {
        hi = (q[3] << 16) | q[2];
        lo = (q[1] << 16) | q[0];
    }

    shi = (LONG)hi;
    if (neg) {
        FFTimeNegate(&shi, &lo);
    }
    dst->ft_Hi = shi;
    dst->ft_Lo = lo;
}
