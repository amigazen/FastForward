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
 * ff_error.c - per-client structured error recording.
 *
 * The record belongs to the calling task's FFClient (engine-spawned
 * Processes resolve to the client that owns them), so one application's
 * failure is never reported to another.
 */

#include <exec/types.h>
#include <exec/memory.h>
#include <proto/exec.h>

#include <libraries/fastforward.h>
#include <fastforward/ff_internal.h>

VOID
FFSetLastError(struct FastForwardBase *base, LONG code,
    CONST_STRPTR component, CONST_STRPTR function, CONST_STRPTR message)
{
    struct FFClient *c;
    struct FFErrorInfo *ei;
    ULONG n;

    c = FFClientCurrent(base);
    if (c == NULL) {
        return;
    }

    ei = &c->fc_LastError;
    ei->ei_Code = code;
    ei->ei_Subsystem = 0;
    ei->ei_Operation = 0;
    ei->ei_Component = component;
    ei->ei_Function = function;

    n = 0;
    c->fc_ErrorFlags = FFSF_NUL_TERMINATED | FFSF_READONLY;
    if (message != NULL) {
        while (message[n] != '\0' && n < FF_ERROR_TEXT_MAX - 1) {
            c->fc_ErrorText[n] = message[n];
            n++;
        }
        if (message[n] != '\0') {
            c->fc_ErrorFlags |= FFSF_TRUNCATED;
        }
    }
    c->fc_ErrorText[n] = '\0';
    ei->ei_Message.fs_Data = (STRPTR)c->fc_ErrorText;
    ei->ei_Message.fs_Length = n;
    ei->ei_Message.fs_Capacity = 0;
    ei->ei_Message.fs_Encoding = FFSE_UNKNOWN;
    ei->ei_Message.fs_Flags = c->fc_ErrorFlags;
}

LONG
FFGetLastErrorInfo(struct FastForwardBase *base, struct FFErrorInfo *info)
{
    struct FFClient *c;
    ULONG size;
    ULONG i;
    UBYTE *dst;
    const UBYTE *src;

    if (base == NULL || info == NULL) {
        return FFERR_NOTOPEN;
    }
    c = FFClientCurrent(base);
    if (c == NULL) {
        return FFERR_NOTOPEN;
    }

    /* Copy no more than the caller's declared struct size. */
    size = info->ei_StructSize;
    if (size == 0 || size > sizeof(struct FFErrorInfo)) {
        size = sizeof(struct FFErrorInfo);
    }
    dst = (UBYTE *)info;
    src = (const UBYTE *)&c->fc_LastError;
    for (i = sizeof(ULONG); i < size; i++) {
        dst[i] = src[i];
    }
    info->ei_StructSize = size;
    return c->fc_LastError.ei_Code;
}
