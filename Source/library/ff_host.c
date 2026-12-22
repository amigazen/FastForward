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
 * ff_host.c - host services vtable for plugins.
 *
 * Allocation routes through Exec MEMF_ANY; logging goes through ff_log.c;
 * library open/close trampolines through Exec, allowing plugins to depend on tier-3
 * engines (mpega.library, liba52, faad2, etc.). v1 adds clock query,
 * event posting, and pooled buffer allocation hooks.
 */

#include <exec/types.h>
#include <exec/execbase.h>
#include <exec/memory.h>
#include <proto/exec.h>
#include <proto/dos.h>

#include <libraries/ffplugin.h>
#include <fastforward/ff_internal.h>
#include <fastforward/ff_c2p.h>
#include <fastforward/ff_video_convert.h>
#include <fastforward/ff_ham_enc.h>

extern struct ExecBase   *SysBase;
extern struct DosLibrary *DOSBase;

/*
 * FFHost callbacks are plain C function pointers, but they are often
 * called from LoadSeg() plugins compiled DATA=FARONLY. Such plugins
 * may enter with their own A4, not fastforward.library's small-data
 * base. Mark the host thunks __SAVE_DS__ so callbacks that touch
 * library globals, DOSBase, or engine helpers run with the same data
 * segment setup as public LVO entry points.
 */
#define FF_HOST_ENTRY FF_ABI __SAVE_DS__

static APTR FF_HOST_ENTRY FFHostAlloc(ULONG size, ULONG flags);
static void FF_HOST_ENTRY FFHostFree(APTR ptr, ULONG size);
static void FF_HOST_ENTRY FFHostLog(struct FFHost *host, ULONG level,
    CONST_STRPTR fmt, APTR args);
static void FF_HOST_ENTRY FFHostLogV(struct FFHost *host, ULONG level,
    CONST_STRPTR component, CONST_STRPTR fmt, APTR args);
static APTR FF_HOST_ENTRY FFHostOpenLibrary(CONST_STRPTR name, ULONG version);
static void FF_HOST_ENTRY FFHostCloseLibrary(APTR lib);
static void FF_HOST_ENTRY FFHostGetTime(struct FFClock *clock,
    struct FFTime *out);
static void FF_HOST_ENTRY FFHostMulDivTime(struct FFTime *dst,
    const struct FFTime *src, ULONG num, ULONG den);
static LONG FF_HOST_ENTRY FFHostPostEvent(struct FFHost *host, APTR element,
    struct FFEvent *event);
static APTR FF_HOST_ENTRY FFHostAllocBuffer(struct FFHost *host, ULONG size,
    ULONG flags);
static void FF_HOST_ENTRY FFHostFreeBuffer(struct FFHost *host, APTR buffer);
static APTR FF_HOST_ENTRY FFHostAllocBufferClass(struct FFHost *host, ULONG size,
    UBYTE memclass);
static void FF_HOST_ENTRY FFHostRetainBuffer(struct FFBuffer *buf);
static void FF_HOST_ENTRY FFHostReleaseBuffer(struct FFHost *host,
    struct FFBuffer *buf);
static APTR FF_HOST_ENTRY FFHostC2PCreate(struct FFHost *host,
    struct TagItem *tags);
static LONG FF_HOST_ENTRY FFHostC2PRender(struct FFHost *host, APTR ctx,
    struct FFC2PRequest *req);
static void FF_HOST_ENTRY FFHostC2PDispose(struct FFHost *host, APTR ctx);
static LONG FF_HOST_ENTRY FFHostSetClockTime(struct FFHost *host,
    struct FFClock *clock, const struct FFTime *time);
static void FF_HOST_ENTRY FFHostBumpDropped(struct FFHost *host, ULONG count);
static void FF_HOST_ENTRY FFHostNotifyVideoPresented(struct FFHost *host,
    APTR element, const struct FFTime *timestamp);
static void FF_HOST_ENTRY FFHostLogLock(struct FFHost *host);
static void FF_HOST_ENTRY FFHostLogUnlock(struct FFHost *host);
static APTR FF_HOST_ENTRY FFHostQuantCreate(struct FFHost *host,
    struct TagItem *tags);
