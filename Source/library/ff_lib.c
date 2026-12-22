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
 * ff_lib.c - public LVO entry points for fastforward.library.
 *
 * Naming follows AmigaOS conventions: verb-then-object, no FF_ prefix on
 * the verb, library tag rolled into the object name. Tag-list entries
 * carry the A suffix; SAS/C #pragma tagcall in proto/fastforward.h gives
 * apps the ergonomic varargs equivalents (OpenFFMovie(...) -> OpenFFMovieA).
 *
 * The library base is implicit: each entry point receives it in A6 via
 * the ROM-style LVO trap, exactly like exec.library, intuition.library
 * or datatypes.library functions. Apps never pass it explicitly; their
 * SAS/C compiler reads the global FastForwardBase symbol from the call
 * site and the pragma loads it into A6 before dispatching.
 *
 * Each function is a thin shim that hands control to the corresponding
 * internal helper in ff_movie.c / ff_graph.c / ff_clock.c / ff_pipeline.c
 * which take an explicit struct FastForwardBase * (because they are
 * called both from these wrappers AND from each other internally).
 */

#include <exec/types.h>
#include <exec/libraries.h>
#include <exec/memory.h>
#include <proto/exec.h>
#include <proto/dos.h>
#include <proto/utility.h>

#include <libraries/fastforward.h>
#include <fastforward/ff_internal.h>
#include <fastforward/ff_builtin.h>
#include <fastforward/compiler.h>
#include <fastforward/ff_c2p.h>

/* Generated declarations: definitions below must match the .sfd. */
#include "ff_lvo.h"

extern struct Library *UtilityBase;
extern struct DosLibrary *DOSBase;

/* ------------------------------------------------------------------ */
/* Plugin registry                                                     */
/* ------------------------------------------------------------------ */

/*
 * Set once the default plugin directory has been scanned; cleared by
 * UnloadFFPlugins. The library stays resident between applications, so
 * without it every client's LoadFFPlugins(NULL) would LoadSeg and
 * register all the plugins again.
 */
static UBYTE FFDefaultPluginsLoaded = 0;

LONG __ASM__ __SAVE_DS__
LoadFFPlugins(__REG__(a0, CONST_STRPTR dir),
    __REG__(a6, struct FastForwardBase *base))
{
    CONST_STRPTR usedir;

    if (base == NULL) {
        return 0;
    }
    FFRegisterBuiltinPlugins();
    if (dir != NULL) {
        usedir = dir;
    } else {
        if (FFDefaultPluginsLoaded) {
            return (LONG)base->fb_PluginCount;
        }
        FFDefaultPluginsLoaded = 1;
        if (FFLoaderResolveDir(base) == 0 && base->fb_PluginDir != NULL) {
            usedir = base->fb_PluginDir;
        } else {
            usedir = (CONST_STRPTR)FF_PLUGIN_FALLBACK;
        }
    }
    return FFRegistryLoadDir(base, usedir);
}

VOID __ASM__ __SAVE_DS__
UnloadFFPlugins(__REG__(a6, struct FastForwardBase *base))
{
    if (base != NULL) {
        FFRegistryUnloadExternal(base);
        FFDefaultPluginsLoaded = 0;
    }
}

VOID __ASM__ __SAVE_DS__
SetFFLogLevel(__REG__(d0, ULONG level),
    __REG__(a6, struct FastForwardBase *base))
{
    BPTR out;
    struct FFClient *c;

    if (base == NULL) {
        return;
    }

    /*
     * Threshold and output handle are recorded on the *calling task's*
     * client record, never on the shared base: two applications can
     * trace at different levels to their own shells. The Output() BPTR
     * is captured so traces raised on engine-spawned Processes (whose
     * own Output() is NIL:) still reach this application's shell; it is
     * borrowed, never closed. Graphs created afterwards copy both into
     * their FFHost (fh_LogLevel / fh_LogOutput) for their plugins.
     */
    c = FFClientCurrent(base);
    if (c == NULL) {
        return;
    }
    c->fc_LogLevel = level;
    if (DOSBase != NULL) {
        out = Output();
        c->fc_LogOutput = (APTR)out;
    }
    FFLogLevelChanged(base);
}

