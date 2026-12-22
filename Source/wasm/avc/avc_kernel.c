/*
 * avc_kernel.c - the libavc H.264 decoder as a WARP Wasm kernel
 *
 * Exports the ffavc_* front end (3rdparty/libavc/common/ff_avcdec.c)
 * one call per function, for wasm/h264video.codec. The 68k side is
 * 3rdparty/libavc/common/ff_avcdec_warp.c; the contract between the two
 * is ff_avc_kabi.h.
 *
 * One Wasm context holds one decoder, so no handle crosses the
 * boundary. libavc's allocations come from the kernel heap
 * (rt/ffw_rt.c); the packet bytes and the caller's frame buffer are
 * mapped 68k memory, read and written in place.
 *
 * Written for FastForward; Apache License 2.0, like libavc.
 */

#include "warpkernel.h"
#include "ffw_rt.h"

#include "ih264_typedefs.h"
#include "ff_avcdec.h"
#include "ff_avc_kabi.h"

static ffavc_t *Dec;

static void *KAlloc(void *ctx, UWORD32 size)
{
    (void)ctx;
    return malloc(size);
}

static void KFree(void *ctx, void *ptr, UWORD32 size)
{
    (void)ctx;
    (void)size;
    free(ptr);
}

static void FillInfo(wk_u8 *info, UWORD32 used, UWORD32 got)
{
    if (!info)
        return;
    warp_store_be32(info + FFAVCK_I_CONSUMED, used);
    warp_store_be32(info + FFAVCK_I_GOT, got);
    warp_store_be32(info + FFAVCK_I_WIDTH, Dec ? Dec->u4_width : 0);
    warp_store_be32(info + FFAVCK_I_HEIGHT, Dec ? Dec->u4_height : 0);
    warp_store_be32(info + FFAVCK_I_HDRDONE, Dec ? Dec->u4_header_done : 0);
    warp_store_be32(info + FFAVCK_I_LASTERR, Dec ? Dec->u4_last_error : 0);
    warp_store_be32(info + FFAVCK_I_TSOUT, Dec ? Dec->u4_ts_out : 0);
    warp_store_be32(info + FFAVCK_I_STATUS, FfwHeapFailed ? FFAVCK_ST_NOMEM : 0);
}

WARP_EXPORT(avc_create)
wk_s32 avc_create(void)
{
    if (Dec)
        return FFAVC_OK;
    FfwHeapFailed = 0;
    Dec = ffavc_create(KAlloc, KFree, 0);
    if (!Dec)
        return FfwHeapFailed ? FFAVC_NOMEM : FFAVC_ERROR;
    return FFAVC_OK;
}

WARP_EXPORT(avc_decode)
wk_s32 avc_decode(wk_u8 *data, wk_u32 len, wk_u8 *out, wk_u32 outlen,
                  wk_u32 ts_in, wk_u8 *info)
{
    UWORD32 used;
    UWORD32 got;
    WORD32 r;

    used = 0;
    got = 0;
    if (!Dec)
    {
        FillInfo(info, 0, 0);
        return FFAVCK_NOINIT;
    }
    /* A frame buffer smaller than a picture would be overrun: refuse it */
    if (out && outlen < ffavc_frame_size(Dec))
        out = 0;
    Dec->u4_ts_in = ts_in;
    r = ffavc_decode(Dec, data, len, out, &used, &got);
    FillInfo(info, used, got);
    return r;
}

WARP_EXPORT(avc_frame_size)
wk_u32 avc_frame_size(void)
{
    return Dec ? ffavc_frame_size(Dec) : 0;
}

WARP_EXPORT(avc_set_skip)
void avc_set_skip(wk_u32 mode)
{
    if (Dec)
        ffavc_set_skip(Dec, mode);
}

WARP_EXPORT(avc_set_degrade)
void avc_set_degrade(wk_u32 mode)
{
    if (Dec)
        ffavc_set_degrade(Dec, mode);
}

WARP_EXPORT(avc_flush)
void avc_flush(void)
{
    if (Dec)
        ffavc_flush(Dec);
}

WARP_EXPORT(avc_reset)
void avc_reset(void)
{
    if (Dec)
        ffavc_reset(Dec);
}

WARP_EXPORT(avc_destroy)
void avc_destroy(void)
{
    if (Dec)
        ffavc_destroy(Dec);
    Dec = 0;
}

/* Diagnostics: the heap's high-water mark in bytes */
WARP_EXPORT(avc_heap_peak)
wk_u32 avc_heap_peak(void)
{
    return FfwHeapPeak();
}
