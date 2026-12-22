/*
 * SPDX-License-Identifier: BSD-2-Clause
 * SPDX-FileCopyrightText: Copyright 2026 amigazen project
 *
 * mpegvideo_warp.c - the MpvDecoder* API (mpegvideo_dec.h) over
 * warp.library, for the Wasm build of mpegvideo.codec
 * (plugins/wasm/mpegvideo.codec)
 *
 * The native build links mpegvideo_adapter.c and the MSSG core
 * (plugins/mpegdec) as 68k code. This build links this file instead:
 * the same adapter and core run as a Wasm kernel (wasm/mpv/mpv_kernel.c,
 * embedded by ff_mpv_wasm.s), so both builds produce the same pictures.
 * mpegvideo_codec.c is the same object in both builds. The contract with
 * the kernel is mpegvideo_kabi.h.
 *
 * Decoding a picture is an asynchronous WARP call (FFWarpCallAsync):
 * the host decodes while the FastForward video process sleeps. The
 * picture unit is mapped read-only, and when the call completes a
 * frame, the kernel writes it straight into the buffer the codec named
 * with MpvDecoderSetOutput(); MpvDecoderCopyFrame() then has nothing
 * left to do. (Only the first frame, and the first after a size
 * change, takes a second, synchronous call.) Nothing is copied on the
 * 68k.
 *
 * Like the native adapter, there is one decoder per plugin: the state
 * below is static, and the Wasm context is opened by MpvDecoderInit()
 * and closed by MpvDecoderExit(). The plane getters return NULL: the
 * planes live in the kernel's memory.
 */

#include <exec/types.h>
#include <exec/memory.h>
#include <libraries/fastforward.h>
#include <libraries/ffplugin.h>
#include <libraries/warp.h>

#include "mpegvideo_dec.h"
#include "mpegvideo_kabi.h"
#include "ff_warp.h"

/* ff_mpv_wasm.s: the kernel image, in a code hunk */
extern UBYTE FF_WARP_FAR FFMpvWasmImage[];
extern ULONG FF_WARP_FAR FFMpvWasmBytes;

/* Exports, in the order of MpvFuncNames */
#define VW_INIT     0
#define VW_DECODE   1
#define VW_FLUSH    2
#define VW_COPY     3
#define VW_RESET    4

static CONST_STRPTR MpvFuncNames[] = {
    (CONST_STRPTR)"mpv_init",
    (CONST_STRPTR)"mpv_decode",
    (CONST_STRPTR)"mpv_flush",
    (CONST_STRPTR)"mpv_copy",
    (CONST_STRPTR)"mpv_reset",
    NULL
};

static struct FFWarpKernel MpvKernel = {
    (CONST_STRPTR)"mpv", NULL, 0, MpvFuncNames
};

static struct FFWarpCtx MpvWarp;
static UBYTE MpvInfo[FFMPVK_INFO];
static UBYTE MpvOpen = 0;
static UBYTE MpvBroken = 0;         /* a call failed: decoder unusable */
static UBYTE MpvReady = 0;          /* a frame is ready */
static UBYTE MpvWrote = 0;          /* ...and is already in MpvWroteTo */
static UBYTE MpvNoMemLogged = 0;
static int MpvHurry = 0;
static int MpvWidth = 0;
static int MpvHeight = 0;
static int MpvFrameRate = 0;
static UBYTE *MpvOut = NULL;        /* MpvDecoderSetOutput() */
static ULONG MpvOutCap = 0;
static UBYTE *MpvWroteTo = NULL;

static ULONG
MpvGet32(const UBYTE *p)
{
    return ((ULONG)p[0] << 24) | ((ULONG)p[1] << 16) |
           ((ULONG)p[2] << 8) | (ULONG)p[3];
}

/*
 * After a call: take the kernel's view of the frame. A failed call (a
 * trap, or the kernel's heap full) leaves the decoder unusable.
 */
