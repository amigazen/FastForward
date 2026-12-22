/*
 * SPDX-License-Identifier: BSD-2-Clause
 * SPDX-FileCopyrightText: Copyright 2026 amigazen project
 *
 * dviadpcm_dec.c - AVI IMA/DVI ADPCM (WAVE wFormatTag 0x0011) decoder.
 *
 * Adapted from the CyberAVI/CyberQT player's DecodeDVIADPCM.c by Thore
 * Boeckelmann <tboeckel@uni-paderborn.de>. The complete CyberAVI/CyberQT
 * sources were released as free software in 1999 (Aminet dev/misc,
 * CyberAVI_QT_Sr.lha) with the author's wish that derivative programs also
 * remain freely available. The CyberAVI version used SAS/C __asm register
 * entry points and separate channel buffers; this rewrite is plain C89,
 * decodes one self-contained AVI-IMA block at a time, and writes interleaved
 * native signed-16-bit frames.
 */

#include <exec/types.h>

#include "dviadpcm_dec.h"

#define DVIADPCM_HDR_PER_CH 4

static const WORD DVIIndexTable[16] = {
    -1, -1, -1, -1, 2, 4, 6, 8,
    -1, -1, -1, -1, 2, 4, 6, 8
};

static const WORD DVIStepSizeTable[89] = {
    7, 8, 9, 10, 11, 12, 13, 14, 16, 17,
    19, 21, 23, 25, 28, 31, 34, 37, 41, 45,
    50, 55, 60, 66, 73, 80, 88, 97, 107, 118,
    130, 143, 157, 173, 190, 209, 230, 253, 279, 307,
    337, 371, 408, 449, 494, 544, 598, 658, 724, 796,
    876, 963, 1060, 1166, 1282, 1411, 1552, 1707, 1878, 2066,
    2272, 2499, 2749, 3024, 3327, 3660, 4026, 4428, 4871, 5358,
    5894, 6484, 7132, 7845, 8630, 9493, 10442, 11487, 12635, 13899,
    15289, 16818, 18500, 20350, 22385, 24623, 27086, 29794, 32767
};

ULONG
DVIADPCMSamplesPerBlock(UWORD blockAlign, UWORD channels)
{
    ULONG headerBytes;
    ULONG dataBytes;

    if (channels != 1 && channels != 2) {
        return 0;
    }
    headerBytes = (ULONG)DVIADPCM_HDR_PER_CH * (ULONG)channels;
    if ((ULONG)blockAlign <= headerBytes) {
        return 0;
    }
    dataBytes = (ULONG)blockAlign - headerBytes;
    return 1UL + (dataBytes * 2UL) / (ULONG)channels;
}

static WORD
DVIReadLE16(const UBYTE *p)
{
    return (WORD)((UWORD)p[0] | ((UWORD)p[1] << 8));
}

static void
DVIDecodeNibble(LONG *sample, LONG *index, LONG *step, ULONG nibble)
{
    LONG diff;
    LONG sign;

    *index += DVIIndexTable[nibble & 15];
    if (*index < 0) {
        *index = 0;
    } else if (*index > 88) {
        *index = 88;
    }

    sign = (LONG)(nibble & 8);
    nibble = nibble & 7;
    diff = *step >> 3;
    if (nibble & 4) {
        diff += *step;
    }
    if (nibble & 2) {
        diff += *step >> 1;
    }
    if (nibble & 1) {
        diff += *step >> 2;
    }

    if (sign) {
        *sample -= diff;
    } else {
        *sample += diff;
    }
    if (*sample > 32767) {
        *sample = 32767;
    } else if (*sample < -32768) {
        *sample = -32768;
    }
    *step = DVIStepSizeTable[*index];
}

