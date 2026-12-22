/*
 * SPDX-License-Identifier: GPL-2.0
 * ff_aacdec_warp.c - the ffaac_* API (ff_aacdec.h) over warp.library,
 * for the Wasm build of aac.codec (plugins-gpl/wasm/aac.codec)
 *
 * The native build links ff_aacdec.c and FAAD2 as 68k code. This build
 * links this file instead: FAAD2 runs as a Wasm kernel
 * (plugins-gpl/wasm/aac/aac_kernel.c, embedded by ff_aac_wasm.s), one
 * Wasm context per decoder. aac_codec.c is the same object in both
 * builds. The contract with the kernel is ff_aac_kabi.h.
 *
 * Decoding a frame is an asynchronous WARP call (FFWarpCallAsync): the
 * host decodes while the calling FastForward process sleeps, so the
 * Amiga CPU stays free, and a video codec's Wasm context can decode on
 * another host thread at the same time. The packet bytes are mapped
 * read-only and the PCM is written by the kernel, as S16BE, straight
 * into the caller's buffer; nothing is copied.
 *
 * FAAD2's memory is the kernel's own heap; this side allocates only its
 * own state, from the host. No private stack is needed: the kernel has
 * its own Wasm stack.
 */

#include <exec/types.h>
#include <exec/memory.h>
#include <libraries/fastforward.h>
#include <libraries/ffplugin.h>
#include <libraries/warp.h>

#include "ff_aacdec.h"
#include "ff_aac_kabi.h"
#include "ff_warp.h"

/* ff_aac_wasm.s: the kernel image, in a code hunk */
extern UBYTE FF_WARP_FAR FFAacWasmImage[];
extern ULONG FF_WARP_FAR FFAacWasmBytes;

/* Exports, in the order of AacFuncNames */
#define AW_OPEN     0
#define AW_INIT     1
#define AW_DECODE   2
#define AW_RESET    3

static CONST_STRPTR AacFuncNames[] = {
    (CONST_STRPTR)"aac_open",
    (CONST_STRPTR)"aac_init",
    (CONST_STRPTR)"aac_decode",
    (CONST_STRPTR)"aac_reset",
    NULL
};

static struct FFWarpKernel AacKernel = {
    (CONST_STRPTR)"aac", NULL, 0, AacFuncNames
};

struct ffaac_s {
    struct FFWarpCtx    aw_Warp;
    struct FFHost      *aw_Host;
    UBYTE               aw_Info[FFAACK_INFO];
    UWORD               aw_Broken;      /* a call failed: decoder unusable */
    UWORD               aw_NoMemLogged;
};

static ULONG
AacGet32(const UBYTE *p)
{
    return ((ULONG)p[0] << 24) | ((ULONG)p[1] << 16) |
           ((ULONG)p[2] << 8) | (ULONG)p[3];
}

/* A trap or a failed call leaves the kernel's state undefined. */
static LONG
AacCheck(ffaac_t *aw, LONG err)
{
    if (err != WAERR_SUCCESS) {
        aw->aw_Broken = 1;
        return FFAAC_ERROR;
    }
    if ((AacGet32(aw->aw_Info + FFAACK_I_STATUS) & FFAACK_ST_NOMEM) != 0) {
        aw->aw_Broken = 1;
        if (aw->aw_NoMemLogged == 0) {
            aw->aw_NoMemLogged = 1;
            FFWarpLog(&aw->aw_Warp, FFLOG_ERROR,
                (CONST_STRPTR)"the Wasm decoder ran out"
                " of memory", NULL);
        }
        return FFAAC_ERROR;
    }
    return FFAAC_OK;
}

ffaac_t *
ffaac_open(struct FFHost *host)
{
    ffaac_t *aw;
    struct WasmArgs wa;
    struct TagItem tags[2];
    LONG err;

    if (host == NULL) {
        return NULL;
    }
    aw = (ffaac_t *)host->fh_Alloc(sizeof(ffaac_t), MEMF_CLEAR | MEMF_ANY);
    if (aw == NULL) {
        return NULL;
    }
    aw->aw_Host = host;

    AacKernel.wk_Image = (APTR)FFAacWasmImage;
    AacKernel.wk_Size = FFAacWasmBytes;
    tags[0].ti_Tag = WA_MaxPages;
    tags[0].ti_Data = FFAACK_MAXPAGES;
    tags[1].ti_Tag = TAG_DONE;
    tags[1].ti_Data = 0;
    if (!FFWarpOpen(&aw->aw_Warp, &AacKernel, tags, host,
            (CONST_STRPTR)"aac.codec")) {
        host->fh_Free(aw, sizeof(ffaac_t));
        return NULL;
    }
    FFWarpArgs(&aw->aw_Warp, &wa, AW_OPEN);
    err = FFWarpCall(&aw->aw_Warp, &wa);
    if (err != WAERR_SUCCESS || (LONG)wa.wa_Result[0] != FFAAC_OK) {
        if (err == WAERR_SUCCESS) {
            FFWarpLog(&aw->aw_Warp, FFLOG_ERROR,
                (CONST_STRPTR)"the Wasm decoder could"
                " not start", NULL);
        }
        FFWarpClose(&aw->aw_Warp);
        host->fh_Free(aw, sizeof(ffaac_t));
        return NULL;
    }
    return aw;
}

