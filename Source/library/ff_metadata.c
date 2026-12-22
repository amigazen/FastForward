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
 * ff_metadata.c - tag-list metadata attached to movies and probe results.
 */

#include <exec/types.h>
#include <exec/memory.h>
#include <exec/lists.h>
#include <proto/exec.h>
#include <proto/alib.h>     /* NewList */

#include <libraries/fastforward.h>
#include <fastforward/ff_internal.h>

VOID
FFMetaInitList(struct List *list)
{
    if (list != NULL) {
        NewList(list);
    }
}

static struct FFMetaEntry *
FFMetaFindEntry(struct List *list, ULONG key)
{
    struct Node *n;
    struct FFMetaEntry *e;

    if (list == NULL) {
        return NULL;
    }

    for (n = list->lh_Head; n->ln_Succ != NULL; n = n->ln_Succ) {
        e = (struct FFMetaEntry *)n;
        if (e->me_Key == key) {
            return e;
        }
    }
    return NULL;
}

VOID
FFMetaFreeList(struct List *list)
{
    struct Node *n;
    struct FFMetaEntry *e;

    if (list == NULL) {
        return;
    }

    while ((n = RemHead(list)) != NULL) {
        e = (struct FFMetaEntry *)n;
        if (e->me_String != NULL) {
            FreeMem(e->me_String, FFStrLen(e->me_String) + 1);
        }
        FreeMem(e, sizeof(struct FFMetaEntry));
    }
}

LONG
FFMetaSetString(struct List *list, ULONG key, CONST_STRPTR value)
{
    struct FFMetaEntry *e;
    ULONG len;

    if (list == NULL || value == NULL) {
        return -1;
    }

    e = FFMetaFindEntry(list, key);
    if (e == NULL) {
        e = (struct FFMetaEntry *)AllocMem(sizeof(struct FFMetaEntry),
            MEMF_CLEAR | MEMF_ANY);
        if (e == NULL) {
            return -1;
        }
        e->me_Key = key;
        AddTail(list, &e->me_Node);
    } else if (e->me_String != NULL) {
        FreeMem(e->me_String, FFStrLen(e->me_String) + 1);
        e->me_String = NULL;
    }

    len = FFStrLen(value);
    e->me_String = (STRPTR)AllocMem(len + 1, MEMF_ANY);
    if (e->me_String == NULL) {
        return -1;
    }
    FFStrCopy(e->me_String, value);
    e->me_Type = FFMV_STRING;
    return 0;
}

LONG
FFMetaSetLong(struct List *list, ULONG key, ULONG value)
{
    struct FFMetaEntry *e;

    if (list == NULL) {
        return -1;
    }

    e = FFMetaFindEntry(list, key);
    if (e == NULL) {
        e = (struct FFMetaEntry *)AllocMem(sizeof(struct FFMetaEntry),
            MEMF_CLEAR | MEMF_ANY);
        if (e == NULL) {
            return -1;
        }
        e->me_Key = key;
        AddTail(list, &e->me_Node);
    }

    e->me_Type = FFMV_LONG;
    e->me_Long = value;
    return 0;
}

STRPTR
FFMetaGetString(struct List *list, ULONG key)
{
    struct FFMetaEntry *e;

    e = FFMetaFindEntry(list, key);
    if (e == NULL || e->me_Type != FFMV_STRING) {
        return NULL;
    }
    return e->me_String;
}

ULONG
FFMetaGetLong(struct List *list, ULONG key, ULONG defval)
{
    struct FFMetaEntry *e;

    e = FFMetaFindEntry(list, key);
    if (e == NULL || e->me_Type != FFMV_LONG) {
        return defval;
    }
    return e->me_Long;
}

LONG
FFMetaFillFromProbe(struct List *list, struct FFMediaInfo *info)
{
    if (list == NULL || info == NULL) {
        return -1;
    }

    if (info->mi_Mime != NULL) {
        FFMetaSetString(list, FFMETA_Mime, info->mi_Mime);
    }
    if (info->mi_Title != NULL) {
        FFMetaSetString(list, FFMETA_Title, info->mi_Title);
    }
    if (info->mi_DemuxerName != NULL) {
        FFMetaSetString(list, FFMETA_CodecName, info->mi_DemuxerName);
    }
    FFMetaSetLong(list, FFMETA_BitRate, 0);
    return 0;
}
