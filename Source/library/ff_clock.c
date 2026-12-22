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
 * ff_clock.c - master timing for FastForward graphs.
 *
 *   FFCK_TIMER     timer.device UNIT_MICROHZ. TR_GETSYSTIME via DoIO so
 *                  no global TimerBase symbol is required. Default
 *                  backend, microsecond resolution.
 *   FFCK_REALTIME  realtime.library Player attached to a Conductor.
 *                  Lets sequencers / NLE timelines share tempo with
 *                  CAMD, OctaMED, Bars&Pipes. Falls back to timer
 *                  resolution when realtime.library is unavailable.
 *   FFCK_AUDIO     slaved to the audio sink's sample clock; the sink
 *                  calls SetClockTime as samples advance.
 *   FFCK_EXTERNAL  app drives the clock entirely via SetClockTime.
 *
 * Clock time is a struct FFTime: signed 64-bit microseconds. There is
 * no per-clock time scale; sequencers convert SMPTE / PPQN positions
 * with MulDivFFTime().
 */

#define __USE_NEW_TIMEVAL__

#include <exec/types.h>
#include <exec/memory.h>
#include <exec/ports.h>
#include <devices/timer.h>
#include <libraries/realtime.h>

#include <proto/exec.h>
#include <proto/dos.h>
#include <proto/utility.h>
#include <proto/realtime.h>

#include <libraries/fastforward.h>
#include <fastforward/ff_internal.h>

extern struct ExecBase    *SysBase;
extern struct DosLibrary  *DOSBase;
extern struct Library     *UtilityBase;

/*
 * RealTimeBase is referenced by the libcall pragmas in <proto/realtime.h>
 * (SAS/C) and by the inline veneers (gcc/vbcc). It is published at file
 * scope as a shadow of FastForwardBase->fb_RealtimeBase: the library is
 * opened the first time an FFCK_REALTIME clock is created and closed
 * when the last one is destroyed. All FFClock instances within the
 * library share the same handle; ref counts are tracked in fb_RtUseCount.
 */
struct Library *RealTimeBase = NULL;

static LONG FFClockOpenTimer(struct FFClock *clock);
static VOID FFClockCloseTimer(struct FFClock *clock);
static VOID FFClockReadSysTimeLocked(struct FFClock *clock, struct TimeVal *out);
static VOID FFClockUSecSinceLocked(struct FFClock *clock, struct FFTime *out);
static LONG FFClockOpenRealtime(struct FFClock *clock);
static VOID FFClockCloseRealtime(struct FFClock *clock);

struct FFClock *
FFClockCreate(struct FastForwardBase *base, struct TagItem *tags)
{
    struct FFClock *c;
    APTR *out;

    if (base == NULL) {
        return NULL;
    }

    c = (struct FFClock *)AllocMem(sizeof(struct FFClock),
        MEMF_CLEAR | MEMF_ANY);
    if (c == NULL) {
        return NULL;
    }

    c->fc_Base = base;
    c->fc_Kind = FFCK_TIMER;
    c->fc_TickRate = 0;
    c->fc_Tempo = 120000UL;
    c->fc_DeviceOpen = -1;
    c->fc_Running = 0;
    InitSemaphore(&c->fc_TimerLock);

    if (tags != NULL) {
        c->fc_Kind = (UBYTE)GetTagData(FFCT_Kind, FFCK_TIMER, tags);
        c->fc_Conductor = (APTR)GetTagData(FFCT_Conductor, 0UL, tags);
        c->fc_TickRate = GetTagData(FFCT_TickRate, 0UL, tags);
        c->fc_Tempo = GetTagData(FFCT_Tempo, 120000UL, tags);
        c->fc_ExtSync = (UBYTE)GetTagData(FFCT_ExternalSync, 0UL, tags);
        c->fc_ConductorName =
            (STRPTR)GetTagData(FFCT_ConductorName, 0UL, tags);
    }

    if (c->fc_Kind == FFCK_TIMER || c->fc_Kind == FFCK_REALTIME ||
        c->fc_Kind == FFCK_AUDIO) {
        if (FFClockOpenTimer(c) < 0) {
            FreeMem(c, sizeof(struct FFClock));
            return NULL;
        }
    }

    if (c->fc_Kind == FFCK_REALTIME) {
        FFClockOpenRealtime(c);
        /*
         * No realtime.library or Player creation failed? We silently
         * degrade to the timer backend so apps written for FFCK_REALTIME
         * still work on machines without RT installed.
         */
    }

    /*
     * Output: stash the underlying realtime.library Player handle into
     * the caller's variable when they passed FFCT_PlayerHandle. Apps
     * that want to drive ExternalSync() themselves need this pointer.
     */
    if (tags != NULL) {
        out = (APTR *)GetTagData(FFCT_PlayerHandle, 0UL, tags);
        if (out != NULL) {
            *out = c->fc_Player;
        }
    }

    AddTail(&base->fb_Clocks, &c->fc_Node);

    return c;
}

