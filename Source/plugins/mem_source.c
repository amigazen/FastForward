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
 * mem_source.c - read media bytes from an application memory buffer.
 *
 * Used by file manager previews, browser embedded media, and probe-heavy
 * paths that already hold the file in RAM.
 */

#include <exec/types.h>
#include <exec/memory.h>
#include <proto/exec.h>
#include <proto/utility.h>

#include <libraries/ffplugin.h>
#include <libraries/fastforward.h>
#include <fastforward/ff_string.h>

struct MemSourcePriv {
    APTR  sp_Data;
    ULONG sp_Size;
    ULONG sp_Pos;
    UBYTE sp_OwnsCopy;
};

static CONST_STRPTR MemTypes[] = {
    "memory/buffer",
    NULL
};

const UBYTE version[] =
    "$VER: mem.source 0.1 (FastForward)";

static LONG FF_PLUGIN_ENTRY MemProbe(struct FFHost *host,
    struct FFProbe *probe);
static struct FFInstance *FF_PLUGIN_ENTRY MemOpen(struct FFHost *host);
static LONG FF_PLUGIN_ENTRY MemConfigure(struct FFInstance *inst,
    struct TagItem *tags);
static LONG FF_PLUGIN_ENTRY MemPull(struct FFInstance *inst,
    struct FFBuffer *buf);
static void FF_PLUGIN_ENTRY MemClose(struct FFInstance *inst);
static LONG FF_PLUGIN_ENTRY MemSeek(struct FFInstance *inst,
    const struct FFTime *target,
    ULONG flags);

struct FFPlugin MemSourcePlugin = {
    FF_PLUGIN_HEADER("org.amigazen.mem.source", FFK_SOURCE,
                     FFC_AUDIO | FFC_VIDEO | FFC_REENTRANT | FFC_DATA, 0, 2),
    "FastForward memory source",
    MemTypes,
    MemProbe, MemOpen, MemConfigure,
    NULL, MemPull, MemClose,
    NULL, MemSeek, NULL, NULL
};

static LONG FF_PLUGIN_ENTRY
MemProbe(struct FFHost *host, struct FFProbe *probe)
{
    (void)host;

    if (probe == NULL || probe->fp_Header == NULL) {
        return 0;
    }
    return probe->fp_Score;
}

static struct FFInstance *FF_PLUGIN_ENTRY
MemOpen(struct FFHost *host)
{
    struct FFInstance *in;
    struct MemSourcePriv *priv;

    if (host == NULL) {
        return NULL;
    }

    in = (struct FFInstance *)host->fh_Alloc(sizeof(struct FFInstance),
        MEMF_CLEAR | MEMF_ANY);
    if (in == NULL) {
        return NULL;
    }

    priv = (struct MemSourcePriv *)host->fh_Alloc(
        sizeof(struct MemSourcePriv), MEMF_CLEAR | MEMF_ANY);
    if (priv == NULL) {
        host->fh_Free(in, sizeof(struct FFInstance));
        return NULL;
    }

    in->fi_Host = host;
    in->fi_Plugin = &MemSourcePlugin;
    in->fi_Private = priv;
    in->fi_PortIndex = 0;

    return in;
}

static LONG FF_PLUGIN_ENTRY
MemConfigure(struct FFInstance *inst, struct TagItem *tags)
{
    struct MemSourcePriv *priv;
    APTR data;
    ULONG size;
    APTR copy;

    if (inst == NULL || inst->fi_Private == NULL || tags == NULL) {
        return -1;
    }

    priv = (struct MemSourcePriv *)inst->fi_Private;
    data = (APTR)GetTagData(FFSO_MemData, 0UL, tags);
    size = GetTagData(FFSO_MemSize, 0UL, tags);

    if (data == NULL || size == 0) {
        return -1;
    }

    if (priv->sp_Data != NULL && priv->sp_OwnsCopy) {
        inst->fi_Host->fh_Free(priv->sp_Data, priv->sp_Size);
    }

    copy = inst->fi_Host->fh_Alloc(size, MEMF_ANY);
    if (copy == NULL) {
        return -1;
    }
    FFCopyBytes(data, copy, size);

    priv->sp_Data = copy;
    priv->sp_Size = size;
    priv->sp_Pos = 0;
    priv->sp_OwnsCopy = 1;
    return 0;
}

static LONG FF_PLUGIN_ENTRY
MemPull(struct FFInstance *inst, struct FFBuffer *buf)
{
    struct MemSourcePriv *priv;
    ULONG remain;
    ULONG chunk;

    if (inst == NULL || inst->fi_Private == NULL || buf == NULL) {
        return -1;
    }

    priv = (struct MemSourcePriv *)inst->fi_Private;
    if (priv->sp_Data == NULL || priv->sp_Size == 0) {
        buf->fb_Flags = FFBF_EOF;
        buf->fb_Size = 0;
        return 0;
    }

    if (priv->sp_Pos >= priv->sp_Size) {
        buf->fb_Flags = FFBF_EOF;
        buf->fb_Size = 0;
        return 0;
    }

    remain = priv->sp_Size - priv->sp_Pos;
    chunk = remain;
    if (buf->fb_Size > 0 && chunk > buf->fb_Size) {
        chunk = buf->fb_Size;
    }

    if (buf->fb_Data != NULL && chunk > 0) {
        FFCopyBytes((APTR)((UBYTE *)priv->sp_Data + priv->sp_Pos),
            buf->fb_Data, chunk);
    }

    buf->fb_Size = chunk;
    buf->fb_Offset = priv->sp_Pos;
    priv->sp_Pos += chunk;
    buf->fb_Flags = 0;

    if (priv->sp_Pos >= priv->sp_Size) {
        buf->fb_Flags |= FFBF_EOF;
    }

    return 0;
}

static LONG FF_PLUGIN_ENTRY
MemSeek(struct FFInstance *inst, const struct FFTime *target, ULONG flags)
{
    struct MemSourcePriv *priv;
    ULONG time;

    /* Sources seek by byte position only (FFSEEK_BYTE). */
    if (inst == NULL || inst->fi_Private == NULL || target == NULL ||
        (flags & FFSEEK_BYTE) == 0) {
        return -1;
    }
    time = FFTIME_USEC_SAT(target);

    priv = (struct MemSourcePriv *)inst->fi_Private;
    if (time > priv->sp_Size) {
        priv->sp_Pos = priv->sp_Size;
    } else {
        priv->sp_Pos = time;
    }
    return 0;
}

static void FF_PLUGIN_ENTRY
MemClose(struct FFInstance *inst)
{
    struct MemSourcePriv *priv;
    struct FFHost *host;

    if (inst == NULL) {
        return;
    }

    host = inst->fi_Host;
    priv = (struct MemSourcePriv *)inst->fi_Private;

    if (priv != NULL) {
        if (priv->sp_Data != NULL && priv->sp_OwnsCopy) {
            host->fh_Free(priv->sp_Data, priv->sp_Size);
        }
        host->fh_Free(priv, sizeof(struct MemSourcePriv));
    }
    host->fh_Free(inst, sizeof(struct FFInstance));
}
