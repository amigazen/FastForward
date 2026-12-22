/*
 * SPDX-License-Identifier: BSD-2-Clause
 * SPDX-FileCopyrightText: Copyright 2026 amigazen project
 *
 * pcm_convert.h - sample-level converters for pcm.codec.
 *
 * Kept separate from pcm_codec.c so the G.711 tables and the integer
 * IEEE-float decoders can be unit-tested on a host compiler without
 * the AmigaOS plugin scaffolding. Included by pcm_codec.c only; every
 * symbol is static.
 *
 * Every converter returns a signed 16-bit sample as a LONG. No FPU and
 * no utility.library: only shifts, masks and adds (SAS/C routes 32-bit
 * mul/div through utility.library, which a LoadSeg plugin has no base
 * for).
 */

#ifndef PCM_CONVERT_H
#define PCM_CONVERT_H

/*
 * Input sample layouts pcm.codec understands. Wider than FFAF_*
 * (a UWORD shared with every other plugin), so private to the codec.
 */
#define PCF_NONE    0
#define PCF_U8      1   /* unsigned 8-bit (WAV, QuickTime 'raw ')   */
#define PCF_S8      2   /* signed 8-bit (AIFF, 8SVX, CDXL, AU 2)    */
#define PCF_S16BE   3
#define PCF_S16LE   4
#define PCF_S24BE   5
#define PCF_S24LE   6
#define PCF_S32BE   7
#define PCF_S32LE   8
#define PCF_F32BE   9
#define PCF_F32LE   10
#define PCF_F64BE   11
#define PCF_F64LE   12
#define PCF_ULAW    13  /* G.711 mu-law                             */
#define PCF_ALAW    14  /* G.711 A-law                              */

/*
 * G.711 expansion tables, 16-bit linear output (same values as the
 * ITU/Sun reference decoder: mu-law +-32124, A-law +-32256).
 */
static const WORD PcmUlawTable[256] = {
    -32124, -31100, -30076, -29052, -28028, -27004, -25980, -24956,
    -23932, -22908, -21884, -20860, -19836, -18812, -17788, -16764,
    -15996, -15484, -14972, -14460, -13948, -13436, -12924, -12412,
    -11900, -11388, -10876, -10364,  -9852,  -9340,  -8828,  -8316,
     -7932,  -7676,  -7420,  -7164,  -6908,  -6652,  -6396,  -6140,
     -5884,  -5628,  -5372,  -5116,  -4860,  -4604,  -4348,  -4092,
     -3900,  -3772,  -3644,  -3516,  -3388,  -3260,  -3132,  -3004,
     -2876,  -2748,  -2620,  -2492,  -2364,  -2236,  -2108,  -1980,
     -1884,  -1820,  -1756,  -1692,  -1628,  -1564,  -1500,  -1436,
     -1372,  -1308,  -1244,  -1180,  -1116,  -1052,   -988,   -924,
      -876,   -844,   -812,   -780,   -748,   -716,   -684,   -652,
      -620,   -588,   -556,   -524,   -492,   -460,   -428,   -396,
      -372,   -356,   -340,   -324,   -308,   -292,   -276,   -260,
      -244,   -228,   -212,   -196,   -180,   -164,   -148,   -132,
      -120,   -112,   -104,    -96,    -88,    -80,    -72,    -64,
       -56,    -48,    -40,    -32,    -24,    -16,     -8,      0,
     32124,  31100,  30076,  29052,  28028,  27004,  25980,  24956,
     23932,  22908,  21884,  20860,  19836,  18812,  17788,  16764,
     15996,  15484,  14972,  14460,  13948,  13436,  12924,  12412,
     11900,  11388,  10876,  10364,   9852,   9340,   8828,   8316,
      7932,   7676,   7420,   7164,   6908,   6652,   6396,   6140,
      5884,   5628,   5372,   5116,   4860,   4604,   4348,   4092,
      3900,   3772,   3644,   3516,   3388,   3260,   3132,   3004,
      2876,   2748,   2620,   2492,   2364,   2236,   2108,   1980,
      1884,   1820,   1756,   1692,   1628,   1564,   1500,   1436,
      1372,   1308,   1244,   1180,   1116,   1052,    988,    924,
       876,    844,    812,    780,    748,    716,    684,    652,
       620,    588,    556,    524,    492,    460,    428,    396,
       372,    356,    340,    324,    308,    292,    276,    260,
       244,    228,    212,    196,    180,    164,    148,    132,
       120,    112,    104,     96,     88,     80,     72,     64,
        56,     48,     40,     32,     24,     16,      8,      0
};

