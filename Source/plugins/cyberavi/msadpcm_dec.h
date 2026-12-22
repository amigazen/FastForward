/*
 * SPDX-License-Identifier: BSD-2-Clause
 * SPDX-FileCopyrightText: Copyright 2026 amigazen project
 *
 * msadpcm_dec.h - Microsoft ADPCM (WAVE wFormatTag 0x0002) block decoder.
 *
 * Algorithm adapted from the CyberAVI/CyberQT player's DecodeMSADPCM.c by
 * Thore Boeckelmann <tboeckel@uni-paderborn.de>, whose complete CyberAVI and
 * CyberQT sources were released as free software in 1999 (Aminet dev/misc,
 * CyberAVI_QT_Sr.lha) with the author's wish that "any future program based
 * on these sources will also be available for free". Rewritten here as a
 * self-contained, display-independent C89 core that emits native (host-
 * endian) interleaved signed 16-bit frames; the codec wrapper handles S16BE
 * promotion and block framing.
 */

#ifndef MSADPCM_DEC_H
#define MSADPCM_DEC_H

#include <exec/types.h>

/*
 * Standard samples-per-block for a given WAVE nBlockAlign and channel
 * count. MS ADPCM uses a 7-byte-per-channel block header (predictor index,
 * initial delta, two seed samples) followed by 4-bit nibbles, one sample
 * each. Returns 0 if the geometry is invalid.
 */
ULONG MSADPCMSamplesPerBlock(UWORD blockAlign, UWORD channels);

/*
 * Decode exactly one MS ADPCM block of blockAlign bytes into
 * samplesPerBlock interleaved frames written to out (out must hold
 * samplesPerBlock * channels WORDs). channels must be 1 or 2. Returns the
 * number of frames decoded, or -1 on malformed input.
 */
LONG MSADPCMDecodeBlock(const UBYTE *in, ULONG inLen, UWORD channels,
    ULONG samplesPerBlock, WORD *out);

#endif /* MSADPCM_DEC_H */
