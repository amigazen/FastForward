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
 * ff_pool.c - per-link buffer pool for task-mode elements.
 *
 * The BeOS Media Kit moved BBuffers between nodes through low-latency
 * kernel ports. The Amiga equivalent is exec MsgPorts: a producer
 * Task allocates a fixed ring of FFBufferEnvelope objects (each
 * envelope embeds a struct Message at offset zero so PutMsg /
 * ReplyMsg work directly on it), parks them on its free port, and
 * fills/sends them as the Conductor advances. Consumers ReplyMsg the
 * envelope back to the same free port when they are done with the
 * payload.
 *
 * Why a ring (rather than malloc-on-demand): every FFBufferAlloc is
 * a Forbid()/Permit() trip into Exec; for high-rate audio packets
 * that overhead is the difference between glitch-free playback and
 * dropped frames. With a ring we allocate once per graph run and
 * recycle for free.
 *
 * Why envelope-prefix-Message rather than a sibling pointer: PutMsg
 * casts to struct Message *, so the Message must come first. Plugins
 * see only the embedded fbe_Buffer; the envelope back-pointer is
 * stashed in fb_Envelope so FFBufferRelease can locate the free port
 * without a search.
 */

#include <exec/types.h>
#include <exec/memory.h>
#include <exec/ports.h>
#include <proto/exec.h>

#include <libraries/ffplugin.h>
#include <fastforward/ff_internal.h>

extern struct ExecBase *SysBase;

#define FFPOOL_MIN_DEPTH    2UL
#define FFPOOL_MAX_DEPTH    32UL

static struct FFBufferEnvelope *
FFEnvelopeAlloc(struct FFHost *host, ULONG capacity, UBYTE memclass,
    struct MsgPort *freeport)
{
    struct FFBufferEnvelope *env;
    ULONG fast_flags;
    ULONG data_flags;

    fast_flags = MEMF_PUBLIC | MEMF_CLEAR;
#ifdef MEMF_FAST
    fast_flags |= MEMF_FAST;
#else
    fast_flags |= MEMF_ANY;
#endif

    env = (struct FFBufferEnvelope *)host->fh_Alloc(
        sizeof(struct FFBufferEnvelope), fast_flags);
    if (env == NULL) {
        return NULL;
    }

    /* Same FFBM_* translation table as ff_buffer.c keeps. */
    data_flags = MEMF_PUBLIC | MEMF_CLEAR;
    switch (memclass) {
    case FFBM_CHIP:
        data_flags |= MEMF_CHIP;
        break;
    case FFBM_LOCAL:
#ifdef MEMF_LOCAL
        data_flags |= MEMF_LOCAL;
#else
        data_flags |= MEMF_ANY;
#endif
        break;
    case FFBM_FAST:
#ifdef MEMF_FAST
        data_flags |= MEMF_FAST;
#else
        data_flags |= MEMF_ANY;
#endif
        break;
    default:
        data_flags |= MEMF_ANY;
        break;
    }

    env->fbe_Buffer.fb_Data = host->fh_Alloc(capacity, data_flags);
    if (env->fbe_Buffer.fb_Data == NULL) {
        host->fh_Free(env, sizeof(struct FFBufferEnvelope));
        return NULL;
    }

    env->fbe_Msg.mn_Node.ln_Type = NT_MESSAGE;
    env->fbe_Msg.mn_Length = sizeof(struct FFBufferEnvelope);
    env->fbe_Msg.mn_ReplyPort = freeport;
    env->fbe_FreePort = freeport;
    env->fbe_Capacity = capacity;
    env->fbe_MemClass = memclass;

    env->fbe_Buffer.fb_Size = capacity;
    env->fbe_Buffer.fb_Type = FFBT_UNKNOWN;
    env->fbe_Buffer.fb_Flags = 0;
    FFTIME_SET_NONE(&env->fbe_Buffer.fb_Timestamp);
    env->fbe_Buffer.fb_MemClass = memclass;
    env->fbe_Buffer.fb_RefCount = 0;
    env->fbe_Buffer.fb_Envelope = (APTR)env;
    /*
     * Mirror the capacity into the buffer's own fb_Capacity so any
     * code that calls FFBufferFree() on a pool buffer (because it was
     * detached from the pool) still frees with the right size.
     * FFEnvelopeFree() above still uses fbe_Capacity, which is the
     * canonical source for envelope teardown.
     */
    env->fbe_Buffer.fb_Capacity = capacity;

    return env;
}

static VOID
FFEnvelopeFree(struct FFHost *host, struct FFBufferEnvelope *env)
{
    if (env == NULL) {
        return;
    }
    if (env->fbe_Buffer.fb_Data != NULL) {
        host->fh_Free(env->fbe_Buffer.fb_Data, env->fbe_Capacity);
        env->fbe_Buffer.fb_Data = NULL;
    }
    host->fh_Free(env, sizeof(struct FFBufferEnvelope));
}

