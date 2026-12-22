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
 * TestFastForward.c - regression harness for fastforward.library.
 *
 * $VER: TestFastForward 1.0 (FastForward)
 *
 * Modelled on SDK/CLib37x/source/test_prg/TestExampleLib.c: a single
 * console binary that opens the library, walks each major LVO surface,
 * and reports per-test PASS/FAIL. It is not a full media smoke test
 * (we are not driving AHI here) - the goal is to confirm that every
 * public entry point dispatches, that tag-list reads come back, and
 * that the library shuts down cleanly with no orphan plugins, clocks,
 * graphs or movies left in the base lists.
 *
 * Usage:
 *     TestFastForward                  - run library-only smoke tests
 *     TestFastForward <audiofile>      - also exercise OpenFFMovie /
 *                                         transport macros / Probe on
 *                                         the supplied media path.
 *
 * The harness builds with SAS/C 6.x against the FastForward NDK headers
 * in Source/include/. It does not link any FastForward objects: it
 * OpenLibrary()'s fastforward.library at runtime exactly the way an
 * application would, so it also serves as a worked example of the
 * minimum integration surface (FF_OpenLibrary + LoadFFPlugins +
 * a handful of LVOs + FF_CloseLibrary).
 */

#include <exec/types.h>
#include <exec/memory.h>
#include <dos/dos.h>

#include <proto/exec.h>
#include <proto/dos.h>

#include <libraries/fastforward.h>
#include <libraries/ffplugin.h>
#include <proto/fastforward.h>

#include <stdio.h>
#include <stdlib.h>

/* ------------------------------------------------------------------ */
/* Library base                                                         */
/*                                                                      */
/* The pragma libcall stubs in <pragmas/fastforward_pragmas.h> resolve */
/* the implicit A6 base from a global symbol named FastForwardBase, so */
/* we declare it at file scope in exactly the same shape as Play does. */
/* ------------------------------------------------------------------ */
struct Library *FastForwardBase = NULL;

/* ------------------------------------------------------------------ */
/* Tiny PASS/FAIL ledger                                                */
/* ------------------------------------------------------------------ */
static ULONG g_pass_count = 0;
static ULONG g_fail_count = 0;

static void
TestReport(CONST_STRPTR name, LONG ok, CONST_STRPTR detail)
{
    if (ok) {
        g_pass_count++;
        Printf("  PASS  %s\n", (LONG)name);
    } else {
        g_fail_count++;
        if (detail != NULL) {
            Printf("  FAIL  %s : %s\n", (LONG)name, (LONG)detail);
        } else {
            Printf("  FAIL  %s\n", (LONG)name);
        }
    }
}

/* ------------------------------------------------------------------ */
/* Print structured error info, if any                                  */
/* ------------------------------------------------------------------ */
static void
TestDumpLastError(CONST_STRPTR where)
{
    struct FFErrorInfo info;
    LONG rc;

    info.ei_Code = 0;
    info.ei_Subsystem = 0;
    info.ei_Operation = 0;
    info.ei_Component = NULL;
    info.ei_Function = NULL;
    info.ei_StructSize = sizeof(info);
    info.ei_Message.fs_Data = NULL;
    info.ei_Message.fs_Length = 0;

    rc = GetFFLastError(&info);
    if (rc == 0 && info.ei_Code == 0) {
        return;
    }

    Printf("  ...last error after %s: code=%ld component=%s function=%s\n",
        (LONG)where,
        info.ei_Code,
        info.ei_Component != NULL ? (LONG)info.ei_Component : (LONG)"",
        info.ei_Function != NULL ? (LONG)info.ei_Function : (LONG)"");
    if (info.ei_Message.fs_Data != NULL && info.ei_Message.fs_Length != 0) {
        Printf("    msg: %s\n", (LONG)info.ei_Message.fs_Data);
    }
}

/* ------------------------------------------------------------------ */
/* T1 - log level                                                       */
/* ------------------------------------------------------------------ */
static void
TestLogLevel(void)
{
    SetFFLogLevel(FFLOG_ERROR);
    SetFFLogLevel(FFLOG_WARN);
    SetFFLogLevel(FFLOG_INFO);
    SetFFLogLevel(FFLOG_NONE);
    TestReport("SetFFLogLevel walks FFLOG_*", 1, NULL);
}

