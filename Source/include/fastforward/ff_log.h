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
 * ff_log.h - diagnostics for FastForward plugins (see Docs/LOGGING.md).
 *
 * One main source file per plugin defines its component name and
 * includes this header, which then also emits the helper functions:
 *
 *     #define FF_LOG_COMPONENT "audio.sink"
 *     #include <fastforward/ff_log.h>
 *
 * Other source files linked into the same plugin define FF_LOG_EXTERN
 * before the include and get the prototypes only.
 *
 * Every call takes the host it was given - p_Probe's host argument, or
 * inst->fi_Host from p_Open to p_Close - and writes one line through
 * fh_LogV:
 *
 *     FFPLogDebug(inst->fi_Host, "Init rate=%ld chans=%ld", rate, ch);
 *     FF_PTRACE((inst->fi_Host, "push size=%ld", buf->fb_Size));
 *
 *   [   12.345] D movie  audio.sink: Init rate=22050 chans=2
 *
 * Format and arguments follow RawDoFmt: %ld/%lu/%lx for 32-bit values
 * (cast them to LONG/ULONG), %s for strings, no "\n". Never keep a
 * host pointer in a static variable: the per-graph host is freed with
 * its movie.
 *
 * Levels: FFPLogError (operation failed), FFPLogWarn (recoverable
 * problem), FFPLogInfo (rare, user-relevant), FFPLogDebug (lifecycle:
 * open, configure summary, seek, EOF, stats) and FF_PTRACE (per buffer,
 * step by step). A disabled level costs a call and one compare.
 * FF_PTRACE compiles to nothing when FF_LOG_NO_TRACE is defined
 * (release builds: DEFINE=FF_LOG_NO_TRACE). C89 has no variadic
 * macros, hence the double parentheses.
 *
 * Repeated warnings: count them and log the 1st, 2nd, 4th, 8th...
 *     if (FF_LOG_RATE_OK(++priv->bad)) FFPLogWarn(h, "bad frame n=%lu", ...);
 */

#ifndef FASTFORWARD_FF_LOG_H
#define FASTFORWARD_FF_LOG_H

#ifndef EXEC_TYPES_H
#include <exec/types.h>
#endif
#ifndef LIBRARIES_FASTFORWARD_H
#include <libraries/fastforward.h>
#endif
#ifndef LIBRARIES_FFPLUGIN_H
#include <libraries/ffplugin.h>
#endif

/* TRUE when a line at level would be written (cheap: one compare). */
#define FF_PLOG_ON(host, level) \
    ((host) != NULL && (host)->fh_LogLevel >= (ULONG)(level))

/* TRUE for n = 1, 2, 4, 8, ...: thins out a repeating message. */
#define FF_LOG_RATE_OK(n) ((n) != 0 && (((n) & ((n) - 1)) == 0))

void FFPLogV(struct FFHost *host, ULONG level, CONST_STRPTR fmt, APTR args);
void FFPLogError(struct FFHost *host, CONST_STRPTR fmt, ...);
void FFPLogWarn(struct FFHost *host, CONST_STRPTR fmt, ...);
void FFPLogInfo(struct FFHost *host, CONST_STRPTR fmt, ...);
void FFPLogDebug(struct FFHost *host, CONST_STRPTR fmt, ...);
void FFPLogTrace(struct FFHost *host, CONST_STRPTR fmt, ...);

#ifdef FF_LOG_NO_TRACE
#define FF_PTRACE(args) ((void)0)
#else
#define FF_PTRACE(args) FFPLogTrace args
#endif

#ifndef FF_LOG_EXTERN

#ifndef FF_LOG_COMPONENT
#error "define FF_LOG_COMPONENT (the plugin's short name) before ff_log.h"
#endif

/*
 * fh_LogV formats and writes the line (one locked write); engines older
 * than FFHOST_VERSION 2 only have fh_Log, which lacks the component.
 */
void
FFPLogV(struct FFHost *host, ULONG level, CONST_STRPTR fmt, APTR args)
{
    if (!FF_PLOG_ON(host, level) || fmt == NULL) {
        return;
    }
    if (FF_HOST_HAS(host, fh_LogV) && host->fh_LogV != NULL) {
        host->fh_LogV(host, level, (CONST_STRPTR)FF_LOG_COMPONENT, fmt, args);
    } else if (host->fh_Log != NULL) {
        host->fh_Log(host, level, fmt, args);
    }
}

void
FFPLogError(struct FFHost *host, CONST_STRPTR fmt, ...)
{
    if (FF_PLOG_ON(host, FFLOG_ERROR)) {
        FFPLogV(host, FFLOG_ERROR, fmt, (APTR)(&fmt + 1));
    }
}

void
FFPLogWarn(struct FFHost *host, CONST_STRPTR fmt, ...)
{
    if (FF_PLOG_ON(host, FFLOG_WARN)) {
        FFPLogV(host, FFLOG_WARN, fmt, (APTR)(&fmt + 1));
    }
}

void
FFPLogInfo(struct FFHost *host, CONST_STRPTR fmt, ...)
{
    if (FF_PLOG_ON(host, FFLOG_INFO)) {
        FFPLogV(host, FFLOG_INFO, fmt, (APTR)(&fmt + 1));
    }
}

void
FFPLogDebug(struct FFHost *host, CONST_STRPTR fmt, ...)
{
    if (FF_PLOG_ON(host, FFLOG_DEBUG)) {
        FFPLogV(host, FFLOG_DEBUG, fmt, (APTR)(&fmt + 1));
    }
}

void
FFPLogTrace(struct FFHost *host, CONST_STRPTR fmt, ...)
{
    if (FF_PLOG_ON(host, FFLOG_TRACE)) {
        FFPLogV(host, FFLOG_TRACE, fmt, (APTR)(&fmt + 1));
    }
}

#endif /* !FF_LOG_EXTERN */

#endif /* FASTFORWARD_FF_LOG_H */
