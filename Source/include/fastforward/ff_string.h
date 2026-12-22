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
 * ff_string.h - Amiga-native string and memory helpers for FastForward.
 *
 * No libc. CopyMem-backed copy, manual ASCII compare, and an optional
 * case-insensitive compare backed by utility.library Stricmp guarded by
 * FF_USE_UTILITY (define before including in code that already opens
 * utility.library).
 *
 * Plugins that do *not* hold their own UtilityBase must not define
 * FF_USE_UTILITY - they get host services through FFHost only. Plugins
 * that lazy-open utility.library and store a real UtilityBase in their
 * own global (the new mpeg/ts/mkv/ogg/flac demuxers) MAY define
 * FF_USE_UTILITY before including this header to pull in the
 * Stricmp-backed FFStrEqualNoCase. The core library defines it via
 * ff_internal.h so engine code can reach Stricmp directly.
 *
 * For plugins that need case-insensitive comparison without owning a
 * UtilityBase, do an ASCII-only fold locally (see cdxl_demux.c for
 * the pattern).
 */

#ifndef FASTFORWARD_FF_STRING_H
#define FASTFORWARD_FF_STRING_H

#include <exec/types.h>
#include <proto/exec.h>

#ifdef FF_USE_UTILITY
#include <proto/utility.h>
#endif

static __inline ULONG
FFStrLen(CONST_STRPTR s)
{
    CONST_STRPTR p;
    if (s == NULL) {
        return 0;
    }
    p = s;
    while (*p != '\0') {
        p++;
    }
    return (ULONG)(p - s);
}

static __inline BOOL
FFStrEqual(CONST_STRPTR a, CONST_STRPTR b)
{
    if (a == b) {
        return TRUE;
    }
    if (a == NULL || b == NULL) {
        return FALSE;
    }
    while (*a != '\0' && *a == *b) {
        a++;
        b++;
    }
    return (BOOL)((*a == *b) ? TRUE : FALSE);
}

#ifdef FF_USE_UTILITY
static __inline BOOL
FFStrEqualNoCase(CONST_STRPTR a, CONST_STRPTR b)
{
    if (a == b) {
        return TRUE;
    }
    if (a == NULL || b == NULL) {
        return FALSE;
    }
    return (BOOL)((Stricmp(a, b) == 0) ? TRUE : FALSE);
}
#endif

static __inline VOID
FFStrCopyN(STRPTR dst, CONST_STRPTR src, ULONG maxlen)
{
    ULONG len;
    ULONG copy;

    if (dst == NULL || maxlen == 0) {
        return;
    }
    if (src == NULL) {
        dst[0] = '\0';
        return;
    }
    len = FFStrLen(src);
    copy = len;
    if (copy >= maxlen) {
        copy = maxlen - 1;
    }
    if (copy > 0) {
        CopyMem((APTR)src, (APTR)dst, copy);
    }
    dst[copy] = '\0';
}

static __inline VOID
FFStrCopy(STRPTR dst, CONST_STRPTR src)
{
    ULONG len;
    if (dst == NULL) {
        return;
    }
    if (src == NULL) {
        dst[0] = '\0';
        return;
    }
    len = FFStrLen(src);
    CopyMem((APTR)src, (APTR)dst, len + 1);
}

static __inline VOID
FFCopyBytes(CONST_APTR src, APTR dst, ULONG n)
{
    if (src != NULL && dst != NULL && n != 0) {
        CopyMem((APTR)src, dst, n);
    }
}

static __inline VOID
FFFillBytes(APTR dst, ULONG n, UBYTE value)
{
    UBYTE *p;
    ULONG i;
    if (dst == NULL || n == 0) {
        return;
    }
    p = (UBYTE *)dst;
    for (i = 0; i < n; i++) {
        p[i] = value;
    }
}

