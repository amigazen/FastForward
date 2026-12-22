/*
 * SPDX-License-Identifier: GPL-2.0-or-later
 * platform.h - FastForward stand-in for Rockbox's platform.h, for the
 * vendored Rockbox libwma (Source/plugins-gpl/libwma).
 *
 * Supplies what the decoder core expects from the Rockbox build:
 * endianness, the IRAM/alignment attributes (all empty here), DEBUGF,
 * swap16/swap32, and GCC keyword shims for SAS/C 6.58.
 *
 * FF_WMA_NO_INT64 (always on under SAS/C, optional on a host build)
 * selects the 32-bit code paths the FastForward edits add to libwma:
 * 64-bit products are built from 16x16 partial products by
 * ff_wma64.h, bit-exact with the int64 originals. See
 * FASTFORWARD_CHANGES.md.
 */
#ifndef FF_WMA_PLATFORM_H
#define FF_WMA_PLATFORM_H

#include <stddef.h>
#include <string.h>
#include <stdint.h>

#ifdef __SASC
#ifndef FF_WMA_NO_INT64
#define FF_WMA_NO_INT64
#endif
#endif

/* Byte order (68k is big-endian). */
#if defined(__SASC) || defined(__mc68000__) || defined(__m68k__) || \
    (defined(__BYTE_ORDER__) && __BYTE_ORDER__ == __ORDER_BIG_ENDIAN__)
#define ROCKBOX_BIG_ENDIAN 1
#else
#define ROCKBOX_LITTLE_ENDIAN 1
#endif

/* GCC keywords. SAS/C knows __inline; C89 hosts (gate) too. */
#if defined(__SASC) || !defined(__GNUC__)
#define __attribute__(x)
#endif
#if defined(__SASC) || !defined(__STDC_VERSION__) || \
    __STDC_VERSION__ < 199901L
#ifndef inline
#define inline __inline
#endif
#endif

/* Rockbox IRAM / alignment / profiling attributes: unused. */
#define ICODE_ATTR
#define ICONST_ATTR
#define IDATA_ATTR
#define IBSS_ATTR
#define MEM_ALIGN_ATTR
#define NO_PROF_ATTR
#define MEM_ALIGN_SIZE 4
#define MEM_ALIGN_UP(x) (((x) + MEM_ALIGN_SIZE - 1) & ~(MEM_ALIGN_SIZE - 1))

#define LIKELY(x)   (x)
#define UNLIKELY(x) (x)

/* No debug output from the decoder core (no variadic macros in C89):
 * DEBUGF(...) becomes a discarded comma expression. */
#define DEBUGF 1 ? (void)0 : (void)

#define swap16(x) ((uint16_t)((((uint16_t)(x)) << 8) | (((uint16_t)(x)) >> 8)))
#define swap32(x) ((uint32_t)( \
    ((((uint32_t)(x)) & 0xFFUL) << 24) | ((((uint32_t)(x)) & 0xFF00UL) << 8) | \
    ((((uint32_t)(x)) >> 8) & 0xFF00UL) | (((uint32_t)(x)) >> 24)))

#ifdef FF_WMA_NO_INT64
#include "ff_wma64.h"
#endif

#endif