struct FFPlugin * __ASM__ __SAVE_DS__
FindFFPluginA(__REG__(a0, struct TagItem *tags),
    __REG__(a6, struct FastForwardBase *base))
{
    UWORD kind;
    CONST_STRPTR pname;
    CONST_STRPTR name;
    CONST_STRPTR mime;

    if (base == NULL || tags == NULL) {
        return NULL;
    }

    pname = (CONST_STRPTR)GetTagData(FFE_PluginName, 0UL, tags);
    kind = (UWORD)GetTagData(FFE_Kind, 0UL, tags);
    name = (CONST_STRPTR)GetTagData(FFE_Name, 0UL, tags);
    mime = (CONST_STRPTR)GetTagData(FFE_Mime, 0UL, tags);

    if (pname != NULL) {
        return FFRegistryFindByPluginName(base, pname);
    }
    if (name != NULL) {
        return FFRegistryFindByName(base, name);
    }
    if (mime != NULL && kind != 0) {
        return FFRegistryFindByMime(base, kind, mime);
    }
    if (kind != 0) {
        return FFRegistryFindByKind(base, kind);
    }
    return NULL;
}

/*
 * NextFFPlugin: registry walker. Pass NULL to obtain the first
 * registered plugin, or a previously returned plugin pointer to
 * advance one step. Returns NULL at end-of-list. Apps can also
 * inline-walk via prev->p_Next once they hold any record (it is
 * a public field of struct FFPlugin); the LVO exists to expose
 * the head of the list without leaking the registry's internal
 * dummy-node into the public API.
 */
struct FFPlugin * __ASM__ __SAVE_DS__
NextFFPlugin(__REG__(a0, struct FFPlugin *prev),
    __REG__(a6, struct FastForwardBase *base))
{
    if (base == NULL) {
        return NULL;
    }
    if (prev == NULL) {
        return FFRegistryFirstPlugin(base);
    }
    return prev->p_Next;
}

/* ------------------------------------------------------------------ */
/* Movie                                                                */
/* ------------------------------------------------------------------ */

struct FFMovie * __ASM__ __SAVE_DS__
OpenFFMovieA(__REG__(a0, struct TagItem *tags),
    __REG__(a6, struct FastForwardBase *base))
{
    return FFMovieOpen(base, tags);
}

VOID __ASM__ __SAVE_DS__
CloseFFMovie(__REG__(a0, struct FFMovie *movie),
    __REG__(a6, struct FastForwardBase *base))
{
    FFMovieClose(base, movie);
}

LONG __ASM__ __SAVE_DS__
PlayFFMovie(__REG__(a0, struct FFMovie *movie),
    __REG__(a6, struct FastForwardBase *base))
{
    return FFMoviePlay(base, movie);
}

LONG __ASM__ __SAVE_DS__
PauseFFMovie(__REG__(a0, struct FFMovie *movie),
    __REG__(a6, struct FastForwardBase *base))
{
    return FFMoviePause(base, movie);
}

LONG __ASM__ __SAVE_DS__
StopFFMovie(__REG__(a0, struct FFMovie *movie),
    __REG__(a6, struct FastForwardBase *base))
{
    return FFMovieStop(base, movie);
}

LONG __ASM__ __SAVE_DS__
SeekFFMovie(__REG__(a0, struct FFMovie *movie),
    __REG__(a1, const struct FFTime *time),
    __REG__(d0, ULONG flags),
    __REG__(a6, struct FastForwardBase *base))
{
    return FFMovieSeek(base, movie, time, flags);
}

VOID __ASM__ __SAVE_DS__
GetFFMoviePosition(__REG__(a0, struct FFMovie *movie),
    __REG__(a1, struct FFTime *time),
    __REG__(a6, struct FastForwardBase *base))
{
    FFMovieGetPosition(base, movie, time);
}

VOID __ASM__ __SAVE_DS__
GetFFMovieDuration(__REG__(a0, struct FFMovie *movie),
    __REG__(a1, struct FFTime *time),
    __REG__(a6, struct FastForwardBase *base))
{
    FFMovieGetDuration(base, movie, time);
}