/* --------------------------------------------------------------------
 * Counted buffer helpers (FFData / FFString).
 *
 * The structs live in <libraries/fastforward.h>. The inline helpers
 * below are deliberately small and library-base-free: they manipulate
 * borrowed views, length-bounded copies, and equality checks without
 * ever touching AllocMem. The allocation forms (NewFFStringAlloc /
 * DisposeFFStringAlloc) use AllocMem directly so any caller - core,
 * plugin, application - can build owned buffers on the fly.
 *
 * Borrow semantics:
 *   FFBorrowData / FFBorrowString / FFBorrowCString create a view
 *   into someone else's memory. Capacity is 0 and FFSF_READONLY is
 *   set; FFDisposeData / FFDisposeString are no-ops on borrowed
 *   views, so caller code can mix owned and borrowed values freely.
 *
 * Length-bounded copy:
 *   FFCopyIntoString writes into a pre-allocated owned FFString,
 *   truncating to fs_Capacity-1 and setting FFSF_TRUNCATED if the
 *   source was longer. There is no path by which a NUL-less source
 *   buffer can overrun the destination.
 * ------------------------------------------------------------------ */

#include <libraries/fastforward.h>

static __inline VOID
FFBorrowData(struct FFData *d, CONST_APTR src, ULONG length)
{
    if (d == NULL) {
        return;
    }
    d->fd_Data     = (APTR)src;
    d->fd_Length   = (src != NULL) ? length : 0;
    d->fd_Capacity = 0;
    d->fd_Flags    = FFSF_READONLY;
}

static __inline VOID
FFBorrowString(struct FFString *s, CONST_STRPTR src, ULONG length,
    UWORD encoding)
{
    if (s == NULL) {
        return;
    }
    s->fs_Data     = (STRPTR)src;
    s->fs_Length   = (src != NULL) ? length : 0;
    s->fs_Capacity = 0;
    s->fs_Encoding = encoding;
    s->fs_Flags    = FFSF_READONLY;
}

static __inline VOID
FFBorrowCString(struct FFString *s, CONST_STRPTR src, UWORD encoding)
{
    if (s == NULL) {
        return;
    }
    s->fs_Data     = (STRPTR)src;
    s->fs_Length   = FFStrLen(src);
    s->fs_Capacity = 0;
    s->fs_Encoding = encoding;
    s->fs_Flags    = FFSF_READONLY | FFSF_NUL_TERMINATED;
}

static __inline BOOL
FFStringIsEmpty(CONST struct FFString *s)
{
    return (BOOL)((s == NULL || s->fs_Length == 0) ? TRUE : FALSE);
}

static __inline BOOL
FFStringEqual(CONST struct FFString *a, CONST struct FFString *b)
{
    ULONG i;
    if (a == b) {
        return TRUE;
    }
    if (a == NULL || b == NULL) {
        return FALSE;
    }
    if (a->fs_Length != b->fs_Length) {
        return FALSE;
    }
    if (a->fs_Length == 0) {
        return TRUE;
    }
    if (a->fs_Data == NULL || b->fs_Data == NULL) {
        return FALSE;
    }
    for (i = 0; i < a->fs_Length; i++) {
        if (a->fs_Data[i] != b->fs_Data[i]) {
            return FALSE;
        }
    }
    return TRUE;
}

/*
 * Copy a counted source into an already-owned FFString. The
 * destination's fs_Capacity bounds the write; if the source is
 * longer, the copy is truncated to fs_Capacity-1 bytes, a trailing
 * NUL is written so the buffer is also a valid C string for display,
 * and FFSF_TRUNCATED is set so callers that care can detect the
 * loss. Borrowed (read-only) destinations are silently rejected.
 */
