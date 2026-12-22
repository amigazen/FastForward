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
 * ff_thumbnail.c - DecodeFFThumbnailA() single-frame preview helper.
 *
 * Still bitmaps (PNG/GIF/JPEG/ILBM) should be routed through
 * datatypes.library for Workbench/file-manager previews until image
 * codec plugins land. This entry point probes first and returns a clear
 * error for those cases. Timed media uses the graph + callback sink when
 * a video decoder is available.
 */

#include <exec/types.h>
#include <exec/memory.h>
#include <proto/exec.h>
#include <proto/utility.h>

#include <libraries/ffplugin.h>
#include <libraries/fastforward.h>
#include <fastforward/ff_internal.h>

extern struct Library *UtilityBase;

struct FFFrameResult *
FFDecodeThumbnail(struct FastForwardBase *base, struct TagItem *tags)
{
    struct FFMediaInfo *info;
    struct TagItem probe_tags[8];
    CONST_STRPTR path;
    APTR memdata;
    ULONG memsize;
    UBYTE i;

    if (base == NULL || tags == NULL) {
        FFSetLastError(base, FFERR_NOTOPEN, "ff_thumbnail",
            "FFDecodeThumbnail", NULL);
        return NULL;
    }

    path = (CONST_STRPTR)GetTagData(FFTH_Path, 0UL, tags);
    memdata = (APTR)GetTagData(FFTH_MemData, 0UL, tags);
    memsize = GetTagData(FFTH_MemSize, 0UL, tags);

    i = 0;
    if (path != NULL) {
        probe_tags[i].ti_Tag = FFPG_Path;
        probe_tags[i].ti_Data = (ULONG)path;
        i++;
    } else if (memdata != NULL) {
        probe_tags[i].ti_Tag = FFPG_MemData;
        probe_tags[i].ti_Data = (ULONG)memdata;
        i++;
        probe_tags[i].ti_Tag = FFPG_MemSize;
        probe_tags[i].ti_Data = memsize;
        i++;
    } else {
        FFSetLastError(base, FFERR_NOTOPEN, "ff_thumbnail",
            "FFDecodeThumbnail", "no path or memory buffer");
        return NULL;
    }
    probe_tags[i].ti_Tag = FFPG_Recognition;
    probe_tags[i].ti_Data = FFREC_LIGHT;
    i++;
    probe_tags[i].ti_Tag = TAG_DONE;
    probe_tags[i].ti_Data = 0;

    info = FFProbeMedia(base, probe_tags);
    if (info == NULL) {
        return NULL;
    }

    /*
     * Still images: defer to datatypes.library. FastForward will gain
     * ilbm/png/gif codec plugins later; until then the file manager and
     * browser should use ReadDTObjectA() for static bitmap previews.
     */
    if (info->mi_Mime != NULL &&
        (FFStrEqual(info->mi_Mime, FF_MIME_PNG) ||
         FFStrEqual(info->mi_Mime, FF_MIME_GIF) ||
         FFStrEqual(info->mi_Mime, FF_MIME_JPEG) ||
         FFStrEqual(info->mi_Mime, FF_MIME_ILBM))) {
        FFMediaInfoFree(info);
        FFSetLastError(base, FFERR_NOTSUPPORTED, "ff_thumbnail",
            "FFDecodeThumbnail",
            "still image: use datatypes.library for preview");
        return NULL;
    }

    if (!info->mi_HasVideo) {
        FFMediaInfoFree(info);
        FFSetLastError(base, FFERR_NOTSUPPORTED, "ff_thumbnail",
            "FFDecodeThumbnail", "no decodable video track");
        return NULL;
    }

    FFMediaInfoFree(info);
    FFSetLastError(base, FFERR_CODEC, "ff_thumbnail",
        "FFDecodeThumbnail", "video decoder plugin required");
    return NULL;
}

VOID
FFFrameResultFree(struct FFFrameResult *frame)
{
    if (frame == NULL) {
        return;
    }
    if (frame->fr_Data != NULL) {
        FreeMem(frame->fr_Data, frame->fr_Size);
    }
    FreeMem(frame, sizeof(struct FFFrameResult));
}
