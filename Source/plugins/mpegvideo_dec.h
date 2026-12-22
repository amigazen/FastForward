/*
 * SPDX-License-Identifier: BSD-2-Clause
 * SPDX-FileCopyrightText: Copyright 2026 amigazen project
 *
 * mpegvideo_dec.h - MSSG-based MPEG-1/2 video decoder adapter API
 *
 * Core decode algorithm: examples3/mpeg2vidcodec_v12 (MSSG reference).
 * Adapter and plugin wrapper are BSD-2; MSSG sources retain their
 * original copyright notices under plugins/mpegdec/.
 *
 * mpegvideo_codec.c calls only this API, so mpegvideo_codec.o is the
 * same object in both builds of mpegvideo.codec:
 *
 *   native  mpegvideo_adapter.c  the MSSG core linked as 68k code
 *   Wasm    mpegvideo_warp.c     the same adapter and core in a WARP
 *                                Wasm kernel (mpv.wasm), run by
 *                                warp.library V50
 *
 * There is one decoder (the MSSG core keeps its state in globals).
 */

#ifndef FF_MPEGVIDEO_DEC_H
#define FF_MPEGVIDEO_DEC_H

#ifndef EXEC_TYPES_H
#include <exec/types.h>
#endif

struct FFHost;

/*
 * host provides the log (the Wasm build reports a missing warp.library
 * there). 0 on success, -1 if the decoder cannot be started.
 */
int MpvDecoderInit(struct FFHost *host);
void MpvDecoderExit(void);
int MpvDecoderReset(void);
/*
 * Decode one picture unit. Returns 0 when a frame is ready, -1 when
 * none is (first reference, error), 1 when a B-picture was skipped
 * under MpvDecoderSetHurry() and a whole frame period passed without
 * output, 2 for a skipped first field (the frame completes with the
 * second).
 */
int MpvDecoderDecode(const UBYTE *data, ULONG len);
void MpvDecoderSetHurry(int hurry);
int MpvDecoderWidth(void);
int MpvDecoderHeight(void);
const UBYTE *MpvDecoderPlaneY(void);
const UBYTE *MpvDecoderPlaneU(void);
const UBYTE *MpvDecoderPlaneV(void);
int MpvDecoderFrameReady(void);
void MpvDecoderClearFrameReady(void);
/*
 * Where the next frame will be copied (the Wasm build has the kernel
 * write it there during MpvDecoderDecode() / MpvDecoderFlush(); the
 * native build ignores it). dst may be NULL.
 */
void MpvDecoderSetOutput(UBYTE *dst, ULONG cap);
/*
 * Copy the ready frame to dst, packed I420: Y at MpvDecoderWidth() x
 * MpvDecoderHeight(), then U and V at half that. 0 when copied, -1 if
 * there is no frame or cap is too small.
 */
int MpvDecoderCopyFrame(UBYTE *dst, ULONG cap);
int MpvDecoderFlush(void);
int MpvDecoderFrameRateCode(void);

#endif /* FF_MPEGVIDEO_DEC_H */
