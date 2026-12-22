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
 * null_sink.c - bit-bucket sink for benchmarks and pipeline shape tests
 *
 * Discards every buffer pushed at it after counting the bytes. Reports
 * the running tally back to the host log on Close. Useful for:
 *
 *   - Measuring decoder throughput in isolation (run a graph with the
 *     real source/demux/codec but no real sink; the time spent is all
 *     decoder + bus traffic).
 *   - Smoke-testing a new demuxer/codec without an audible sink set
 *     up. The pipeline still runs end-to-end and EOF behaviour is
 *     observable via the FFCallbacks attached to the movie.
 *   - Capacity tests for the buffer pool: pushing into null.sink
 *     never blocks, so the upstream Pull rate is determined entirely
 *     by the producer.
 *
 * Counts are 64-bit (split into two ULONGs because we are C89 and
 * SAS/C does not provide a portable 64-bit integer); overflow on the
 * low half rolls into the high half. A 32-bit play would saturate at
 * ~4 GiB which is reachable in a long benchmark.
 */

#include <exec/types.h>
#include <exec/memory.h>
#include <proto/exec.h>
#include <proto/utility.h>
#include <proto/dos.h>

#include <libraries/ffplugin.h>
#include <libraries/fastforward.h>

#define FF_LOG_COMPONENT "null.sink"
#include <fastforward/ff_log.h>

struct NullSinkPriv {
    ULONG ns_BytesLo;
    ULONG ns_BytesHi;
    ULONG ns_Buffers;
    ULONG ns_Verbose;
};

static CONST_STRPTR NullTypes[] = {
    "any/any",
    NULL
};

const UBYTE version[] =
    "$VER: null.sink 0.1 (FastForward)";

static LONG FF_PLUGIN_ENTRY NullProbe(struct FFHost *host,
    struct FFProbe *probe);
static struct FFInstance *FF_PLUGIN_ENTRY NullOpen(struct FFHost *host);
static LONG FF_PLUGIN_ENTRY NullConfigure(struct FFInstance *inst,
    struct TagItem *tags);
static LONG FF_PLUGIN_ENTRY NullPush(struct FFInstance *inst,
    struct FFBuffer *buf);
static void FF_PLUGIN_ENTRY NullClose(struct FFInstance *inst);

struct FFPlugin NullSinkPlugin = {
    FF_PLUGIN_HEADER("org.amigazen.null.sink", FFK_SINK,
                     FFC_AUDIO | FFC_VIDEO | FFC_DATA | FFC_REENTRANT, 0, 1),
    "Bit-bucket sink (benchmark / smoke test)",
    NullTypes,
    NullProbe, NullOpen, NullConfigure,
    NullPush, NULL, NullClose,
    NULL, NULL, NULL, NULL
};

static LONG FF_PLUGIN_ENTRY
NullProbe(struct FFHost *host, struct FFProbe *probe)
{
    (void)host;
    (void)probe;
    /*
     * Score is intentionally low: a real sink (ahi.sink, cgx.sink,
     * etc.) should always win. null.sink is selected only when the
     * caller asks for it explicitly via tag, e.g. FFMT_Sink or by
     * binding null.sink directly through the Graph API.
     */
    return 1;
}

static struct FFInstance *FF_PLUGIN_ENTRY
NullOpen(struct FFHost *host)
{
    struct FFInstance *in;
    struct NullSinkPriv *priv;

    if (host == NULL) {
        return NULL;
    }

    in = (struct FFInstance *)host->fh_Alloc(sizeof(struct FFInstance),
        MEMF_CLEAR | MEMF_ANY);
    if (in == NULL) {
        return NULL;
    }

    priv = (struct NullSinkPriv *)host->fh_Alloc(
        sizeof(struct NullSinkPriv), MEMF_CLEAR | MEMF_ANY);
    if (priv == NULL) {
        host->fh_Free(in, sizeof(struct FFInstance));
        return NULL;
    }

    priv->ns_BytesLo = 0;
    priv->ns_BytesHi = 0;
    priv->ns_Buffers = 0;
    priv->ns_Verbose = 0;

    in->fi_Plugin = &NullSinkPlugin;
    in->fi_Host = host;
    in->fi_Private = priv;

    /* Confirms which sink the registry chose. */
    FFPLogDebug(host, "Open inst=%lx", (ULONG)in);
    return in;
}

static LONG FF_PLUGIN_ENTRY
NullConfigure(struct FFInstance *inst, struct TagItem *tags)
{
    struct NullSinkPriv *priv;
    struct TagItem *t;

    if (inst == NULL || inst->fi_Private == NULL) {
        return -1;
    }
    priv = (struct NullSinkPriv *)inst->fi_Private;

    /*
     * FFT_LogLevel acts as the verbosity dial: any level >= FFLOG_INFO
     * makes Close() log its stats line at INFO (else DEBUG). Apps
     * building a benchmark graph pass it explicitly via the codec /
     * sink configure tags, e.g.:
     *
     *   struct TagItem cfg[] = {
     *       { FFT_LogLevel, FFLOG_INFO },
     *       { TAG_DONE,     0 }
     *   };
     */
    if (tags != NULL) {
        for (t = tags; t->ti_Tag != TAG_DONE; t++) {
            if (t->ti_Tag == FFT_LogLevel) {
                if ((ULONG)t->ti_Data >= FFLOG_INFO) {
                    priv->ns_Verbose = 1;
                }
            }
        }
    }
    return 0;
}

static LONG FF_PLUGIN_ENTRY
NullPush(struct FFInstance *inst, struct FFBuffer *buf)
{
    struct NullSinkPriv *priv;
    ULONG addlo;
    ULONG newlo;

    if (inst == NULL || inst->fi_Private == NULL || buf == NULL) {
        return -1;
    }
    priv = (struct NullSinkPriv *)inst->fi_Private;

    addlo = buf->fb_Size;
    newlo = priv->ns_BytesLo + addlo;
    if (newlo < priv->ns_BytesLo) {
        priv->ns_BytesHi += 1;
    }
    priv->ns_BytesLo = newlo;
    priv->ns_Buffers += 1;
    return 0;
}

static void FF_PLUGIN_ENTRY
NullClose(struct FFInstance *inst)
{
    struct FFHost *host;
    struct NullSinkPriv *priv;

    if (inst == NULL) {
        return;
    }
    host = inst->fi_Host;
    priv = (struct NullSinkPriv *)inst->fi_Private;

    if (priv != NULL) {
        if (priv->ns_Verbose != 0) {
            FFPLogInfo(host, "Close buffers=%lu bytesHi=%lu bytesLo=%lu",
                priv->ns_Buffers, priv->ns_BytesHi, priv->ns_BytesLo);
        } else {
            FFPLogDebug(host, "Close buffers=%lu bytesHi=%lu bytesLo=%lu",
                priv->ns_Buffers, priv->ns_BytesHi, priv->ns_BytesLo);
        }
        host->fh_Free(priv, sizeof(struct NullSinkPriv));
    }
    host->fh_Free(inst, sizeof(struct FFInstance));
}
