/*
 * SPDX-License-Identifier: BSD-2-Clause
 * SPDX-FileCopyrightText: Copyright 2026 amigazen project
 *
 * mpegvideo_kabi.h - the contract between mpegvideo_warp.c (68k, the
 * wasm/mpegvideo.codec build) and the MPEG-1/2 video Wasm kernel
 * (Source/wasm/mpv/mpv_kernel.c, built into mpv.wasm).
 *
 * Only #defines, so SAS/C and clang both read it. Every multi-byte
 * value the two sides share in a buffer is big-endian (the 68k's
 * order); the kernel converts with warpkernel.h's helpers. I420 picture
 * bytes need no conversion.
 *
 * The kernel runs mpegvideo_adapter.c and the MSSG core (plugins/mpegdec)
 * unchanged, so the MpvDecoder* calls below behave exactly as in the
 * native build. Exports (one decoder per Wasm context, no handle):
 *
 *   mpv_init()                               -> MpvDecoderInit()
 *   mpv_decode(data, len, hurry, out, outcap, info)
 *                                            -> MpvDecoderDecode()
 *       MpvDecoderSetHurry(hurry), decode one picture unit, and if that
 *       made a frame ready, copy it to out (MpvDecoderCopyFrame).
 *       data  WAB_IN     the picture unit
 *       out   WAB_INOUT  the caller's frame buffer, outcap bytes (may be
 *                        NULL). INOUT, not OUT: OUT would clear a whole
 *                        frame before every call.
 *       info  WAB_INOUT  FFMPVK_INFO bytes, filled in by the call
 *   mpv_flush(out, outcap, info)             -> MpvDecoderFlush()
 *       The same, for the frame held back at the end of the stream.
 *   mpv_copy(out, outcap, info)              -> MpvDecoderCopyFrame()
 *       Copy the ready frame again (to a different buffer).
 *   mpv_reset()                              MpvDecoderReset()
 *   mpv_heap_peak()                          -> kernel heap high-water
 *                                               mark (bytes; diagnostics)
 */

#ifndef MPEGVIDEO_KABI_H
#define MPEGVIDEO_KABI_H

/* The info block (WAB_INOUT, FFMPVK_INFO bytes, ULONGs) */
#define FFMPVK_INFO         32
#define FFMPVK_I_READY      0       /* MpvDecoderFrameReady() */
#define FFMPVK_I_WROTE      4       /* 1 if the frame was copied to out */
#define FFMPVK_I_WIDTH      8       /* MpvDecoderWidth() */
#define FFMPVK_I_HEIGHT     12      /* MpvDecoderHeight() */
#define FFMPVK_I_FRCODE     16      /* MpvDecoderFrameRateCode() */
#define FFMPVK_I_STATUS     20      /* FFMPVK_ST_* */
#define FFMPVK_I_RESERVED   24      /* two ULONGs */

#define FFMPVK_ST_NOMEM     0x0001  /* the kernel's heap could not grow */

/*
 * Linear memory cap for one decoder (WA_MaxPages, 64 KB pages). The
 * decoder holds three pictures: about 1.9 MB at 720x576, 9.4 MB at
 * 1920x1088. A failed allocation stops the call (WATRAP_ABORT) with
 * FFMPVK_ST_NOMEM set. warp.library builds before 2026-12-21 cap every
 * context at 256 pages (16 MiB), which still holds 1920x1088.
 */
#define FFMPVK_MAXPAGES     512

#endif /* MPEGVIDEO_KABI_H */