struct FFBufferPool *
FFBufferPoolCreate(struct FastForwardBase *base, ULONG depth, ULONG capacity,
    UBYTE memclass, struct MsgPort *freeport)
{
    struct FFBufferPool *pool;
    struct FFBufferEnvelope *env;
    ULONG fast_flags;
    ULONG i;

    if (base == NULL || capacity == 0) {
        return NULL;
    }
    if (depth < FFPOOL_MIN_DEPTH) {
        depth = FFPOOL_MIN_DEPTH;
    }
    if (depth > FFPOOL_MAX_DEPTH) {
        depth = FFPOOL_MAX_DEPTH;
    }

    fast_flags = MEMF_PUBLIC | MEMF_CLEAR;
#ifdef MEMF_FAST
    fast_flags |= MEMF_FAST;
#else
    fast_flags |= MEMF_ANY;
#endif

    pool = (struct FFBufferPool *)AllocMem(sizeof(struct FFBufferPool),
        fast_flags);
    if (pool == NULL) {
        return NULL;
    }

    pool->fbp_Base = base;
    pool->fbp_Depth = depth;
    pool->fbp_Capacity = capacity;
    pool->fbp_MemClass = memclass;
    pool->fbp_OwnFreePort = 0;
    pool->fbp_FreePort = freeport;

    if (pool->fbp_FreePort == NULL) {
        pool->fbp_FreePort = CreateMsgPort();
        if (pool->fbp_FreePort == NULL) {
            FreeMem(pool, sizeof(struct FFBufferPool));
            return NULL;
        }
        pool->fbp_OwnFreePort = 1;
    }

    pool->fbp_Envelopes = (struct FFBufferEnvelope **)AllocMem(
        depth * sizeof(struct FFBufferEnvelope *), fast_flags);
    if (pool->fbp_Envelopes == NULL) {
        if (pool->fbp_OwnFreePort) {
            DeleteMsgPort(pool->fbp_FreePort);
        }
        FreeMem(pool, sizeof(struct FFBufferPool));
        return NULL;
    }

    /* Allocate, park each envelope on the free port so the producer
     * picks them up via GetMsg() the same way it would consume any
     * other reply. */
    for (i = 0; i < depth; i++) {
        env = FFEnvelopeAlloc(&base->fb_Host, capacity, memclass,
            pool->fbp_FreePort);
        if (env == NULL) {
            while (i-- > 0) {
                FFEnvelopeFree(&base->fb_Host, pool->fbp_Envelopes[i]);
            }
            FreeMem(pool->fbp_Envelopes,
                depth * sizeof(struct FFBufferEnvelope *));
            if (pool->fbp_OwnFreePort) {
                DeleteMsgPort(pool->fbp_FreePort);
            }
            FreeMem(pool, sizeof(struct FFBufferPool));
            return NULL;
        }
        env->fbe_Pool = (APTR)pool;
        pool->fbp_Envelopes[i] = env;
        PutMsg(pool->fbp_FreePort, (struct Message *)env);
    }

    return pool;
}

VOID
FFBufferPoolDestroy(struct FastForwardBase *base, struct FFBufferPool *pool)
{
    ULONG i;
    struct Message *msg;

    if (base == NULL || pool == NULL) {
        return;
    }

    /* Drain any envelopes still parked on the free port; the producer
     * task is already gone by the time this runs (FFGraphStop has
     * waited for it). */
    if (pool->fbp_FreePort != NULL) {
        while ((msg = GetMsg(pool->fbp_FreePort)) != NULL) {
            (void)msg;
        }
    }

    if (pool->fbp_Envelopes != NULL) {
        for (i = 0; i < pool->fbp_Depth; i++) {
            FFEnvelopeFree(&base->fb_Host, pool->fbp_Envelopes[i]);
        }
        FreeMem(pool->fbp_Envelopes,
            pool->fbp_Depth * sizeof(struct FFBufferEnvelope *));
    }

    if (pool->fbp_OwnFreePort && pool->fbp_FreePort != NULL) {
        DeleteMsgPort(pool->fbp_FreePort);
    }

    FreeMem(pool, sizeof(struct FFBufferPool));
}

/*
 * Block until either the pool has a free envelope or one of the
 * caller's signal bits fires (typically the quit signal). Returns the
 * acquired buffer or NULL if a non-pool signal woke us; the actual
 * signal mask that fired is written to *signals if non-NULL.
 */
struct FFBuffer *
FFBufferPoolAcquire(struct FFBufferPool *pool, ULONG sigmask, ULONG *signals)
{
    struct FFBufferEnvelope *env;
    ULONG poolmask;
    ULONG got;

    if (signals != NULL) {
        *signals = 0;
    }
    if (pool == NULL || pool->fbp_FreePort == NULL) {
        return NULL;
    }

    poolmask = 1UL << pool->fbp_FreePort->mp_SigBit;

    for (;;) {
        env = (struct FFBufferEnvelope *)GetMsg(pool->fbp_FreePort);
        if (env != NULL) {
            env->fbe_Buffer.fb_RefCount = 1;
            env->fbe_Buffer.fb_Flags = 0;
            env->fbe_Buffer.fb_Size = env->fbe_Capacity;
            env->fbe_Buffer.fb_Offset = 0;
            return &env->fbe_Buffer;
        }
        got = Wait(poolmask | sigmask);
        if ((got & sigmask) != 0) {
            if (signals != NULL) {
                *signals = got & sigmask;
            }
            /* Try one more drain in case the pool also fired. */
            env = (struct FFBufferEnvelope *)GetMsg(pool->fbp_FreePort);
            if (env != NULL) {
                env->fbe_Buffer.fb_RefCount = 1;
                env->fbe_Buffer.fb_Flags = 0;
                env->fbe_Buffer.fb_Size = env->fbe_Capacity;
                env->fbe_Buffer.fb_Offset = 0;
                return &env->fbe_Buffer;
            }
            return NULL;
        }
    }
}

VOID
FFBufferPoolRecycle(struct FastForwardBase *base, struct FFBuffer *buf)
{
    if (base == NULL) {
        return;
    }
    FFBufferRelease(&base->fb_Host, buf);
}

ULONG
FFBufferPoolFreeSig(struct FFBufferPool *pool)
{
    if (pool == NULL || pool->fbp_FreePort == NULL) {
        return 0;
    }
    return 1UL << pool->fbp_FreePort->mp_SigBit;
}
