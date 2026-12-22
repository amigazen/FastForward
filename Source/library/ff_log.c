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
 * ff_log.c - the one diagnostic writer (see Docs/LOGGING.md).
 *
 * Engine code (FFLog*), plugins (fh_Log / fh_LogV) and applications
 * (LogFF / VLogFF) all end up in FFLogWrite, which builds the whole
 * line in fb_LogLine and writes it with one FPuts + Flush while holding
 * fb_LogLock, so lines from different Processes never interleave:
 *
 *   [   12.345] D movie  pipeline: seek to=258130ms rc=0
 *
 * time since logging was first enabled (EClock), level letter, the
 * logging task (main = the application's own task, otherwise the engine
 * Process name without "FastForward "), component, message.
 *
 * The target is resolved per line: a per-graph host carries its
 * creating client's handle and threshold; everything else (engine code,
 * the engine-wide host given to p_Probe, LogFF) uses the calling task's
 * client record, aliases included, so engine Processes log to their
 * application. Lines raised on a task that is not a Process (DOS cannot
 * be called there, e.g. input.device) are dropped.
 */

#include <exec/types.h>
#include <exec/memory.h>
#include <exec/tasks.h>
#include <exec/execbase.h>
#include <exec/io.h>
#include <devices/timer.h>
#include <dos/dos.h>
#include <proto/exec.h>
#include <proto/dos.h>
#include <proto/timer.h>

#include <libraries/fastforward.h>
#include <libraries/ffplugin.h>
#include <fastforward/ff_internal.h>
#include <fastforward/compiler.h>

extern struct ExecBase   *SysBase;
extern struct DosLibrary *DOSBase;

/* RawDoFmt output cursor; the last byte is kept for the newline. */
struct FFLogPut {
    UBYTE *lp_Ptr;
    UBYTE *lp_End;
};

/* RawDoFmt PutChProc: character in D0, cursor in A3. Drops overflow. */
static VOID __ASM__
FFLogPutCh(__REG__(d0, UBYTE c), __REG__(a3, struct FFLogPut *lp))
{
    if (c != 0 && lp->lp_Ptr < lp->lp_End) {
        *lp->lp_Ptr++ = c;
    }
}

static UBYTE
FFLogLetter(ULONG level)
{
    switch (level) {
    case FFLOG_ERROR:
        return 'E';
    case FFLOG_WARN:
        return 'W';
    case FFLOG_INFO:
        return 'I';
    case FFLOG_DEBUG:
        return 'D';
    case FFLOG_TRACE:
        return 'T';
    default:
        break;
    }
    return '?';
}

/*
 * Seconds and milliseconds since fb_LogEpoch. EClock ticks are 64-bit
 * (hi:lo); divide by the EClock frequency with a shift-subtract loop
 * (no 64-bit type in C89). Zero when timer.device could not be opened.
 */
static void
FFLogStamp(struct FastForwardBase *base, ULONG *secs, ULONG *msecs)
{
    struct Device *TimerBase;
    struct EClockVal ev;
    ULONG freq;
    ULONG hi;
    ULONG lo;
    ULONG q;
    ULONG r;
    LONG i;

    *secs = 0;
    *msecs = 0;
    if (base->fb_LogTimer == NULL) {
        return;
    }
    TimerBase = ((struct IORequest *)base->fb_LogTimer)->io_Device;
    freq = ReadEClock(&ev);
    if (freq == 0) {
        return;
    }
    hi = ev.ev_hi - base->fb_LogEpochHi -
        ((ev.ev_lo < base->fb_LogEpochLo) ? 1UL : 0UL);
    lo = ev.ev_lo - base->fb_LogEpochLo;
    q = 0;
    r = 0;
    for (i = 63; i >= 0; i--) {
        r = (r << 1) | (((i >= 32 ? (hi >> (i - 32)) : (lo >> i))) & 1UL);
        if (r >= freq) {
            r -= freq;
            if (i < 32) {
                q |= (1UL << i);
            }
        }
    }
    *secs = q;
    if (freq <= 4000000UL) {
        *msecs = (r * 1000UL) / freq;
    } else {
        *msecs = r / (freq / 1000UL);
    }
}

static UBYTE *
FFLogPutDec(UBYTE *p, ULONG v, LONG width, UBYTE pad)
{
    UBYTE tmp[12];
    LONG n;

    n = 0;
    do {
        tmp[n++] = (UBYTE)('0' + (v % 10UL));
        v /= 10UL;
    } while (v != 0 && n < 11);
    while (width > n) {
        *p++ = pad;
        width--;
    }
    while (n > 0) {
        *p++ = tmp[--n];
    }
    return p;
}

