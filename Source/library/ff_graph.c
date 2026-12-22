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
 * ff_graph.c - first-class Graph / Element / Pad implementation.
 *
 * GStreamer / DirectShow / QuickTime concepts, Amiga implementation.
 *
 *   - FFGraph     bin of FFElements + a master FFClock
 *   - FFElement   plugin instance with named pads
 *   - FFPad       FFPD_SRC or FFPD_SINK port; carries a typed format
 *
 * For MVP we run linear chains: every src pad must link to exactly one
 * sink pad on the next element. This is enough for player, transcoder
 * and most NLE timelines (mixers/compositors are themselves elements
 * with multiple sink pads). Branching and complex routing land in v2.
 */

#include <exec/types.h>
#include <exec/memory.h>
#include <exec/lists.h>
#include <proto/exec.h>
#include <proto/dos.h>
#include <proto/utility.h>
#include <proto/alib.h>     /* NewList */

#include <libraries/ffplugin.h>
#include <libraries/fastforward.h>
#include <fastforward/ff_internal.h>
#include <fastforward/ff_builtin.h>

extern struct Library  *UtilityBase;
extern struct FFPlugin  FFCallbackSinkPlugin;

static void FFElementInitPads(struct FFElement *element);
static struct FFElement *FFElementCreate(struct FastForwardBase *base,
    struct FFGraph *graph, struct FFPlugin *plugin);
static void FFElementDestroy(struct FastForwardBase *base,
    struct FFElement *element);
static LONG FFElementOpenInstance(struct FastForwardBase *base,
    struct FFElement *element);

static struct FFElement *FFFindFirstByKind(struct FFGraph *graph, UWORD kind);

/* ----- Graph ----- */

struct FFGraph *
FFGraphCreate(struct FastForwardBase *base, struct TagItem *tags)
{
    struct FFGraph *g;

    if (base == NULL) {
        return NULL;
    }

    g = (struct FFGraph *)AllocMem(sizeof(struct FFGraph),
        MEMF_CLEAR | MEMF_ANY);
    if (g == NULL) {
        return NULL;
    }

    g->fg_Base = base;
    NewList(&g->fg_Elements);
    g->fg_State = FFMS_STOPPED;
    g->fg_Client = FFClientCurrent(base);
    FFHostInitGraph(base, &g->fg_Host, g);

    if (tags != NULL) {
        g->fg_Clock = (struct FFClock *)GetTagData(FFMT_Clock, 0UL, tags);
    }

    AddTail(&base->fb_Graphs, &g->fg_Node);

    return g;
}

void
FFGraphDestroy(struct FastForwardBase *base, struct FFGraph *graph)
{
    struct Node *n;
    struct Node *n2;

    if (base == NULL || graph == NULL) {
        return;
    }

    n = graph->fg_Elements.lh_Head;
    while (n->ln_Succ != NULL) {
        n2 = n->ln_Succ;
        FFElementDestroy(base, (struct FFElement *)n);
        n = n2;
    }

    if (graph->fg_OwnsClock && graph->fg_Clock != NULL) {
        FFClockDestroy(base, graph->fg_Clock);
        graph->fg_Clock = NULL;
    }

    Remove(&graph->fg_Node);
    /*
     * Freed with the graph: every element (and so every plugin instance
     * holding fi_Host = &graph->fg_Host) was closed above, and plugins
     * keep no host pointer beyond the call or instance it was given for
     * (see <libraries/ffplugin.h>).
     */
    FreeMem(graph, sizeof(struct FFGraph));
}

/* ----- Element ----- */

static void
FFElementInitPads(struct FFElement *element)
{
    UBYTE i;
    UBYTE direction;
    STRPTR name;

    if (element == NULL || element->fe_Plugin == NULL) {
        return;
    }

    /*
     * Pads per kind:
     *   SOURCE: src
     *   DEMUX : sink, src
     *   CODEC : sink, src
     *   FILTER: sink, src
     *   SINK  : sink
     *   MUX   : sink, src
     */
    switch (element->fe_Plugin->p_Kind) {
    case FFK_SOURCE:
        element->fe_PadCount = 1;
        break;
    case FFK_SINK:
        element->fe_PadCount = 1;
        break;
    case FFK_DEMUX:
    case FFK_CODEC:
    case FFK_FILTER:
    case FFK_MUX:
        element->fe_PadCount = 2;
        break;
    default:
        element->fe_PadCount = 0;
        break;
    }

    for (i = 0; i < element->fe_PadCount; i++) {
        if (element->fe_Plugin->p_Kind == FFK_SOURCE) {
            direction = FFPD_SRC;
            name = (STRPTR)FFPAD_SRC;
        } else if (element->fe_Plugin->p_Kind == FFK_SINK) {
            direction = FFPD_SINK;
            name = (STRPTR)FFPAD_SINK;
        } else {
            if (i == 0) {
                direction = FFPD_SINK;
                name = (STRPTR)FFPAD_SINK;
            } else {
                direction = FFPD_SRC;
                name = (STRPTR)FFPAD_SRC;
            }
        }
        element->fe_Pads[i].fp_Element = element;
        element->fe_Pads[i].fp_Direction = direction;
        element->fe_Pads[i].fp_Name = name;
        element->fe_Pads[i].fp_Linked = 0;
        element->fe_Pads[i].fp_Peer = NULL;
        element->fe_Pads[i].fp_Caps = element->fe_Plugin->p_Caps;
    }
}

