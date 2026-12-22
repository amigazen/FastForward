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
 * ff_task.c - per-FFElement Task / Process and Conductor synchronisation.
 *
 * BeOS Media Kit ran one OS thread per node; that worked because BeOS
 * had cheap kernel threads. Amiga has cheap exec Tasks - the cost of
 * AddTask + AllocSignal is a handful of microseconds, the running
 * cost is a node on TaskWait, and IPC is PutMsg / GetMsg into a
 * MsgPort. So we do the same thing here.
 *
 * Lifecycle:
 *
 *   FFGraphRun ----> for each FFER_TASK / FFER_PROCESS element:
 *                       FFElementStartTask(base, element)
 *                          - allocates fe_QuitSig
 *                          - allocates fe_BufferPool on the output pad
 *                          - if FFE_SyncToConductor: FFElementCreatePlayer
 *                          - CreateNewProc -> task entry below
 *
 *   FFGraphStop ---> for each running task:
 *                       FFElementStopTask(base, element)
 *                          - Signal(fe_Task, 1<<fe_QuitSig)
 *                          - Wait for task to clear fe_TaskRunning
 *                          - destroy player, pool, signals
 *
 * Task entry FFElementTaskEntry pulls FFBuffer envelopes from its pool
 * (or, for sinks, its input port), invokes the plugin's Pull or Push,
 * forwards the result downstream, and ReplyMsgs the envelope back to
 * the appropriate free port. If FFE_SyncToConductor is set on the
 * element, the task also waits on PLAYER_AlarmSigBit so it wakes at
 * Conductor-defined frame boundaries instead of as fast as it can
 * push - the Amiga answer to BeOS BTimeSource pacing.
 */

#include <exec/types.h>
#include <exec/memory.h>
#include <exec/tasks.h>
#include <exec/ports.h>
#include <dos/dos.h>
#include <dos/dostags.h>
#include <libraries/realtime.h>

#include <proto/exec.h>
#include <proto/dos.h>
#include <proto/utility.h>
#include <proto/realtime.h>

#include <libraries/ffplugin.h>
#include <fastforward/ff_internal.h>

extern struct ExecBase    *SysBase;
extern struct DosLibrary  *DOSBase;
extern struct Library     *UtilityBase;
extern struct Library     *RealTimeBase;

/* Default task parameters (override via FFE_TaskPriority / FFE_StackSize). */
#define FF_TASK_DEFAULT_STACK   8192UL
#define FF_TASK_DEFAULT_PRI     0
#define FF_TASK_DEFAULT_DEPTH   4UL
#define FF_TASK_DEFAULT_BUFSIZE (16UL * 1024UL)

static VOID __SAVE_DS__ FFElementTaskEntry(VOID);

/*
 * Helper: locate the downstream input port for a producer's first
 * source pad. Used when starting the producer task to know where to
 * PutMsg outgoing buffers.
 */
static struct MsgPort *
FFElementDownstreamInPort(struct FFElement *element)
{
    UWORD i;
    struct FFPad *src;
    struct FFPad *peer;
    struct FFElement *down;

    if (element == NULL) {
        return NULL;
    }
    for (i = 0; i < element->fe_PadCount; i++) {
        src = &element->fe_Pads[i];
        if (src->fp_Direction != FFPD_SRC) {
            continue;
        }
        peer = src->fp_Peer;
        if (peer == NULL) {
            continue;
        }
        down = peer->fp_Element;
        if (down != NULL && down->fe_RunMode != FFER_INLINE) {
            return down->fe_InPort;
        }
    }
    return NULL;
}

/*
 * Allocate task plumbing: fe_QuitSig, fe_InPort, output pool. The
 * pool only exists for elements that *produce* data; pure sinks own
 * an input port but no output pool.
 */