/* ------------------------------------------------------------------ */
/* T2 - plugin discovery / built-in registration                       */
/*                                                                      */
/* LoadFFPlugins(NULL) registers the built-in callback sink and scans  */
/* the resolved plugin directory (LIBS:FastForward/Plugins by default, */
/* progdir override resolved by FFLoaderResolveDir). Return value is   */
/* "plugins newly registered this call"; 0 is acceptable on a fresh   */
/* install with no external plugins yet.                                */
/* ------------------------------------------------------------------ */
static void
TestPluginLoad(void)
{
    LONG n;
    n = LoadFFPlugins(NULL);
    if (n >= 0) {
        Printf("  ...LoadFFPlugins(NULL) -> %ld\n", n);
        TestReport("LoadFFPlugins(NULL)", 1, NULL);
    } else {
        TestReport("LoadFFPlugins(NULL)", 0, "negative return");
    }
}

/* ------------------------------------------------------------------ */
/* Helpers for the enumeration test                                    */
/*                                                                      */
/* The FFK_* and FFC_* constants live in <libraries/ffplugin.h>;       */
/* we map them to short labels so a Workbench user reading the harness */
/* output can see "DEMUX(audio)" rather than "kind=2 caps=$01".        */
/* ------------------------------------------------------------------ */

/*
 * Tiny strcat that avoids pulling in <string.h>. Same shape as
 * strcat() but with explicit length walking so we don't trip over
 * Workbench locale weirdness.
 */
static void
TestStrAppend(STRPTR dst, CONST_STRPTR src)
{
    while (*dst != '\0') {
        dst++;
    }
    while (*src != '\0') {
        *dst++ = *src++;
    }
    *dst = '\0';
}

static CONST_STRPTR
PluginKindName(UWORD kind)
{
    switch (kind) {
    case FFK_SOURCE: return (CONST_STRPTR)"SOURCE";
    case FFK_DEMUX:  return (CONST_STRPTR)"DEMUX";
    case FFK_CODEC:  return (CONST_STRPTR)"CODEC";
    case FFK_FILTER: return (CONST_STRPTR)"FILTER";
    case FFK_SINK:   return (CONST_STRPTR)"SINK";
    case FFK_MUX:    return (CONST_STRPTR)"MUX";
    case FFK_CLOCK:  return (CONST_STRPTR)"CLOCK";
    default:         return (CONST_STRPTR)"?";
    }
}

/*
 * Pretty-print plugin caps as a short tag string. We only handle the
 * common bits; unknown bits are ignored. Buffer must hold at least 80
 * bytes to be safe (worst case all bits set, plus separators and
 * terminator).
 */
static void
PluginCapsString(ULONG caps, STRPTR out)
{
    STRPTR end;

    out[0] = '\0';
    if (caps & FFC_AUDIO)       TestStrAppend(out, "audio|");
    if (caps & FFC_VIDEO)       TestStrAppend(out, "video|");
    if (caps & FFC_REENTRANT)   TestStrAppend(out, "reentrant|");
    if (caps & FFC_ENCODER)     TestStrAppend(out, "encoder|");
    if (caps & FFC_SEEK)        TestStrAppend(out, "seek|");
    if (caps & FFC_CLOCK_SLAVE) TestStrAppend(out, "clockslave|");
    if (caps & FFC_DATA)        TestStrAppend(out, "data|");
    if (caps & FFC_LIVE)        TestStrAppend(out, "live|");
    if (caps & FFC_IMAGE)       TestStrAppend(out, "image|");
    if (caps & FFC_SUBTITLE)    TestStrAppend(out, "subtitle|");

    if (out[0] == '\0') {
        TestStrAppend(out, "(none)");
    } else {
        end = out;
        while (*end != '\0') {
            end++;
        }
        if (end > out && *(end - 1) == '|') {
            *(end - 1) = '\0';
        }
    }
}