ULONG __ASM__ __SAVE_DS__
GetFFMovieState(__REG__(a0, struct FFMovie *movie),
    __REG__(a6, struct FastForwardBase *base))
{
    return FFMovieGetState(base, movie);
}

ULONG __ASM__ __SAVE_DS__
GetFFMovieSignalMask(__REG__(a0, struct FFMovie *movie),
    __REG__(a6, struct FastForwardBase *base))
{
    return FFMovieGetSignalMask(base, movie);
}

LONG __ASM__ __SAVE_DS__
PollFFMovieEvent(__REG__(a0, struct FFMovie *movie),
    __REG__(a1, struct FFEvent *event),
    __REG__(a6, struct FastForwardBase *base))
{
    return FFMoviePollEvent(base, movie, event);
}

LONG __ASM__ __SAVE_DS__
GetFFMovieAttrsA(__REG__(a0, struct FFMovie *movie),
    __REG__(a1, struct TagItem *tags),
    __REG__(a6, struct FastForwardBase *base))
{
    return FFMovieGetAttrs(base, movie, tags);
}

LONG __ASM__ __SAVE_DS__
SetFFMovieAttrsA(__REG__(a0, struct FFMovie *movie),
    __REG__(a1, struct TagItem *tags),
    __REG__(a6, struct FastForwardBase *base))
{
    return FFMovieSetAttrs(base, movie, tags);
}

ULONG __ASM__ __SAVE_DS__
GetFFTrackCount(__REG__(a0, struct FFMovie *movie),
    __REG__(a6, struct FastForwardBase *base))
{
    return FFMovieGetTrackCount(base, movie);
}

struct FFTrack * __ASM__ __SAVE_DS__
GetFFTrack(__REG__(a0, struct FFMovie *movie),
    __REG__(d0, ULONG index),
    __REG__(a6, struct FastForwardBase *base))
{
    return FFMovieGetTrack(base, movie, index);
}

LONG __ASM__ __SAVE_DS__
GetFFTrackAttrsA(__REG__(a0, struct FFTrack *track),
    __REG__(a1, struct TagItem *tags),
    __REG__(a6, struct FastForwardBase *base))
{
    return FFTrackGetAttrs(base, track, tags);
}

LONG __ASM__ __SAVE_DS__
SetFFTrackAttrsA(__REG__(a0, struct FFTrack *track),
    __REG__(a1, struct TagItem *tags),
    __REG__(a6, struct FastForwardBase *base))
{
    return FFTrackSetAttrs(base, track, tags);
}

/* ------------------------------------------------------------------ */
/* Graph / Element / Pad                                               */
/* ------------------------------------------------------------------ */

struct FFGraph * __ASM__ __SAVE_DS__
CreateFFGraphA(__REG__(a0, struct TagItem *tags),
    __REG__(a6, struct FastForwardBase *base))
{
    return FFGraphCreate(base, tags);
}

VOID __ASM__ __SAVE_DS__
DeleteFFGraph(__REG__(a0, struct FFGraph *graph),
    __REG__(a6, struct FastForwardBase *base))
{
    FFGraphDestroy(base, graph);
}

struct FFElement * __ASM__ __SAVE_DS__
NewFFElementA(__REG__(a0, struct FFGraph *graph),
    __REG__(a1, struct TagItem *tags),
    __REG__(a6, struct FastForwardBase *base))
{
    return FFGraphAddElement(base, graph, tags);
}

VOID __ASM__ __SAVE_DS__
DisposeFFElement(__REG__(a0, struct FFElement *element),
    __REG__(a6, struct FastForwardBase *base))
{
    FFGraphRemoveElement(base, element);
}

struct FFPad * __ASM__ __SAVE_DS__
GetFFElementPad(__REG__(a0, struct FFElement *element),
    __REG__(a1, CONST_STRPTR name),
    __REG__(a6, struct FastForwardBase *base))
{
    (void)base;
    return FFElementGetPad(element, name);
}

LONG __ASM__ __SAVE_DS__
LinkFFPads(__REG__(a0, struct FFPad *src),
    __REG__(a1, struct FFPad *dst),
    __REG__(a6, struct FastForwardBase *base))
{
    return FFPadLink(base, src, dst);
}