static const WORD PcmAlawTable[256] = {
     -5504,  -5248,  -6016,  -5760,  -4480,  -4224,  -4992,  -4736,
     -7552,  -7296,  -8064,  -7808,  -6528,  -6272,  -7040,  -6784,
     -2752,  -2624,  -3008,  -2880,  -2240,  -2112,  -2496,  -2368,
     -3776,  -3648,  -4032,  -3904,  -3264,  -3136,  -3520,  -3392,
    -22016, -20992, -24064, -23040, -17920, -16896, -19968, -18944,
    -30208, -29184, -32256, -31232, -26112, -25088, -28160, -27136,
    -11008, -10496, -12032, -11520,  -8960,  -8448,  -9984,  -9472,
    -15104, -14592, -16128, -15616, -13056, -12544, -14080, -13568,
      -344,   -328,   -376,   -360,   -280,   -264,   -312,   -296,
      -472,   -456,   -504,   -488,   -408,   -392,   -440,   -424,
       -88,    -72,   -120,   -104,    -24,     -8,    -56,    -40,
      -216,   -200,   -248,   -232,   -152,   -136,   -184,   -168,
     -1376,  -1312,  -1504,  -1440,  -1120,  -1056,  -1248,  -1184,
     -1888,  -1824,  -2016,  -1952,  -1632,  -1568,  -1760,  -1696,
      -688,   -656,   -752,   -720,   -560,   -528,   -624,   -592,
      -944,   -912,  -1008,   -976,   -816,   -784,   -880,   -848,
      5504,   5248,   6016,   5760,   4480,   4224,   4992,   4736,
      7552,   7296,   8064,   7808,   6528,   6272,   7040,   6784,
      2752,   2624,   3008,   2880,   2240,   2112,   2496,   2368,
      3776,   3648,   4032,   3904,   3264,   3136,   3520,   3392,
     22016,  20992,  24064,  23040,  17920,  16896,  19968,  18944,
     30208,  29184,  32256,  31232,  26112,  25088,  28160,  27136,
     11008,  10496,  12032,  11520,   8960,   8448,   9984,   9472,
     15104,  14592,  16128,  15616,  13056,  12544,  14080,  13568,
       344,    328,    376,    360,    280,    264,    312,    296,
       472,    456,    504,    488,    408,    392,    440,    424,
        88,     72,    120,    104,     24,      8,     56,     40,
       216,    200,    248,    232,    152,    136,    184,    168,
      1376,   1312,   1504,   1440,   1120,   1056,   1248,   1184,
      1888,   1824,   2016,   1952,   1632,   1568,   1760,   1696,
       688,    656,    752,    720,    560,    528,    624,    592,
       944,    912,   1008,    976,    816,    784,    880,    848
};

/* Bytes per single-channel sample, 0 if the layout is unknown. */
static UWORD
PcmSampleBytes(UBYTE fmt)
{
    switch (fmt) {
    case PCF_U8: case PCF_S8: case PCF_ULAW: case PCF_ALAW:
        return 1;
    case PCF_S16BE: case PCF_S16LE:
        return 2;
    case PCF_S24BE: case PCF_S24LE:
        return 3;
    case PCF_S32BE: case PCF_S32LE: case PCF_F32BE: case PCF_F32LE:
        return 4;
    case PCF_F64BE: case PCF_F64LE:
        return 8;
    }
    return 0;
}

/*
 * IEEE-754 single (as raw bits) -> S16, by exponent arithmetic.
 * value = 1.m * 2^(e-127); S16 = value * 32768 = m24 * 2^(e-135)
 * where m24 includes the hidden bit. |value| >= 1.0 (e >= 127, also
 * Inf/NaN) clamps; e < 111 shifts every mantissa bit out (-> 0).
 * Truncates toward zero, so it can sit 1 LSB below a rounding decoder.
 */
static LONG
PcmF32ToS16(ULONG bits)
{
    ULONG e;
    ULONG m;
    LONG v;

    e = (bits >> 23) & 0xFFUL;
    if (e >= 127UL) {
        return (bits & 0x80000000UL) ? -32768L : 32767L;
    }
    if (e < 111UL) {
        return 0;
    }
    m = (bits & 0x007FFFFFUL) | 0x00800000UL;
    v = (LONG)(m >> (135UL - e));
    return (bits & 0x80000000UL) ? -v : v;
}