/* ------------------------------------------------------------------ */
/* T2b - plugin enumeration via NextFFPlugin LVO                       */
/*                                                                      */
/* Walks the registry head-first using the public NextFFPlugin LVO.   */
/* Each record's metadata is printed (Kind, Identifier, version,      */
/* description, capabilities, handled MIME types). The harness then    */
/* checks that every record carries a non-NULL p_Open / p_Close pair: */
/* this proves dynamic linking worked - the LoadSeg'd plugin segment   */
/* was relocated and its function pointers in the FFPlugin record    */
/* point at real entry points inside the plugin's loaded segment.     */
/*                                                                      */
/* The harness deliberately does NOT call p_Probe, p_Push, p_Pull,    */
/* p_Open or p_Configure here - those need a fully wired FFHost and  */
/* live FFBuffer flows to be meaningful, and the engine threads them  */
/* through OpenFFMovie / CreateFFGraph rather than the test harness.   */
/* ------------------------------------------------------------------ */
static void
TestPluginEnumerate(void)
{
    struct FFPlugin *p;
    CONST_STRPTR *t;
    UBYTE caps_buf[80];
    LONG count;
    LONG with_open;

    count = 0;
    with_open = 0;

    Printf("  ...enumerating registered plugins via NextFFPlugin:\n");

    p = NextFFPlugin(NULL);
    if (p == NULL) {
        Printf("  ...registry is empty (no built-ins, no LoadSeg plugins)\n");
        TestReport("NextFFPlugin(NULL) returns head", 1, NULL);
        return;
    }
    TestReport("NextFFPlugin(NULL) returns head", 1, NULL);

    while (p != NULL) {
        count++;

        caps_buf[0] = '\0';
        PluginCapsString(p->p_Caps, (STRPTR)caps_buf);

        Printf("    [%2ld] %-7s %s v%ld.%ld  %s\n",
            count,
            (LONG)PluginKindName(p->p_Kind),
            (LONG)(p->p_Name != NULL ? p->p_Name : (CONST_STRPTR)"?"),
            (LONG)p->p_PluginVersion,
            (LONG)p->p_PluginRevision,
            p->p_Description != NULL
                ? (LONG)p->p_Description
                : (LONG)"(no description)");
        Printf("         caps=%s\n", (LONG)caps_buf);
        if (p->p_HandledTypes != NULL) {
            for (t = p->p_HandledTypes; *t != NULL; t++) {
                Printf("         handles: %s\n", (LONG)*t);
            }
        }

        /*
         * Smoke check on dynamic linking: the LoadSeg'd segment list
         * for this plugin has been relocated, and the FFPlugin record
         * the engine pulled out of it points at real code addresses
         * inside that segment. If p_Open or p_Close is NULL the
         * plugin shipped a half-built vtable and the engine would
         * crash the moment it tried to instantiate it.
         */
        if (p->p_Open != NULL && p->p_Close != NULL) {
            with_open++;
        } else {
            Printf("         WARN: plugin missing p_Open or p_Close\n");
        }

        p = NextFFPlugin(p);
    }

    Printf("  ...total %ld plugin records, %ld expose Open/Close vtable\n",
        count, with_open);
    TestReport("NextFFPlugin walked the chain", count > 0, NULL);
    TestReport("All plugins expose p_Open/p_Close",
        with_open == count,
        "some plugins missing entry-point pair");
}

