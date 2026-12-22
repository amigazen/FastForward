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
#ifndef _OS_CVTYPES_H
#define _OS_CVTYPES_H

/* int64 only seems to be used for large file support and high accuracy 
   so if building low accuracy you can set it to 32 bit and save some bytes
*/

#ifdef __LOW_ACCURACY__
typedef int ogg_int64_t;
#else
typedef long long int ogg_int64_t;
#endif
typedef int ogg_int32_t;
typedef unsigned int ogg_uint32_t;
typedef short int ogg_int16_t;

#endif
