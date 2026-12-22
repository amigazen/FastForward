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
 * ff_client.c - per-client state for a shared library.
 *
 * fastforward.library is opened by many applications at once. Anything
 * that belongs to "the application" - log threshold, log file handle,
 * last error - therefore lives in an FFClient record keyed by the
 * opening Task, never in FastForwardBase.
 *
 * Engine-spawned Processes (movie player, element tasks, video chain)
 * are registered as *aliases* of the client that caused them to exist,
 * so a trace or error raised on the video Process lands with the
 * application that opened the movie.
 *
 * The list is tiny (one record per opener plus a few aliases) and the
 * critical sections are a handful of instructions, so it is guarded with
 * Forbid()/Permit(). That also lets a caller register an alias in the
 * same Forbid() as CreateNewProc(), before the child can run.
 */

#include <exec/types.h>
#include <exec/memory.h>
#include <proto/exec.h>

#include <libraries/fastforward.h>
#include <fastforward/ff_internal.h>

static struct FFClient *
FFClientFindTaskLocked(struct FastForwardBase *base, struct Task *task)
{
    struct MinNode *n;
    struct FFClient *c;

    for (n = base->fb_Clients.mlh_Head; n->mln_Succ != NULL; n = n->mln_Succ) {
        c = (struct FFClient *)n;
        if (c->fc_Task == task) {
            return (c->fc_Owner != NULL) ? c->fc_Owner : c;
        }
    }
    return NULL;
}

/* LibOpen: create or re-reference the caller's record. */
void
FFClientOpen(struct FastForwardBase *base)
{
    struct Task *me;
    struct FFClient *c;
    struct FFClient *fresh;

    if (base == NULL) {
        return;
    }
    me = FindTask(NULL);
    fresh = (struct FFClient *)AllocMem(sizeof(struct FFClient),
        MEMF_PUBLIC | MEMF_CLEAR);

    Forbid();
    c = FFClientFindTaskLocked(base, me);
    if (c != NULL && c->fc_Task == me) {
        c->fc_OpenCount++;
    } else if (fresh != NULL) {
        fresh->fc_Task = me;
        fresh->fc_OpenCount = 1;
        fresh->fc_LogLevel = FFLOG_ERROR;
        fresh->fc_LastError.ei_StructSize = sizeof(struct FFErrorInfo);
        AddTail((struct List *)&base->fb_Clients, (struct Node *)fresh);
        fresh = NULL;
    }
    Permit();

    if (fresh != NULL) {
        FreeMem(fresh, sizeof(struct FFClient));
    }
}

/* LibClose: drop the caller's reference; free it and its aliases at 0. */
void
FFClientClose(struct FastForwardBase *base)
{
    struct Task *me;
    struct MinNode *n;
    struct MinNode *next;
    struct FFClient *c;
    struct FFClient *mine;

    if (base == NULL) {
        return;
    }
    me = FindTask(NULL);
    mine = NULL;

    Forbid();
    for (n = base->fb_Clients.mlh_Head; n->mln_Succ != NULL; n = n->mln_Succ) {
        c = (struct FFClient *)n;
        if (c->fc_Task == me && c->fc_Owner == NULL) {
            mine = c;
            break;
        }
    }
    if (mine != NULL && --mine->fc_OpenCount == 0) {
        for (n = base->fb_Clients.mlh_Head; n->mln_Succ != NULL; n = next) {
            next = n->mln_Succ;
            c = (struct FFClient *)n;
            if (c == mine || c->fc_Owner == mine) {
                Remove((struct Node *)c);
                FreeMem(c, sizeof(struct FFClient));
            }
        }
    }
    Permit();
}

/*
 * Register child as an alias of owner. Call inside the same Forbid() as
 * the CreateNewProc() that produced child (Forbid nests), so the child
 * can never run unregistered. owner NULL is a no-op.
 */
void
FFClientAddAlias(struct FastForwardBase *base, struct Task *child,
    struct FFClient *owner)
{
    struct FFClient *a;

    if (base == NULL || child == NULL || owner == NULL) {
        return;
    }
    a = (struct FFClient *)AllocMem(sizeof(struct FFClient),
        MEMF_PUBLIC | MEMF_CLEAR);
    if (a == NULL) {
        return;
    }
    a->fc_Task = child;
    a->fc_Owner = owner;
    Forbid();
    AddTail((struct List *)&base->fb_Clients, (struct Node *)a);
    Permit();
}

/* Remove child's alias (call once the child has exited). */
void
FFClientRemoveAlias(struct FastForwardBase *base, struct Task *child)
{
    struct MinNode *n;
    struct FFClient *c;
    struct FFClient *found;

    if (base == NULL || child == NULL) {
        return;
    }
    found = NULL;
    Forbid();
    for (n = base->fb_Clients.mlh_Head; n->mln_Succ != NULL; n = n->mln_Succ) {
        c = (struct FFClient *)n;
        if (c->fc_Task == child && c->fc_Owner != NULL) {
            Remove((struct Node *)c);
            found = c;
            break;
        }
    }
    Permit();
    if (found != NULL) {
        FreeMem(found, sizeof(struct FFClient));
    }
}

/* The calling task's client record (resolving aliases), or NULL. */
struct FFClient *
FFClientCurrent(struct FastForwardBase *base)
{
    struct FFClient *c;

    if (base == NULL) {
        return NULL;
    }
    Forbid();
    c = FFClientFindTaskLocked(base, FindTask(NULL));
    Permit();
    return c;
}

APTR
FFClientLogOutput(struct FastForwardBase *base)
{
    struct FFClient *c;

    c = FFClientCurrent(base);
    return (c != NULL) ? c->fc_LogOutput : NULL;
}

ULONG
FFClientLogLevel(struct FastForwardBase *base)
{
    struct FFClient *c;

    c = FFClientCurrent(base);
    return (c != NULL) ? c->fc_LogLevel : (ULONG)FFLOG_NONE;
}
