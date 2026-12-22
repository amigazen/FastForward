/*
 * SPDX-License-Identifier: BSD-2-Clause
 * SPDX-FileCopyrightText: Copyright 2026 amigazen project
 *
 * smc_dec.h - Apple SMC video decoder core (C89 CyberAVI port).
 */

#ifndef SMC_DEC_H
#define SMC_DEC_H

#include <exec/types.h>

#define SMC_MAX_CNT 256

struct SmcState {
    ULONG ss_Smc8Cnt;
    ULONG ss_SmcACnt;
    ULONG ss_SmcCCnt;
    ULONG ss_Smc8[2 * SMC_MAX_CNT];
    ULONG ss_SmcA[4 * SMC_MAX_CNT];
    ULONG ss_SmcC[8 * SMC_MAX_CNT];
};

void SmcInit(struct SmcState *st);
LONG SmcDecode(const UBYTE *from, ULONG enc_size, UBYTE *to,
    ULONG width, ULONG height, struct SmcState *st);

#endif /* SMC_DEC_H */