static int
MpvAfterCall(LONG err, UBYTE *out)
{
    if ((MpvGet32(MpvInfo + FFMPVK_I_STATUS) & FFMPVK_ST_NOMEM) != 0) {
        MpvBroken = 1;
        if (MpvNoMemLogged == 0) {
            MpvNoMemLogged = 1;
            FFWarpLog(&MpvWarp, FFLOG_ERROR,
                (CONST_STRPTR)"the Wasm decoder ran"
                " out of memory", NULL);
        }
        return -1;
    }
    if (err != WAERR_SUCCESS) {
        MpvBroken = 1;
        return -1;
    }
    MpvReady = (UBYTE)(MpvGet32(MpvInfo + FFMPVK_I_READY) != 0);
    MpvWrote = (UBYTE)(MpvReady && MpvGet32(MpvInfo + FFMPVK_I_WROTE) != 0);
    MpvWroteTo = MpvWrote ? out : NULL;
    MpvWidth = (int)MpvGet32(MpvInfo + FFMPVK_I_WIDTH);
    MpvHeight = (int)MpvGet32(MpvInfo + FFMPVK_I_HEIGHT);
    MpvFrameRate = (int)MpvGet32(MpvInfo + FFMPVK_I_FRCODE);
    return 0;
}

/*
 * Map out and the info block as buffers 1 and 2 of a call. Only one
 * picture's bytes of out are mapped (each call copies its windows in
 * and out under the JIT, and the engine's frame buffers are larger),
 * and none before the first sequence header: a frame that does not fit
 * is copied by MpvDecoderCopyFrame() instead, once the size is known.
 */
static void
MpvMapOut(struct WasmArgs *wa, UBYTE *out, ULONG cap, UWORD outarg)
{
    ULONG fs;

    fs = (ULONG)MpvWidth * (ULONG)MpvHeight +
        2UL * (((ULONG)MpvWidth >> 1) * ((ULONG)MpvHeight >> 1));
    if (out == NULL || fs > cap) {
        cap = 0;
    } else {
        cap = fs;
    }
    wa->wa_Args[outarg + 1] = cap;
    /* INOUT, not OUT: OUT would clear a whole frame before each call */
    FFWarpBuf(wa, 1, (cap != 0) ? (APTR)out : NULL, cap, WAB_INOUT, outarg);
    FFWarpBuf(wa, 2, (APTR)MpvInfo, FFMPVK_INFO, WAB_INOUT,
        (UWORD)(outarg + 2));
}

int
MpvDecoderInit(struct FFHost *host)
{
    struct WasmArgs wa;
    struct TagItem tags[2];
    LONG err;

    if (MpvOpen != 0) {
        return 0;
    }
    MpvBroken = 0;
    MpvReady = 0;
    MpvWrote = 0;
    MpvNoMemLogged = 0;
    MpvWidth = 0;
    MpvHeight = 0;
    MpvFrameRate = 0;
    MpvOut = NULL;
    MpvOutCap = 0;
    MpvWroteTo = NULL;

    MpvKernel.wk_Image = (APTR)FFMpvWasmImage;
    MpvKernel.wk_Size = FFMpvWasmBytes;
    tags[0].ti_Tag = WA_MaxPages;
    tags[0].ti_Data = FFMPVK_MAXPAGES;
    tags[1].ti_Tag = TAG_DONE;
    tags[1].ti_Data = 0;
    if (!FFWarpOpen(&MpvWarp, &MpvKernel, tags, host,
            (CONST_STRPTR)"mpegvideo.codec")) {
        return -1;
    }
    FFWarpArgs(&MpvWarp, &wa, VW_INIT);
    err = FFWarpCall(&MpvWarp, &wa);
    if (err != WAERR_SUCCESS || (LONG)wa.wa_Result[0] != 0) {
        if (err == WAERR_SUCCESS) {
            FFWarpLog(&MpvWarp, FFLOG_ERROR,
                (CONST_STRPTR)"the Wasm decoder"
                " could not start", NULL);
        }
        FFWarpClose(&MpvWarp);
        return -1;
    }
    MpvOpen = 1;
    return 0;
}