static void FF_HOST_ENTRY FFHostQuantDispose(struct FFHost *host, APTR ctx);
static void FF_HOST_ENTRY FFHostQuantRgb(struct FFHost *host, APTR ctx,
    UBYTE r, UBYTE g, UBYTE b, UBYTE *out_pen);
static void FF_HOST_ENTRY FFHostQuantFrame(struct FFHost *host, APTR ctx,
    const UBYTE *rgb24, UWORD w, UWORD h, UBYTE *chunky_out);
static APTR FF_HOST_ENTRY FFHostPalRemapCreate(struct FFHost *host,
    struct TagItem *tags);
static void FF_HOST_ENTRY FFHostPalRemapDispose(struct FFHost *host, APTR ctx);
static LONG FF_HOST_ENTRY FFHostPalRemapBuild(struct FFHost *host, APTR ctx,
    const UBYTE *rgb888, ULONG count, APTR colormap);
static void FF_HOST_ENTRY FFHostPalRemapFrame(struct FFHost *host, APTR ctx,
    const UBYTE *chunky_in, ULONG pixels, UBYTE *chunky_out);
static APTR FF_HOST_ENTRY FFHostHamEncCreate(struct FFHost *host,
    struct TagItem *tags);
static void FF_HOST_ENTRY FFHostHamEncDispose(struct FFHost *host, APTR ctx);
static LONG FF_HOST_ENTRY FFHostHamEncodeRgb24(struct FFHost *host, APTR ctx,
    const UBYTE *rgb24, UWORD w, UWORD h, const UBYTE *palette_rgb,
    ULONG pal_count, UBYTE depth, UBYTE *ham_out);

void
FFHostInit(struct FastForwardBase *base)
{
    if (base == NULL) {
        return;
    }

    base->fb_Host.fh_Version = FFHOST_VERSION;
    base->fb_Host.fh_Size = (UWORD)sizeof(struct FFHost);
    base->fb_Host.fh_Engine = (APTR)base;
    base->fb_Host.fh_Context = NULL;
    base->fb_Host.fh_LogOutput = NULL;
    base->fb_Host.fh_LogLevel = FFLOG_NONE;
    base->fb_Host.fh_SysBase = (void *)SysBase;
    base->fb_Host.fh_DOSBase = (void *)DOSBase;
    base->fb_Host.fh_Alloc = FFHostAlloc;
    base->fb_Host.fh_Free = FFHostFree;
    base->fb_Host.fh_Log = FFHostLog;
    base->fb_Host.fh_OpenLibrary = FFHostOpenLibrary;
    base->fb_Host.fh_CloseLibrary = FFHostCloseLibrary;
    base->fb_Host.fh_GetTime = FFHostGetTime;
    base->fb_Host.fh_MulDivTime = FFHostMulDivTime;
    base->fb_Host.fh_PostEvent = FFHostPostEvent;
    base->fb_Host.fh_AllocBuffer = FFHostAllocBuffer;
    base->fb_Host.fh_FreeBuffer = FFHostFreeBuffer;
    base->fb_Host.fh_AllocBufferClass = FFHostAllocBufferClass;
    base->fb_Host.fh_RetainBuffer = FFHostRetainBuffer;
    base->fb_Host.fh_ReleaseBuffer = FFHostReleaseBuffer;
    base->fb_Host.fh_C2PCreate = FFHostC2PCreate;
    base->fb_Host.fh_C2PRender = FFHostC2PRender;
    base->fb_Host.fh_C2PDispose = FFHostC2PDispose;
    base->fb_Host.fh_SetClockTime = FFHostSetClockTime;
    base->fb_Host.fh_BumpDropped = FFHostBumpDropped;
    base->fb_Host.fh_NotifyVideoPresented = FFHostNotifyVideoPresented;
    base->fb_Host.fh_LogLock = FFHostLogLock;
    base->fb_Host.fh_LogUnlock = FFHostLogUnlock;
    base->fb_Host.fh_QuantCreate = FFHostQuantCreate;
    base->fb_Host.fh_QuantDispose = FFHostQuantDispose;
    base->fb_Host.fh_QuantRgb = FFHostQuantRgb;
    base->fb_Host.fh_QuantFrame = FFHostQuantFrame;
    base->fb_Host.fh_PalRemapCreate = FFHostPalRemapCreate;
    base->fb_Host.fh_PalRemapDispose = FFHostPalRemapDispose;
    base->fb_Host.fh_PalRemapBuild = FFHostPalRemapBuild;
    base->fb_Host.fh_PalRemapFrame = FFHostPalRemapFrame;
    base->fb_Host.fh_HamEncCreate = FFHostHamEncCreate;
    base->fb_Host.fh_HamEncDispose = FFHostHamEncDispose;
    base->fb_Host.fh_HamEncodeRgb24 = FFHostHamEncodeRgb24;
    base->fb_Host.fh_LogV = FFHostLogV;
}