static LONG
DVIADPCMDecodeMono(const UBYTE *in, ULONG inLen, ULONG samplesPerBlock,
    WORD *out)
{
    LONG sample;
    LONG index;
    LONG step;
    ULONG pos;
    ULONG n;
    ULONG hiNibble;
    UBYTE firstNibble;

    if (inLen < DVIADPCM_HDR_PER_CH) {
        return -1;
    }
    sample = (LONG)DVIReadLE16(in);
    index = (LONG)in[2];
    if (index > 88) {
        index = 88;
    }
    step = DVIStepSizeTable[index];
    pos = DVIADPCM_HDR_PER_CH;
    hiNibble = 0;
    firstNibble = 1;

    out[0] = (WORD)sample;
    for (n = 1; n < samplesPerBlock; n++) {
        ULONG nibble;

        if (firstNibble) {
            if (pos >= inLen) {
                return (LONG)n;
            }
            nibble = (ULONG)(in[pos] & 0x0F);
            hiNibble = (ULONG)((in[pos] >> 4) & 0x0F);
            pos++;
            firstNibble = 0;
        } else {
            nibble = hiNibble;
            firstNibble = 1;
        }
        DVIDecodeNibble(&sample, &index, &step, nibble);
        out[n] = (WORD)sample;
    }
    return (LONG)samplesPerBlock;
}

static LONG
DVIADPCMDecodeStereo(const UBYTE *in, ULONG inLen, ULONG samplesPerBlock,
    WORD *out)
{
    LONG sample[2];
    LONG index[2];
    LONG step[2];
    ULONG pos;
    ULONG n;

    if (inLen < (DVIADPCM_HDR_PER_CH * 2UL)) {
        return -1;
    }

    sample[0] = (LONG)DVIReadLE16(in);
    index[0] = (LONG)in[2];
    sample[1] = (LONG)DVIReadLE16(in + DVIADPCM_HDR_PER_CH);
    index[1] = (LONG)in[DVIADPCM_HDR_PER_CH + 2];
    if (index[0] > 88) {
        index[0] = 88;
    }
    if (index[1] > 88) {
        index[1] = 88;
    }
    step[0] = DVIStepSizeTable[index[0]];
    step[1] = DVIStepSizeTable[index[1]];
    pos = DVIADPCM_HDR_PER_CH * 2UL;

    out[0] = (WORD)sample[0];
    out[1] = (WORD)sample[1];

    for (n = 1; n < samplesPerBlock; n += 8) {
        ULONG store[2];
        ULONG count;
        ULONG limit;

        if (pos + 8UL > inLen) {
            return (LONG)n;
        }
        store[0] = ((ULONG)in[pos]) | ((ULONG)in[pos + 1] << 8) |
            ((ULONG)in[pos + 2] << 16) | ((ULONG)in[pos + 3] << 24);
        pos += 4;
        store[1] = ((ULONG)in[pos]) | ((ULONG)in[pos + 1] << 8) |
            ((ULONG)in[pos + 2] << 16) | ((ULONG)in[pos + 3] << 24);
        pos += 4;

        limit = samplesPerBlock - n;
        if (limit > 8) {
            limit = 8;
        }
        for (count = 0; count < limit; count++) {
            ULONG nibble;

            nibble = store[0] & 0x0F;
            DVIDecodeNibble(&sample[0], &index[0], &step[0], nibble);
            store[0] >>= 4;
            nibble = store[1] & 0x0F;
            DVIDecodeNibble(&sample[1], &index[1], &step[1], nibble);
            store[1] >>= 4;
            out[(n + count) * 2UL + 0] = (WORD)sample[0];
            out[(n + count) * 2UL + 1] = (WORD)sample[1];
        }
    }
    return (LONG)samplesPerBlock;
}

LONG
DVIADPCMDecodeBlock(const UBYTE *in, ULONG inLen, UWORD channels,
    ULONG samplesPerBlock, WORD *out)
{
    if (in == NULL || out == NULL) {
        return -1;
    }
    if (channels == 1) {
        return DVIADPCMDecodeMono(in, inLen, samplesPerBlock, out);
    }
    if (channels == 2) {
        return DVIADPCMDecodeStereo(in, inLen, samplesPerBlock, out);
    }
    return -1;
}