VOID
FFClockDestroy(struct FastForwardBase *base, struct FFClock *clock)
{
    if (base == NULL || clock == NULL) {
        return;
    }

    FFClockCloseRealtime(clock);
    FFClockCloseTimer(clock);

    Remove(&clock->fc_Node);
    FreeMem(clock, sizeof(struct FFClock));
}

VOID
FFClockGetTime(struct FastForwardBase *base, struct FFClock *clock,
    struct FFTime *out)
{
    struct FFTime since;

    (void)base;

    if (out == NULL) {
        return;
    }
    if (clock == NULL) {
        FFTIME_SET_ZERO(out);
        return;
    }

    ObtainSemaphore(&clock->fc_TimerLock);
    FFTIME_COPY(out, &clock->fc_BasePos);
    if (clock->fc_Kind != FFCK_AUDIO && clock->fc_Kind != FFCK_EXTERNAL &&
        clock->fc_Running != 0) {
        FFClockUSecSinceLocked(clock, &since);
        FFTIME_ADD(out, out, &since);
    }
    ReleaseSemaphore(&clock->fc_TimerLock);
}

LONG
FFClockSetTime(struct FastForwardBase *base, struct FFClock *clock,
    const struct FFTime *time)
{
    (void)base;

    if (clock == NULL || time == NULL) {
        return -1;
    }
    ObtainSemaphore(&clock->fc_TimerLock);
    FFTIME_COPY(&clock->fc_BasePos, time);
    /*
     * Audio sinks call SetClockTime as samples leave the device, so this
     * is where the real playback position is known. While running, the
     * timer-backed path restarts its interval here so later reads are
     * fc_BasePos + (now - fc_Private).
     *
     * Driving the realtime.library Conductor from here was tried and
     * reverted: without PLAYER_ExtSync on CreatePlayer the externalTime
     * argument of SetConductorState is ignored. External-sync drivers
     * (FFCT_ExternalSync) use realtime.library's ExternalSync() directly.
     */
    if (clock->fc_Running) {
        FFClockReadSysTimeLocked(clock,
            (struct TimeVal *)clock->fc_Private);
    }
    ReleaseSemaphore(&clock->fc_TimerLock);
    return 0;
}

LONG
FFClockStart(struct FastForwardBase *base, struct FFClock *clock)
{
    (void)base;

    if (clock == NULL) {
        return -1;
    }
    ObtainSemaphore(&clock->fc_TimerLock);
    if (clock->fc_Kind == FFCK_TIMER || clock->fc_Kind == FFCK_REALTIME ||
        clock->fc_Kind == FFCK_AUDIO) {
        FFClockReadSysTimeLocked(clock,
            (struct TimeVal *)clock->fc_Private);
    }
    clock->fc_Running = 1;
    ReleaseSemaphore(&clock->fc_TimerLock);
    if (clock->fc_Kind == FFCK_REALTIME && clock->fc_Player != NULL) {
        SetConductorState((struct Player *)clock->fc_Player, CONDSTATE_RUNNING,
            (LONG)FFTIME_USEC_SAT(&clock->fc_BasePos));
    }
    return 0;
}

LONG
FFClockStop(struct FastForwardBase *base, struct FFClock *clock)
{
    struct FFTime time;

    if (clock == NULL) {
        return -1;
    }
    FFClockGetTime(base, clock, &time);
    ObtainSemaphore(&clock->fc_TimerLock);
    FFTIME_COPY(&clock->fc_BasePos, &time);
    clock->fc_Running = 0;
    ReleaseSemaphore(&clock->fc_TimerLock);
    if (clock->fc_Kind == FFCK_REALTIME && clock->fc_Player != NULL) {
        SetConductorState((struct Player *)clock->fc_Player, CONDSTATE_STOPPED,
            (LONG)FFTIME_USEC_SAT(&time));
    }
    return 0;
}