/*
 * Give a graph its own host: a copy of the engine-wide vtable tagged
 * with the graph (fh_Context) and with the *creating client's* log
 * target. Plugins opened into the graph receive this copy, so their
 * diagnostics, dropped-frame counts and events are scoped to it.
 */
void
FFHostInitGraph(struct FastForwardBase *base, struct FFHost *dst,
    struct FFGraph *graph)
{
    struct FFClient *c;

    if (base == NULL || dst == NULL) {
        return;
    }
    *dst = base->fb_Host;
    dst->fh_Context = (APTR)graph;
    c = FFClientCurrent(base);
    dst->fh_LogOutput = NULL;
    dst->fh_LogLevel = FFLOG_NONE;
    if (c != NULL && c->fc_LogOutput != NULL) {
        dst->fh_LogOutput = c->fc_LogOutput;
        dst->fh_LogLevel = c->fc_LogLevel;
    }
}

/* Owning movie of the graph a host copy belongs to, or NULL. */
static struct FFMovie *
FFHostMovieOf(struct FFHost *host)
{
    struct FastForwardBase *base;
    struct FFGraph *g;
    struct Node *n;
    struct FFMovie *m;

    if (host == NULL || host->fh_Context == NULL) {
        return NULL;
    }
    base = (struct FastForwardBase *)host->fh_Engine;
    g = (struct FFGraph *)host->fh_Context;
    if (base == NULL) {
        return NULL;
    }
    for (n = base->fb_Movies.lh_Head; n->ln_Succ != NULL; n = n->ln_Succ) {
        m = (struct FFMovie *)n;
        if (m->fm_Graph == g) {
            return m;
        }
    }
    return NULL;
}

static APTR FF_HOST_ENTRY
FFHostAlloc(ULONG size, ULONG flags)
{
    return (APTR)AllocMem(size, flags);
}

static void FF_HOST_ENTRY
FFHostFree(APTR ptr, ULONG size)
{
    if (ptr != NULL) {
        FreeMem(ptr, size);
    }
}

/*
 * fh_Log (v1, no component) and fh_LogV (v2): one line each through the
 * shared writer in ff_log.c, to this host's target - the graph's
 * creating client for a per-graph host, the calling task's client for
 * the engine-wide one.
 */
static void FF_HOST_ENTRY
FFHostLog(struct FFHost *host, ULONG level, CONST_STRPTR fmt, APTR args)
{
    FFLogHostV(host, level, NULL, fmt, args);
}

static void FF_HOST_ENTRY
FFHostLogV(struct FFHost *host, ULONG level, CONST_STRPTR component,
    CONST_STRPTR fmt, APTR args)
{
    FFLogHostV(host, level, component, fmt, args);
}

static APTR FF_HOST_ENTRY
FFHostOpenLibrary(CONST_STRPTR name, ULONG version)
{
    return (APTR)OpenLibrary((STRPTR)name, version);
}

static void FF_HOST_ENTRY
FFHostCloseLibrary(APTR lib)
{
    if (lib != NULL) {
        CloseLibrary((struct Library *)lib);
    }
}

static void FF_HOST_ENTRY
FFHostGetTime(struct FFClock *clock, struct FFTime *out)
{
    if (out == NULL) {
        return;
    }
    if (clock == NULL || clock->fc_Base == NULL) {
        FFTIME_SET_ZERO(out);
        return;
    }
    FFClockGetTime(clock->fc_Base, clock, out);
}

