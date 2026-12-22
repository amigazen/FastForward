/*
** ff_faad_glue.h - FastForward / SAS/C environment for FAAD2.
**
** LoadSeg plugins have no hosted C runtime (no sc.lib), and SAS/C 6 has
** no <stdint.h> and no 64-bit integer type. common.h includes this file
** instead of the hosted headers when FF_FAAD_GLUE is defined (always
** under __SASC; optionally on a host compiler to test this path).
**
**  - fixed-width integer typedefs (no 64-bit types: FF_NO_INT64 routes
**    the fixed-point 64-bit intermediates to ff_int64.c);
**  - memory comes from ff_faad_malloc / ff_faad_free (ff_faad_glue.c),
**    which allocate through the plugin's FFHost;
**  - memset / memcpy are inlined by SAS/C via <string.h>; memmove and
**    qsort are provided by ff_faad_glue.c.
**
** This file is part of the FAAD2 port and is distributed under the GPL.
*/

#ifndef FF_FAAD_GLUE_H
#define FF_FAAD_GLUE_H

#include <stddef.h>
#include <string.h>
#include <stdlib.h>

#ifdef __SASC
typedef unsigned long  uint32_t;
typedef signed long    int32_t;
#else
typedef unsigned int   uint32_t;
typedef signed int     int32_t;
#endif
typedef unsigned short uint16_t;
typedef signed short   int16_t;
typedef unsigned char  uint8_t;
typedef signed char    int8_t;
typedef float          float32_t;

/*
 * Nonzero: ignore SBR (HE-AAC) and output the half-rate AAC core. Set by
 * aac.codec when the sink cannot use the full rate (Paula), saving the
 * SBR synthesis CPU and the decimation that would follow it.
 */
extern int ff_FaadSkipSbr;

void *ff_faad_malloc(uint32_t size);
void  ff_faad_free(void *ptr);

#ifdef __SASC
/* Not inlined by SAS/C and not available without sc.lib. */
void *memmove(void *dst, const void *src, size_t n);
/*
 * FAAD2 sources call faad_memcpy / faad_memset (common.h maps them to
 * the libc names elsewhere). SAS/C only inlines memcpy/memset for some calls; variable-length ones
 * become calls to sc.lib helpers (__CXAMEMCPY). Route them to the glue.
 */
void *ff_faad_memcpy(void *dst, const void *src, size_t n);
void *ff_faad_memset(void *dst, int c, size_t n);
#undef faad_memcpy
#undef faad_memset
#define faad_memcpy ff_faad_memcpy
#define faad_memset ff_faad_memset
#endif

#endif /* FF_FAAD_GLUE_H */