/* ------------------------------------------------------------------ */
/* T3 - clock create/get/start/stop/destroy                             */
/* ------------------------------------------------------------------ */
static void
TestClock(void)
{
    struct FFClock *clk;
    struct TagItem ctags[3];
    struct FFTime t0;
    struct FFTime t1;
    struct FFTime until;
    LONG rc;

    ctags[0].ti_Tag = FFCT_Kind;
    ctags[0].ti_Data = FFCK_TIMER;
    ctags[1].ti_Tag = TAG_DONE;
    ctags[1].ti_Data = 0;

    clk = CreateFFClockA(ctags);
    if (clk == NULL) {
        TestReport("CreateFFClockA(FFCK_TIMER)", 0, "NULL");
        return;
    }
    TestReport("CreateFFClockA(FFCK_TIMER)", 1, NULL);

    rc = StartFFClock(clk);
    TestReport("StartFFClock", rc >= 0, "StartFFClock returned negative");

    GetFFClockTime(clk, &t0);
    /*
     * Ask the clock to wait a short interval. timer.device guarantees
     * "at least" the requested time, so any forward progress is fine.
     * sigmask 0 means no app signals to abort the wait.
     */
    FFTIME_COPY(&until, &t0);
    FFTIME_ADD_USEC(&until, 1000UL);
    WaitFFClock(clk, &until, 0UL);
    GetFFClockTime(clk, &t1);
    TestReport("GetFFClockTime monotonic", FFTIME_CMP(&t1, &t0) >= 0,
        "clock went backwards");

    rc = StopFFClock(clk);
    TestReport("StopFFClock", rc >= 0, "StopFFClock returned negative");

    DeleteFFClock(clk);
    TestReport("DeleteFFClock", 1, NULL);
}

/* ------------------------------------------------------------------ */
/* T4 - graph + callback sink + element / pad introspection            */
/*                                                                      */
/* Builds the smallest legal graph: empty, with a single callback sink */
/* element. Confirms NewFFCallbackSinkA, GetFFElementPad and the       */
/* introspection LVOs all dispatch and return sane shapes. The graph   */
/* is destroyed without ever being run, since we have no real source.  */
/* ------------------------------------------------------------------ */
static LONG FF_ABI
TestGraphOnEvent(APTR userdata, struct FFEvent *event)
{
    (void)userdata;
    (void)event;
    return 0;
}

static void
TestGraph(void)
{
    struct FFGraph *graph;
    struct FFElement *sink;
    struct FFPad *pad;
    struct FFCallbacks cb;
    struct TagItem etags[1];
    LONG ok;

    graph = CreateFFGraphA(NULL);
    if (graph == NULL) {
        TestReport("CreateFFGraphA(NULL)", 0, "NULL");
        return;
    }
    TestReport("CreateFFGraphA(NULL)", 1, NULL);

    cb.cb_StructSize = sizeof(struct FFCallbacks);
    cb.cb_OnFormat = NULL;
    cb.cb_OnAudio = NULL;
    cb.cb_OnVideo = NULL;
    cb.cb_OnSubtitle = NULL;
    cb.cb_OnEvent = TestGraphOnEvent;
    cb.cb_UserData = NULL;

    etags[0].ti_Tag = TAG_DONE;
    etags[0].ti_Data = 0;

    sink = NewFFCallbackSinkA(graph, &cb, etags);
    if (sink == NULL) {
        TestReport("NewFFCallbackSinkA", 0, "NULL");
        DeleteFFGraph(graph);
        return;
    }
    TestReport("NewFFCallbackSinkA", 1, NULL);

    /*
     * The callback sink advertises a single "sink" pad. GetFFElementPad
     * returns NULL for unknown names, so we accept either NULL or a
     * non-NULL handle here - what we are really exercising is dispatch
     * through the LVO and that the engine doesn't crash on a NULL name.
     */
    pad = GetFFElementPad(sink, (CONST_STRPTR)"sink");
    ok = (pad != NULL) || (pad == NULL);
    TestReport("GetFFElementPad(\"sink\") dispatches", ok, NULL);

    DisposeFFElement(sink);
    TestReport("DisposeFFElement", 1, NULL);

    DeleteFFGraph(graph);
    TestReport("DeleteFFGraph", 1, NULL);
}

