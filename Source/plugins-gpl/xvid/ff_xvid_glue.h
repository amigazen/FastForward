/*
** ff_xvid_glue.h - FastForward / SAS/C environment for the xvidcore
** decoder (mpeg4video.codec).
**
** portab.h includes this file first when FF_XVID_GLUE is defined (always
** under __SASC; optionally on a host compiler to test this path). It
** provides what portab.h otherwise takes from <inttypes.h> and the
** per-compiler sections:
**
**  - fixed-width integer typedefs. SAS/C 6 has no 64-bit type, so on
**    SAS/C int64_t is 32 bits: xvid uses it only for VOP time stamps,
**    whose differences (B-frame TRB/TRD) wrap consistently;
**  - architecture: generic C, 32-bit pointers, big-endian on 68k;
**  - DPRINTF / read_counter / BSWAP / DECLARE_ALIGNED_MATRIX;
**  - memory through ff_xvid_malloc / ff_xvid_free (ff_xvid_glue.c),
**    which allocate through the plugin's FFHost.
**
** This file is part of the xvidcore port and is distributed under the GPL.
*/

#ifndef FF_XVID_GLUE_H
#define FF_XVID_GLUE_H

#include <stddef.h>
#include <string.h>
#include <stdlib.h>

#ifdef __SASC
typedef signed char     int8_t;
typedef unsigned char   uint8_t;
typedef signed short    int16_t;
typedef unsigned short  uint16_t;
typedef signed long     int32_t;
typedef unsigned long   uint32_t;
typedef signed long     int64_t;    /* see above: 32 bits on SAS/C */
typedef unsigned long   uint64_t;

#define ARCH_IS_GENERIC
#define ARCH_IS_32BIT
#define ARCH_IS_BIG_ENDIAN
#else
#include <stdint.h>
#endif

void *ff_xvid_malloc(size_t size);
void  ff_xvid_free(void *ptr);

/* mem_align.c is the only malloc/free user. */
#define malloc(n) ff_xvid_malloc(n)
#define free(p)   ff_xvid_free(p)

#endif /* FF_XVID_GLUE_H */
