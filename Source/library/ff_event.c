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
 * ff_event.c - per-movie event queue.
 *
 * Producer: playback task (or any plugin via fh_PostEvent / fi_Element).
 * Consumer: application task (Movie owner) via PollFFMovieEvent and
 * GetFFMovieSignalMask.
 *
 * Lifetime: the queue owns a private copy of each event's tag list
 * (CloneTagItems), so posters may pass stack tags. An event returned by
 * PollFFMovieEvent - including fe_Tags - stays valid until the next
 * PollFFMovieEvent on the same movie, or until the movie is closed. Locking is a SignalSemaphore - safe between
 * tasks but not from interrupts. Plugins that fire events from within
 * a Hook (e.g. AHI sound function) must defer via Signal()/Software
 * interrupt rather than calling fh_PostEvent directly.
 */

#include <exec/types.h>
#include <exec/memory.h>
#include <exec/lists.h>
#include <exec/semaphores.h>
#include <proto/exec.h>
#include <proto/alib.h>     /* NewList */
#include <proto/utility.h>  /* CloneTagItems / FreeTagItems */

extern struct Library *UtilityBase;

#include <libraries/fastforward.h>
#include <fastforward/ff_internal.h>

struct FFEventNode {
    struct Node     en_Node;
    struct FFEvent  en_Event;
};

static void
FFEventNodeFree(struct FFEventNode *en)
{
    if (en == NULL) {
        return;
    }
    if (en->en_Event.fe_Tags != NULL) {
        FreeTagItems(en->en_Event.fe_Tags);
    }
    FreeMem(en, sizeof(struct FFEventNode));
}

LONG
FFEventInit(struct FFMovie *movie)
{
    if (movie == NULL) {
        return -1;
    }
    InitSemaphore(&movie->fm_EventLock);
    NewList(&movie->fm_EventQueue);
    movie->fm_EventCount = 0;
    return 0;
}

void
FFEventCleanup(struct FFMovie *movie)
{
    FFEventClear(movie);
}

void
FFEventClear(struct FFMovie *movie)
{
    struct Node *n;
    struct FFEventNode *en;

    if (movie == NULL) {
        return;
    }

    ObtainSemaphore(&movie->fm_EventLock);
    while ((n = RemHead(&movie->fm_EventQueue)) != NULL) {
        FFEventNodeFree((struct FFEventNode *)n);
    }
    movie->fm_EventCount = 0;
    FFEventNodeFree((struct FFEventNode *)movie->fm_LastPolled);
    movie->fm_LastPolled = NULL;
    ReleaseSemaphore(&movie->fm_EventLock);
}

LONG
FFEventPost(struct FFMovie *movie, ULONG kind, const struct FFTime *time,
    struct TagItem *tags)
{
    struct FFEventNode *en;

    if (movie == NULL) {
        return -1;
    }

    en = (struct FFEventNode *)AllocMem(sizeof(struct FFEventNode),
        MEMF_CLEAR | MEMF_ANY);
    if (en == NULL) {
        return -1;
    }

    en->en_Event.fe_Kind = kind;
    if (time != NULL) {
        FFTIME_COPY(&en->en_Event.fe_Time, time);
    } else {
        FFTIME_SET_NONE(&en->en_Event.fe_Time);
    }
    en->en_Event.fe_Tags = (tags != NULL) ? CloneTagItems(tags) : NULL;

    ObtainSemaphore(&movie->fm_EventLock);
    if (movie->fm_EventCount >= FF_EVENT_QUEUE_MAX) {
        /* Drop oldest to keep memory bounded; QoS plugins prefer recent. */
        struct Node *old;
        old = RemHead(&movie->fm_EventQueue);
        if (old != NULL) {
            FFEventNodeFree((struct FFEventNode *)old);
            movie->fm_EventCount--;
        }
    }
    AddTail(&movie->fm_EventQueue, &en->en_Node);
    movie->fm_EventCount++;
    ReleaseSemaphore(&movie->fm_EventLock);

    if (movie->fm_OwnerTask != NULL && movie->fm_EventSignal >= 0) {
        Signal(movie->fm_OwnerTask,
            (1L << (ULONG)movie->fm_EventSignal));
    }

    return 0;
}

LONG
FFEventPoll(struct FFMovie *movie, struct FFEvent *out)
{
    struct Node *n;
    struct FFEventNode *en;

    if (movie == NULL || out == NULL) {
        return -1;
    }

    ObtainSemaphore(&movie->fm_EventLock);
    n = RemHead(&movie->fm_EventQueue);
    if (n == NULL) {
        ReleaseSemaphore(&movie->fm_EventLock);
        return 0;
    }
    en = (struct FFEventNode *)n;
    *out = en->en_Event;
    movie->fm_EventCount--;
    /* Keep this node (and its cloned tags) alive until the next poll. */
    FFEventNodeFree((struct FFEventNode *)movie->fm_LastPolled);
    movie->fm_LastPolled = (APTR)en;
    ReleaseSemaphore(&movie->fm_EventLock);
    return 1;
}