static struct FFElement *
FFElementCreate(struct FastForwardBase *base, struct FFGraph *graph,
    struct FFPlugin *plugin)
{
    struct FFElement *e;

    if (base == NULL || graph == NULL || plugin == NULL) {
        return NULL;
    }

    e = (struct FFElement *)AllocMem(sizeof(struct FFElement),
        MEMF_CLEAR | MEMF_ANY);
    if (e == NULL) {
        return NULL;
    }

    e->fe_Graph = graph;
    e->fe_Plugin = plugin;
    e->fe_Name = plugin->p_Description;
    e->fe_Active = 0;

    FFElementInitPads(e);

    AddTail(&graph->fg_Elements, &e->fe_Node);

    return e;
}

static LONG
FFElementOpenInstance(struct FastForwardBase *base, struct FFElement *element)
{
    struct FFInstance *inst;

    if (element == NULL || element->fe_Plugin == NULL) {
        return -1;
    }
    if (element->fe_Plugin->p_Open == NULL) {
        return -1;
    }
    if (element->fe_Instance != NULL) {
        return 0;
    }

    inst = element->fe_Plugin->p_Open(&element->fe_Graph->fg_Host);
    if (inst == NULL) {
        return -1;
    }

    element->fe_Instance = inst;
    element->fe_Instance->fi_Clock = element->fe_Graph->fg_Clock;
    element->fe_Instance->fi_Element = element;

    return 0;
}

static void
FFElementDestroy(struct FastForwardBase *base, struct FFElement *element)
{
    UBYTE i;

    if (base == NULL || element == NULL) {
        return;
    }

    for (i = 0; i < element->fe_PadCount; i++) {
        FFPadUnlink(base, &element->fe_Pads[i]);
    }

    if (element->fe_Instance != NULL && element->fe_Plugin != NULL &&
        element->fe_Plugin->p_Close != NULL) {
        element->fe_Plugin->p_Close(element->fe_Instance);
    }
    element->fe_Instance = NULL;

    Remove(&element->fe_Node);
    FreeMem(element, sizeof(struct FFElement));
}

struct FFElement *
FFGraphAddElement(struct FastForwardBase *base, struct FFGraph *graph,
    struct TagItem *tags)
{
    struct FFPlugin *plugin;
    CONST_STRPTR pname;
    UWORD kind;
    CONST_STRPTR name;
    CONST_STRPTR mime;
    struct FFCallbacks *cb;
    APTR userdata;
    struct FFElement *e;
    UBYTE noconfigure;
    ULONG runmode;
    ULONG stacksize;
    BYTE  taskpri;
    UBYTE syncconductor;

    if (base == NULL || graph == NULL) {
        return NULL;
    }

    plugin = (struct FFPlugin *)GetTagData(FFE_Plugin, 0UL, tags);
    pname = (CONST_STRPTR)GetTagData(FFE_PluginName, 0UL, tags);
    kind = (UWORD)GetTagData(FFE_Kind, 0UL, tags);
    name = (CONST_STRPTR)GetTagData(FFE_Name, 0UL, tags);
    mime = (CONST_STRPTR)GetTagData(FFE_Mime, 0UL, tags);
    cb = (struct FFCallbacks *)GetTagData(FFE_Callbacks, 0UL, tags);
    userdata = (APTR)GetTagData(FFE_UserData, 0UL, tags);
    noconfigure = (UBYTE)GetTagData(FFE_NoAutoConfigure, 0UL, tags);
    runmode = GetTagData(FFE_RunMode, FFER_INLINE, tags);
    stacksize = GetTagData(FFE_StackSize, 0UL, tags);
    taskpri = (BYTE)(LONG)GetTagData(FFE_TaskPriority, 0UL, tags);
    syncconductor = (UBYTE)GetTagData(FFE_SyncToConductor, 0UL, tags);

    if (plugin == NULL) {
        if (pname != NULL) {
            plugin = FFRegistryFindByPluginName(base, pname);
        } else if (name != NULL) {
            plugin = FFRegistryFindByName(base, name);
        } else if (mime != NULL && kind != 0) {
            plugin = FFRegistryFindByMime(base, kind, mime);
        } else if (kind != 0) {
            plugin = FFRegistryFindByKind(base, kind);
        }
    }