LONG
ffaac_init(ffaac_t *aw, const UBYTE *asc, ULONG asclen, const UBYTE *data,
    ULONG len, ULONG maxrate, ULONG *rate, ULONG *channels)
{
    struct WasmArgs wa;
    LONG err;

    if (aw == NULL || aw->aw_Broken) {
        return FFAAC_ERROR;
    }
    if (asc == NULL || asclen < 2) {
        asc = NULL;
        asclen = 0;
    }
    if (data == NULL) {
        len = 0;
    }
    FFWarpArgs(&aw->aw_Warp, &wa, AW_INIT);
    wa.wa_Args[1] = asclen;
    wa.wa_Args[3] = len;
    wa.wa_Args[4] = maxrate;
    FFWarpBuf(&wa, 0, (APTR)asc, asclen, WAB_IN, 0);
    FFWarpBuf(&wa, 1, (len != 0) ? (APTR)data : NULL, len, WAB_IN, 2);
    FFWarpBuf(&wa, 2, (APTR)aw->aw_Info, FFAACK_INFO, WAB_INOUT, 5);
    err = FFWarpCall(&aw->aw_Warp, &wa);
    if (AacCheck(aw, err) != FFAAC_OK) {
        return FFAAC_ERROR;
    }
    if ((LONG)wa.wa_Result[0] != FFAAC_OK) {
        return FFAAC_ERROR;
    }
    *rate = AacGet32(aw->aw_Info + FFAACK_I_RATE);
    *channels = AacGet32(aw->aw_Info + FFAACK_I_CHANNELS);
    return FFAAC_OK;
}

LONG
ffaac_decode(ffaac_t *aw, const UBYTE *data, ULONG len, ULONG maxrate,
    UBYTE *out, ULONG outcap, struct FFAacFrame *fr)
{
    struct WasmArgs wa;
    LONG err;
    LONG rc;

    fr->af_Bytes = 0;
    fr->af_Samples = 0;
    fr->af_Channels = 0;
    fr->af_SampleRate = 0;
    fr->af_OutRate = 0;
    fr->af_Error = 0;
    if (aw == NULL || aw->aw_Broken || data == NULL || len == 0) {
        return FFAAC_ERROR;
    }
    if (out == NULL) {
        outcap = 0;
    }
    FFWarpArgs(&aw->aw_Warp, &wa, AW_DECODE);
    wa.wa_Args[1] = len;
    wa.wa_Args[3] = outcap;
    wa.wa_Args[4] = maxrate;
    FFWarpBuf(&wa, 0, (APTR)data, len, WAB_IN, 0);
    /* INOUT, not OUT: OUT would clear the whole buffer before each call */
    FFWarpBuf(&wa, 1, (outcap != 0) ? (APTR)out : NULL, outcap, WAB_INOUT, 2);
    FFWarpBuf(&wa, 2, (APTR)aw->aw_Info, FFAACK_INFO, WAB_INOUT, 5);
    err = FFWarpCallAsync(&aw->aw_Warp, &wa);
    if (AacCheck(aw, err) != FFAAC_OK) {
        return FFAAC_ERROR;
    }
    fr->af_Bytes = AacGet32(aw->aw_Info + FFAACK_I_BYTES);
    fr->af_Samples = AacGet32(aw->aw_Info + FFAACK_I_SAMPLES);
    fr->af_Channels = AacGet32(aw->aw_Info + FFAACK_I_CHANNELS);
    fr->af_SampleRate = AacGet32(aw->aw_Info + FFAACK_I_RATE);
    fr->af_OutRate = AacGet32(aw->aw_Info + FFAACK_I_OUTRATE);
    fr->af_Error = AacGet32(aw->aw_Info + FFAACK_I_ERROR);
    rc = (LONG)wa.wa_Result[0];
    if (rc == FFAAC_OK || rc == FFAAC_NOROOM) {
        return rc;
    }
    return FFAAC_ERROR;
}

void
ffaac_reset(ffaac_t *aw)
{
    struct WasmArgs wa;

    if (aw == NULL || aw->aw_Broken) {
        return;
    }
    FFWarpArgs(&aw->aw_Warp, &wa, AW_RESET);
    if (FFWarpCall(&aw->aw_Warp, &wa) != WAERR_SUCCESS) {
        aw->aw_Broken = 1;
    }
}

void
ffaac_close(ffaac_t *aw)
{
    struct FFHost *host;

    if (aw == NULL) {
        return;
    }
    host = aw->aw_Host;
    /* Deleting the context frees the kernel's whole heap: no aac_close */
    FFWarpClose(&aw->aw_Warp);
    host->fh_Free(aw, sizeof(ffaac_t));
}