/*
 * Short name of the logging task, 6 columns: "main" for the client's
 * own task, the engine Process name without "FastForward " ("movie",
 * "video", "visual"), else the first characters of the task name.
 */
static UBYTE *
FFLogPutTask(UBYTE *p, struct Task *me, struct FFClient *c)
{
    CONST_STRPTR name;
    LONG n;
    UBYTE ch;

    n = 0;
    if (c != NULL && c->fc_Task == me) {
        name = (CONST_STRPTR)"main";
    } else {
        name = (CONST_STRPTR)me->tc_Node.ln_Name;
        if (name == NULL) {
            name = (CONST_STRPTR)"?";
        } else if (name[0] == 'F' && name[1] == 'a' && name[2] == 's' &&
            name[3] == 't' && name[4] == 'F' && name[5] == 'o' &&
            name[6] == 'r' && name[7] == 'w' && name[8] == 'a' &&
            name[9] == 'r' && name[10] == 'd' && name[11] == ' ') {
            name += 12;
        }
    }
    while (n < 6 && name[n] != '\0') {
        ch = (UBYTE)name[n];
        if (ch >= 'A' && ch <= 'Z') {
            ch = (UBYTE)(ch + ('a' - 'A'));
        } else if (ch == ' ') {
            ch = '_';
        }
        *p++ = ch;
        n++;
    }
    while (n < 6) {
        *p++ = ' ';
        n++;
    }
    return p;
}

/* Format and write one line to out. Caller has checked the threshold. */
static void
FFLogWrite(struct FastForwardBase *base, BPTR out, struct FFClient *c,
    ULONG level, CONST_STRPTR comp, CONST_STRPTR fmt, APTR args)
{
    struct Task *me;
    struct FFLogPut lp;
    UBYTE *p;
    ULONG secs;
    ULONG msecs;

    me = FindTask(NULL);
    if (out == 0 || DOSBase == NULL || me->tc_Node.ln_Type != NT_PROCESS) {
        return;
    }
    ObtainSemaphore(&base->fb_LogLock);
    FFLogStamp(base, &secs, &msecs);
    p = base->fb_LogLine;
    *p++ = '[';
    p = FFLogPutDec(p, secs, 5, ' ');
    *p++ = '.';
    p = FFLogPutDec(p, msecs, 3, '0');
    *p++ = ']';
    *p++ = ' ';
    *p++ = FFLogLetter(level);
    *p++ = ' ';
    p = FFLogPutTask(p, me, c);
    *p++ = ' ';
    if (comp != NULL) {
        while (*comp != '\0' && p < base->fb_LogLine + 40) {
            *p++ = (UBYTE)*comp++;
        }
        *p++ = ':';
        *p++ = ' ';
    }
    lp.lp_Ptr = p;
    lp.lp_End = base->fb_LogLine + FF_LOG_LINE_MAX - 2;
    RawDoFmt((STRPTR)fmt, args, (VOID (*)())FFLogPutCh, (APTR)&lp);
    p = lp.lp_Ptr;
    /* A caller's own trailing newline is not doubled. */
    while (p > base->fb_LogLine && (p[-1] == '\n' || p[-1] == '\r')) {
        p--;
    }
    *p++ = '\n';
    *p = '\0';
    FPuts(out, (STRPTR)base->fb_LogLine);
    Flush(out);
    ReleaseSemaphore(&base->fb_LogLock);
}

BOOL
FFLogEnabled(struct FastForwardBase *base, ULONG level)
{
    struct FFClient *c;

    if (base == NULL || base->fb_LogMax < level) {
        return FALSE;
    }
    c = FFClientCurrent(base);
    return (BOOL)(c != NULL && c->fc_LogOutput != NULL &&
        c->fc_LogLevel >= level);
}

void
FFLogV(struct FastForwardBase *base, ULONG level, CONST_STRPTR comp,
    CONST_STRPTR fmt, APTR args)
{
    struct FFClient *c;

    if (base == NULL || fmt == NULL || base->fb_LogMax < level) {
        return;
    }
    c = FFClientCurrent(base);
    if (c == NULL || c->fc_LogOutput == NULL || c->fc_LogLevel < level) {
        return;
    }
    FFLogWrite(base, (BPTR)c->fc_LogOutput, c, level, comp, fmt, args);
}

void
FFLogError(struct FastForwardBase *base, CONST_STRPTR comp,
    CONST_STRPTR fmt, ...)
{
    if (base != NULL && base->fb_LogMax >= FFLOG_ERROR) {
        FFLogV(base, FFLOG_ERROR, comp, fmt, (APTR)(&fmt + 1));
    }
}