    if (plugin == NULL && cb != NULL) {
        plugin = &FFCallbackSinkPlugin;
    }

    if (plugin == NULL) {
        return NULL;
    }

    e = FFElementCreate(base, graph, plugin);
    if (e == NULL) {
        return NULL;
    }

    e->fe_Callbacks = cb;
    e->fe_UserData = userdata;
    e->fe_RunMode = (UBYTE)runmode;
    e->fe_StackSize = stacksize;
    e->fe_TaskPri = taskpri;
    e->fe_SyncToConductor = syncconductor;
    e->fe_QuitSig = -1;
    e->fe_AlarmSig = -1;

    if (FFElementOpenInstance(base, e) < 0) {
        FFElementDestroy(base, e);
        return NULL;
    }

    if (cb != NULL && e->fe_Plugin->p_Configure != NULL && !noconfigure) {
        struct TagItem cb_tags[3];
        cb_tags[0].ti_Tag = FFE_Callbacks;
        cb_tags[0].ti_Data = (ULONG)cb;
        cb_tags[1].ti_Tag = FFE_UserData;
        cb_tags[1].ti_Data = (ULONG)userdata;
        cb_tags[2].ti_Tag = TAG_DONE;
        cb_tags[2].ti_Data = 0;
        e->fe_Plugin->p_Configure(e->fe_Instance, cb_tags);
    }

    if (kind == FFK_SINK || (e->fe_Plugin->p_Caps & FFC_AUDIO)) {
        if (graph->fg_AudioSink == NULL && e->fe_Plugin->p_Kind == FFK_SINK) {
            graph->fg_AudioSink = e;
        }
    }
    if (e->fe_Plugin->p_Caps & FFC_VIDEO) {
        if (graph->fg_VideoSink == NULL && e->fe_Plugin->p_Kind == FFK_SINK) {
            graph->fg_VideoSink = e;
        }
    }

    return e;
}

void
FFGraphRemoveElement(struct FastForwardBase *base, struct FFElement *element)
{
    if (base == NULL || element == NULL) {
        return;
    }

    if (element->fe_Graph != NULL) {
        if (element->fe_Graph->fg_AudioSink == element) {
            element->fe_Graph->fg_AudioSink = NULL;
        }
        if (element->fe_Graph->fg_VideoSink == element) {
            element->fe_Graph->fg_VideoSink = NULL;
        }
    }

    FFElementDestroy(base, element);
}

LONG
FFGraphConfigureElement(struct FastForwardBase *base,
    struct FFElement *element, struct TagItem *tags)
{
    if (base == NULL || element == NULL ||
        element->fe_Plugin == NULL || element->fe_Instance == NULL) {
        return -1;
    }
    if (element->fe_Plugin->p_Configure == NULL) {
        return 0;
    }
    return element->fe_Plugin->p_Configure(element->fe_Instance, tags);
}

/* ----- Pad ----- */

struct FFPad *
FFElementGetPad(struct FFElement *element, CONST_STRPTR name)
{
    UBYTE i;

    if (element == NULL || name == NULL) {
        return NULL;
    }

    for (i = 0; i < element->fe_PadCount; i++) {
        if (element->fe_Pads[i].fp_Name != NULL &&
            FFStrEqual(element->fe_Pads[i].fp_Name, name)) {
            return &element->fe_Pads[i];
        }
    }

    return NULL;
}

LONG
FFPadLink(struct FastForwardBase *base, struct FFPad *src, struct FFPad *dst)
{
    (void)base;

    if (src == NULL || dst == NULL) {
        return -1;
    }
    if (src->fp_Direction != FFPD_SRC || dst->fp_Direction != FFPD_SINK) {
        return -1;
    }
    if (src->fp_Linked || dst->fp_Linked) {
        return -1;
    }

    src->fp_Peer = dst;
    dst->fp_Peer = src;
    src->fp_Linked = 1;
    dst->fp_Linked = 1;

    return 0;
}

LONG
FFPadUnlink(struct FastForwardBase *base, struct FFPad *pad)
{
    (void)base;

    if (pad == NULL) {
        return -1;
    }
    if (pad->fp_Peer != NULL) {
        pad->fp_Peer->fp_Peer = NULL;
        pad->fp_Peer->fp_Linked = 0;
        pad->fp_Peer = NULL;
    }
    pad->fp_Linked = 0;
    return 0;
}

/* ----- Run loop ----- */

static struct FFElement *
FFFindFirstByKind(struct FFGraph *graph, UWORD kind)
{
    struct Node *n;
    struct FFElement *e;

    if (graph == NULL) {
        return NULL;
    }

    for (n = graph->fg_Elements.lh_Head; n->ln_Succ != NULL; n = n->ln_Succ) {
        e = (struct FFElement *)n;
        if (e->fe_Plugin != NULL && e->fe_Plugin->p_Kind == kind) {
            return e;
        }
    }
    return NULL;
}