ULONG
FFClockWait(struct FastForwardBase *base, struct FFClock *clock,
    const struct FFTime *time, ULONG sigmask)
{
    struct FFTime now;
    struct FFTime delta;
    struct FFTime secs;
    ULONG delta_secs;
    ULONG delta_us;
    ULONG signals;
    struct TimeRequest *req;

    signals = 0;

    if (clock == NULL || time == NULL ||
        clock->fc_Req == NULL || clock->fc_Port == NULL) {
        if (sigmask != 0) {
            signals = Wait(sigmask);
        }
        return signals;
    }

    FFClockGetTime(base, clock, &now);
    if (FFTIME_CMP(time, &now) <= 0) {
        if (sigmask != 0) {
            signals = SetSignal(0, 0) & sigmask;
        }
        return signals;
    }

    /* Split the (positive) delta into whole seconds + microseconds. */
    FFTIME_SUB(&delta, time, &now);
    FFTimeMulDiv(&secs, &delta, 1UL, FF_USEC_PER_SEC);
    delta_secs = FFTIME_USEC_SAT(&secs);
    FFTimeMulDiv(&secs, &secs, FF_USEC_PER_SEC, 1UL);
    FFTIME_SUB(&delta, &delta, &secs);
    delta_us = delta.ft_Lo;

    req = clock->fc_Req;
    /*
     * The IORequest belongs to the clock, not to the caller. Guard the
     * whole async request lifetime so a concurrent FFClockGetTime() /
     * FFClockSetTime() cannot reuse fc_Req for TR_GETSYSTIME while the
     * timer wait is still pending. The video pipeline avoids this path
     * for frame pacing because blocking the clock lock would make the
     * inspector position stall during long frame sleeps.
     */
    ObtainSemaphore(&clock->fc_TimerLock);
    req->tr_node.io_Command = TR_ADDREQUEST;
    req->tr_time.tv_secs = delta_secs;
    req->tr_time.tv_micro = delta_us;
    SendIO((struct IORequest *)req);

    signals = Wait((1L << clock->fc_Port->mp_SigBit) | sigmask);

    if (CheckIO((struct IORequest *)req) == NULL) {
        AbortIO((struct IORequest *)req);
    }
    WaitIO((struct IORequest *)req);
    ReleaseSemaphore(&clock->fc_TimerLock);

    return signals & sigmask;
}

static LONG
FFClockOpenTimer(struct FFClock *clock)
{
    struct TimeVal *tv;

    clock->fc_Port = CreateMsgPort();
    if (clock->fc_Port == NULL) {
        return -1;
    }
    clock->fc_Req = (struct TimeRequest *)CreateIORequest(clock->fc_Port,
        sizeof(struct TimeRequest));
    if (clock->fc_Req == NULL) {
        DeleteMsgPort(clock->fc_Port);
        clock->fc_Port = NULL;
        return -1;
    }
    if (OpenDevice(TIMERNAME, UNIT_MICROHZ,
            (struct IORequest *)clock->fc_Req, 0) != 0) {
        DeleteIORequest((struct IORequest *)clock->fc_Req);
        DeleteMsgPort(clock->fc_Port);
        clock->fc_Req = NULL;
        clock->fc_Port = NULL;
        return -1;
    }
    clock->fc_DeviceOpen = 0;
    clock->fc_Base->fb_TimerBase =
        (APTR)clock->fc_Req->tr_node.io_Device;

    tv = (struct TimeVal *)AllocMem(sizeof(struct TimeVal),
        MEMF_CLEAR | MEMF_ANY);
    if (tv == NULL) {
        FFClockCloseTimer(clock);
        return -1;
    }
    clock->fc_Private = tv;
    return 0;
}

