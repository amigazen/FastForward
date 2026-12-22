/*
 * ff_avc_glue.h - FastForward / SAS/C environment for the libavc H.264
 * decoder (h264video.codec).
 *
 * ih264_typedefs.h includes this file in place of <stdint.h>. Under
 * __SASC it defines FF_AVC_GLUE and provides what SAS/C 6.58 lacks:
 *
 *  - <stdint.h>: fixed-width integer typedefs and limits. SAS/C has no
 *    64-bit integer type, so int64_t / uint64_t are 32 bits here. libavc
 *    uses WORD64 only to guard 32-bit sums and differences against
 *    overflow on corrupt streams (POC arithmetic, parsed parameter
 *    ranges); valid streams stay well inside 32 bits;
 *  - variadic debug macros, which C89 does not have, are defined away
 *    by the headers that declare them when FF_AVC_GLUE is set.
 *
 * Define FF_AVC_GLUE on a host compiler to exercise this path there.
 *
 * This file is part of the libavc port and is distributed under the
 * Apache License 2.0, like libavc.
 */

#ifndef FF_AVC_GLUE_H
#define FF_AVC_GLUE_H

#ifdef __SASC
#ifndef FF_AVC_GLUE
#define FF_AVC_GLUE 1
#endif
typedef signed char     int8_t;
typedef unsigned char   uint8_t;
typedef signed short    int16_t;
typedef unsigned short  uint16_t;
typedef signed long     int32_t;
typedef unsigned long   uint32_t;
typedef signed long     int64_t;    /* 32 bits: see above */
typedef unsigned long   uint64_t;
typedef signed long     intptr_t;
typedef unsigned long   uintptr_t;

#define INT8_MIN    (-128)
#define INT8_MAX    127
#define UINT8_MAX   255
#define INT16_MIN   (-32767 - 1)
#define INT16_MAX   32767
#define UINT16_MAX  65535
#define INT32_MIN   (-2147483647L - 1)
#define INT32_MAX   2147483647L
#define UINT32_MAX  0xFFFFFFFFUL
#else
#include <stdint.h>
#endif

#endif /* FF_AVC_GLUE_H */