LONG
FFGraphRun(struct FastForwardBase *base, struct FFGraph *graph)
{
    struct Node *n;
    struct FFElement *e;
    struct FFPipeline *pipe;
    BOOL any_task;

    if (base == NULL || graph == NULL) {
        return -1;
    }

    /*
     * Per-stage trace so a graph that drops audio is identifiable from
     * the log alone: was FFGraphRun reached, did it descend into
     * FFPipelineRun, or did it return without doing useful work.
     */
    FF_TRACE((base, "graph", "run graph=%lx linearPipe=%lx",
        (ULONG)graph, (ULONG)graph->fg_LinearPipe));

    /* If any element opted into FFER_TASK / FFER_PROCESS, start every
     * such task before falling through to the linear pipeline. The
     * INLINE pipeline runs on the caller's task as before; the
     * task-mode elements run alongside it driven by their pad ports.
     * Mixed mode is intentional: small graphs stay single-thread for
     * lowest overhead, complex ones spread across tasks for true
     * BeOS-style concurrency. */
    any_task = FALSE;
    for (n = graph->fg_Elements.lh_Head; n->ln_Succ != NULL; n = n->ln_Succ) {
        e = (struct FFElement *)n;
        if (e->fe_RunMode != FFER_INLINE) {
            if (FFElementStartTask(base, e) < 0) {
                /* Roll back any tasks we already started. */
                struct Node *m;
                struct FFElement *e2;
                for (m = graph->fg_Elements.lh_Head; m != n;
                    m = m->ln_Succ) {
                    e2 = (struct FFElement *)m;
                    if (e2->fe_RunMode != FFER_INLINE) {
                        FFElementStopTask(base, e2);
                    }
                }
                return -1;
            }
            any_task = TRUE;
        }
    }

    if (graph->fg_LinearPipe != NULL) {
        pipe = graph->fg_LinearPipe;
        /*
         * The movie clock is owned by the graph, but the parallel video
         * chain runs from the pipeline object in a separate Process.
         * Keep the graph back-pointer and each already-open instance's
         * fi_Clock refreshed immediately before run. This is deliberately
         * a run-time invariant, not only a build-time convenience: class
         * libraries such as player.gadget can open/retarget a movie long
         * before the user presses Play, and sync must not depend on which
         * build path most recently touched the pipeline.
         */
        pipe->p_Graph = graph;
        if (graph->fg_Clock != NULL) {
            if (pipe->pn_Source.pn_Instance != NULL) {
                pipe->pn_Source.pn_Instance->fi_Clock = graph->fg_Clock;
            }
            if (pipe->pn_Demux.pn_Instance != NULL) {
                pipe->pn_Demux.pn_Instance->fi_Clock = graph->fg_Clock;
            }
            if (pipe->pn_Codec.pn_Instance != NULL) {
                pipe->pn_Codec.pn_Instance->fi_Clock = graph->fg_Clock;
            }
            if (pipe->pn_Sink.pn_Instance != NULL) {
                pipe->pn_Sink.pn_Instance->fi_Clock = graph->fg_Clock;
            }
            if (pipe->pn_VideoDemux.pn_Instance != NULL) {
                pipe->pn_VideoDemux.pn_Instance->fi_Clock = graph->fg_Clock;
            }
            if (pipe->pn_VideoCodec.pn_Instance != NULL) {
                pipe->pn_VideoCodec.pn_Instance->fi_Clock = graph->fg_Clock;
            }
            if (pipe->pn_VideoSink.pn_Instance != NULL) {
                pipe->pn_VideoSink.pn_Instance->fi_Clock = graph->fg_Clock;
            }
        }
        FF_TRACE((base, "graph", "run -> pipeline pipe=%lx clock=%lx",
            (ULONG)pipe, (ULONG)graph->fg_Clock));
        return FFPipelineRun(base, pipe);
    }
    if (any_task) {
        /* Pure task-mode graph: caller drives via the message ports
         * directly; FFGraphRun returns immediately, FFGraphStop tears
         * down the tasks. */
        FFLogDebug(base, "graph", "run: pure task-mode graph");
        return 0;
    }
    FFLogError(base, "graph", "run: no linear pipe and no task elements");
    return -1;
}

void
FFGraphStop(struct FastForwardBase *base, struct FFGraph *graph)
{
    struct Node *n;
    struct FFElement *e;

    if (base == NULL || graph == NULL) {
        return;
    }
    if (graph->fg_LinearPipe != NULL) {
        FFPipelineStop(base, graph->fg_LinearPipe);
    }
    for (n = graph->fg_Elements.lh_Head; n->ln_Succ != NULL; n = n->ln_Succ) {
        e = (struct FFElement *)n;
        if (e->fe_RunMode != FFER_INLINE) {
            FFElementStopTask(base, e);
        }
    }
}

