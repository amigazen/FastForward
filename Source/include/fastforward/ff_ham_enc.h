/*
 * SPDX-License-Identifier: BSD-2-Clause
 * SPDX-FileCopyrightText: Copyright 2026 amigazen project
 *
 * fastforward/ff_ham_enc.h - RGB24 to HAM6/HAM8 chunky encoder.
 *
 * Used by ham.sink and by codecs that must hand HAM-native frames to a
 * display configured for Hold-And-Modify modes. Encoding is scanline-
 * local: each row resets its hold state to palette entry 0, matching the
 * CDXL decoder's row-reset semantics.
 */

#ifndef FASTFORWARD_FF_HAM_ENC_H
#define FASTFORWARD_FF_HAM_ENC_H

#ifndef EXEC_TYPES_H
#include <exec/types.h>
#endif

struct FFHamEncContext;

APTR FFHamEncCreate(void);
void FFHamEncDispose(APTR ctx);
LONG FFHamEncodeRgb24(APTR ctx, const UBYTE *rgb24, UWORD w, UWORD h,
    const UBYTE *palette_rgb, ULONG pal_count, UBYTE depth,
    UBYTE *ham_out);

#endif /* FASTFORWARD_FF_HAM_ENC_H */
