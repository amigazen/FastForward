/********************************************************************
 *                                                                  *
 * THIS FILE IS PART OF THE OggVorbis 'TREMOR' CODEC SOURCE CODE.   *
 *                                                                  *
 * USE, DISTRIBUTION AND REPRODUCTION OF THIS LIBRARY SOURCE IS     *
 * GOVERNED BY A BSD-STYLE SOURCE LICENSE INCLUDED WITH THIS SOURCE *
 * IN 'COPYING'. PLEASE READ THESE TERMS BEFORE DISTRIBUTING.       *
 *                                                                  *
 * THE OggVorbis 'TREMOR' SOURCE CODE IS (C) COPYRIGHT 1994-2002    *
 * BY THE Xiph.Org FOUNDATION http://www.xiph.org/                  *
 *                                                                  *
 ********************************************************************

 function: #ifdef jail to whip a few platforms into the UNIX ideal.

 ********************************************************************/
#ifndef _OS_TYPES_H
#define _OS_TYPES_H

#ifdef _LOW_ACCURACY_
#  define X(n) (((((n)>>22)+1)>>1) - ((((n)>>22)+1)>>9))
#  define LOOKUP_T const unsigned char
#else
#  define X(n) (n)
#  define LOOKUP_T const ogg_int32_t
#endif

/* make it easy on the folks that want to compile the libs with a
   different malloc than stdlib */
#ifdef __SASC
   /* SAS/C 6.58 LoadSeg'd plugin: no hosted C runtime, so route
    * Tremor's stdlib allocator calls to the FFHost-backed wrappers
    * in ff_tremor_alloc.c. The plugin must publish its FFHost into
    * ff_TremorHost (see ff_tremor_alloc.h) before any Tremor entry
    * point that allocates. */
#  include "ff_tremor_alloc.h"
#  define _ogg_malloc  ff_tremor_malloc
#  define _ogg_calloc  ff_tremor_calloc
#  define _ogg_realloc ff_tremor_realloc
#  define _ogg_free    ff_tremor_free
#else
#  define _ogg_malloc  malloc
#  define _ogg_calloc  calloc
#  define _ogg_realloc realloc
#  define _ogg_free    free
#endif

#ifdef _WIN32 

#  ifndef __GNUC__
   /* MSVC/Borland */
   typedef __int64 ogg_int64_t;
   typedef __int32 ogg_int32_t;
   typedef unsigned __int32 ogg_uint32_t;
   typedef __int16 ogg_int16_t;
#  else
   /* Cygwin */
   #include <_G_config.h>
   typedef _G_int64_t ogg_int64_t;
   typedef _G_int32_t ogg_int32_t;
   typedef _G_uint32_t ogg_uint32_t;
   typedef _G_int16_t ogg_int16_t;
#  endif

#elif defined(__MACOS__)

#  include <sys/types.h>
   typedef SInt16 ogg_int16_t;
   typedef SInt32 ogg_int32_t;
   typedef UInt32 ogg_uint32_t;
   typedef SInt64 ogg_int64_t;

#elif defined(__MACOSX__) /* MacOS X Framework build */

#  include <sys/types.h>
   typedef int16_t ogg_int16_t;
   typedef int32_t ogg_int32_t;
   typedef u_int32_t ogg_uint32_t;
   typedef int64_t ogg_int64_t;

#elif defined(__BEOS__)

   /* Be */
#  include <inttypes.h>

#elif defined (__EMX__)

   /* OS/2 GCC */
   typedef short ogg_int16_t;
   typedef int ogg_int32_t;
   typedef unsigned int ogg_uint32_t;
   typedef long long ogg_int64_t;

#elif defined(__SASC)

   /* SAS/C 6.58 on AmigaOS / 68k. SAS/C is C89 only and has no
    * native 'long long'. Tremor uses ogg_int64_t in only two
    * places that matter: ogg_packet.granulepos / packetno (used
    * as opaque counters by the framing layer) and a 64-bit
    * helper in misc.h MULT32 for high-accuracy fixed-point
    * multiply. The framing layer is happy with a 32-bit value;
    * the high-accuracy path is gated on _LOW_ACCURACY_ being
    * undefined, so we force _LOW_ACCURACY_ to keep all the
    * 64-bit multiplies 32-bit-clean for SAS/C. */
#  ifndef _LOW_ACCURACY_
#    define _LOW_ACCURACY_
#  endif
   typedef short          ogg_int16_t;
   typedef long           ogg_int32_t;
   typedef unsigned long  ogg_uint32_t;
   /* 32-bit "ogg_int64_t" is enough for any granulepos value we
    * care about (a 32-bit signed sample counter at 48 kHz still
    * gives ~12 hours) and lets the codec compile under SAS/C. */
   typedef long           ogg_int64_t;

#else

/*#  include <sys/types.h>*/
#  include "config_types.h"

#endif

#endif  /* _OS_TYPES_H */
