/*
 * ffw_rt.h - FastForward Wasm kernel runtime (ffw_rt.c)
 *
 * malloc/free/calloc/realloc and the string helpers are declared by the
 * shim headers in ../shim, which the decoders include as the usual
 * <stdlib.h> / <string.h>. This header adds the runtime's own extras.
 *
 * SPDX-License-Identifier: BSD-2-Clause
 * SPDX-FileCopyrightText: Copyright 2026 amigazen project
 */

#ifndef FFW_RT_H
#define FFW_RT_H

#include <stdlib.h>
#include <string.h>

/* Set when the heap could not grow (WA_MaxPages reached) */
extern int FfwHeapFailed;

/* Bytes in live blocks now, and the most there have been */
unsigned long FfwHeapInUse(void);
unsigned long FfwHeapPeak(void);

#endif
