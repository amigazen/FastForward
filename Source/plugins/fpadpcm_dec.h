/*
 * SPDX-License-Identifier: BSD-2-Clause
 * SPDX-FileCopyrightText: Copyright 2026 amigazen project
 *
 * fpadpcm_dec.h - FP_ADPCM (FlowerPower / MT_ADPCM) decode core
 *
 * The decode algorithm is Public Domain. It is the ANSI-C re-write by
 * Tobias Seiler ("MastaTabs", MT_ADPCM 1.0, Aminet util/pack) of
 * Christian "FlowerPower" Buchner's original 68k assembler cruncher
 * for the FP_ADPCM 2/3/4-bit Amiga sample format. See
 * examples7/ADPCM/MT_ADPCM/ for the original sources.
 *
 * Only the decompressor is needed by FastForward; it has been adapted
 * to AmigaOS exec types and a streaming, re-entrant signature so the
 * codec wrapper can decode one packet at a time while carrying the
 * predictor state between calls.
 */

#ifndef FPADPCM_DEC_H
#define FPADPCM_DEC_H

#ifndef EXEC_TYPES_H
#include <exec/types.h>
#endif

/*
 * Decode a run of FP_ADPCM bytes into 8-bit signed PCM samples.
 *
 *   bits      compressed sample width: 2, 3 or 4
 *   source    compressed input bytes
 *   length    number of input bytes; only whole 3-byte groups are
 *             consumed, any trailing 1-2 bytes are ignored (the caller
 *             is responsible for only passing multiples of 3)
 *   dest      receives the decoded samples, one signed byte each;
 *             must hold (length / 3) * (24 / bits) bytes
 *   joinCode  packed predictor state (delta << 16 | estMax & 0xffff);
 *             pass 0 for the first call, then feed the return value
 *             back in for the next packet to continue seamlessly
 *
 * Returns the updated joinCode for the next call.
 */
ULONG FPADPCMDecompress(UBYTE bits, const UBYTE *source, ULONG length,
    UBYTE *dest, ULONG joinCode);

/*
 * Number of PCM samples a given run of FP_ADPCM bytes decodes to.
 * Uses only whole 3-byte groups, matching FPADPCMDecompress().
 */
ULONG FPADPCMSampleCount(UBYTE bits, ULONG length);

#endif /* FPADPCM_DEC_H */
