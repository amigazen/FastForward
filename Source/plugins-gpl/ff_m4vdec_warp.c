/*
 * SPDX-License-Identifier: GPL-2.0
 * ff_m4vdec_warp.c - the ffm4v_* API (ff_m4vdec.h) over warp.library,
 * for the Wasm build of mpeg4video.codec
 * (plugins-gpl/wasm/mpeg4video.codec)
 *
 * The native build links ff_m4vdec.c and xvidcore as 68k code. This
 * build links this file instead: xvidcore runs as a Wasm kernel
 * (plugins-gpl/wasm/m4v/m4v_kernel.c, embedded by ff_m4v_wasm.s), one
 * Wasm context per decoder. mpeg4video_codec.c is the same object in
 * both builds. The contract with the kernel is ff_m4v_kabi.h.
 *
 * Decoding is an asynchronous WARP call (FFWarpCallAsync): the host
 * decodes while the FastForward video process sleeps, so audio, the UI
 * and the rest of the pipeline keep the Amiga CPU. The packet bytes are
 * mapped read-only and the picture is written straight into the
 * pipeline's frame buffer.
 *
 * xvid's memory is the kernel's own heap; this side allocates only its
 * own state, from the host.
 */

#include <exec/types.h>
#include <exec/memory.h>
#include <libraries/fastforward.h>
#include <libraries/ffplugin.h>
#include <libraries/warp.h>

#include "ff_m4vdec.h"
#include "ff_m4v_kabi.h"
#include "ff_warp.h"

/* ff_m4v_wasm.s: the kernel image, in a code hunk */
extern UBYTE FF_WARP_FAR FFM4vWasmImage[];
extern ULONG FF_WARP_FAR FFM4vWasmBytes;

/* Exports, in the order of M4vFuncNames */
#define MW_OPEN     0
#define MW_DECODE   1

static CONST_STRPTR M4vFuncNames[] = {
    (CONST_STRPTR)"m4v_open",
    (CONST_STRPTR)"m4v_decode",
    NULL
};

static struct FFWarpKernel M4vKernel = {
    (CONST_STRPTR)"m4v", NULL, 0, M4vFuncNames
};

struct ffm4v_s {
    struct FFWarpCtx    mw_Warp;
    struct FFHost      *mw_Host;
    UBYTE               mw_Info[FFM4VK_INFO];
    UWORD               mw_Broken;      /* a call failed: decoder unusable */
    UWORD               mw_Pad;
};

static ULONG
M4vGet32(const UBYTE *p)
{
    return ((ULONG)p[0] << 24) | ((ULONG)p[1] << 16) |
           ((ULONG)p[2] << 8) | (ULONG)p[3];
}

ffm4v_t *
ffm4v_open(struct FFHost *host)
{
    ffm4v_t *mw;
    struct WasmArgs wa;
    struct TagItem tags[2];
    LONG err;

    if (host == NULL) {
        return NULL;
    }
    mw = (ffm4v_t *)host->fh_Alloc(sizeof(ffm4v_t), MEMF_CLEAR | MEMF_ANY);
    if (mw == NULL) {
        return NULL;
    }
    mw->mw_Host = host;

    M4vKernel.wk_Image = (APTR)FFM4vWasmImage;
    M4vKernel.wk_Size = FFM4vWasmBytes;
    tags[0].ti_Tag = WA_MaxPages;
    tags[0].ti_Data = FFM4VK_MAXPAGES;
    tags[1].ti_Tag = TAG_DONE;
    tags[1].ti_Data = 0;
    if (!FFWarpOpen(&mw->mw_Warp, &M4vKernel, tags, host,
            (CONST_STRPTR)"mpeg4video.codec")) {
        host->fh_Free(mw, sizeof(ffm4v_t));
        return NULL;
    }
    FFWarpArgs(&mw->mw_Warp, &wa, MW_OPEN);
    err = FFWarpCall(&mw->mw_Warp, &wa);
    if (err != WAERR_SUCCESS || (LONG)wa.wa_Result[0] != 0) {
        if (err == WAERR_SUCCESS) {
            FFWarpLog(&mw->mw_Warp, FFLOG_ERROR,
                (CONST_STRPTR)"the Wasm decoder"
                " could not start", NULL);
        }
        FFWarpClose(&mw->mw_Warp);
        host->fh_Free(mw, sizeof(ffm4v_t));
        return NULL;
    }
    return mw;
}

LONG
ffm4v_decode(ffm4v_t *mw, const UBYTE *bits, LONG len, ULONG flags,
    UBYTE *out, ULONG width, ULONG height, struct FFM4vResult *res)
{
    struct WasmArgs wa;
    ULONG fs;
    LONG err;

    res->mr_Type = FFM4V_T_NOTHING;
    res->mr_Width = 0;
    res->mr_Height = 0;
    if (mw == NULL || mw->mw_Broken) {
        return FFM4V_ERROR;
    }
    if (bits == NULL || len < 0) {
        bits = NULL;
        len = -1;
    }
    fs = 0;
    if (out != NULL && width != 0 && height != 0) {
        fs = FFM4V_FRAMESIZE(width, height);
    } else {
        out = NULL;
    }
    FFWarpArgs(&mw->mw_Warp, &wa, MW_DECODE);
    wa.wa_Args[1] = (ULONG)len;
    wa.wa_Args[2] = flags;
    wa.wa_Args[4] = width;
    wa.wa_Args[5] = height;
    FFWarpBuf(&wa, 0, (len > 0) ? (APTR)bits : NULL, (len > 0) ? (ULONG)len : 0,
        WAB_IN, 0);
    /* INOUT, not OUT: OUT would clear the whole frame before each call */
    FFWarpBuf(&wa, 1, (APTR)out, fs, WAB_INOUT, 3);
    FFWarpBuf(&wa, 2, (APTR)mw->mw_Info, FFM4VK_INFO, WAB_INOUT, 6);
    err = FFWarpCallAsync(&mw->mw_Warp, &wa);
    if (err != WAERR_SUCCESS) {
        /* A trap leaves the kernel's state undefined: stop using it. */
        mw->mw_Broken = 1;
        return FFM4V_ERROR;
    }
    if ((M4vGet32(mw->mw_Info + FFM4VK_I_STATUS) & FFM4VK_ST_NOMEM) != 0) {
        /* xvid cannot recover from a failed allocation: stop here */
        mw->mw_Broken = 1;
        FFWarpLog(&mw->mw_Warp, FFLOG_ERROR,
            (CONST_STRPTR)"the Wasm decoder ran out"
            " of memory: warp.library's memory limit is too small for this"
            " stream", NULL);
        return FFM4V_ERROR;
    }
    res->mr_Type = (LONG)M4vGet32(mw->mw_Info + FFM4VK_I_TYPE);
    res->mr_Width = M4vGet32(mw->mw_Info + FFM4VK_I_WIDTH);
    res->mr_Height = M4vGet32(mw->mw_Info + FFM4VK_I_HEIGHT);
    return (LONG)wa.wa_Result[0];
}

void
ffm4v_close(ffm4v_t *mw)
{
    struct FFHost *host;

    if (mw == NULL) {
        return;
    }
    host = mw->mw_Host;
    /* Deleting the context frees the kernel's whole heap: no m4v_close */
    FFWarpClose(&mw->mw_Warp);
    host->fh_Free(mw, sizeof(ffm4v_t));
}
