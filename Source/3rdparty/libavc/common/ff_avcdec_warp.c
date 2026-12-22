/*
 * ff_avcdec_warp.c - the ffavc_* API (ff_avcdec.h) over warp.library,
 * for the Wasm build of h264video.codec (plugins/wasm/h264video.codec).
 *
 * The native build links ff_avcdec.c and libavc as 68k code. This build
 * links this file instead: libavc and ff_avcdec.c run as a Wasm kernel
 * (Source/wasm/avc/avc_kernel.c, embedded by plugins/ff_avc_wasm.s),
 * one Wasm context per decoder. h264video_codec.c is the same object in
 * both builds.
 *
 * Decoding a picture is an asynchronous WARP call (FFWarpCallAsync):
 * the host decodes while the calling FastForward process sleeps. The
 * packet bytes are mapped read-only and the picture is written straight
 * into the caller's frame buffer; nothing is copied. The ffavc_t fields
 * h264video_codec.c reads are mirrored from the info block each decode
 * call returns (ff_avc_kabi.h).
 *
 * pf_alloc / pf_free allocate only this side's state; libavc's memory
 * is the kernel's own heap. pv_ctx must be the plugin's struct FFHost
 * (as h264video.codec passes it): warp failures are logged through it.
 *
 * Written for FastForward; Apache License 2.0, like libavc.
 */

#include <exec/types.h>
#include <libraries/fastforward.h>
#include <libraries/ffplugin.h>
#include <libraries/warp.h>

#include "ff_avcdec.h"
#include "ff_avc_kabi.h"
#include "ff_warp.h"

/* ff_avc_wasm.s: the kernel image, in a code hunk */
extern UBYTE FF_WARP_FAR FFAvcWasmImage[];
extern ULONG FF_WARP_FAR FFAvcWasmBytes;

/* Exports, in the order of AvcFuncNames */
#define AW_CREATE       0
#define AW_DECODE       1
#define AW_SET_SKIP     2
#define AW_SET_DEGRADE  3
#define AW_FLUSH        4
#define AW_RESET        5

static CONST_STRPTR AvcFuncNames[] = {
    (CONST_STRPTR)"avc_create",
    (CONST_STRPTR)"avc_decode",
    (CONST_STRPTR)"avc_set_skip",
    (CONST_STRPTR)"avc_set_degrade",
    (CONST_STRPTR)"avc_flush",
    (CONST_STRPTR)"avc_reset",
    NULL
};

static struct FFWarpKernel AvcKernel = {
    (CONST_STRPTR)"avc", NULL, 0, AvcFuncNames
};

typedef struct ffavc_warp_s {
    ffavc_t          aw_Pub;            /* first: callers see an ffavc_t */
    struct FFWarpCtx aw_Warp;
    UBYTE            aw_Info[FFAVCK_INFO];
    UWORD32          aw_Broken;         /* a call failed: decoder unusable */
} ffavc_warp_t;

static UWORD32 AvcGet32(const UBYTE *p)
{
    return ((UWORD32)p[0] << 24) | ((UWORD32)p[1] << 16) |
           ((UWORD32)p[2] << 8) | (UWORD32)p[3];
}

/* A short call with one scalar argument (or none). */
static LONG AvcCall1(ffavc_warp_t *aw, ULONG func, ULONG arg)
{
    struct WasmArgs wa;
    LONG err;

    if (aw->aw_Broken)
        return WAERR_MODULE;
    FFWarpArgs(&aw->aw_Warp, &wa, func);
    wa.wa_Args[0] = arg;
    err = FFWarpCall(&aw->aw_Warp, &wa);
    if (err != WAERR_SUCCESS)
        aw->aw_Broken = 1;
    return (err == WAERR_SUCCESS) ? (LONG)wa.wa_Result[0] : -1L;
}

ffavc_t *ffavc_create(ffavc_alloc_fn pf_alloc, ffavc_free_fn pf_free,
                      void *pv_ctx)
{
    ffavc_warp_t *aw;
    struct TagItem tags[2];
    UBYTE *p;
    ULONG i;

    aw = (ffavc_warp_t *)pf_alloc(pv_ctx, sizeof(ffavc_warp_t));
    if(aw == NULL)
        return NULL;
    p = (UBYTE *)aw;
    for(i = 0; i < sizeof(ffavc_warp_t); i++)
        p[i] = 0;
    aw->aw_Pub.pf_alloc = pf_alloc;
    aw->aw_Pub.pf_free = pf_free;
    aw->aw_Pub.pv_ctx = pv_ctx;
    aw->aw_Pub.pv_codec = (void *)aw;

    AvcKernel.wk_Image = (APTR)FFAvcWasmImage;
    AvcKernel.wk_Size = FFAvcWasmBytes;
    tags[0].ti_Tag = WA_MaxPages;
    tags[0].ti_Data = FFAVCK_MAXPAGES;
    tags[1].ti_Tag = TAG_DONE;
    tags[1].ti_Data = 0;
    if(!FFWarpOpen(&aw->aw_Warp, &AvcKernel, tags,
                   (struct FFHost *)pv_ctx, (CONST_STRPTR)"h264video.codec"))
    {
        pf_free(pv_ctx, aw, sizeof(ffavc_warp_t));
        return NULL;
    }
    if(AvcCall1(aw, AW_CREATE, 0) != FFAVC_OK)
    {
        FFWarpClose(&aw->aw_Warp);
        pf_free(pv_ctx, aw, sizeof(ffavc_warp_t));
        return NULL;
    }
    return &aw->aw_Pub;
}