LONG __ASM__ __SAVE_DS__
UnlinkFFPad(__REG__(a0, struct FFPad *pad),
    __REG__(a6, struct FastForwardBase *base))
{
    return FFPadUnlink(base, pad);
}

LONG __ASM__ __SAVE_DS__
RunFFGraph(__REG__(a0, struct FFGraph *graph),
    __REG__(a6, struct FastForwardBase *base))
{
    if (graph != NULL && graph->fg_LinearPipe != NULL) {
        graph->fg_LinearPipe->p_Stop = 0;
    }
    return FFGraphRun(base, graph);
}

VOID __ASM__ __SAVE_DS__
StopFFGraph(__REG__(a0, struct FFGraph *graph),
    __REG__(a6, struct FastForwardBase *base))
{
    FFGraphStop(base, graph);
}

LONG __ASM__ __SAVE_DS__
SetFFElementAttrsA(__REG__(a0, struct FFElement *element),
    __REG__(a1, struct TagItem *tags),
    __REG__(a6, struct FastForwardBase *base))
{
    return FFGraphConfigureElement(base, element, tags);
}

struct FFGraph * __ASM__ __SAVE_DS__
BuildFFGraphFromFileA(__REG__(a0, CONST_STRPTR path),
    __REG__(a1, struct TagItem *tags),
    __REG__(a6, struct FastForwardBase *base))
{
    return FFGraphBuildFromFile(base, path, tags);
}

struct FFElement * __ASM__ __SAVE_DS__
NewFFCallbackSinkA(__REG__(a0, struct FFGraph *graph),
    __REG__(a1, struct FFCallbacks *cb),
    __REG__(a2, struct TagItem *tags),
    __REG__(a6, struct FastForwardBase *base))
{
    return FFGraphNewCallbackSink(base, graph, cb, tags);
}

/* ------------------------------------------------------------------ */
/* Clock                                                                */
/* ------------------------------------------------------------------ */

struct FFClock * __ASM__ __SAVE_DS__
CreateFFClockA(__REG__(a0, struct TagItem *tags),
    __REG__(a6, struct FastForwardBase *base))
{
    return FFClockCreate(base, tags);
}

VOID __ASM__ __SAVE_DS__
DeleteFFClock(__REG__(a0, struct FFClock *clock),
    __REG__(a6, struct FastForwardBase *base))
{
    FFClockDestroy(base, clock);
}

VOID __ASM__ __SAVE_DS__
GetFFClockTime(__REG__(a0, struct FFClock *clock),
    __REG__(a1, struct FFTime *time),
    __REG__(a6, struct FastForwardBase *base))
{
    FFClockGetTime(base, clock, time);
}

LONG __ASM__ __SAVE_DS__
SetFFClockTime(__REG__(a0, struct FFClock *clock),
    __REG__(a1, const struct FFTime *time),
    __REG__(a6, struct FastForwardBase *base))
{
    return FFClockSetTime(base, clock, time);
}

LONG __ASM__ __SAVE_DS__
StartFFClock(__REG__(a0, struct FFClock *clock),
    __REG__(a6, struct FastForwardBase *base))
{
    return FFClockStart(base, clock);
}

LONG __ASM__ __SAVE_DS__
StopFFClock(__REG__(a0, struct FFClock *clock),
    __REG__(a6, struct FastForwardBase *base))
{
    return FFClockStop(base, clock);
}

ULONG __ASM__ __SAVE_DS__
WaitFFClock(__REG__(a0, struct FFClock *clock),
    __REG__(a1, const struct FFTime *time),
    __REG__(d0, ULONG sigmask),
    __REG__(a6, struct FastForwardBase *base))
{
    return FFClockWait(base, clock, time, sigmask);
}

VOID __ASM__ __SAVE_DS__
MulDivFFTime(__REG__(a0, struct FFTime *dst),
    __REG__(a1, const struct FFTime *src),
    __REG__(d0, ULONG num),
    __REG__(d1, ULONG den),
    __REG__(a6, struct FastForwardBase *base))
{
    (void)base;
    FFTimeMulDiv(dst, src, num, den);
}