static __inline VOID
FFCopyIntoString(struct FFString *dst, CONST_STRPTR src, ULONG srclen)
{
    ULONG copy;

    if (dst == NULL) {
        return;
    }
    if ((dst->fs_Flags & FFSF_READONLY) != 0 || dst->fs_Capacity == 0) {
        return;
    }
    if (src == NULL || srclen == 0) {
        dst->fs_Length = 0;
        if (dst->fs_Data != NULL) {
            dst->fs_Data[0] = '\0';
        }
        dst->fs_Flags &= ~FFSF_TRUNCATED;
        dst->fs_Flags |= FFSF_NUL_TERMINATED;
        return;
    }
    copy = srclen;
    if (copy >= dst->fs_Capacity) {
        copy = dst->fs_Capacity - 1;
        dst->fs_Flags |= FFSF_TRUNCATED;
    } else {
        dst->fs_Flags &= ~FFSF_TRUNCATED;
    }
    if (copy > 0) {
        CopyMem((APTR)src, (APTR)dst->fs_Data, copy);
    }
    dst->fs_Data[copy] = '\0';
    dst->fs_Length = copy;
    dst->fs_Flags |= FFSF_NUL_TERMINATED;
}

/*
 * Allocate an owned FFString with room for `capacity` bytes including
 * the trailing NUL. The struct itself and its data buffer are packed
 * into a single AllocMem block so DisposeFFStringAlloc is one FreeMem
 * call. Returns NULL on allocation failure or when capacity == 0.
 */
static __inline struct FFString *
FFNewStringAlloc(ULONG capacity, UWORD encoding)
{
    struct FFString *s;
    ULONG block;

    if (capacity == 0) {
        return NULL;
    }
    block = sizeof(struct FFString) + capacity;
    s = (struct FFString *)AllocMem(block, MEMF_CLEAR | MEMF_ANY);
    if (s == NULL) {
        return NULL;
    }
    s->fs_Data     = (STRPTR)(s + 1);
    s->fs_Length   = 0;
    s->fs_Capacity = capacity;
    s->fs_Encoding = encoding;
    s->fs_Flags    = FFSF_OWNED | FFSF_NUL_TERMINATED;
    s->fs_Data[0]  = '\0';
    return s;
}

static __inline VOID
FFDisposeStringAlloc(struct FFString *s)
{
    ULONG block;

    if (s == NULL) {
        return;
    }
    if ((s->fs_Flags & FFSF_OWNED) == 0) {
        return;
    }
    block = sizeof(struct FFString) + s->fs_Capacity;
    FreeMem(s, block);
}

static __inline struct FFData *
FFNewDataAlloc(ULONG capacity)
{
    struct FFData *d;
    ULONG block;

    if (capacity == 0) {
        return NULL;
    }
    block = sizeof(struct FFData) + capacity;
    d = (struct FFData *)AllocMem(block, MEMF_CLEAR | MEMF_ANY);
    if (d == NULL) {
        return NULL;
    }
    d->fd_Data     = (APTR)(d + 1);
    d->fd_Length   = 0;
    d->fd_Capacity = capacity;
    d->fd_Flags    = FFSF_OWNED;
    return d;
}

static __inline VOID
FFDisposeDataAlloc(struct FFData *d)
{
    ULONG block;

    if (d == NULL) {
        return;
    }
    if ((d->fd_Flags & FFSF_OWNED) == 0) {
        return;
    }
    block = sizeof(struct FFData) + d->fd_Capacity;
    FreeMem(d, block);
}

static __inline VOID
FFCopyIntoData(struct FFData *dst, CONST_APTR src, ULONG srclen)
{
    ULONG copy;

    if (dst == NULL) {
        return;
    }
    if ((dst->fd_Flags & FFSF_READONLY) != 0 || dst->fd_Capacity == 0) {
        return;
    }
    if (src == NULL || srclen == 0) {
        dst->fd_Length = 0;
        dst->fd_Flags &= ~FFSF_TRUNCATED;
        return;
    }
    copy = srclen;
    if (copy > dst->fd_Capacity) {
        copy = dst->fd_Capacity;
        dst->fd_Flags |= FFSF_TRUNCATED;
    } else {
        dst->fd_Flags &= ~FFSF_TRUNCATED;
    }
    CopyMem((APTR)src, dst->fd_Data, copy);
    dst->fd_Length = copy;
}

#endif /* FASTFORWARD_FF_STRING_H */