/*
 * Build a linear file -> demux -> codec -> sink graph reusing the
 * pipeline machinery. All elements are exposed as FFElement nodes so
 * applications can introspect or replace pieces (e.g. swap the AHI sink
 * for a callback sink for waveform display).
 */
struct FFGraph *
FFGraphBuildFromFile(struct FastForwardBase *base, CONST_STRPTR path,
    struct TagItem *tags)
{
    struct FFGraph *g;
    struct FFPipeline *pipe;
    struct FFElement *src;
    struct FFElement *demux;
    struct FFElement *codec;
    struct FFElement *sink;

    if (base == NULL || path == NULL) {
        return NULL;
    }

    g = FFGraphCreate(base, tags);
    if (g == NULL) {
        return NULL;
    }

    pipe = FFPipelineCreate(base, tags);
    if (pipe == NULL) {
        FFGraphDestroy(base, g);
        return NULL;
    }
    pipe->p_Graph = g;
    g->fg_LinearPipe = pipe;

    if (FFPipelineBuildFromFile(base, pipe, path) < 0) {
        FFPipelineDestroy(base, pipe);
        g->fg_LinearPipe = NULL;
        FFGraphDestroy(base, g);
        return NULL;
    }

    /*
     * Wrap the four pipeline nodes as FFElements so that the application
     * sees a consistent Graph view. The element shares the existing
     * FFInstance allocated by FFPipelineBuildFromFile via pn_*.
     */
    src = (struct FFElement *)AllocMem(sizeof(struct FFElement),
        MEMF_CLEAR | MEMF_ANY);
    demux = (struct FFElement *)AllocMem(sizeof(struct FFElement),
        MEMF_CLEAR | MEMF_ANY);
    codec = (struct FFElement *)AllocMem(sizeof(struct FFElement),
        MEMF_CLEAR | MEMF_ANY);
    sink = (struct FFElement *)AllocMem(sizeof(struct FFElement),
        MEMF_CLEAR | MEMF_ANY);

    if (src == NULL || demux == NULL || codec == NULL || sink == NULL) {
        if (src != NULL) FreeMem(src, sizeof(struct FFElement));
        if (demux != NULL) FreeMem(demux, sizeof(struct FFElement));
        if (codec != NULL) FreeMem(codec, sizeof(struct FFElement));
        if (sink != NULL) FreeMem(sink, sizeof(struct FFElement));
        FFPipelineDestroy(base, pipe);
        g->fg_LinearPipe = NULL;
        FFGraphDestroy(base, g);
        return NULL;
    }

    src->fe_Graph = g;
    src->fe_Plugin = pipe->pn_Source.pn_Plugin;
    src->fe_Instance = pipe->pn_Source.pn_Instance;
    src->fe_Name = src->fe_Plugin ? src->fe_Plugin->p_Description : NULL;
    FFElementInitPads(src);
    AddTail(&g->fg_Elements, &src->fe_Node);
    pipe->pn_Source.pn_Element = src;

    demux->fe_Graph = g;
    demux->fe_Plugin = pipe->pn_Demux.pn_Plugin;
    demux->fe_Instance = pipe->pn_Demux.pn_Instance;
    demux->fe_Name = demux->fe_Plugin ? demux->fe_Plugin->p_Description : NULL;
    FFElementInitPads(demux);
    AddTail(&g->fg_Elements, &demux->fe_Node);
    pipe->pn_Demux.pn_Element = demux;

    codec->fe_Graph = g;
    codec->fe_Plugin = pipe->pn_Codec.pn_Plugin;
    codec->fe_Instance = pipe->pn_Codec.pn_Instance;
    codec->fe_Name = codec->fe_Plugin ? codec->fe_Plugin->p_Description : NULL;
    FFElementInitPads(codec);
    AddTail(&g->fg_Elements, &codec->fe_Node);
    pipe->pn_Codec.pn_Element = codec;

    sink->fe_Graph = g;
    sink->fe_Plugin = pipe->pn_Sink.pn_Plugin;
    sink->fe_Instance = pipe->pn_Sink.pn_Instance;
    sink->fe_Name = sink->fe_Plugin ? sink->fe_Plugin->p_Description : NULL;
    FFElementInitPads(sink);
    AddTail(&g->fg_Elements, &sink->fe_Node);
    pipe->pn_Sink.pn_Element = sink;

    g->fg_AudioSink = sink;

    FFPadLink(base, &src->fe_Pads[0], &demux->fe_Pads[0]);
    FFPadLink(base, &demux->fe_Pads[1], &codec->fe_Pads[0]);
    FFPadLink(base, &codec->fe_Pads[1], &sink->fe_Pads[0]);