/*
 * IEEE-754 double (hi/lo raw words) -> S16. Takes the top 32 mantissa
 * bits (hidden bit at bit 31): value = m32 * 2^(e-1023-31), so
 * S16 = m32 * 2^(e-1039). Same clamp/underflow rules as the single.
 */
static LONG
PcmF64ToS16(ULONG hi, ULONG lo)
{
    ULONG e;
    ULONG m;
    LONG v;

    e = (hi >> 20) & 0x7FFUL;
    if (e >= 1023UL) {
        return (hi & 0x80000000UL) ? -32768L : 32767L;
    }
    if (e < 1008UL) {
        return 0;
    }
    m = 0x80000000UL | ((hi & 0x000FFFFFUL) << 11) | (lo >> 21);
    v = (LONG)(m >> (1039UL - e));
    return (hi & 0x80000000UL) ? -v : v;
}

#define PCM_BE32(p) (((ULONG)(p)[0] << 24) | ((ULONG)(p)[1] << 16) | \
                     ((ULONG)(p)[2] << 8) | (ULONG)(p)[3])
#define PCM_LE32(p) (((ULONG)(p)[3] << 24) | ((ULONG)(p)[2] << 16) | \
                     ((ULONG)(p)[1] << 8) | (ULONG)(p)[0])

/*
 * One sample -> S16. Integer formats wider than 16 bits keep their top
 * 16 bits (the MSB pair), which is the plain truncating reduction.
 * The UWORD assembly then a cast to WORD keeps the two's-complement
 * pattern without shifting a negative value.
 */
static LONG
PcmReadSample(UBYTE fmt, const UBYTE *p)
{
    switch (fmt) {
    case PCF_U8:
        return (LONG)(WORD)(UWORD)((UWORD)(p[0] ^ 0x80) << 8);
    case PCF_S8:
        return (LONG)(WORD)(UWORD)((UWORD)p[0] << 8);
    case PCF_S16BE:
    case PCF_S24BE:
    case PCF_S32BE:
        return (LONG)(WORD)(UWORD)(((UWORD)p[0] << 8) | p[1]);
    case PCF_S16LE:
        return (LONG)(WORD)(UWORD)(((UWORD)p[1] << 8) | p[0]);
    case PCF_S24LE:
        return (LONG)(WORD)(UWORD)(((UWORD)p[2] << 8) | p[1]);
    case PCF_S32LE:
        return (LONG)(WORD)(UWORD)(((UWORD)p[3] << 8) | p[2]);
    case PCF_F32BE:
        return PcmF32ToS16(PCM_BE32(p));
    case PCF_F32LE:
        return PcmF32ToS16(PCM_LE32(p));
    case PCF_F64BE:
        return PcmF64ToS16(PCM_BE32(p), PCM_BE32(p + 4));
    case PCF_F64LE:
        return PcmF64ToS16(PCM_LE32(p + 4), PCM_LE32(p));
    case PCF_ULAW:
        return (LONG)PcmUlawTable[p[0]];
    case PCF_ALAW:
        return (LONG)PcmAlawTable[p[0]];
    }
    return 0;
}

/*
 * Fold up to 8 channels (WAV/SMPTE order FL FR FC LFE BL BR SL SR) to
 * stereo with shifts only. LFE is dropped. Weights per side sum to 1
 * so the result cannot overflow before the clamp:
 *   3 ch  L = FL/2 + FC/2
 *   4 ch  L = FL/2 + BL/2            (quad: FL FR BL BR)
 *   5 ch  L = FL/2 + FC/4 + BL/4     (FL FR FC BL BR)
 *   6+ ch L = FL/2 + FC/4 + BL/4     (5.1; 7.1 side pair ignored)
 */
static void
PcmDownmix(const LONG *s, UWORD ch, LONG *l, LONG *r)
{
    if (ch == 3) {
        *l = (s[0] >> 1) + (s[2] >> 1);
        *r = (s[1] >> 1) + (s[2] >> 1);
    } else if (ch == 4) {
        *l = (s[0] >> 1) + (s[2] >> 1);
        *r = (s[1] >> 1) + (s[3] >> 1);
    } else if (ch == 5) {
        *l = (s[0] >> 1) + (s[2] >> 2) + (s[3] >> 2);
        *r = (s[1] >> 1) + (s[2] >> 2) + (s[4] >> 2);
    } else {
        *l = (s[0] >> 1) + (s[2] >> 2) + (s[4] >> 2);
        *r = (s[1] >> 1) + (s[2] >> 2) + (s[5] >> 2);
    }
}

#endif /* PCM_CONVERT_H */
