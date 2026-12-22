/*
 * SPDX-License-Identifier: GPL-2.0
 * ff_m4v_kabi.h - the contract between ff_m4vdec_warp.c (68k, the
 * wasm/mpeg4video.codec build) and the xvidcore Wasm kernel
 * (plugins-gpl/wasm/m4v/m4v_kernel.c, built into m4v.wasm).
 *
 * Only #defines, so SAS/C and clang both read it. Every multi-byte
 * value the two sides share in a buffer is big-endian (the 68k's
 * order); the kernel converts with warpkernel.h's helpers.
 *
 * Exports (one decoder per Wasm context, so no handle is passed):
 *
 *   m4v_open()                                -> 0 / FFM4VK_NOMEM / -1
 *   m4v_decode(bits, len, flags, out, width, height, info)
 *                                             -> bytes consumed, or < 0
 *       bits  WAB_IN     len bytes of bitstream (NULL with len < 0:
 *                        flush). The kernel copies them into its own
 *                        heap, behind FFM4VK_SLACK readable bytes, so
 *                        xvid's bit reader never runs off the window,
 *                        however damaged the stream.
 *       flags            ff_m4vdec.h's FFM4V_F_*
 *       out   WAB_INOUT  the caller's frame, FFM4V_FRAMESIZE(width,
 *                        height) bytes, or NULL. INOUT, not OUT: OUT
 *                        would clear it before every call. The kernel
 *                        writes no picture if width x height is not the
 *                        size of its last VOL.
 *       info  WAB_INOUT  FFM4VK_INFO bytes, filled in by the call
 *   m4v_close()
 *   m4v_heap_peak()                           -> kernel heap high-water
 *                                                mark (bytes; diagnostics)
 */

#ifndef FF_M4V_KABI_H
#define FF_M4V_KABI_H

/* The info block of m4v_decode (WAB_INOUT, LONGs) */
#define FFM4VK_INFO         16
#define FFM4VK_I_TYPE       0       /* FFM4V_T_* */
#define FFM4VK_I_WIDTH      4       /* after a VOL: its size, else 0 */
#define FFM4VK_I_HEIGHT     8
#define FFM4VK_I_STATUS     12      /* FFM4VK_ST_* */

#define FFM4VK_ST_NOMEM     0x0001  /* the kernel's heap could not grow */

/* Results besides xvid's */
#define FFM4VK_NOMEM        (-100)  /* m4v_open: out of memory */
#define FFM4VK_NOINIT       (-101)  /* m4v_open was not called or failed */

/* Readable bytes the kernel keeps after its copy of the bitstream */
#define FFM4VK_SLACK        65536

/*
 * Linear memory cap for one decoder (WA_MaxPages, 64 KB pages). xvid
 * keeps about six edged YUV420 pictures: about 4 MB at 640x480, 6 MB
 * at 800x600, 9 MB at 1280x720 and 19 MB at 1920x1080. 1024 pages
 * (64 MiB) covers that with the heap's growth steps; warp.library
 * builds older than 2026-12-21 keep their 16 MiB default, enough up to
 * about 1280x720.
 */
#define FFM4VK_MAXPAGES     1024

#endif /* FF_M4V_KABI_H */
