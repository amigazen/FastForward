/*
 * SPDX-License-Identifier: BSD-2-Clause
 * SPDX-FileCopyrightText: Copyright 2026 amigazen project
 *
 * ff_mpadec_warp.c - the ffmpa_* API (ff_mpadec.h) over warp.library,
 * for the Wasm build of mpegaudio.codec (plugins/wasm/mpegaudio.codec)
 *
 * The native build links ff_mpadec.c, which decodes through
 * mpega.library. That library is closed 68k code, so this build decodes
 * with minimp3 (3rdparty/minimp3, CC0) instead, as a Wasm kernel
 * (wasm/mpa/mpa_kernel.c, embedded by ff_mpa_wasm.s), one Wasm context
 * per decoder. mpegaudio_codec.c is the same object in both builds. The
 * contract with the kernel is ff_mpa_kabi.h.
 *
 * Decoding a frame is an asynchronous WARP call (FFWarpCallAsync): the
 * host decodes while the calling FastForward process sleeps. The
 * codec's queued bytes (at most FFMPAK_WINDOW of them) are mapped
 * read-only and the PCM is written by the kernel, as S16BE, straight
 * into the caller's buffer (only one frame's worth is mapped); the 68k
 * copies nothing. The kernel reports how many queued bytes it used and
 * this side moves the queue's read position past them.
 */

#include <exec/types.h>
#include <exec/memory.h>
#include <libraries/fastforward.h>
#include <libraries/ffplugin.h>
#include <libraries/warp.h>

#include "ff_mpadec.h"
#include "ff_mpa_kabi.h"
#include "ff_warp.h"

/* The kernel's results are ff_mpadec.h's: fail to compile otherwise */
typedef char FFMpaKabiCheck[(FFMPAK_R_OK == FFMPA_OK &&
    FFMPAK_R_SKIP == FFMPA_SKIP && FFMPAK_R_NEEDDATA == FFMPA_NEEDDATA &&
    FFMPAK_R_ERROR == FFMPA_ERROR && FFMPAK_R_EOF == FFMPA_EOF) ? 1 : -1];

const UBYTE FFMpaDecoderName[] = "MPEG audio decoder (minimp3, Wasm)";

/* ff_mpa_wasm.s: the kernel image, in a code hunk */
extern UBYTE FF_WARP_FAR FFMpaWasmImage[];
extern ULONG FF_WARP_FAR FFMpaWasmBytes;

/* Exports, in the order of MpaFuncNames */
#define MW_OPEN     0
#define MW_START    1
#define MW_DECODE   2

static CONST_STRPTR MpaFuncNames[] = {
    (CONST_STRPTR)"mpa_open",
    (CONST_STRPTR)"mpa_start",
    (CONST_STRPTR)"mpa_decode",
    NULL
};

static struct FFWarpKernel MpaKernel = {
    (CONST_STRPTR)"mpa", NULL, 0, MpaFuncNames
};

struct ffmpa_s {
    struct FFWarpCtx    mw_Warp;
    struct FFHost      *mw_Host;
    UBYTE               mw_Info[FFMPAK_INFO];
    UWORD               mw_Shift;
    UWORD               mw_Broken;      /* a call failed: decoder unusable */
};

static ULONG
MpaGet32(const UBYTE *p)
{
    return ((ULONG)p[0] << 24) | ((ULONG)p[1] << 16) |
           ((ULONG)p[2] << 8) | (ULONG)p[3];
}

ffmpa_t *
ffmpa_open(struct FFHost *host)
{
    ffmpa_t *mw;
    struct WasmArgs wa;
    struct TagItem tags[2];
    LONG err;

    if (host == NULL) {
        return NULL;
    }
    mw = (ffmpa_t *)host->fh_Alloc(sizeof(ffmpa_t), MEMF_CLEAR | MEMF_ANY);
    if (mw == NULL) {
        return NULL;
    }
    mw->mw_Host = host;

    MpaKernel.wk_Image = (APTR)FFMpaWasmImage;
    MpaKernel.wk_Size = FFMpaWasmBytes;
    tags[0].ti_Tag = WA_MaxPages;
    tags[0].ti_Data = FFMPAK_MAXPAGES;
    tags[1].ti_Tag = TAG_DONE;
    tags[1].ti_Data = 0;
    if (!FFWarpOpen(&mw->mw_Warp, &MpaKernel, tags, host,
            (CONST_STRPTR)"mpegaudio.codec")) {
        host->fh_Free(mw, sizeof(ffmpa_t));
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
        host->fh_Free(mw, sizeof(ffmpa_t));
        return NULL;
    }
    return mw;
}

LONG
ffmpa_start(ffmpa_t *mw, struct FFMpaQueue *q, UWORD freqdiv,
    struct FFMpaStream *st)
{
    struct WasmArgs wa;
    ULONG len;

