/*
 * SPDX-License-Identifier: BSD-2-Clause
 * SPDX-FileCopyrightText: Copyright 2026 amigazen project
 *
 * Copyright (c) 2026, amigazen project
 * All rights reserved.
 *
 * Redistribution and use in source and binary forms, with or without
 * modification, are permitted provided that the following conditions
 * are met:
 *
 * 1. Redistributions of source code must retain the above copyright
 *    notice, this list of conditions and the following disclaimer.
 *
 * 2. Redistributions in binary form must reproduce the above copyright
 *    notice, this list of conditions and the following disclaimer in
 *    the documentation and/or other materials provided with the
 *    distribution.
 *
 * THIS SOFTWARE IS PROVIDED BY THE COPYRIGHT HOLDERS AND CONTRIBUTORS
 * "AS IS" AND ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT
 * LIMITED TO, THE IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS
 * FOR A PARTICULAR PURPOSE ARE DISCLAIMED. IN NO EVENT SHALL THE
 * COPYRIGHT HOLDER OR CONTRIBUTORS BE LIABLE FOR ANY DIRECT, INDIRECT,
 * INCIDENTAL, SPECIAL, EXEMPLARY, OR CONSEQUENTIAL DAMAGES (INCLUDING,
 * BUT NOT LIMITED TO, PROCUREMENT OF SUBSTITUTE GOODS OR SERVICES;
 * LOSS OF USE, DATA, OR PROFITS; OR BUSINESS INTERRUPTION) HOWEVER
 * CAUSED AND ON ANY THEORY OF LIABILITY, WHETHER IN CONTRACT, STRICT
 * LIABILITY, OR TORT (INCLUDING NEGLIGENCE OR OTHERWISE) ARISING IN
 * ANY WAY OUT OF THE USE OF THIS SOFTWARE, EVEN IF ADVISED OF THE
 * POSSIBILITY OF SUCH DAMAGE.
 */

/*
 * ff_probe.c - ProbeFFMediaA() and media info helpers.
 *
 * Fast path (FFREC_LIGHT): header sniff only, no graph allocation.
 * Heavy path (FFREC_HEAVY): opens demuxer briefly via a scratch pipeline
 * to learn duration and track layout when plugins expose QueryDuration.
 */

#include <exec/types.h>
#include <exec/memory.h>
#include <proto/exec.h>
#include <proto/utility.h>

#include <libraries/ffplugin.h>
#include <libraries/fastforward.h>
#include <fastforward/ff_internal.h>

extern struct Library *UtilityBase;

static STRPTR
FFProbeDupString(CONST_STRPTR s)
{
    STRPTR out;
    ULONG len;

    if (s == NULL) {
        return NULL;
    }
    len = FFStrLen(s);
    out = (STRPTR)AllocMem(len + 1, MEMF_ANY);
    if (out != NULL) {
        FFStrCopy(out, s);
    }
    return out;
}

static VOID
FFProbeFillFromMime(struct FFMediaInfo *info, CONST_STRPTR mime)
{
    if (info == NULL || mime == NULL) {
        return;
    }

    info->mi_Mime = FFProbeDupString(mime);
    info->mi_Seekable = 1;
    info->mi_TrackCount = 1;

    if (FFStrEqual(mime, FF_MIME_WAV) ||
        FFStrEqual(mime, FF_MIME_AIFF) ||
        FFStrEqual(mime, FF_MIME_8SVX) ||
        FFStrEqual(mime, FF_MIME_16SV) ||
        FFStrEqual(mime, FF_MIME_MP3)) {
        info->mi_HasAudio = 1;
    }

    if (FFStrEqual(mime, FF_MIME_AVI) ||
        FFStrEqual(mime, FF_MIME_MOV) ||
        FFStrEqual(mime, FF_MIME_MPEGPS)) {
        info->mi_HasAudio = 1;
        info->mi_HasVideo = 1;
        info->mi_TrackCount = 2;
    }

    if (FFStrEqual(mime, FF_MIME_PNG) ||
        FFStrEqual(mime, FF_MIME_GIF) ||
        FFStrEqual(mime, FF_MIME_JPEG) ||
        FFStrEqual(mime, FF_MIME_ILBM)) {
        info->mi_HasVideo = 1;
        info->mi_TrackCount = 1;
    }

    if (FFStrEqual(mime, FF_MIME_SRT) ||
        FFStrEqual(mime, FF_MIME_SSA)) {
        info->mi_HasSubtitle = 1;
        info->mi_TrackCount = 1;
    }
}

