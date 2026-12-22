/*
 * mpv_kernel.c - the MSSG MPEG-1/2 video decoder as a WARP Wasm kernel,
 * for the Wasm build of mpegvideo.codec (plugins/wasm/mpegvideo.codec)
 *
 * The kernel is the native build's decoder, unchanged: the MSSG core
 * (plugins/mpegdec) and FastForward's adapter (plugins/mpegvideo_adapter.c)
 * compiled for wasm32, with the exec calls the adapter makes mapped onto
 * the kernel heap (mpv/shim/proto/exec.h, Source/wasm/rt). The 68k side
 * is plugins/mpegvideo_warp.c; the contract is plugins/mpegvideo_kabi.h.
 * One Wasm context holds the one decoder (the core keeps its state in
 * globals), so no handle crosses the boundary.
 *
 * The picture unit and the caller's frame buffer are mapped 68k memory,
 * read and written in place: a frame made ready by a call is copied
 * straight into the frame buffer, packed I420.
 *
 * The core's spatial-scalability, substitute-picture and reference-IDCT
 * paths depend on flags the adapter forces off (Spatial_Flag,
 * Ersatz_Flag, Reference_IDCT_Flag), and need files and libm, so their
 * entry points are empty here instead of linking spatscal.c, subspic.c
 * and idctref.c.
 *
 * SPDX-License-Identifier: BSD-2-Clause
 * SPDX-FileCopyrightText: Copyright 2026 amigazen project
 */

#include "warpkernel.h"
#include "ffw_rt.h"

#include <exec/types.h>
#include "mpegvideo_dec.h"
#include "mpegvideo_kabi.h"

static wk_u8 *CurInfo;
static int Inited;

static void SetStatus(wk_u32 status)
{
    if (CurInfo)
        warp_store_be32(CurInfo + FFMPVK_I_STATUS, status);
}

/* The adapter's AllocMem/FreeMem (mpv/shim/proto/exec.h) */
void *MpvKernelAlloc(ULONG size)
{
    void *p;

    p = calloc(1, size);
    if (!p) {
        /* The core would carry on with NULL and write over the start of
         * linear memory: stop the call instead. */
        SetStatus(FFMPVK_ST_NOMEM);
        warp_abort(1);
    }
    return p;
}

void MpvKernelFree(void *p)
{
    free(p);
}

/*
 * systems.c's MPEG-1 system-stream parser (behind System_Stream_Flag,
 * which the adapter keeps at 0) calls exit() on a damaged packet
 * header: stop the call.
 */
void exit(int status)
{
    warp_abort(status);
    for (;;)
        ;
}

/* Paths behind flags the adapter keeps at 0 (see the top of this file) */
void Spatial_Prediction(void)
{
}

void Substitute_Frame_Buffer(int bitstream_framenum, int sequence_framenum)
{
    (void)bitstream_framenum;
    (void)sequence_framenum;
}

void Initialize_Reference_IDCT(void)
{
}

void Reference_IDCT(short *block)
{
    (void)block;
}

static void Begin(wk_u8 *info)
{
    CurInfo = info;
    SetStatus(FfwHeapFailed ? FFMPVK_ST_NOMEM : 0);
}

/* End of a call: copy a ready frame to out, describe the decoder. */
static void Finish(wk_u8 *out, wk_u32 outcap)
{
    int ready;
    int wrote;

    ready = MpvDecoderFrameReady();
    wrote = 0;
    if (ready && out && MpvDecoderCopyFrame(out, outcap) == 0)
        wrote = 1;
    if (CurInfo) {
        warp_store_be32(CurInfo + FFMPVK_I_READY, (wk_u32)ready);
        warp_store_be32(CurInfo + FFMPVK_I_WROTE, (wk_u32)wrote);
        warp_store_be32(CurInfo + FFMPVK_I_WIDTH, (wk_u32)MpvDecoderWidth());
        warp_store_be32(CurInfo + FFMPVK_I_HEIGHT,
                        (wk_u32)MpvDecoderHeight());
        warp_store_be32(CurInfo + FFMPVK_I_FRCODE,
                        (wk_u32)MpvDecoderFrameRateCode());
        warp_store_be32(CurInfo + FFMPVK_I_STATUS,
                        FfwHeapFailed ? FFMPVK_ST_NOMEM : 0);
        warp_store_be32(CurInfo + FFMPVK_I_RESERVED, 0);
        warp_store_be32(CurInfo + FFMPVK_I_RESERVED + 4, 0);
    }
    CurInfo = 0;
}

WARP_EXPORT(mpv_init)
wk_s32 mpv_init(void)
{
    if (Inited)
        return 0;
    FfwHeapFailed = 0;
    if (MpvDecoderInit(0) != 0)
        return -1;
    Inited = 1;
    return 0;
}

WARP_EXPORT(mpv_decode)
wk_s32 mpv_decode(const wk_u8 *data, wk_u32 len, wk_u32 hurry, wk_u8 *out,
                  wk_u32 outcap, wk_u8 *info)
{
    int r;

    Begin(info);
    r = -1;
    if (Inited && data && len) {
        MpvDecoderSetHurry((int)hurry);
        r = MpvDecoderDecode(data, len);
    }
    Finish(out, outcap);
    return r;
}

WARP_EXPORT(mpv_flush)
wk_s32 mpv_flush(wk_u8 *out, wk_u32 outcap, wk_u8 *info)
{
    int r;

    Begin(info);
    r = Inited ? MpvDecoderFlush() : -1;
    Finish(out, outcap);
    return r;
}

WARP_EXPORT(mpv_copy)
wk_s32 mpv_copy(wk_u8 *out, wk_u32 outcap, wk_u8 *info)
{
    Begin(info);
    Finish(out, outcap);
    return 0;
}

WARP_EXPORT(mpv_reset)
void mpv_reset(void)
{
    if (Inited)
        MpvDecoderReset();
}

/* Diagnostics: the heap's high-water mark in bytes */
WARP_EXPORT(mpv_heap_peak)
wk_u32 mpv_heap_peak(void)
{
    return FfwHeapPeak();
}