static LONG
FFElementSetupPlumbing(struct FastForwardBase *base, struct FFElement *element)
{
    UWORD i;
    BOOL has_src;
    BOOL has_sink;

    has_src = FALSE;
    has_sink = FALSE;
    for (i = 0; i < element->fe_PadCount; i++) {
        if (element->fe_Pads[i].fp_Direction == FFPD_SRC) {
            has_src = TRUE;
        } else if (element->fe_Pads[i].fp_Direction == FFPD_SINK) {
            has_sink = TRUE;
        }
    }

    if (has_sink && element->fe_InPort == NULL) {
        element->fe_InPort = CreateMsgPort();
        if (element->fe_InPort == NULL) {
            return -1;
        }
    }

    if (has_src && element->fe_BufferPool == NULL) {
        element->fe_BufferPool = (APTR)FFBufferPoolCreate(base,
            FF_TASK_DEFAULT_DEPTH, FF_TASK_DEFAULT_BUFSIZE,
            FFBM_FAST, NULL);
        if (element->fe_BufferPool == NULL) {
            if (element->fe_InPort != NULL) {
                DeleteMsgPort(element->fe_InPort);
                element->fe_InPort = NULL;
            }
            return -1;
        }
    }

    return 0;
}

static VOID
FFElementTeardownPlumbing(struct FastForwardBase *base,
    struct FFElement *element)
{
    if (element->fe_BufferPool != NULL) {
        FFBufferPoolDestroy(base, (struct FFBufferPool *)element->fe_BufferPool);
        element->fe_BufferPool = NULL;
    }
    if (element->fe_InPort != NULL) {
        struct Message *msg;
        while ((msg = GetMsg(element->fe_InPort)) != NULL) {
            ReplyMsg(msg);
        }
        DeleteMsgPort(element->fe_InPort);
        element->fe_InPort = NULL;
    }
}

/*
 * realtime.library Player attached to the graph's master Conductor.
 * Wakes element->fe_Task on PLAYER_AlarmSigBit at the Conductor's
 * tick rate. This is the BeOS BTimeSource hookup, mapped onto the
 * Amiga primitive that actually exists.
 */
LONG
FFElementCreatePlayer(struct FastForwardBase *base, struct FFElement *element)
{
    struct TagItem ptags[10];
    UWORD i;
    APTR conductor;

    if (base == NULL || element == NULL) {
        return -1;
    }
    if (RealTimeBase == NULL || element->fe_Task == NULL) {
        return -1;
    }
    if (element->fe_AlarmSig < 0) {
        return -1;
    }

    conductor = NULL;
    if (element->fe_Graph != NULL && element->fe_Graph->fg_Clock != NULL) {
        conductor = element->fe_Graph->fg_Clock->fc_Conductor;
    }

    i = 0;
    if (conductor != NULL) {
        ptags[i].ti_Tag = PLAYER_Conductor;
        ptags[i].ti_Data = (ULONG)conductor;
        i++;
    }
    ptags[i].ti_Tag = PLAYER_Name;
    ptags[i].ti_Data = (ULONG)(element->fe_Name != NULL ?
        element->fe_Name : (STRPTR)"FFElement");
    i++;
    ptags[i].ti_Tag = PLAYER_AlarmSigTask;
    ptags[i].ti_Data = (ULONG)element->fe_Task;
    i++;
    ptags[i].ti_Tag = PLAYER_AlarmSigBit;
    ptags[i].ti_Data = (ULONG)element->fe_AlarmSig;
    i++;
    ptags[i].ti_Tag = PLAYER_Conducted;
    ptags[i].ti_Data = TRUE;
    i++;
    ptags[i].ti_Tag = TAG_DONE;
    ptags[i].ti_Data = 0;

    element->fe_Player = (APTR)CreatePlayerA(ptags);
    if (element->fe_Player == NULL) {
        return -1;
    }
    return 0;
}

VOID
FFElementDeletePlayer(struct FastForwardBase *base, struct FFElement *element)
{
    (VOID)base;
    if (element == NULL || element->fe_Player == NULL) {
        return;
    }
    if (RealTimeBase != NULL) {
        DeletePlayer((struct Player *)element->fe_Player);
    }
    element->fe_Player = NULL;
}