static LONG
FFProbeHeavy(struct FastForwardBase *base, CONST_STRPTR path,
    struct FFMediaInfo *info)
{
    struct FFPipeline *pipe;
    struct FFPlugin *demux;
    struct FFTime dur;

    if (base == NULL || path == NULL || info == NULL) {
        return -1;
    }

    pipe = FFPipelineCreate(base, NULL);
    if (pipe == NULL) {
        return -1;
    }

    if (FFPipelineBuildFromFile(base, pipe, path) < 0) {
        FFPipelineDestroy(base, pipe);
        return -1;
    }

    if (pipe->pn_Demux.pn_Plugin != NULL) {
        info->mi_DemuxerName = FFProbeDupString(
            pipe->pn_Demux.pn_Plugin->p_Description);
    }

    demux = pipe->pn_Demux.pn_Plugin;
    FFTIME_SET_NONE(&dur);
    if (demux != NULL && demux->p_QueryDuration != NULL &&
        pipe->pn_Demux.pn_Instance != NULL) {
        if (demux->p_QueryDuration(pipe->pn_Demux.pn_Instance, &dur) == 0) {
            FFTIME_COPY(&info->mi_Duration, &dur);
        }
    }

    FFPipelineDestroy(base, pipe);
    return 0;
}

struct FFMediaInfo *
FFProbeMedia(struct FastForwardBase *base, struct TagItem *tags)
{
    struct FFMediaInfo *info;
    struct FFProbe probe;
    CONST_STRPTR path;
    CONST_STRPTR url;
    APTR memdata;
    ULONG memsize;
    ULONG recognition;
    ULONG mediatypes;
    LONG ok;
    struct FFPlugin *demux;

    if (base == NULL || tags == NULL) {
        FFSetLastError(base, FFERR_NOTOPEN, "ff_probe", "FFProbeMedia",
            "missing base or tags");
        return NULL;
    }

    path = (CONST_STRPTR)GetTagData(FFPG_Path, 0UL, tags);
    url = (CONST_STRPTR)GetTagData(FFPG_URL, 0UL, tags);
    memdata = (APTR)GetTagData(FFPG_MemData, 0UL, tags);
    memsize = GetTagData(FFPG_MemSize, 0UL, tags);
    recognition = GetTagData(FFPG_Recognition, FFREC_LIGHT, tags);
    mediatypes = GetTagData(FFPG_MediaTypes, 0UL, tags);

    info = (struct FFMediaInfo *)AllocMem(sizeof(struct FFMediaInfo),
        MEMF_CLEAR | MEMF_ANY);
    if (info == NULL) {
        FFSetLastError(base, FFERR_NOMEM, "ff_probe", "FFProbeMedia", NULL);
        return NULL;
    }

    info->mi_StructSize = sizeof(struct FFMediaInfo);
    FFTIME_SET_NONE(&info->mi_Duration);
    ok = 0;

    if (path != NULL) {
        info->mi_Path = FFProbeDupString(path);
        ok = FFSniffPath(path, &probe);
    } else if (memdata != NULL && memsize > 0) {
        ok = FFSniffBuffer(memdata, memsize, &probe);
    } else if (url != NULL) {
        info->mi_Path = FFProbeDupString(url);
        ok = FFSniffURL(url, &probe);
    }

    if (!ok) {
        FFSetLastError(base, FFERR_FORMAT, "ff_probe", "FFProbeMedia",
            "could not read source bytes");
        FFMediaInfoFree(info);
        return NULL;
    }

    /*
     * Recognition is the demuxer plugins' job (same contract as
     * datatypes.library's DTMethod recognition). FFSniffFile only
     * staged the bytes; FFRegistryFindDemux walks every registered
     * FFK_DEMUX, lets each p_Probe inspect the FFProbe and writes
     * its own fp_Mime on a successful claim. We then read fp_Mime
     * back out of the probe to fill the media-info MIME/track
     * defaults exactly as the old in-house sniffer did.
     */
    demux = FFRegistryFindDemux(base, &probe);
    if (demux == NULL) {
        FFSetLastError(base, FFERR_FORMAT, "ff_probe", "FFProbeMedia",
            "no demuxer claimed this content");
        FFMediaInfoFree(info);
        return NULL;
    }
    info->mi_DemuxerName = FFProbeDupString(demux->p_Description);
    info->mi_Score = probe.fp_Score;
    FFProbeFillFromMime(info, probe.fp_Mime);

    if (mediatypes != 0) {
        if ((mediatypes & FFTK_AUDIO) && !info->mi_HasAudio) {
            FFMediaInfoFree(info);
            FFSetLastError(base, FFERR_NOTSUPPORTED, "ff_probe",
                "FFProbeMedia", "no audio track");
            return NULL;
        }
        if ((mediatypes & FFTK_VIDEO) && !info->mi_HasVideo) {
            FFMediaInfoFree(info);
            FFSetLastError(base, FFERR_NOTSUPPORTED, "ff_probe",
                "FFProbeMedia", "no video track");
            return NULL;
        }
    }

    if (recognition == FFREC_HEAVY && path != NULL) {
        FFProbeHeavy(base, path, info);
    }

    return info;
}

