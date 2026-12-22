/*
 * SPDX-License-Identifier: GPL-2.0-or-later
 * stdint.h - FastForward shim for SAS/C 6.58 (no <stdint.h>), used only
 * by the vendored Rockbox libwma (INCLUDEDIR libwma/ffinc).
 *
 * The 64-bit types are deliberately structs: libwma is built with
 * FF_WMA_NO_INT64 (see ../platform.h), so any 64-bit arithmetic left
 * in the vendored code fails to compile instead of miscompiling.
 */
#ifndef FF_WMA_STDINT_H
#define FF_WMA_STDINT_H

typedef signed char        int8_t;
typedef unsigned char      uint8_t;
typedef short              int16_t;
typedef unsigned short     uint16_t;
typedef long               int32_t;
typedef unsigned long      uint32_t;
typedef long               intptr_t;
typedef unsigned long      uintptr_t;
typedef struct { unsigned long hi, lo; } int64_t;
typedef struct { unsigned long hi, lo; } uint64_t;

#endif