static void FF_HOST_ENTRY
FFHostMulDivTime(struct FFTime *dst, const struct FFTime *src, ULONG num,
    ULONG den)
{
    FFTimeMulDiv(dst, src, num, den);
}

static LONG FF_HOST_ENTRY
FFHostPostEvent(struct FFHost *host, APTR element, struct FFEvent *event)
{
    struct FFMovie *m;

    (void)element;
    if (event == NULL) {
        return -1;
    }
    m = FFHostMovieOf(host);
    if (m == NULL) {
        return 0;
    }
    return FFEventPost(m, event->fe_Kind, &event->fe_Time, event->fe_Tags);
}

static APTR FF_HOST_ENTRY
FFHostAllocBuffer(struct FFHost *host, ULONG size, ULONG flags)
{
    (void)flags;
    return (APTR)FFBufferAlloc(host, size);
}

static void FF_HOST_ENTRY
FFHostFreeBuffer(struct FFHost *host, APTR buffer)
{
    FFBufferFree(host, (struct FFBuffer *)buffer);
}

static APTR FF_HOST_ENTRY
FFHostAllocBufferClass(struct FFHost *host, ULONG size, UBYTE memclass)
{
    return (APTR)FFBufferAllocClass(host, size, memclass);
}

static void FF_HOST_ENTRY
FFHostRetainBuffer(struct FFBuffer *buf)
{
    FFBufferRetain(buf);
}

static void FF_HOST_ENTRY
FFHostReleaseBuffer(struct FFHost *host, struct FFBuffer *buf)
{
    FFBufferRelease(host, buf);
}

static APTR FF_HOST_ENTRY
FFHostC2PCreate(struct FFHost *host, struct TagItem *tags)
{
    struct FastForwardBase *base;
    APTR result;

    if (host == NULL) {
        return NULL;
    }
    base = (struct FastForwardBase *)host->fh_Engine;
    result = (APTR)FFC2PCreate(base, tags);
    FF_TRACE((base, "host", "C2PCreate host=%lx ctx=%lx",
        (ULONG)host, (ULONG)result));
    return result;
}

static LONG FF_HOST_ENTRY
FFHostC2PRender(struct FFHost *host, APTR ctx, struct FFC2PRequest *req)
{
    (void)host;
    return FFC2PRender((struct FFC2PContext *)ctx, req);
}

static void FF_HOST_ENTRY
FFHostC2PDispose(struct FFHost *host, APTR ctx)
{
    struct FastForwardBase *base;

    if (host == NULL) {
        return;
    }
    base = (struct FastForwardBase *)host->fh_Engine;
    FFC2PDispose(base, (struct FFC2PContext *)ctx);
}

static LONG FF_HOST_ENTRY
FFHostSetClockTime(struct FFHost *host, struct FFClock *clock,
    const struct FFTime *time)
{
    struct FastForwardBase *base;

    if (host == NULL || clock == NULL || time == NULL) {
        return -1;
    }
    base = (struct FastForwardBase *)host->fh_Engine;
    if (base == NULL) {
        return -1;
    }
    return FFClockSetTime(base, clock, time);
}

static void FF_HOST_ENTRY
FFHostBumpDropped(struct FFHost *host, ULONG count)
{
    struct FFMovie *m;

    if (count == 0) {
        return;
    }
    m = FFHostMovieOf(host);
    if (m != NULL) {
        m->fm_DroppedFrames += count;
    }
}

static void FF_HOST_ENTRY
FFHostNotifyVideoPresented(struct FFHost *host, APTR element,
    const struct FFTime *timestamp)
{
    struct FFElement *e;
    struct FFMovie *m;

    if (element != NULL && timestamp != NULL) {
        e = (struct FFElement *)element;
        FFTIME_COPY(&e->fe_LastTimestamp, timestamp);
    }
    m = FFHostMovieOf(host);
    if (m != NULL) {
        m->fm_VideoFrames++;
    }
}

