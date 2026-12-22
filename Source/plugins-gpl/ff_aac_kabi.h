/*
 * SPDX-License-Identifier: GPL-2.0
 * ff_aac_kabi.h - the contract between ff_aacdec_warp.c (68k, the
 * wasm/aac.codec build) and the FAAD2 Wasm kernel
 * (plugins-gpl/wasm/aac/aac_kernel.c, built into aac.wasm).
 *
 * Only #defines, so SAS/C and clang both read it. Every multi-byte
 * value the two sides share in a buffer is big-endian (the 68k's
 * order); the kernel converts with warpkernel.h's helpers. The PCM is
 * S16BE, as the 68k side wants it.
 *
 * Exports (one decoder per Wasm context, so no handle is passed):
 *
 *   aac_open()                                -> FFAAC_OK / FFAAC_ERROR
 *   aac_init(asc, asclen, data, len, maxrate, info)
 *                                             -> FFAAC_OK / FFAAC_ERROR /
 *                                                FFAACK_NOINIT
 *       asc   WAB_IN     the AudioSpecificConfig (NULL: use data)
 *       data  WAB_IN     the first packet (ADTS/ADIF header), may be NULL
 *       info  WAB_INOUT  FFAACK_INFO bytes: FFAACK_I_RATE, _CHANNELS
 *   aac_decode(data, len, out, outcap, maxrate, info)
 *                                             -> FFAAC_OK / FFAAC_ERROR /
 *                                                FFAAC_NOROOM / FFAACK_NOINIT
 *       data  WAB_IN     one access unit
 *       out   WAB_INOUT  the caller's PCM buffer, outcap bytes. INOUT,
 *                        not OUT: OUT would clear it before every call.
 *       info  WAB_INOUT  FFAACK_INFO bytes, filled in by the call
 *   aac_reset()                               after a seek
 *   aac_close()
 *   aac_heap_peak()                           -> kernel heap high-water
 *                                                mark (bytes; diagnostics)
 *
 * The FFAAC_* results are ff_aacdec.h's.
 */

#ifndef FF_AAC_KABI_H
#define FF_AAC_KABI_H

/* The info block of aac_init / aac_decode (WAB_INOUT, ULONGs) */
#define FFAACK_INFO         32
#define FFAACK_I_BYTES      0       /* PCM bytes written to out */
#define FFAACK_I_SAMPLES    4       /* FAAD2 samples, all channels */
#define FFAACK_I_CHANNELS   8       /* decoded channels */
#define FFAACK_I_RATE       12      /* decoded rate */
#define FFAACK_I_OUTRATE    16      /* PCM rate after decimation */
#define FFAACK_I_ERROR      20      /* FAAD2 error number */
#define FFAACK_I_STATUS     24      /* FFAACK_ST_* */
#define FFAACK_I_RESERVED   28

#define FFAACK_ST_NOMEM     0x0001  /* the kernel's heap could not grow */

/* Result besides the FFAAC_* ones */
#define FFAACK_NOINIT       (-100)  /* aac_open was not called or failed */

/*
 * Linear memory cap for one decoder (WA_MaxPages, 64 KB pages). The
 * module starts with 384 KB (256 KB of it Wasm stack); AAC-LC stereo
 * decodes in that, HE-AAC stereo grows it to about 1.4 MB. 256 pages
 * (16 MiB, warp.library's default) leaves room for multichannel
 * HE-AAC v2 and stops a broken stream from taking more.
 */
#define FFAACK_MAXPAGES     256

#endif /* FF_AAC_KABI_H */