static VOID
FFClockCloseTimer(struct FFClock *clock)
{
    if (clock->fc_Private != NULL) {
        FreeMem(clock->fc_Private, sizeof(struct TimeVal));
        clock->fc_Private = NULL;
    }
    if (clock->fc_Req != NULL) {
        if (clock->fc_DeviceOpen == 0) {
            CloseDevice((struct IORequest *)clock->fc_Req);
            clock->fc_DeviceOpen = -1;
        }
        DeleteIORequest((struct IORequest *)clock->fc_Req);
        clock->fc_Req = NULL;
    }
    if (clock->fc_Port != NULL) {
        DeleteMsgPort(clock->fc_Port);
        clock->fc_Port = NULL;
    }
}

static VOID
FFClockReadSysTimeLocked(struct FFClock *clock, struct TimeVal *out)
{
    struct TimeRequest *req;

    if (clock == NULL || clock->fc_Req == NULL || out == NULL) {
        return;
    }

    req = clock->fc_Req;
    req->tr_node.io_Command = TR_GETSYSTIME;
    DoIO((struct IORequest *)req);
    *out = req->tr_time;
}

static VOID
FFClockUSecSinceLocked(struct FFClock *clock, struct FFTime *out)
{
    struct TimeRequest *req;
    struct TimeVal *start;
    struct TimeVal now;
    ULONG sec;
    ULONG usec;

    FFTIME_SET_ZERO(out);
    if (clock == NULL || clock->fc_Req == NULL ||
        clock->fc_Private == NULL) {
        return;
    }

    req = clock->fc_Req;
    req->tr_node.io_Command = TR_GETSYSTIME;
    DoIO((struct IORequest *)req);
    now = req->tr_time;

    start = (struct TimeVal *)clock->fc_Private;

    if (now.tv_secs < start->tv_secs) {
        return;
    }
    sec = now.tv_secs - start->tv_secs;
    if (now.tv_micro >= start->tv_micro) {
        usec = now.tv_micro - start->tv_micro;
    } else {
        if (sec == 0) {
            return;
        }
        sec--;
        usec = (1000000UL - (ULONG)start->tv_micro) +
            (ULONG)now.tv_micro;
    }

    /* sec * 1e6 + usec without a 32-bit wrap after ~71 minutes. */
    FFTIME_SET_USEC(out, sec);
    FFTimeMulDiv(out, out, FF_USEC_PER_SEC, 1UL);
    FFTIME_ADD_USEC(out, usec);
}

/*
 * realtime.library integration
 *
 * The Conductor is the system-wide tempo source; multiple Players
 * attach to it. We create a single Player per FFClock, with optional
 * external Conductor passed in via FFCT_Conductor (e.g. one created
 * by OctaMED or CAMD). If no Conductor is supplied we let the library
 * pick the default one.
 *
 * The library handle itself is shared across the whole FastForward base
 * - opened on the first FFCK_REALTIME clock, closed when the last is
 * destroyed. fb_RtUseCount tracks references; fb_RealtimeBase holds the
 * pointer; the file-scope RealTimeBase shadow is what proto/realtime.h's
 * libcall pragmas resolve against.
 */
