/*
 * SPDX-License-Identifier: BSD-2-Clause
 * SPDX-FileCopyrightText: Copyright 2026 amigazen project
 *
 * ff_mpa_kabi.h - the contract between ff_mpadec_warp.c (68k, the
 * wasm/mpegaudio.codec build) and the minimp3 Wasm kernel
 * (Source/wasm/mpa/mpa_kernel.c, built into mpa.wasm).
 *
 * Only #defines, so SAS/C and clang both read it. Every multi-byte
 * value the two sides share in a buffer is big-endian (the 68k's
 * order); the kernel converts with warpkernel.h's helpers. The PCM is
 * S16BE, as the 68k side wants it.
 *
 * Exports (one decoder per Wasm context, so no handle is passed):
 *
 *   mpa_open()                         -> 0
 *   mpa_start(data, len, shift, info)  -> 0
 *       Forget the old stream, output 1 sample in 1 << shift from now
 *       on (0, 1 or 2), and describe the first frame found in data
 *       (nothing is consumed; the info fields stay 0 if there is none).
 *       data  WAB_IN     the queued bytes from the read position
 *       info  WAB_INOUT  FFMPAK_INFO bytes
 *   mpa_decode(data, len, eof, out, outcap, info)
 *                                      -> FFMPA_* (ff_mpadec.h)
 *       Decode the frame at the start of data, or skip what precedes
 *       it. FFMPAK_I_CONSUMED says how many bytes of data were used.
 *       data  WAB_IN     the queued bytes from the read position
 *       out   WAB_INOUT  the caller's PCM buffer, outcap bytes. INOUT,
 *                        not OUT: OUT would clear it before every call.
 *       info  WAB_INOUT  FFMPAK_INFO bytes, filled in by the call
 */

#ifndef FF_MPA_KABI_H
#define FF_MPA_KABI_H

/* The info block of mpa_start / mpa_decode (WAB_INOUT, ULONGs) */
#define FFMPAK_INFO         32
#define FFMPAK_I_CONSUMED   0       /* bytes of data used */
#define FFMPAK_I_BYTES      4       /* PCM bytes written to out */
#define FFMPAK_I_CHANNELS   8       /* the frame's channels (1, 2) */
#define FFMPAK_I_RATE       12      /* the frame's rate, Hz */
#define FFMPAK_I_OUTRATE    16      /* PCM rate after decimation */
#define FFMPAK_I_LAYER      20      /* 1, 2, 3 */
#define FFMPAK_I_BITRATE    24      /* kbit/s */
#define FFMPAK_I_RESERVED   28

/* mpa_decode results: ff_mpadec.h's FFMPA_* (ff_mpadec_warp.c checks) */
#define FFMPAK_R_OK         0
#define FFMPAK_R_SKIP       1
#define FFMPAK_R_NEEDDATA   2
#define FFMPAK_R_ERROR      (-1)
#define FFMPAK_R_EOF        (-2)

/*
 * At most this many bytes of a sync search are kept for the next call
 * when the stream has not ended: the longest frame minimp3 decodes
 * (2304 bytes free format, 1729 for 384 kbps layer II at 32 kHz) plus
 * the next header must still fit when more data arrives.
 */
#define FFMPAK_TAIL         2560

/*
 * At most this many queued bytes are mapped into one mpa_decode (the
 * eof flag is only passed when the window reaches the end of the data).
 * Every call copies its windows in under the JIT, and a frame needs at
 * most 2.3 KB plus the next header; a sync search after damage needs a
 * few frames.
 */
#define FFMPAK_WINDOW       16384

/*
 * Linear memory cap for one decoder (WA_MaxPages, 64 KB pages). The
 * kernel has no heap: the decoder state, one frame of PCM and a 64 KB
 * Wasm stack fit in two pages.
 */
#define FFMPAK_MAXPAGES     16

#endif /* FF_MPA_KABI_H */