void
MpvDecoderExit(void)
{
    if (MpvOpen == 0) {
        return;
    }
    /* Deleting the context frees the kernel's pictures and state */
    FFWarpClose(&MpvWarp);
    MpvOpen = 0;
    MpvReady = 0;
    MpvWrote = 0;
}

int
MpvDecoderReset(void)
{
    struct WasmArgs wa;

    MpvReady = 0;
    MpvWrote = 0;
    MpvWroteTo = NULL;
    if (MpvOpen == 0 || MpvBroken != 0) {
        return 0;
    }
    FFWarpArgs(&MpvWarp, &wa, VW_RESET);
    if (FFWarpCall(&MpvWarp, &wa) != WAERR_SUCCESS) {
        MpvBroken = 1;
    }
    return 0;
}

void
MpvDecoderSetHurry(int hurry)
{
    MpvHurry = hurry;
}

void
MpvDecoderSetOutput(UBYTE *dst, ULONG cap)
{
    MpvOut = dst;
    MpvOutCap = (dst != NULL) ? cap : 0;
}

int
MpvDecoderDecode(const UBYTE *data, ULONG len)
{
    struct WasmArgs wa;
    LONG err;

    MpvReady = 0;
    MpvWrote = 0;
    if (MpvOpen == 0 || MpvBroken != 0 || data == NULL || len == 0) {
        return -1;
    }
    FFWarpArgs(&MpvWarp, &wa, VW_DECODE);
    wa.wa_Args[1] = len;
    wa.wa_Args[2] = (MpvHurry != 0) ? 1 : 0;
    FFWarpBuf(&wa, 0, (APTR)data, len, WAB_IN, 0);
    MpvMapOut(&wa, MpvOut, MpvOutCap, 3);
    err = FFWarpCallAsync(&MpvWarp, &wa);
    if (MpvAfterCall(err, MpvOut) != 0) {
        return -1;
    }
    return (int)(LONG)wa.wa_Result[0];
}

int
MpvDecoderFlush(void)
{
    struct WasmArgs wa;
    LONG err;

    MpvReady = 0;
    MpvWrote = 0;
    if (MpvOpen == 0 || MpvBroken != 0) {
        return -1;
    }
    FFWarpArgs(&MpvWarp, &wa, VW_FLUSH);
    MpvMapOut(&wa, MpvOut, MpvOutCap, 0);
    err = FFWarpCallAsync(&MpvWarp, &wa);
    if (MpvAfterCall(err, MpvOut) != 0) {
        return -1;
    }
    return (int)(LONG)wa.wa_Result[0];
}

int
MpvDecoderCopyFrame(UBYTE *dst, ULONG cap)
{
    struct WasmArgs wa;
    LONG err;

    if (MpvReady == 0 || dst == NULL) {
        return -1;
    }
    if (MpvWrote != 0 && MpvWroteTo == dst) {
        return 0;           /* the kernel wrote it during the decode */
    }
    if (MpvOpen == 0 || MpvBroken != 0) {
        return -1;
    }
    FFWarpArgs(&MpvWarp, &wa, VW_COPY);
    MpvMapOut(&wa, dst, cap, 0);
    err = FFWarpCall(&MpvWarp, &wa);
    if (MpvAfterCall(err, dst) != 0) {
        return -1;
    }
    return (MpvWrote != 0) ? 0 : -1;
}

int
MpvDecoderWidth(void)
{
    return MpvWidth;
}

int
MpvDecoderHeight(void)
{
    return MpvHeight;
}

/* The planes are in the kernel's memory: use MpvDecoderCopyFrame(). */
const UBYTE *
MpvDecoderPlaneY(void)
{
    return NULL;
}

const UBYTE *
MpvDecoderPlaneU(void)
{
    return NULL;
}

const UBYTE *
MpvDecoderPlaneV(void)
{
    return NULL;
}

int
MpvDecoderFrameReady(void)
{
    return (int)MpvReady;
}

void
MpvDecoderClearFrameReady(void)
{
    MpvReady = 0;
    MpvWrote = 0;
    MpvWroteTo = NULL;
}

int
MpvDecoderFrameRateCode(void)
{
    return MpvFrameRate;
}
