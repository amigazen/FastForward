/*
 * SPDX-License-Identifier: BSD-2-Clause
 * SPDX-FileCopyrightText: Copyright 2026 amigazen project
 *
 * dviadpcm_dec.h - AVI IMA/DVI ADPCM (WAVE wFormatTag 0x0011) decoder.
 *
 * Algorithm adapted from the CyberAVI/CyberQT player's DecodeDVIADPCM.c by
 * Thore Boeckelmann <tboeckel@uni-paderborn.de>, whose complete CyberAVI and
 * CyberQT sources were released as free software in 1999 (Aminet dev/misc,
 * CyberAVI_QT_Sr.lha) with the author's wish that future programs based on
 * them also remain freely available. Rewritten here as a self-contained C89
 * core that decodes one AVI-IMA block into native interleaved signed-16-bit
 * frames; the plugin wrapper byte-swaps to FastForward S16BE.
 */

#ifndef DVIADPCM_DEC_H
#define DVIADPCM_DEC_H

#include <exec/types.h>

ULONG DVIADPCMSamplesPerBlock(UWORD blockAlign, UWORD channels);
LONG DVIADPCMDecodeBlock(const UBYTE *in, ULONG inLen, UWORD channels,
    ULONG samplesPerBlock, WORD *out);

#endif /* DVIADPCM_DEC_H */