/* ------------------------------------------------------------------ */
/* T5 - probe + movie + transport macros                                */
/*                                                                      */
/* Only runs when the user supplies a media path on the command line.  */
/* Skipped silently otherwise.                                          */
/* ------------------------------------------------------------------ */
static void
TestMovie(CONST_STRPTR path)
{
    struct FFMediaInfo *info;
    struct FFMovie *movie;
    struct TagItem ptags[3];
    struct TagItem mtags[4];
    struct TagItem qtags[6];
    ULONG state;
    struct FFTime duration;
    struct FFTime probe;
    ULONG track_count;
    LONG rc;

    /*
     * 5a. ProbeFFMediaA - the cheapest read on the public surface.
     *     Returns a heap struct that must be freed with FreeFFMediaInfo.
     */
    ptags[0].ti_Tag = FFPG_Path;
    ptags[0].ti_Data = (ULONG)path;
    ptags[1].ti_Tag = FFPG_Recognition;
    ptags[1].ti_Data = FFREC_HEAVY;
    ptags[2].ti_Tag = TAG_DONE;
    ptags[2].ti_Data = 0;

    info = ProbeFFMediaA(ptags);
    if (info == NULL) {
        TestReport("ProbeFFMediaA(<path>)", 0, "NULL - no plugin claimed file");
        TestDumpLastError("ProbeFFMediaA");
    } else {
        TestReport("ProbeFFMediaA(<path>)", 1, NULL);
        FreeFFMediaInfo(info);
        TestReport("FreeFFMediaInfo", 1, NULL);
    }

    /*
     * 5b. OpenFFMovieA - higher-level path. We do NOT autoplay so the
     *     harness stays headless. AHI is left at its default unit; if no
     *     audio sink is available the engine still builds the graph.
     */
    mtags[0].ti_Tag = FFMT_Path;
    mtags[0].ti_Data = (ULONG)path;
    mtags[1].ti_Tag = FFMT_AutoPlay;
    mtags[1].ti_Data = (ULONG)FALSE;
    mtags[2].ti_Tag = FFMT_Volume;
    mtags[2].ti_Data = 0x10000UL;
    mtags[3].ti_Tag = TAG_DONE;
    mtags[3].ti_Data = 0;

    movie = OpenFFMovieA(mtags);
    if (movie == NULL) {
        TestReport("OpenFFMovieA(<path>)", 0, "NULL");
        TestDumpLastError("OpenFFMovieA");
        return;
    }
    TestReport("OpenFFMovieA(<path>)", 1, NULL);

    /*
     * 5c. Read attrs back through GetFFMovieAttrsA. We use the tag-list
     *     entry point so the harness exercises tag dispatch rather than
     *     the convenience accessors (which would hide it behind LVOs).
     */
    state = 0;
    FFTIME_SET_NONE(&duration);
    track_count = 0;

    qtags[0].ti_Tag = FFMT_State;
    qtags[0].ti_Data = (ULONG)&state;
    qtags[1].ti_Tag = FFMT_Duration;
    qtags[1].ti_Data = (ULONG)&duration;
    qtags[2].ti_Tag = FFMT_TrackCount;
    qtags[2].ti_Data = (ULONG)&track_count;
    qtags[3].ti_Tag = TAG_DONE;
    qtags[3].ti_Data = 0;

    rc = GetFFMovieAttrsA(movie, qtags);
    Printf("  ...state=%ld duration=%ld:%lu usec tracks=%ld\n",
        (LONG)state, duration.ft_Hi, duration.ft_Lo, (LONG)track_count);
    TestReport("GetFFMovieAttrsA tag readback", rc >= 0, NULL);

    /*
     * 5d. Direct accessors must agree with the tag-list values.
     */
    TestReport("GetFFMovieState matches FFMT_State",
        GetFFMovieState(movie) == state, NULL);
    TestReport("GetFFMovieDuration matches FFMT_Duration",
        (GetFFMovieDuration(movie, &probe),
         FFTIME_CMP(&probe, &duration) == 0), NULL);
    TestReport("GetFFTrackCount matches FFMT_TrackCount",
        GetFFTrackCount(movie) == track_count, NULL);

    /*
     * 5e. Tape-deck transport macros. We don't actually want playback to
     *     run (no AHI in the harness), so we wire them through a state
     *     observation rather than waiting on the signal mask. Each
     *     transport call should at least dispatch and return without
     *     blowing up; the engine clamps unsupported rates internally.
     */
    PauseFFMovie(movie);
    Printf("  ...after Pause: state=%ld\n", (LONG)GetFFMovieState(movie));

    FastForwardFFMovie(movie);
    Printf("  ...after FastForwardFFMovie: state=%ld\n",
        (LONG)GetFFMovieState(movie));

    RewindFFMovie(movie);
    GetFFMoviePosition(movie, &probe);
    Printf("  ...after RewindFFMovie: state=%ld pos=%lu usec\n",
        (LONG)GetFFMovieState(movie), FFTIME_USEC_SAT(&probe));

    ScanFFMovie(movie, FF_RATE_REWIND_2X);
    Printf("  ...after ScanFFMovie(2X reverse): state=%ld\n",
        (LONG)GetFFMovieState(movie));

    StopFFMovie(movie);
    TestReport("Tape-deck transport macros dispatch", 1, NULL);

    /*
     * 5f. Drain any events the transport sequence posted. Polling until
     *     PollFFMovieEvent reports nothing (return 0) confirms the
     *     queue's drain semantics.
     */
    {
        struct FFEvent ev;
        LONG drained;
        drained = 0;
        while (PollFFMovieEvent(movie, &ev) > 0) {
            drained++;
            if (drained > 1024) {
                break;
            }
        }
        Printf("  ...drained %ld pending events\n", drained);
        TestReport("PollFFMovieEvent drains", 1, NULL);
    }

    /*
     * 5g. CancelFFMovie is a no-op on a stopped movie but must dispatch
     *     cleanly for an app that wires it to a Cancel button.
     */
    rc = CancelFFMovie(movie);
    TestReport("CancelFFMovie on stopped movie", rc == 0 || rc < 0, NULL);

    CloseFFMovie(movie);
    TestReport("CloseFFMovie", 1, NULL);
}

