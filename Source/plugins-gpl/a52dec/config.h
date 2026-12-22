/*
 * config.h - FastForward build configuration for liba52 0.7.4.
 *
 * Written for FastForward; replaces upstream's autoconf-generated
 * include/config.h (which describes the host it was generated on). Every
 * liba52 source includes this first. The fixed-width integer types come
 * from the upstream default inttypes.h, vendored unchanged next to this
 * file (smakefile: INCLUDEDIR a52dec, so <inttypes.h> resolves to it).
 *
 * This file is part of the a52dec port and is distributed under the GPL.
 */

#ifndef FF_A52_CONFIG_H
#define FF_A52_CONFIG_H

/* No djbfft, single-precision samples (sample_t is float). */
#undef LIBA52_DJBFFT
#undef LIBA52_DOUBLE

/* No ATTRIBUTE_ALIGNED_MAX: attributes.h's ATTR_ALIGN() stays empty. */

#include <stddef.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>

#ifdef __SASC

/* 68k is big-endian: bitstream.h reads 32-bit words directly. */
#define WORDS_BIGENDIAN 1

/* SAS/C 6 spells it __inline. */
#define inline __inline

/*
 * Transcendentals (only a52_imdct_init uses them, once per a52_init):
 * sc.lib's versions would drag C-startup code into this LoadSeg plugin,
 * so route them through mathieeedoubtrans.library, which a52_codec.c
 * opens via the host before calling a52_init. <math.h> is included
 * above so its prototypes are seen before these macros exist.
 */
#include <proto/mathieeedoubtrans.h>
#undef cos
#undef sin
#undef sqrt
#define cos(x)  IEEEDPCos((double)(x))
#define sin(x)  IEEEDPSin((double)(x))
#define sqrt(x) IEEEDPSqrt((double)(x))

#else /* host compilers (syntax checks / tests) */

#if defined(__BYTE_ORDER__) && defined(__ORDER_BIG_ENDIAN__)
#if __BYTE_ORDER__ == __ORDER_BIG_ENDIAN__
#define WORDS_BIGENDIAN 1
#endif
#endif

#if !defined(__STDC_VERSION__) || (__STDC_VERSION__ < 199901L)
#if defined(__GNUC__)
#define inline __inline__
#else
#define inline
#endif
#endif

#endif /* __SASC */

/*
 * Memory: no C runtime in a LoadSeg plugin, so liba52's malloc/free
 * (a52_init / a52_free; memalign maps to malloc, HAVE_MEMALIGN is unset)
 * go to ff_a52_malloc / ff_a52_free in a52_codec.c, which allocate
 * through the plugin's FFHost. <stdlib.h> is included above, so its
 * malloc/free prototypes are not affected by these macros.
 */
void *ff_a52_malloc(size_t size);
void  ff_a52_free(void *ptr);
#undef malloc
#undef free
#define malloc(n) ff_a52_malloc(n)
#define free(p)   ff_a52_free(p)

#endif /* FF_A52_CONFIG_H */
