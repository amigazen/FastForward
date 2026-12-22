/*
 * ff_avc_kabi.h - the contract between ff_avcdec_warp.c (68k, the
 * wasm/h264video.codec build) and the libavc Wasm kernel
 * (Source/wasm/avc/avc_kernel.c, built into avc.wasm).
 *
 * Only #defines, so SAS/C and clang both read it. Every multi-byte
 * value the two sides share in a buffer is big-endian (the 68k's
 * order); the kernel converts with warpkernel.h's helpers. I420 picture
 * bytes need no conversion.
 *
 * Exports (one decoder per Wasm context, so no handle is passed):
 *
 *   avc_create()                          -> FFAVC_OK, FFAVC_NOMEM or
 *                                            FFAVC_ERROR
 *   avc_decode(data, len, out, outlen,    -> FFAVC_OK / FFAVC_ERROR /
 *              ts_in, info)                  FFAVCK_NOINIT
 *       data  WAB_IN     the Annex B bytes (NULL when len is 0)
 *       out   WAB_INOUT  the caller's I420 frame buffer, outlen bytes
 *                        (NULL until the picture size is known).
 *                        INOUT, not OUT: OUT would clear a whole frame
 *                        before every call.
 *       info  WAB_INOUT  FFAVCK_INFO bytes, filled in by the call
 *   avc_frame_size()                      -> bytes of one I420 picture
 *   avc_set_skip(mode)                    FFAVC_SKIP_*
 *   avc_set_degrade(mode)                 FFAVC_DEGRADE_*
 *   avc_flush()
 *   avc_reset()
 *   avc_destroy()
 *   avc_heap_peak()                       -> kernel heap high-water mark
 *                                            (bytes; diagnostics)
 *
 * Written for FastForward; Apache License 2.0, like libavc.
 */

#ifndef FF_AVC_KABI_H
#define FF_AVC_KABI_H

/* avc_decode's info block (WAB_INOUT, FFAVCK_INFO bytes, ULONGs) */
#define FFAVCK_INFO         32
#define FFAVCK_I_CONSUMED   0       /* bytes of data used */
#define FFAVCK_I_GOT        4       /* 1 if a picture was written to out */
#define FFAVCK_I_WIDTH      8       /* ffavc_t u4_width */
#define FFAVCK_I_HEIGHT     12      /* ffavc_t u4_height */
#define FFAVCK_I_HDRDONE    16      /* ffavc_t u4_header_done */
#define FFAVCK_I_LASTERR    20      /* ffavc_t u4_last_error */
#define FFAVCK_I_TSOUT      24      /* ffavc_t u4_ts_out */
#define FFAVCK_I_STATUS     28      /* FFAVCK_ST_* */

#define FFAVCK_ST_NOMEM     0x0001  /* the kernel's heap could not grow */

/* Results besides FFAVC_OK / FFAVC_ERROR / FFAVC_NOMEM (ff_avcdec.h) */
#define FFAVCK_NOINIT       (-100)  /* avc_create was not called or failed */

/*
 * Linear memory cap for one decoder (WA_MaxPages, 64 KB pages). The
 * heap grows only as libavc asks for it: 13-16 MB for SD streams
 * (libavc sizes its picture and motion-vector pools from the stream's
 * level), several times that for 1080p. NOTE: warp.library V50 (native,
 * WinUAE and FS-UAE builds alike) only lets WA_MaxPages lower its
 * default cap of 256 pages (16 MiB), so today this has no effect and
 * streams above about 704x464 run out of memory. See
 * Docs/WASM_BUILDS.md.
 */
#define FFAVCK_MAXPAGES     4096

#endif /* FF_AVC_KABI_H */