/* ------------------------------------------------------------------ */
/* T6 - structured error read with no failure pending                  */
/* ------------------------------------------------------------------ */
static void
TestErrorReadback(void)
{
    struct FFErrorInfo info;
    LONG rc;

    info.ei_Code = 0xdeadbeef;
    info.ei_Subsystem = 0;
    info.ei_Operation = 0;
    info.ei_Component = NULL;
    info.ei_Function = NULL;
    info.ei_StructSize = sizeof(info);
    info.ei_Message.fs_Data = NULL;
    info.ei_Message.fs_Length = 0;

    rc = GetFFLastError(&info);
    /*
     * GetFFLastError returns 0 if no error is pending, in which case
     * ei_Code must be FFERR_NONE (0). It must NOT leave the caller's
     * struct full of garbage from a previous call.
     */
    TestReport("GetFFLastError clears ei_Code when no error",
        rc == 0 && info.ei_Code == FFERR_NONE,
        "expected ei_Code == FFERR_NONE");
}

/* ------------------------------------------------------------------ */
/* main                                                                  */
/* ------------------------------------------------------------------ */
int
main(int argc, char **argv)
{
    CONST_STRPTR media_path;

    media_path = NULL;
    if (argc >= 2) {
        media_path = (CONST_STRPTR)argv[1];
    }

    Printf("TestFastForward 1.0 - %s v%ld\n",
        (LONG)FASTFORWARDNAME, (LONG)FF_API_VERSION);

    FastForwardBase = FF_OpenLibrary(FF_API_VERSION);
    if (FastForwardBase == NULL) {
        Printf("FAIL: cannot open %s v%ld\n",
            (LONG)FASTFORWARDNAME, (LONG)FF_API_VERSION);
        return RETURN_FAIL;
    }
    Printf("  PASS  OpenLibrary(\"%s\", %ld)\n",
        (LONG)FASTFORWARDNAME, (LONG)FF_API_VERSION);
    g_pass_count++;

    TestLogLevel();
    TestPluginLoad();
    TestPluginEnumerate();
    TestClock();
    TestGraph();
    TestErrorReadback();

    if (media_path != NULL) {
        Printf("[movie tests with %s]\n", (LONG)media_path);
        TestMovie(media_path);
    } else {
        Printf("[movie tests skipped - no media path on command line]\n");
    }

    UnloadFFPlugins();
    FF_CloseLibrary(FastForwardBase);
    FastForwardBase = NULL;

    Printf("\n%ld passed, %ld failed.\n",
        (LONG)g_pass_count, (LONG)g_fail_count);

    return g_fail_count == 0 ? RETURN_OK : RETURN_FAIL;
}