    /*
     * Optional video branch: wrap demux/codec/sink as elements so
     * FFMT_PipelineVideoSink and FFMT_AVDrift can see live stats.
     */
    /*
     * Phase 2: the video branch is codec + sink fed by the router from
     * the single demuxer, so pn_VideoDemux is normally NULL and gets no
     * element of its own.
     */
    if (pipe->pn_VideoSink.pn_Instance != NULL &&
        pipe->pn_VideoCodec.pn_Instance != NULL) {
        struct FFElement *vdemux;
        struct FFElement *vcodec;
        struct FFElement *vsink;

        vdemux = (struct FFElement *)AllocMem(sizeof(struct FFElement),
            MEMF_CLEAR | MEMF_ANY);
        vcodec = (struct FFElement *)AllocMem(sizeof(struct FFElement),
            MEMF_CLEAR | MEMF_ANY);
        vsink = (struct FFElement *)AllocMem(sizeof(struct FFElement),
            MEMF_CLEAR | MEMF_ANY);
        if (vdemux != NULL && vcodec != NULL && vsink != NULL) {
            if (pipe->pn_VideoDemux.pn_Instance != NULL) {
                vdemux->fe_Graph = g;
                vdemux->fe_Plugin = pipe->pn_VideoDemux.pn_Plugin;
                vdemux->fe_Instance = pipe->pn_VideoDemux.pn_Instance;
                vdemux->fe_Name = vdemux->fe_Plugin ?
                    vdemux->fe_Plugin->p_Description : NULL;
                FFElementInitPads(vdemux);
                AddTail(&g->fg_Elements, &vdemux->fe_Node);
                pipe->pn_VideoDemux.pn_Element = vdemux;
                pipe->pn_VideoDemux.pn_Instance->fi_Element = vdemux;
            } else {
                FreeMem(vdemux, sizeof(struct FFElement));
                vdemux = NULL;
            }

            vcodec->fe_Graph = g;
            vcodec->fe_Plugin = pipe->pn_VideoCodec.pn_Plugin;
            vcodec->fe_Instance = pipe->pn_VideoCodec.pn_Instance;
            vcodec->fe_Name = vcodec->fe_Plugin ?
                vcodec->fe_Plugin->p_Description : NULL;
            FFElementInitPads(vcodec);
            AddTail(&g->fg_Elements, &vcodec->fe_Node);
            pipe->pn_VideoCodec.pn_Element = vcodec;
            pipe->pn_VideoCodec.pn_Instance->fi_Element = vcodec;
            g->fg_VideoCodecElem = vcodec;

            vsink->fe_Graph = g;
            vsink->fe_Plugin = pipe->pn_VideoSink.pn_Plugin;
            vsink->fe_Instance = pipe->pn_VideoSink.pn_Instance;
            vsink->fe_Name = vsink->fe_Plugin ?
                vsink->fe_Plugin->p_Description : NULL;
            FFElementInitPads(vsink);
            AddTail(&g->fg_Elements, &vsink->fe_Node);
            pipe->pn_VideoSink.pn_Element = vsink;
            pipe->pn_VideoSink.pn_Instance->fi_Element = vsink;
            g->fg_VideoSink = vsink;
        } else {
            if (vdemux != NULL) {
                FreeMem(vdemux, sizeof(struct FFElement));
            }
            if (vcodec != NULL) {
                FreeMem(vcodec, sizeof(struct FFElement));
            }
            if (vsink != NULL) {
                FreeMem(vsink, sizeof(struct FFElement));
            }
        }
    }

    /*
     * Sanity trace after the Graph wraps the four pipeline nodes.
     * If FFPipelineBuildFromFile reports four valid instance pointers
     * and this line shows any of them as zero, the corruption is
     * inside the wrap; if both reports agree but FFRunAudioChain sees
     * zeros, the corruption is between Graph build and play.
     */
    FFLogDebug(base, "graph", "built src=%lx demux=%lx codec=%lx sink=%lx"
        " vdemux=%lx vcodec=%lx vsink=%lx",
        (ULONG)pipe->pn_Source.pn_Instance,
        (ULONG)pipe->pn_Demux.pn_Instance,
        (ULONG)pipe->pn_Codec.pn_Instance,
        (ULONG)pipe->pn_Sink.pn_Instance,
        (ULONG)pipe->pn_VideoDemux.pn_Instance,
        (ULONG)pipe->pn_VideoCodec.pn_Instance,
        (ULONG)pipe->pn_VideoSink.pn_Instance);

    return g;
}

struct FFGraph *
FFGraphBuildFromMemory(struct FastForwardBase *base, APTR data, ULONG size,
    struct TagItem *tags)
{
    struct FFGraph *g;
    struct FFPipeline *pipe;
    struct FFProbe probe;
    struct FFElement *src;
    struct FFElement *demux;
    struct FFElement *codec;
    struct FFElement *sink;

    if (base == NULL || data == NULL || size == 0) {
        return NULL;
    }