static LONG
FFClockOpenRealtime(struct FFClock *clock)
{
    struct FastForwardBase *base;
    struct TagItem ptags[10];
    STRPTR conductor_name;
    APTR lock_handle;
    UWORD i;

    base = clock->fc_Base;

    if (base->fb_RealtimeBase == NULL) {
        base->fb_RealtimeBase = (APTR)OpenLibrary("realtime.library", 39);
        if (base->fb_RealtimeBase == NULL) {
            return -1;
        }
        RealTimeBase = (struct Library *)base->fb_RealtimeBase;
    }
    base->fb_RtUseCount++;
    clock->fc_RtBase = base->fb_RealtimeBase;

    /*
     * Resolve the conductor *name* to feed into PLAYER_Conductor. The
     * realtime.library autodoc is explicit:
     *
     *   PLAYER_Conductor (STRPTR) - name of the conductor to link with.
     *   If the conductor doesn't exist, it is created automatically.
     *
     * Three input paths in order of preference:
     *   1. App passed an explicit struct Conductor * via FFCT_Conductor.
     *      Use its cdt_Link.ln_Name. Caller is responsible for keeping
     *      the conductor alive while we are attached to it.
     *   2. App passed a STRPTR via FFCT_ConductorName. Pass straight
     *      through, and look the conductor struct up under RT_CONDUCTORS
     *      so apps that later read FFCT_Conductor / cdt_ClockTime have
     *      the back-pointer cached without having to LockRealTime() on
     *      every poll.
     *   3. Neither: leave PLAYER_Conductor unset and let realtime.library
     *      give us its default conductor.
     */
    conductor_name = NULL;
    if (clock->fc_Conductor != NULL) {
        conductor_name =
            ((struct Conductor *)clock->fc_Conductor)->cdt_Link.ln_Name;
    } else if (clock->fc_ConductorName != NULL) {
        conductor_name = clock->fc_ConductorName;
        lock_handle = LockRealTime(RT_CONDUCTORS);
        clock->fc_Conductor = (APTR)FindConductor(clock->fc_ConductorName);
        if (lock_handle != NULL) {
            UnlockRealTime(lock_handle);
        }
    }

    i = 0;
    if (conductor_name != NULL) {
        ptags[i].ti_Tag = PLAYER_Conductor;
        ptags[i].ti_Data = (ULONG)conductor_name;
        i++;
    }
    ptags[i].ti_Tag = PLAYER_Name;
    ptags[i].ti_Data = (ULONG)"FastForward";
    i++;
    /*
     * Tick rate is a Conductor property and realtime.library exposes no
     * CreatePlayer tag for it (no PLAYER_Ticks in <libraries/realtime.h>).
     * Sequencers that need a custom rate either:
     *   - run a maestro player which drives cdt_ClockTime / pl_MetricTime
     *     itself, or
     *   - feed the conductor from a hardware tick source via PLAYER_ExtSync
     *     below and call ExternalSync(player, min, max) once we are up.
     * fc_TickRate is therefore advisory only - we record it on the clock
     * for FFClockGetAttrs introspection but do not feed it to CreatePlayer.
     */
    if (clock->fc_ExtSync) {
        /*
         * Make this Player the external sync source. After CreatePlayer
         * succeeds the application calls ExternalSync(player, min, max)
         * to drive the conductor from its own time source - SMPTE,
         * MIDI clock, audio sample count, network timestamps, etc.
         * GetFFClockAttrsA(... FFCT_PlayerHandle ...) returns the
         * struct Player * to pass to ExternalSync().
         */
        ptags[i].ti_Tag = PLAYER_ExtSync;
        ptags[i].ti_Data = TRUE;
        i++;
    }
    ptags[i].ti_Tag = TAG_DONE;
    ptags[i].ti_Data = 0;

    clock->fc_Player = (APTR)CreatePlayerA(ptags);

    if (clock->fc_Player == NULL) {
        base->fb_RtUseCount--;
        if (base->fb_RtUseCount == 0) {
            CloseLibrary((struct Library *)base->fb_RealtimeBase);
            base->fb_RealtimeBase = NULL;
            RealTimeBase = NULL;
        }
        clock->fc_RtBase = NULL;
        return -1;
    }

    /*
     * Cache the conductor back-pointer that CreatePlayer resolved for us
     * (Player->pl_Source) so apps reading FFCT_Conductor get a struct
     * Conductor * even when they only handed us a name. Saves callers a
     * LockRealTime + FindConductor round-trip every time they want to
     * peek at cdt_ClockTime / cdt_ExternalTime.
     */
    if (clock->fc_Conductor == NULL && clock->fc_Player != NULL) {
        clock->fc_Conductor =
            (APTR)((struct Player *)clock->fc_Player)->pl_Source;
    }
    return 0;
}

static VOID
FFClockCloseRealtime(struct FFClock *clock)
{
    struct FastForwardBase *base;

    if (clock == NULL) {
        return;
    }
    base = clock->fc_Base;
    if (clock->fc_Player != NULL) {
        DeletePlayer((struct Player *)clock->fc_Player);
        clock->fc_Player = NULL;
    }
    if (clock->fc_RtBase != NULL) {
        if (base != NULL && base->fb_RtUseCount > 0) {
            base->fb_RtUseCount--;
            if (base->fb_RtUseCount == 0 &&
                base->fb_RealtimeBase != NULL) {
                CloseLibrary((struct Library *)base->fb_RealtimeBase);
                base->fb_RealtimeBase = NULL;
                RealTimeBase = NULL;
            }
        }
        clock->fc_RtBase = NULL;
    }
}