VOID
FFMediaInfoFree(struct FFMediaInfo *info)
{
    if (info == NULL) {
        return;
    }
    if (info->mi_Mime != NULL) {
        FreeMem(info->mi_Mime, FFStrLen(info->mi_Mime) + 1);
    }
    if (info->mi_Title != NULL) {
        FreeMem(info->mi_Title, FFStrLen(info->mi_Title) + 1);
    }
    if (info->mi_DemuxerName != NULL) {
        FreeMem(info->mi_DemuxerName, FFStrLen(info->mi_DemuxerName) + 1);
    }
    if (info->mi_Path != NULL) {
        FreeMem(info->mi_Path, FFStrLen(info->mi_Path) + 1);
    }
    FreeMem(info, sizeof(struct FFMediaInfo));
}

LONG
FFMediaInfoGetAttrs(struct FFMediaInfo *info, struct TagItem *tags)
{
    struct TagItem *iter;
    struct TagItem *t;
    ULONG *p;

    if (info == NULL || tags == NULL) {
        return -1;
    }

    iter = tags;
    while ((t = NextTagItem(&iter)) != NULL) {
        p = (ULONG *)t->ti_Data;
        if (p == NULL && t->ti_Tag != FFPG_Mime &&
            t->ti_Tag != FFPG_Title && t->ti_Tag != FFPG_DemuxerName) {
            continue;
        }
        switch (t->ti_Tag) {
        case FFPG_Mime:
            *(STRPTR *)t->ti_Data = info->mi_Mime;
            break;
        case FFPG_Score:
            *p = info->mi_Score;
            break;
        case FFPG_Duration:
            FFTIME_COPY((struct FFTime *)p, &info->mi_Duration);
            break;
        case FFPG_TrackCount:
            *p = info->mi_TrackCount;
            break;
        case FFPG_HasAudio:
            *p = info->mi_HasAudio;
            break;
        case FFPG_HasVideo:
            *p = info->mi_HasVideo;
            break;
        case FFPG_HasSubtitle:
            *p = info->mi_HasSubtitle;
            break;
        case FFPG_Seekable:
            *p = info->mi_Seekable;
            break;
        case FFPG_Width:
            *p = info->mi_Width;
            break;
        case FFPG_Height:
            *p = info->mi_Height;
            break;
        case FFPG_SampleRate:
            *p = info->mi_SampleRate;
            break;
        case FFPG_Channels:
            *p = info->mi_Channels;
            break;
        case FFPG_Title:
            *(STRPTR *)t->ti_Data = info->mi_Title;
            break;
        case FFPG_DemuxerName:
            *(STRPTR *)t->ti_Data = info->mi_DemuxerName;
            break;
        default:
            break;
        }
    }
    return 0;
}