/*
 * fh_LogLock / fh_LogUnlock - serialise plugin diagnostics. Kept for
 * plugins built against FFHOST_VERSION 1 that write to fh_LogOutput
 * themselves; fh_LogV needs neither (it writes whole lines under the
 * same lock).
 *
 * Plugins running inside CreateNewProc()-spawned Processes share
 * fh_LogOutput (the parent task's Output() handle). DOS file
 * handles are buffered, so concurrent FPrintf+Flush pairs would
 * race on the handle's private buffer. These two thunks wrap the
 * engine's fb_LogLock so a plugin can emit either one atomic line
 *
 *     host->fh_LogLock(host);
 *     FPrintf(out, "..."); Flush(out);
 *     host->fh_LogUnlock(host);
 *
 * or a multi-line burst between a single Lock/Unlock pair without
 * touching engine internals directly. The semaphore is recursive
 * (Exec ObtainSemaphore), so re-entering on the same task is safe.
 */
static void FF_HOST_ENTRY
FFHostLogLock(struct FFHost *host)
{
    struct FastForwardBase *base;

    if (host == NULL) {
        return;
    }
    base = (struct FastForwardBase *)host->fh_Engine;
    if (base == NULL) {
        return;
    }
    ObtainSemaphore(&base->fb_LogLock);
}

static void FF_HOST_ENTRY
FFHostLogUnlock(struct FFHost *host)
{
    struct FastForwardBase *base;

    if (host == NULL) {
        return;
    }
    base = (struct FastForwardBase *)host->fh_Engine;
    if (base == NULL) {
        return;
    }
    ReleaseSemaphore(&base->fb_LogLock);
}

static APTR FF_HOST_ENTRY
FFHostQuantCreate(struct FFHost *host, struct TagItem *tags)
{
    (void)host;
    return FFQuantCreate(tags);
}

static void FF_HOST_ENTRY
FFHostQuantDispose(struct FFHost *host, APTR ctx)
{
    (void)host;
    FFQuantDispose(ctx);
}

static void FF_HOST_ENTRY
FFHostQuantRgb(struct FFHost *host, APTR ctx, UBYTE r, UBYTE g, UBYTE b,
    UBYTE *out_pen)
{
    (void)host;
    FFQuantRgb(ctx, r, g, b, out_pen);
}

static void FF_HOST_ENTRY
FFHostQuantFrame(struct FFHost *host, APTR ctx, const UBYTE *rgb24,
    UWORD w, UWORD h, UBYTE *chunky_out)
{
    (void)host;
    FFQuantFrame(ctx, rgb24, w, h, chunky_out);
}

static APTR FF_HOST_ENTRY
FFHostPalRemapCreate(struct FFHost *host, struct TagItem *tags)
{
    (void)host;
    return FFPalRemapCreate(tags);
}

static void FF_HOST_ENTRY
FFHostPalRemapDispose(struct FFHost *host, APTR ctx)
{
    (void)host;
    FFPalRemapDispose(ctx);
}

static LONG FF_HOST_ENTRY
FFHostPalRemapBuild(struct FFHost *host, APTR ctx, const UBYTE *rgb888,
    ULONG count, APTR colormap)
{
    (void)host;
    return FFPalRemapBuild(ctx, rgb888, count, colormap);
}

static void FF_HOST_ENTRY
FFHostPalRemapFrame(struct FFHost *host, APTR ctx,
    const UBYTE *chunky_in, ULONG pixels, UBYTE *chunky_out)
{
    (void)host;
    FFPalRemapFrame(ctx, chunky_in, pixels, chunky_out);
}

static APTR FF_HOST_ENTRY
FFHostHamEncCreate(struct FFHost *host, struct TagItem *tags)
{
    (void)host;
    (void)tags;
    return FFHamEncCreate();
}

static void FF_HOST_ENTRY
FFHostHamEncDispose(struct FFHost *host, APTR ctx)
{
    (void)host;
    FFHamEncDispose(ctx);
}

static LONG FF_HOST_ENTRY
FFHostHamEncodeRgb24(struct FFHost *host, APTR ctx, const UBYTE *rgb24,
    UWORD w, UWORD h, const UBYTE *palette_rgb, ULONG pal_count,
    UBYTE depth, UBYTE *ham_out)
{
    (void)host;
    return FFHamEncodeRgb24(ctx, rgb24, w, h, palette_rgb, pal_count,
        depth, ham_out);
}