void
FFLogWarn(struct FastForwardBase *base, CONST_STRPTR comp,
    CONST_STRPTR fmt, ...)
{
    if (base != NULL && base->fb_LogMax >= FFLOG_WARN) {
        FFLogV(base, FFLOG_WARN, comp, fmt, (APTR)(&fmt + 1));
    }
}

void
FFLogInfo(struct FastForwardBase *base, CONST_STRPTR comp,
    CONST_STRPTR fmt, ...)
{
    if (base != NULL && base->fb_LogMax >= FFLOG_INFO) {
        FFLogV(base, FFLOG_INFO, comp, fmt, (APTR)(&fmt + 1));
    }
}

void
FFLogDebug(struct FastForwardBase *base, CONST_STRPTR comp,
    CONST_STRPTR fmt, ...)
{
    if (base != NULL && base->fb_LogMax >= FFLOG_DEBUG) {
        FFLogV(base, FFLOG_DEBUG, comp, fmt, (APTR)(&fmt + 1));
    }
}

void
FFLogTrace(struct FastForwardBase *base, CONST_STRPTR comp,
    CONST_STRPTR fmt, ...)
{
    if (base != NULL && base->fb_LogMax >= FFLOG_TRACE) {
        FFLogV(base, FFLOG_TRACE, comp, fmt, (APTR)(&fmt + 1));
    }
}

/*
 * fh_Log / fh_LogV. A per-graph host (fh_Context != NULL) logs to the
 * handle and threshold its graph's creating client had when the graph
 * was built; the engine-wide host (p_Probe) logs like engine code, to
 * the calling task's client.
 */
void
FFLogHostV(struct FFHost *host, ULONG level, CONST_STRPTR comp,
    CONST_STRPTR fmt, APTR args)
{
    struct FastForwardBase *base;

    if (host == NULL || fmt == NULL || host->fh_LogLevel < level) {
        return;
    }
    base = (struct FastForwardBase *)host->fh_Engine;
    if (base == NULL) {
        return;
    }
    if (host->fh_Context == NULL) {
        FFLogV(base, level, comp, fmt, args);
        return;
    }
    if (host->fh_LogOutput == NULL) {
        return;
    }
    FFLogWrite(base, (BPTR)host->fh_LogOutput, FFClientCurrent(base),
        level, comp, fmt, args);
}

/*
 * Called by SetFFLogLevel after it changed the caller's record: keep
 * fb_LogMax (and the engine-wide host's copy) at the highest threshold
 * any client logs at, and open the timestamp clock the first time
 * logging is switched on. Runs on the application's Process.
 */
void
FFLogLevelChanged(struct FastForwardBase *base)
{
    struct MinNode *n;
    struct FFClient *c;
    struct IORequest *io;
    struct Device *TimerBase;
    struct EClockVal ev;
    ULONG max;

    if (base == NULL) {
        return;
    }
    max = FFLOG_NONE;
    Forbid();
    for (n = base->fb_Clients.mlh_Head; n->mln_Succ != NULL; n = n->mln_Succ) {
        c = (struct FFClient *)n;
        if (c->fc_Owner == NULL && c->fc_LogOutput != NULL &&
            c->fc_LogLevel > max) {
            max = c->fc_LogLevel;
        }
    }
    Permit();

    /* Test-and-open under the log lock so two applications enabling
     * logging at once cannot both open (and one leak) a timer. */
    ObtainSemaphore(&base->fb_LogLock);
    if (max > FFLOG_NONE && base->fb_LogTimer == NULL) {
        io = (struct IORequest *)AllocMem(sizeof(struct timerequest),
            MEMF_PUBLIC | MEMF_CLEAR);
        if (io != NULL) {
            if (OpenDevice((STRPTR)TIMERNAME, UNIT_ECLOCK, io, 0) == 0) {
                TimerBase = io->io_Device;
                ReadEClock(&ev);
                base->fb_LogEpochHi = ev.ev_hi;
                base->fb_LogEpochLo = ev.ev_lo;
                base->fb_LogTimer = (APTR)io;
            } else {
                FreeMem(io, sizeof(struct timerequest));
            }
        }
    }
    ReleaseSemaphore(&base->fb_LogLock);
    base->fb_LogMax = max;
    base->fb_Host.fh_LogLevel = max;
}

/* ExpungeLib: no client is left, so nothing can log any more. */
void
FFLogExpunge(struct FastForwardBase *base)
{
    struct IORequest *io;

    if (base == NULL) {
        return;
    }
    base->fb_LogMax = FFLOG_NONE;
    io = (struct IORequest *)base->fb_LogTimer;
    base->fb_LogTimer = NULL;
    if (io != NULL) {
        CloseDevice(io);
        FreeMem(io, sizeof(struct timerequest));
    }
}
