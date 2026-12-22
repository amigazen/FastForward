/*
 * SPDX-License-Identifier: BSD-2-Clause
 * SPDX-FileCopyrightText: Copyright 2026 amigazen project
 *
 * msadpcm_dec.c - Microsoft ADPCM (WAVE wFormatTag 0x0002) block decoder.
 *
 * Adapted from the CyberAVI/CyberQT player's DecodeMSADPCM.c by Thore
 * Boeckelmann <tboeckel@uni-paderborn.de>. The complete CyberAVI/CyberQT
 * sources were released as free software in 1999 (Aminet dev/misc,
 * CyberAVI_QT_Sr.lha) with the author's wish that derivative programs also
 * remain freely available. The CyberAVI version used SAS/C __asm register
 * entry points and wrote two planar channel buffers; this rewrite is plain
 * C89, decodes one self-contained block at a time, and writes interleaved
 * native signed-16-bit frames. The codec wrapper (msadpcm_codec.c) byte-
 * swaps to S16BE and walks whole blocks out of the demuxer's packets.
 *
 * The 32-bit multiplies below are lowered to utility.library UMult32 calls
 * by the project's UTILLIB SCOPTIONS, so the wrapper must hold a valid
 * UtilityBase before calling in (see PLUGIN_GUIDE.md S4.3).
 */

#include <exec/types.h>

#include "msadpcm_dec.h"

#define MSADPCM_HDR_PER_CH   7   /* predictor(1) + delta(2) + s1(2) + s2(2) */
#define MSADPCM_NUM_COEF     7
#define MSADPCM_SCALE        8   /* fixed-point shift for coef / adapt math */
#define MSADPCM_DELTA_MIN    16

/* Standard MS ADPCM adaptation and the 7 built-in predictor coefficient
 * sets. Files may override the coefficients via WAVE extradata, but the
 * overwhelming majority use these defaults, which is all CyberAVI carried. */
static const WORD MSADPCMAdapt[16] = {
    230, 230, 230, 230, 307, 409, 512, 614,
    768, 614, 512, 409, 307, 230, 230, 230
};
static const WORD MSADPCMCoef1[MSADPCM_NUM_COEF] = {
    256, 512, 0, 192, 240, 460, 392
};
static const WORD MSADPCMCoef2[MSADPCM_NUM_COEF] = {
    0, -256, 0, 64, 0, -208, -232
};

ULONG
MSADPCMSamplesPerBlock(UWORD blockAlign, UWORD channels)
{
    ULONG headerBytes;
    ULONG dataBytes;

    if (channels != 1 && channels != 2) {
        return 0;
    }
    headerBytes = (ULONG)MSADPCM_HDR_PER_CH * (ULONG)channels;
    if ((ULONG)blockAlign <= headerBytes) {
        return 0;
    }
    /*
     * Each data byte holds two 4-bit samples shared across the channel
     * round-robin, so the block carries the two seed frames plus
     * (dataBytes * 2 / channels) further frames.
     */
    dataBytes = (ULONG)blockAlign - headerBytes;
    return 2UL + (dataBytes * 2UL) / (ULONG)channels;
}

/* Read a 16-bit little-endian signed seed sample. */
static WORD
MSADPCMReadLE16(const UBYTE *p)
{
    return (WORD)((UWORD)p[0] | ((UWORD)p[1] << 8));
}

LONG
MSADPCMDecodeBlock(const UBYTE *in, ULONG inLen, UWORD channels,
    ULONG samplesPerBlock, WORD *out)
{
    LONG  coef1[2];
    LONG  coef2[2];
    LONG  delta[2];
    LONG  samp1[2];
    LONG  samp2[2];
    ULONG pos;
    ULONG headerBytes;
    ULONG nibbleHigh;     /* 1 = take high nibble of in[pos] next */
    ULONG n;
    UWORD ch;

    if (in == NULL || out == NULL) {
        return -1;
    }
    if (channels != 1 && channels != 2) {
        return -1;
    }
    if (samplesPerBlock < 2) {
        return -1;
    }
    headerBytes = (ULONG)MSADPCM_HDR_PER_CH * (ULONG)channels;
    if (inLen < headerBytes) {
        return -1;
    }

    pos = 0;
    for (ch = 0; ch < channels; ch++) {
        UBYTE predictor;

        predictor = in[pos++];
        if (predictor >= MSADPCM_NUM_COEF) {
            return -1;
        }
        coef1[ch] = (LONG)MSADPCMCoef1[predictor];
        coef2[ch] = (LONG)MSADPCMCoef2[predictor];
    }
    for (ch = 0; ch < channels; ch++) {
        delta[ch] = (LONG)MSADPCMReadLE16(in + pos);
        pos += 2;
    }
    for (ch = 0; ch < channels; ch++) {
        samp1[ch] = (LONG)MSADPCMReadLE16(in + pos);
        pos += 2;
    }
    for (ch = 0; ch < channels; ch++) {
        samp2[ch] = (LONG)MSADPCMReadLE16(in + pos);
        pos += 2;
    }

    /* Header seeds the first two output frames: samp2 then samp1. */
    for (ch = 0; ch < channels; ch++) {
        out[0 * channels + ch] = (WORD)samp2[ch];
        out[1 * channels + ch] = (WORD)samp1[ch];
    }

    nibbleHigh = 1;
    for (n = 2; n < samplesPerBlock; n++) {
        for (ch = 0; ch < channels; ch++) {
            LONG nib;
            LONG iDelta;
            LONG prediction;
            LONG sample;

            if (nibbleHigh) {
                if (pos >= inLen) {
                    return (LONG)n;
                }
                nib = (LONG)((in[pos] >> 4) & 0x0F);
                nibbleHigh = 0;
            } else {
                nib = (LONG)(in[pos] & 0x0F);
                pos++;
                nibbleHigh = 1;
            }
            if (nib >= 8) {
                nib -= 16;        /* sign-extend the 4-bit code */
            }

            iDelta = delta[ch];
            delta[ch] = (MSADPCMAdapt[nib & 15] * iDelta) >> MSADPCM_SCALE;
            if (delta[ch] < MSADPCM_DELTA_MIN) {
                delta[ch] = MSADPCM_DELTA_MIN;
            }

            prediction = (samp1[ch] * coef1[ch] + samp2[ch] * coef2[ch])
                >> MSADPCM_SCALE;
            sample = nib * iDelta + prediction;
            if (sample > 32767) {
                sample = 32767;
            } else if (sample < -32768) {
                sample = -32768;
            }

            out[n * channels + ch] = (WORD)sample;
            samp2[ch] = samp1[ch];
            samp1[ch] = sample;
        }
    }

    return (LONG)samplesPerBlock;
}