/*
 * Task entry. CreateNewProc launches a Process so plugins that need
 * dos.library calls (file source, AHI sink open) work without further
 * faff. The Process hands us the FFElement pointer via FindTask /
 * pr_Task.tc_UserData.
 *
 * __SAVE_DS__ is mandatory here: the freshly created Process starts
 * with an undefined A4, so before this body touches any of the
 * library's small-data symbols (statics, string literals, engine
 * globals, log facility tables) the compiler must reload A4 from
 * the baked-in small-data base. Without this the very first
 * intra-library call from the body will read garbage and crash.
 */
static VOID __SAVE_DS__
FFElementTaskEntry(VOID)
{
    struct Process *self;
    struct FFElement *element;
    struct FastForwardBase *base;
    struct FFPlugin *plug;
    struct FFInstance *inst;
    struct FFBufferPool *pool;
    struct MsgPort *inport;
    struct MsgPort *downport;
    struct FFBuffer *buf;
    struct FFBufferEnvelope *env;
    struct Message *msg;
    ULONG inmask;
    ULONG quitmask;
    ULONG alarmmask;
    ULONG signals;
    LONG err;
    UBYTE finished;

    self = (struct Process *)FindTask(NULL);
    element = (struct FFElement *)self->pr_Task.tc_UserData;
    if (element == NULL) {
        return;
    }
    base = element->fe_Graph != NULL ? element->fe_Graph->fg_Base : NULL;
    plug = element->fe_Plugin;
    inst = element->fe_Instance;
    pool = (struct FFBufferPool *)element->fe_BufferPool;
    inport = element->fe_InPort;
    downport = FFElementDownstreamInPort(element);

    quitmask = (element->fe_QuitSig >= 0) ?
        (1UL << element->fe_QuitSig) : 0;
    alarmmask = (element->fe_AlarmSig >= 0) ?
        (1UL << element->fe_AlarmSig) : 0;
    inmask = (inport != NULL) ? (1UL << inport->mp_SigBit) : 0;

    element->fe_TaskRunning = 1;
    finished = 0;

    while (finished == 0) {
        signals = 0;

        if (inport != NULL) {
            /* Consumer / filter / sink path: drain pending input. */
            while ((msg = GetMsg(inport)) != NULL) {
                env = (struct FFBufferEnvelope *)msg;
                buf = &env->fbe_Buffer;
                if (plug != NULL && plug->p_Push != NULL) {
                    err = plug->p_Push(inst, buf);
                    (VOID)err;
                }
                /* Refcount path: the plugin saw the buffer once; if it
                 * did not retain it, releasing here returns it to the
                 * upstream free port. */
                FFBufferRelease(&base->fb_Host, buf);
                if ((buf->fb_Flags & FFBF_EOF) != 0) {
                    finished = 1;
                    break;
                }
            }
            if (finished != 0) {
                break;
            }

            /* If we are *also* a producer (filter), pull whatever we
             * just decoded and forward downstream. */
            if (pool != NULL && plug != NULL && plug->p_Pull != NULL &&
                downport != NULL) {
                buf = FFBufferPoolAcquire(pool, quitmask, &signals);
                if ((signals & quitmask) != 0) {
                    if (buf != NULL) {
                        FFBufferRelease(&base->fb_Host, buf);
                    }
                    finished = 1;
                    break;
                }
                if (buf != NULL) {
                    err = plug->p_Pull(inst, buf);
                    if (err < 0 || (buf->fb_Flags & FFBF_EOF) != 0) {
                        FFBufferRelease(&base->fb_Host, buf);
                        if (err < 0) {
                            finished = 1;
                            break;
                        }
                        finished = 1;
                    } else if (buf->fb_Size == 0) {
                        FFBufferRelease(&base->fb_Host, buf);
                    } else {
                        env = (struct FFBufferEnvelope *)buf->fb_Envelope;
                        if (env != NULL) {
                            env->fbe_Msg.mn_ReplyPort = pool->fbp_FreePort;
                            PutMsg(downport, (struct Message *)env);
                        } else {
                            FFBufferRelease(&base->fb_Host, buf);
                        }
                    }
                }
            }

            /* Block until either: more input arrives, we're told to
             * quit, or (when conducted) the next frame alarm fires. */
            if (finished == 0) {
                signals = Wait(inmask | quitmask | alarmmask);
                if ((signals & quitmask) != 0) {
                    finished = 1;
                }
            }
        } else if (pool != NULL && plug != NULL && plug->p_Pull != NULL &&
                   downport != NULL) {
            /* Pure producer: source plugin drives. */
            buf = FFBufferPoolAcquire(pool, quitmask, &signals);
            if ((signals & quitmask) != 0) {
                if (buf != NULL) {
                    FFBufferRelease(&base->fb_Host, buf);
                }
                finished = 1;
                break;
            }
            if (buf == NULL) {
                continue;
            }
            err = plug->p_Pull(inst, buf);
            if (err < 0 || (buf->fb_Flags & FFBF_EOF) != 0) {
                env = (struct FFBufferEnvelope *)buf->fb_Envelope;
                if (env != NULL && downport != NULL) {
                    /* Forward EOF marker to downstream. */
                    env->fbe_Msg.mn_ReplyPort = pool->fbp_FreePort;
                    PutMsg(downport, (struct Message *)env);
                } else {
                    FFBufferRelease(&base->fb_Host, buf);
                }
                finished = 1;
                break;
            }
            env = (struct FFBufferEnvelope *)buf->fb_Envelope;
            if (env != NULL) {
                env->fbe_Msg.mn_ReplyPort = pool->fbp_FreePort;
                PutMsg(downport, (struct Message *)env);
            } else {
                FFBufferRelease(&base->fb_Host, buf);
            }

            /* If conducted, sleep until the next alarm. Otherwise
             * loop and let the pool's free signal natural-rate-limit
             * the producer (it'll block when downstream hasn't
             * recycled). */
            if (alarmmask != 0) {
                signals = Wait(alarmmask | quitmask);
                if ((signals & quitmask) != 0) {
                    finished = 1;
                }
            }
        } else {
            /* No work to do - wait for shutdown. */
            signals = Wait(quitmask);
            if ((signals & quitmask) != 0) {
                finished = 1;
            }
        }
    }

    /* Drain anything still on the input port so upstream tasks don't
     * hang waiting for replies. */
    if (inport != NULL) {
        while ((msg = GetMsg(inport)) != NULL) {
            ReplyMsg(msg);
        }
    }

    if (element->fe_Graph != NULL) {
        FFClientRemoveAlias(element->fe_Graph->fg_Base, &self->pr_Task);
    }
    /* Exit in Forbid (no Permit): once fe_TaskRunning is 0 the owner
     * may free the element/graph and expunge the library, so this
     * Process must not run again until Exec has removed it. */
    Forbid();
    element->fe_TaskRunning = 0;
    /* Process exits when this function returns. */
}