    if (!FFSniffBuffer(data, size, &probe)) {
        return NULL;
    }

    g = FFGraphCreate(base, tags);
    if (g == NULL) {
        return NULL;
    }

    pipe = FFPipelineCreate(base, tags);
    if (pipe == NULL) {
        FFGraphDestroy(base, g);
        return NULL;
    }
    pipe->p_Graph = g;
    g->fg_LinearPipe = pipe;

    if (FFPipelineBuildFromMemory(base, pipe, data, size, &probe) < 0) {
        FFPipelineDestroy(base, pipe);
        g->fg_LinearPipe = NULL;
        FFGraphDestroy(base, g);
        return NULL;
    }

    src = (struct FFElement *)AllocMem(sizeof(struct FFElement),
        MEMF_CLEAR | MEMF_ANY);
    demux = (struct FFElement *)AllocMem(sizeof(struct FFElement),
        MEMF_CLEAR | MEMF_ANY);
    codec = (struct FFElement *)AllocMem(sizeof(struct FFElement),
        MEMF_CLEAR | MEMF_ANY);
    sink = (struct FFElement *)AllocMem(sizeof(struct FFElement),
        MEMF_CLEAR | MEMF_ANY);

    if (src == NULL || demux == NULL || codec == NULL || sink == NULL) {
        if (src != NULL) FreeMem(src, sizeof(struct FFElement));
        if (demux != NULL) FreeMem(demux, sizeof(struct FFElement));
        if (codec != NULL) FreeMem(codec, sizeof(struct FFElement));
        if (sink != NULL) FreeMem(sink, sizeof(struct FFElement));
        FFPipelineDestroy(base, pipe);
        g->fg_LinearPipe = NULL;
        FFGraphDestroy(base, g);
        return NULL;
    }

    src->fe_Graph = g;
    src->fe_Plugin = pipe->pn_Source.pn_Plugin;
    src->fe_Instance = pipe->pn_Source.pn_Instance;
    src->fe_Name = src->fe_Plugin ? src->fe_Plugin->p_Description : NULL;
    FFElementInitPads(src);
    AddTail(&g->fg_Elements, &src->fe_Node);
    pipe->pn_Source.pn_Element = src;

    demux->fe_Graph = g;
    demux->fe_Plugin = pipe->pn_Demux.pn_Plugin;
    demux->fe_Instance = pipe->pn_Demux.pn_Instance;
    demux->fe_Name = demux->fe_Plugin ? demux->fe_Plugin->p_Description : NULL;
    FFElementInitPads(demux);
    AddTail(&g->fg_Elements, &demux->fe_Node);
    pipe->pn_Demux.pn_Element = demux;

    codec->fe_Graph = g;
    codec->fe_Plugin = pipe->pn_Codec.pn_Plugin;
    codec->fe_Instance = pipe->pn_Codec.pn_Instance;
    codec->fe_Name = codec->fe_Plugin ? codec->fe_Plugin->p_Description : NULL;
    FFElementInitPads(codec);
    AddTail(&g->fg_Elements, &codec->fe_Node);
    pipe->pn_Codec.pn_Element = codec;

    sink->fe_Graph = g;
    sink->fe_Plugin = pipe->pn_Sink.pn_Plugin;
    sink->fe_Instance = pipe->pn_Sink.pn_Instance;
    sink->fe_Name = sink->fe_Plugin ? sink->fe_Plugin->p_Description : NULL;
    FFElementInitPads(sink);
    AddTail(&g->fg_Elements, &sink->fe_Node);
    pipe->pn_Sink.pn_Element = sink;

    g->fg_AudioSink = sink;

    FFPadLink(base, &src->fe_Pads[0], &demux->fe_Pads[0]);
    FFPadLink(base, &demux->fe_Pads[1], &codec->fe_Pads[0]);
    FFPadLink(base, &codec->fe_Pads[1], &sink->fe_Pads[0]);

    return g;
}

LONG
FFElementGetAttrs(struct FastForwardBase *base, struct FFElement *element,
    struct TagItem *tags)
{
    struct TagItem *iter;
    struct TagItem *t;
    ULONG *p;

    (void)base;

    if (element == NULL || tags == NULL) {
        return -1;
    }

