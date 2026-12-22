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
 * ff_buffer.c - FFBuffer allocation, refcounting, recycling.
 *
 * Three jobs:
 *   1. One-shot buffer alloc/free (FFBufferAlloc, FFBufferFree) - the
 *      v0/v1 path, used when no pool is in play.
 *   2. Memory-class aware alloc (FFBufferAllocClass) honouring
 *      FFBM_CHIP / FFBM_FAST / FFBM_LOCAL / FFBM_ANY. Sinks ask for
 *      Chip RAM, the rest of the graph stays in Fast.
 *   3. Refcount + envelope-aware release. A buffer that came out of a
 *      pool returns to its free port via ReplyMsg when the last
 *      consumer releases it; a one-shot buffer is FreeMem'd directly.
 *
 * No libc, no globals. SysBase comes in via the host vtable.
 */

#include <exec/types.h>
#include <exec/memory.h>
#include <exec/ports.h>
#include <proto/exec.h>

#include <libraries/ffplugin.h>
#include <fastforward/ff_internal.h>

extern struct ExecBase *SysBase;

/* Translate FFBM_* into MEMF_* flags appropriate for the target. */
static ULONG
FFBufferMemFlags(UBYTE memclass)
{
    ULONG flags;

    flags = MEMF_PUBLIC | MEMF_CLEAR;

    switch (memclass) {
    case FFBM_CHIP:
        flags |= MEMF_CHIP;
        break;
    case FFBM_LOCAL:
#ifdef MEMF_LOCAL
        flags |= MEMF_LOCAL;
#else
        flags |= MEMF_ANY;
#endif
        break;
    case FFBM_VRAM:
        /*
         * RTG framebuffer hint. The engine has no Picasso96 / CGX
         * allocator wired into the host vtable yet, so until a real
         * video sink lands FFBM_VRAM degrades silently to MEMF_FAST.
         * Plugins that target this class today still get correct
         * data; they just don't get the zero-copy bus saving they
         * will get once the RTG path is implemented (see TODO.md).
         */
#ifdef MEMF_FAST
        flags |= MEMF_FAST;
#else
        flags |= MEMF_ANY;
#endif
        break;
    case FFBM_FAST:
#ifdef MEMF_FAST
        flags |= MEMF_FAST;
#else
        flags |= MEMF_ANY;
#endif
        break;
    case FFBM_ANY:
    default:
        flags |= MEMF_ANY;
        break;
    }

    return flags;
}

static VOID
FFBufferInit(struct FFBuffer *buf, ULONG size, UBYTE memclass)
{
    buf->fb_Size = size;
    buf->fb_Flags = 0;
    buf->fb_Type = FFBT_UNKNOWN;
    buf->fb_Offset = 0;
    FFTIME_SET_NONE(&buf->fb_Timestamp);
    FFTIME_SET_ZERO(&buf->fb_Duration);
    buf->fb_Stream = 0;
    buf->fb_Audio.af_SampleRate = 0;
    buf->fb_Audio.af_Channels = 0;
    buf->fb_Audio.af_Format = 0;
    buf->fb_Audio.af_Bits = 0;
    buf->fb_Video.vf_Width = 0;
    buf->fb_Video.vf_Height = 0;
    buf->fb_Video.vf_PixelFormat = FFVF_NONE;
    buf->fb_Video.vf_FrameRateNum = 0;
    buf->fb_Video.vf_FrameRateDen = 0;
    buf->fb_Video.vf_AspectNum = 0;
    buf->fb_Video.vf_AspectDen = 0;
    buf->fb_Video.vf_Stride = 0;
    buf->fb_Event = NULL;
    buf->fb_MemClass = memclass;
    buf->fb_RefCount = 1;
    buf->fb_Envelope = NULL;
    /*
     * fb_Capacity is the AllocMem() size of fb_Data, recorded once
     * at alloc and read again only by FFBufferFree(). Plugins ALWAYS
     * overwrite fb_Size on every Pull / Push with the actual data
     * length, so the previous code freed fb_Data with the wrong size
     * and the system free list slowly disagreed with itself - the
     * "Video task crash" log was the eventual blowup. Keep this
     * write in sync with fb_Size = size above; only the latter is
     * subject to plugin mutation.
     */
    buf->fb_Capacity = size;
}

struct FFBuffer *
FFBufferAllocClass(struct FFHost *host, ULONG size, UBYTE memclass)
{
    struct FFBuffer *buf;
    ULONG fast_flags;
    ULONG data_flags;

    if (host == NULL) {
        return NULL;
    }

    /* The struct itself never needs Chip RAM - keep it in Fast where
     * available; only fb_Data goes to whatever pool the caller asked
     * for. */
    fast_flags = MEMF_PUBLIC | MEMF_CLEAR;
#ifdef MEMF_FAST
    fast_flags |= MEMF_FAST;
#else
    fast_flags |= MEMF_ANY;
#endif

    buf = (struct FFBuffer *)host->fh_Alloc(sizeof(struct FFBuffer),
        fast_flags);
    if (buf == NULL) {
        return NULL;
    }

    data_flags = FFBufferMemFlags(memclass);
    buf->fb_Data = host->fh_Alloc(size, data_flags);
    if (buf->fb_Data == NULL) {
        host->fh_Free(buf, sizeof(struct FFBuffer));
        return NULL;
    }

    FFBufferInit(buf, size, memclass);
    return buf;
}

struct FFBuffer *
FFBufferAlloc(struct FFHost *host, ULONG size)
{
    return FFBufferAllocClass(host, size, FFBM_FAST);
}

VOID
FFBufferFree(struct FFHost *host, struct FFBuffer *buf)
{
    if (host == NULL || buf == NULL) {
        return;
    }

    if (buf->fb_Data != NULL) {
        /*
         * Free with the original AllocMem() size, not fb_Size. Every
         * plugin Pull / Push overwrites fb_Size with the actual data
         * length, so freeing by fb_Size returned the wrong number of
         * bytes to the system free list. The corrupted free list then
         * tripped over the next AllocMem() in an unrelated task and
         * produced a crash dressed up as a "video task" failure
         * (because the video Process happened to allocate next).
         */
        host->fh_Free(buf->fb_Data, buf->fb_Capacity);
        buf->fb_Data = NULL;
        buf->fb_Capacity = 0;
    }

    host->fh_Free(buf, sizeof(struct FFBuffer));
}

VOID
FFBufferRetain(struct FFBuffer *buf)
{
    if (buf == NULL) {
        return;
    }

    /* Single-task code paths (FFER_INLINE) don't need a Disable() here;
     * fan-out crossing task boundaries is rare enough that we wrap the
     * inc/dec under Forbid() / Permit() instead of allocating yet
     * another semaphore per buffer. */
    Forbid();
    buf->fb_RefCount++;
    Permit();
}

VOID
FFBufferRelease(struct FFHost *host, struct FFBuffer *buf)
{
    UWORD newcount;
    struct FFBufferEnvelope *env;

    if (host == NULL || buf == NULL) {
        return;
    }

    Forbid();
    if (buf->fb_RefCount > 0) {
        buf->fb_RefCount--;
    }
    newcount = buf->fb_RefCount;
    Permit();

    if (newcount > 0) {
        return;
    }

    /* Last consumer. If this buffer came from a pool, ReplyMsg recycles
     * it; otherwise free the standalone allocation. */
    env = (struct FFBufferEnvelope *)buf->fb_Envelope;
    if (env != NULL && env->fbe_FreePort != NULL) {
        ReplyMsg((struct Message *)env);
        return;
    }

    FFBufferFree(host, buf);
}