LONG
FFElementStartTask(struct FastForwardBase *base, struct FFElement *element)
{
    struct TagItem ptags[8];
    struct Process *proc;
    BYTE quitsig;
    BYTE alarmsig;
    UWORD i;
    BPTR parentOutput;

    if (base == NULL || element == NULL) {
        return -1;
    }
    if (element->fe_RunMode == FFER_INLINE) {
        return 0;
    }
    if (element->fe_TaskRunning) {
        return 0;
    }

    if (FFElementSetupPlumbing(base, element) < 0) {
        return -1;
    }

    /* The Player alarm signal must be allocated by the *target* task
     * itself (AllocSignal is per-task), so we cannot grab it before
     * CreateNewProc. We use a two-phase startup: spawn the task with
     * fe_AlarmSig=-1, the task allocates its own signals during the
     * first iteration, then if FFE_SyncToConductor is set we attach
     * the Player after the task is up. For simplicity in this v1
     * implementation we allocate the signals from the *parent* task
     * before spawning, then transfer them: AllocSignal returns a
     * task-relative bit number so this is only safe because the
     * spawned Process inherits its parent's signal allocation mask
     * starting from a clean state. We therefore allocate inside the
     * task instead. The parent reads them via fe_AlarmSig once the
     * task has finished its bootstrap.
     *
     * For now we approximate: pick fixed user signal bits the engine
     * reserves (SIGBREAKB_CTRL_E for quit, SIGBREAKB_CTRL_F for alarm)
     * which are unused by the Process startup machinery. This avoids
     * the bootstrap dance entirely.
     */
    quitsig = (BYTE)SIGBREAKB_CTRL_E;
    alarmsig = element->fe_SyncToConductor ?
        (BYTE)SIGBREAKB_CTRL_F : (BYTE)-1;
    element->fe_QuitSig = quitsig;
    element->fe_AlarmSig = alarmsig;
    element->fe_TaskQuit = 0;

    if (element->fe_StackSize == 0) {
        element->fe_StackSize = FF_TASK_DEFAULT_STACK;
    }

    /*
     * Inherit the caller's stdout into the spawned element Process
     * (diagnostics go through fh_LogV / ff_log.c, not Output(), but
     * plugin code may still use it). NP_CloseOutput is FALSE: Output() belongs to
     * the parent and must outlive the element task. Mirror the same
     * handover that the player Process gets in FFMoviePlay.
     */
    parentOutput = Output();

    i = 0;
    ptags[i].ti_Tag = NP_Entry;
    ptags[i].ti_Data = (ULONG)FFElementTaskEntry;
    i++;
    ptags[i].ti_Tag = NP_StackSize;
    ptags[i].ti_Data = element->fe_StackSize;
    i++;
    ptags[i].ti_Tag = NP_Priority;
    ptags[i].ti_Data = (ULONG)(LONG)element->fe_TaskPri;
    i++;
    ptags[i].ti_Tag = NP_Name;
    ptags[i].ti_Data = (ULONG)(element->fe_Name != NULL ?
        element->fe_Name : (STRPTR)"FFElement");
    i++;
    ptags[i].ti_Tag = NP_Output;
    ptags[i].ti_Data = (ULONG)parentOutput;
    i++;
    ptags[i].ti_Tag = NP_CloseOutput;
    ptags[i].ti_Data = (ULONG)FALSE;
    i++;
    /*
     * dos.library has no NP_UserData tag (see <dos/dostags.h>); we
     * hand the FFElement pointer to the spawned task by stashing it
     * in pr_Task.tc_UserData under Forbid() so the child cannot run
     * before the slot is initialised. FFElementTaskEntry recovers
     * the pointer with FindTask(NULL)->tc_UserData on entry.
     */
    ptags[i].ti_Tag = TAG_DONE;
    ptags[i].ti_Data = 0;

    Forbid();
    proc = CreateNewProc(ptags);
    if (proc != NULL) {
        proc->pr_Task.tc_UserData = (APTR)element;
        FFClientAddAlias(base, &proc->pr_Task,
            (element->fe_Graph != NULL && element->fe_Graph->fg_Client != NULL)
                ? element->fe_Graph->fg_Client : FFClientCurrent(base));
    }
    Permit();
    if (proc == NULL) {
        FFElementTeardownPlumbing(base, element);
        return -1;
    }
    element->fe_Task = (struct Task *)proc;

    if (element->fe_SyncToConductor) {
        FFElementCreatePlayer(base, element);
    }

    return 0;
}

VOID
FFElementStopTask(struct FastForwardBase *base, struct FFElement *element)
{
    UWORD spin;

    if (base == NULL || element == NULL) {
        return;
    }
    if (element->fe_Task == NULL) {
        FFElementTeardownPlumbing(base, element);
        return;
    }

    element->fe_TaskQuit = 1;
    Signal(element->fe_Task, 1UL << element->fe_QuitSig);

    /* Wait for the task to clear fe_TaskRunning. We avoid blocking
     * forever by spinning a bounded number of times - in normal
     * operation the task exits within a few microseconds of the quit
     * signal landing. */
    for (spin = 0; spin < 1000 && element->fe_TaskRunning != 0; spin++) {
        Delay(1);
    }

    FFElementDeletePlayer(base, element);
    element->fe_Task = NULL;
    FFElementTeardownPlumbing(base, element);
}