UWORD32 ffavc_frame_size(ffavc_t *ps)
{
    if(ps == NULL || ps->u4_header_done == 0)
        return 0;
    return ps->u4_width * ps->u4_height +
           2 * ((ps->u4_width >> 1) * (ps->u4_height >> 1));
}

WORD32 ffavc_decode(ffavc_t *ps, UWORD8 *data, UWORD32 len, UWORD8 *out,
                    UWORD32 *pu4_consumed, UWORD32 *pu4_got)
{
    ffavc_warp_t *aw;
    struct WasmArgs wa;
    UWORD32 fs;
    ULONG args[2];
    LONG err;

    *pu4_consumed = 0;
    *pu4_got = 0;
    if(ps == NULL)
        return FFAVC_ERROR;
    aw = (ffavc_warp_t *)ps;
    if(aw->aw_Broken)
        return FFAVC_ERROR;
    fs = ffavc_frame_size(ps);
    if(ps->u4_header_done != 0 && out == NULL)
        return FFAVC_ERROR;

    FFWarpArgs(&aw->aw_Warp, &wa, AW_DECODE);
    wa.wa_Args[1] = len;
    wa.wa_Args[3] = (out != NULL) ? fs : 0;
    wa.wa_Args[4] = ps->u4_ts_in;
    FFWarpBuf(&wa, 0, (APTR)data, len, WAB_IN, 0);
    /* INOUT, not OUT: OUT would clear the whole frame before each call */
    FFWarpBuf(&wa, 1, (out != NULL && fs != 0) ? (APTR)out : NULL, fs,
              WAB_INOUT, 2);
    FFWarpBuf(&wa, 2, (APTR)aw->aw_Info, FFAVCK_INFO, WAB_INOUT, 5);

    err = FFWarpCallAsync(&aw->aw_Warp, &wa);
    if(err != WAERR_SUCCESS)
    {
        /* A trap leaves the kernel's state undefined: stop using it. */
        aw->aw_Broken = 1;
        return FFAVC_ERROR;
    }

    *pu4_consumed = AvcGet32(aw->aw_Info + FFAVCK_I_CONSUMED);
    *pu4_got = AvcGet32(aw->aw_Info + FFAVCK_I_GOT);
    ps->u4_width = AvcGet32(aw->aw_Info + FFAVCK_I_WIDTH);
    ps->u4_height = AvcGet32(aw->aw_Info + FFAVCK_I_HEIGHT);
    ps->u4_header_done = AvcGet32(aw->aw_Info + FFAVCK_I_HDRDONE);
    ps->u4_last_error = AvcGet32(aw->aw_Info + FFAVCK_I_LASTERR);
    if(*pu4_got)
        ps->u4_ts_out = AvcGet32(aw->aw_Info + FFAVCK_I_TSOUT);
    if((AvcGet32(aw->aw_Info + FFAVCK_I_STATUS) & FFAVCK_ST_NOMEM) != 0)
    {
        /* libavc cannot recover from a failed allocation: stop here */
        aw->aw_Broken = 1;
        args[0] = (ULONG)ps->u4_width;
        args[1] = (ULONG)ps->u4_height;
        FFWarpLog(&aw->aw_Warp, FFLOG_ERROR,
                  (CONST_STRPTR)"ERROR h264video.codec: the Wasm decoder ran"
                  " out of memory (%ldx%ld): warp.library's memory limit"
                  " is too small for this stream\n", (APTR)args);
        return FFAVC_ERROR;
    }
    return (WORD32)wa.wa_Result[0];
}

void ffavc_set_degrade(ffavc_t *ps, UWORD32 u4_mode)
{
    if(ps == NULL || ps->u4_degrade == u4_mode)
        return;
    ps->u4_degrade = u4_mode;
    (void)AvcCall1((ffavc_warp_t *)ps, AW_SET_DEGRADE, u4_mode);
}

void ffavc_set_skip(ffavc_t *ps, UWORD32 u4_mode)
{
    if(ps == NULL || ps->u4_skip == u4_mode)
        return;
    ps->u4_skip = u4_mode;
    (void)AvcCall1((ffavc_warp_t *)ps, AW_SET_SKIP, u4_mode);
}

void ffavc_flush(ffavc_t *ps)
{
    if(ps == NULL || ps->u4_header_done == 0)
        return;
    (void)AvcCall1((ffavc_warp_t *)ps, AW_FLUSH, 0);
    ps->u4_flushing = 1;
}

void ffavc_reset(ffavc_t *ps)
{
    if(ps == NULL)
        return;
    (void)AvcCall1((ffavc_warp_t *)ps, AW_RESET, 0);
    ps->u4_flushing = 0;
    /* as ff_avcdec.c: reset forgets SPS/PPS */
    ps->u4_header_done = 0;
}

void ffavc_destroy(ffavc_t *ps)
{
    ffavc_warp_t *aw;

    if(ps == NULL)
        return;
    aw = (ffavc_warp_t *)ps;
    /* Deleting the context frees the kernel's whole heap: no avc_destroy */
    FFWarpClose(&aw->aw_Warp);
    ps->pf_free(ps->pv_ctx, aw, sizeof(ffavc_warp_t));
}