/*
 * One diagnostic line from an application or class, in the engine's
 * format and under the calling task's threshold (SetFFLogLevel). args
 * is a RawDoFmt argument array; LogFF() is the SAS/C varargs form.
 */
VOID __ASM__ __SAVE_DS__
VLogFF(__REG__(d0, ULONG level),
    __REG__(a0, CONST_STRPTR component),
    __REG__(a1, CONST_STRPTR fmt),
    __REG__(a2, APTR args),
    __REG__(a6, struct FastForwardBase *base))
{
    FFLogV(base, level, component, fmt, args);
}

/* ------------------------------------------------------------------ */
/* Probe / preview / introspection / errors                          */
/* ------------------------------------------------------------------ */

struct FFMediaInfo * __ASM__ __SAVE_DS__
ProbeFFMediaA(__REG__(a0, struct TagItem *tags),
    __REG__(a6, struct FastForwardBase *base))
{
    return FFProbeMedia(base, tags);
}

VOID __ASM__ __SAVE_DS__
FreeFFMediaInfo(__REG__(a0, struct FFMediaInfo *info),
    __REG__(a6, struct FastForwardBase *base))
{
    (void)base;
    FFMediaInfoFree(info);
}

LONG __ASM__ __SAVE_DS__
GetFFMediaInfoAttrsA(__REG__(a0, struct FFMediaInfo *info),
    __REG__(a1, struct TagItem *tags),
    __REG__(a6, struct FastForwardBase *base))
{
    (void)base;
    return FFMediaInfoGetAttrs(info, tags);
}

struct FFFrameResult * __ASM__ __SAVE_DS__
DecodeFFThumbnailA(__REG__(a0, struct TagItem *tags),
    __REG__(a6, struct FastForwardBase *base))
{
    return FFDecodeThumbnail(base, tags);
}

VOID __ASM__ __SAVE_DS__
FreeFFFrameResult(__REG__(a0, struct FFFrameResult *frame),
    __REG__(a6, struct FastForwardBase *base))
{
    (void)base;
    FFFrameResultFree(frame);
}

LONG __ASM__ __SAVE_DS__
GetFFElementAttrsA(__REG__(a0, struct FFElement *element),
    __REG__(a1, struct TagItem *tags),
    __REG__(a6, struct FastForwardBase *base))
{
    return FFElementGetAttrs(base, element, tags);
}

LONG __ASM__ __SAVE_DS__
GetFFPadAttrsA(__REG__(a0, struct FFPad *pad),
    __REG__(a1, struct TagItem *tags),
    __REG__(a6, struct FastForwardBase *base))
{
    return FFPadGetAttrs(base, pad, tags);
}

LONG __ASM__ __SAVE_DS__
GetFFLastError(__REG__(a0, struct FFErrorInfo *info),
    __REG__(a6, struct FastForwardBase *base))
{
    return FFGetLastErrorInfo(base, info);
}

LONG __ASM__ __SAVE_DS__
CancelFFMovie(__REG__(a0, struct FFMovie *movie),
    __REG__(a6, struct FastForwardBase *base))
{
    return FFMovieCancel(base, movie);
}

/* ------------------------------------------------------------------ */
/* Chunky-to-planar helper                                              */
/* ------------------------------------------------------------------ */

struct FFC2PContext * __ASM__ __SAVE_DS__
CreateFFC2PA(__REG__(a0, struct TagItem *tags),
    __REG__(a6, struct FastForwardBase *base))
{
    return FFC2PCreate(base, tags);
}

LONG __ASM__ __SAVE_DS__
RenderFFC2P(__REG__(a0, struct FFC2PContext *ctx),
    __REG__(a1, struct FFC2PRequest *req),
    __REG__(a6, struct FastForwardBase *base))
{
    (void)base;
    return FFC2PRender(ctx, req);
}

VOID __ASM__ __SAVE_DS__
DeleteFFC2P(__REG__(a0, struct FFC2PContext *ctx),
    __REG__(a6, struct FastForwardBase *base))
{
    FFC2PDispose(base, ctx);
}