    st->ms_Rate = 0;
    st->ms_OutRate = 0;
    st->ms_Layer = 0;
    st->ms_Bitrate = 0;
    st->ms_DecRate = 0;
    st->ms_DecChannels = 0;
    if (mw == NULL || mw->mw_Broken || q == NULL) {
        return -1;
    }
    mw->mw_Shift = (UWORD)((freqdiv == 4) ? 2 : (freqdiv == 2) ? 1 : 0);
    len = q->mq_Used - q->mq_Head;
    if (len > FFMPAK_WINDOW) {
        len = FFMPAK_WINDOW;
    }
    FFWarpArgs(&mw->mw_Warp, &wa, MW_START);
    wa.wa_Args[1] = len;
    wa.wa_Args[2] = mw->mw_Shift;
    FFWarpBuf(&wa, 0, (len != 0) ? (APTR)(q->mq_Data + q->mq_Head) : NULL,
        len, WAB_IN, 0);
    FFWarpBuf(&wa, 1, (APTR)mw->mw_Info, FFMPAK_INFO, WAB_INOUT, 3);
    if (FFWarpCall(&mw->mw_Warp, &wa) != WAERR_SUCCESS) {
        mw->mw_Broken = 1;
        return -1;
    }
    st->ms_Rate = MpaGet32(mw->mw_Info + FFMPAK_I_RATE);
    st->ms_OutRate = MpaGet32(mw->mw_Info + FFMPAK_I_OUTRATE);
    st->ms_Layer = MpaGet32(mw->mw_Info + FFMPAK_I_LAYER);
    st->ms_Bitrate = MpaGet32(mw->mw_Info + FFMPAK_I_BITRATE);
    st->ms_DecRate = st->ms_OutRate;
    st->ms_DecChannels = MpaGet32(mw->mw_Info + FFMPAK_I_CHANNELS);
    return 0;
}

LONG
ffmpa_decode(ffmpa_t *mw, struct FFMpaQueue *q, UBYTE eof, UBYTE *out,
    ULONG outcap, struct FFMpaFrame *fr)
{
    struct WasmArgs wa;
    ULONG len;
    ULONG used;
    LONG rc;

    fr->mf_Bytes = 0;
    fr->mf_Channels = 0;
    fr->mf_OutRate = 0;
    fr->mf_Error = 0;
    if (mw == NULL || mw->mw_Broken || q == NULL) {
        return FFMPA_EOF;
    }
    if (out == NULL) {
        outcap = 0;
    }
    /* One frame at most is written: map no more than that */
    if (outcap > FFMPA_MAXPCM) {
        outcap = FFMPA_MAXPCM;
    }
    len = q->mq_Used - q->mq_Head;
    if (len > FFMPAK_WINDOW) {
        len = FFMPAK_WINDOW;
        eof = 0;                /* the window does not reach the end */
    }
    FFWarpArgs(&mw->mw_Warp, &wa, MW_DECODE);
    wa.wa_Args[1] = len;
    wa.wa_Args[2] = (eof != 0) ? 1 : 0;
    wa.wa_Args[4] = outcap;
    FFWarpBuf(&wa, 0, (len != 0) ? (APTR)(q->mq_Data + q->mq_Head) : NULL,
        len, WAB_IN, 0);
    /* INOUT, not OUT: OUT would clear the whole buffer before each call */
    FFWarpBuf(&wa, 1, (outcap != 0) ? (APTR)out : NULL, outcap, WAB_INOUT, 3);
    FFWarpBuf(&wa, 2, (APTR)mw->mw_Info, FFMPAK_INFO, WAB_INOUT, 5);
    if (FFWarpCallAsync(&mw->mw_Warp, &wa) != WAERR_SUCCESS) {
        /* A trap leaves the kernel's state undefined: end the stream. */
        mw->mw_Broken = 1;
        return FFMPA_EOF;
    }
    used = MpaGet32(mw->mw_Info + FFMPAK_I_CONSUMED);
    if (used > len) {
        used = len;
    }
    q->mq_Head += used;
    fr->mf_Bytes = MpaGet32(mw->mw_Info + FFMPAK_I_BYTES);
    fr->mf_Channels = MpaGet32(mw->mw_Info + FFMPAK_I_CHANNELS);
    fr->mf_OutRate = MpaGet32(mw->mw_Info + FFMPAK_I_OUTRATE);
    rc = (LONG)wa.wa_Result[0];
    if (fr->mf_Bytes > outcap) {
        fr->mf_Bytes = 0;
        rc = FFMPA_ERROR;
    }
    switch (rc) {
    case FFMPA_OK:
    case FFMPA_SKIP:
    case FFMPA_NEEDDATA:
    case FFMPA_EOF:
        return rc;
    default:
        break;
    }
    fr->mf_Error = rc;
    return FFMPA_ERROR;
}

void
ffmpa_stop(ffmpa_t *mw)
{
    /* Nothing to release: mpa_start resets the kernel's decoder. */
    (void)mw;
}

void
ffmpa_close(ffmpa_t *mw)
{
    struct FFHost *host;

    if (mw == NULL) {
        return;
    }
    host = mw->mw_Host;
    /* Deleting the context frees all the kernel's state */
    FFWarpClose(&mw->mw_Warp);
    host->fh_Free(mw, sizeof(ffmpa_t));
}