    iter = tags;
    while ((t = NextTagItem(&iter)) != NULL) {
        p = (ULONG *)t->ti_Data;
        if (p == NULL && t->ti_Tag != FFE_Name && t->ti_Tag != FFE_PluginName) {
            continue;
        }
        switch (t->ti_Tag) {
        case FFE_Name:
            *(STRPTR *)t->ti_Data = element->fe_Name;
            break;
        case FFE_Kind:
            if (element->fe_Plugin != NULL) {
                *p = element->fe_Plugin->p_Kind;
            }
            break;
        case FFE_PluginName:
            if (element->fe_Plugin != NULL) {
                *(CONST_STRPTR *)t->ti_Data = element->fe_Plugin->p_Name;
            }
            break;
        case FFE_PadCount:
            *p = element->fe_PadCount;
            break;
        case FFE_Active:
            *p = element->fe_Active;
            break;
        case FFE_Caps:
            if (element->fe_Plugin != NULL) {
                *p = element->fe_Plugin->p_Caps;
            }
            break;
        case FFE_UserData:
            *p = (ULONG)element->fe_UserData;
            break;
        case FFE_Description:
            /*
             * Plugin description is the human-readable name the FFPlugin
             * registered at compile time (eg. "audio.device Paula audio
             * sink"). Returns NULL when the element has no plugin attached
             * yet, which is rare but possible during graph teardown.
             */
            if (element->fe_Plugin != NULL) {
                *(STRPTR *)t->ti_Data = element->fe_Plugin->p_Description;
            } else {
                *(STRPTR *)t->ti_Data = NULL;
            }
            break;
        case FFE_PluginVersion:
            /*
             * Pack the plugin's version / revision into a single ULONG
             * (major in the high word, minor in the low word) so the
             * caller can print "%lu.%lu" without two extra GetAttr calls.
             * Zero when no plugin is attached.
             */
            if (element->fe_Plugin != NULL) {
                *p = ((ULONG)element->fe_Plugin->p_PluginVersion << 16) |
                     (ULONG)element->fe_Plugin->p_PluginRevision;
            } else {
                *p = 0;
            }
            break;
        case FFE_BuffersIn:
            *p = element->fe_BuffersIn;
            break;
        case FFE_BuffersOut:
            *p = element->fe_BuffersOut;
            break;
        case FFE_BytesIn:
            *p = element->fe_BytesIn;
            break;
        case FFE_BytesOut:
            *p = element->fe_BytesOut;
            break;
        default:
            break;
        }
    }
    return 0;
}

LONG
FFPadGetAttrs(struct FastForwardBase *base, struct FFPad *pad,
    struct TagItem *tags)
{
    struct TagItem *iter;
    struct TagItem *t;
    ULONG *p;
    UBYTE i;
    struct FFElement *element;

    (void)base;

    if (pad == NULL || tags == NULL) {
        return -1;
    }

    element = pad->fp_Element;

    iter = tags;
    while ((t = NextTagItem(&iter)) != NULL) {
        p = (ULONG *)t->ti_Data;
        if (p == NULL && t->ti_Tag != FFPA_Name && t->ti_Tag != FFPA_Peer &&
            t->ti_Tag != FFPA_AudioFormat && t->ti_Tag != FFPA_VideoFormat) {
            continue;
        }
        switch (t->ti_Tag) {
        case FFPA_Name:
            *(STRPTR *)t->ti_Data = pad->fp_Name;
            break;
        case FFPA_Direction:
            *p = pad->fp_Direction;
            break;
        case FFPA_Linked:
            *p = pad->fp_Linked;
            break;
        case FFPA_Peer:
            *(struct FFPad **)t->ti_Data = pad->fp_Peer;
            break;
        case FFPA_Caps:
            *p = pad->fp_Caps;
            break;
        case FFPA_AudioFormat:
            *(struct FFAudioFormat **)t->ti_Data = &pad->fp_Audio;
            break;
        case FFPA_VideoFormat:
            *(struct FFVideoFormat **)t->ti_Data = &pad->fp_Video;
            break;
        case FFPA_Index:
            *p = 0;
            if (element != NULL) {
                for (i = 0; i < element->fe_PadCount; i++) {
                    if (&element->fe_Pads[i] == pad) {
                        *p = i;
                        break;
                    }
                }
            }
            break;
        default:
            break;
        }
    }
    return 0;
}

struct FFElement *
FFGraphNewCallbackSink(struct FastForwardBase *base, struct FFGraph *graph,
    struct FFCallbacks *cb, struct TagItem *tags)
{
    struct TagItem ntags[5];
    UBYTE i;
    struct TagItem *iter;
    struct TagItem *t;

    if (base == NULL || graph == NULL || cb == NULL) {
        return NULL;
    }

    ntags[0].ti_Tag = FFE_Plugin;
    ntags[0].ti_Data = (ULONG)&FFCallbackSinkPlugin;
    ntags[1].ti_Tag = FFE_Callbacks;
    ntags[1].ti_Data = (ULONG)cb;
    ntags[2].ti_Tag = FFE_UserData;
    ntags[2].ti_Data = (ULONG)cb->cb_UserData;
    i = 3;

    if (tags != NULL) {
        iter = tags;
        while (i < 4 && (t = NextTagItem(&iter)) != NULL) {
            ntags[i] = *t;
            i++;
        }
    }
    ntags[i].ti_Tag = TAG_DONE;
    ntags[i].ti_Data = 0;

    return FFGraphAddElement(base, graph, ntags);
}
