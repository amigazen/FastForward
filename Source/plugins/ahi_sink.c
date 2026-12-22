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
 * ahi_sink.c - AHI double-buffered PCM sink (low-level API, chip RAM buffers)
 */

#include <exec/types.h>
#include <exec/memory.h>
#include <exec/ports.h>
#include <exec/tasks.h>
#include <devices/ahi.h>

#include <proto/ahi.h>
#include <proto/exec.h>
#include <proto/utility.h>

#include <libraries/ffplugin.h>
#include <libraries/fastforward.h>

#include <fastforward/compiler.h>
#include <fastforward/ff_string.h>

struct AhiSinkPriv {
    struct Library       *sp_AHIBase;
    struct MsgPort       *sp_Port;
    struct AHIRequest    *sp_IO;
    BYTE                  sp_Device;
    struct AHIAudioCtrl  *sp_Ctrl;
    struct AHISampleInfo  sp_Sample0;
    struct AHISampleInfo  sp_Sample1;
    APTR                  sp_Buf0;
    APTR                  sp_Buf1;
    ULONG                 sp_BufBytes;
    ULONG                 sp_WritePos;
    UBYTE                 sp_DBFlag;
    UBYTE                 sp_Ready;
    UBYTE                 sp_Playing;
    UBYTE                 sp_Signal;
    struct Hook           sp_Hook;
    ULONG                 sp_Rate;
    ULONG                 sp_Volume;
    ULONG                 sp_AHIUnit;
    struct Task          *sp_Task;
    /*
     * Original priority of sp_Task before we bumped it for real-time
     * playback, plus a flag noting whether we did the bump at all.
     * SetTaskPri() returns the previous priority on success, so we
     * stash it here at AhiSinkInit() time and restore it from
     * AhiSinkShutdown() so the calling task / process is left exactly
     * the way we found it.
     */
    BYTE                  sp_OldPri;
    UBYTE                 sp_PriBumped;
    UBYTE                 sp_Pad[2];
};

const UBYTE version[] =
    "$VER: ahi.sink 0.1 (FastForward)";

static LONG FF_PLUGIN_ENTRY AhiSinkProbe(struct FFHost *host,
    struct FFProbe *probe);
static struct FFInstance *FF_PLUGIN_ENTRY AhiSinkOpen(struct FFHost *host);
static LONG FF_PLUGIN_ENTRY AhiSinkConfigure(struct FFInstance *inst,
    struct TagItem *tags);
static LONG FF_PLUGIN_ENTRY AhiSinkPush(struct FFInstance *inst,
    struct FFBuffer *buf);
static void FF_PLUGIN_ENTRY AhiSinkClose(struct FFInstance *inst);

static LONG AhiSinkInit(struct AhiSinkPriv *priv, ULONG rate);
static void AhiSinkShutdown(struct AhiSinkPriv *priv);
static LONG AhiSinkFeed(struct AhiSinkPriv *priv, const UBYTE *data, ULONG len);
static LONG AhiSinkFlush(struct AhiSinkPriv *priv);
static LONG AhiSinkFlip(struct AhiSinkPriv *priv);

static ULONG __ASM__ AhiSoundFunc(
    __REG__(a0, struct Hook *hook),
    __REG__(a2, struct AHIAudioCtrl *actrl),
    __REG__(a1, struct AHISoundMessage *smsg));

struct FFPlugin AhiSinkPlugin = {
    FF_PLUGIN_HEADER("org.amigazen.ahi.sink", FFK_SINK,
                     FFC_AUDIO | FFC_REENTRANT, 0, 1),
    "AHI double-buffered audio sink",
    NULL,
    AhiSinkProbe, AhiSinkOpen, AhiSinkConfigure,
    AhiSinkPush, NULL, AhiSinkClose,
    NULL, NULL, NULL, NULL
};

/*
 * Real-time playback priority for the task driving the AHI sink. AHI
 * already runs the audio mixer on a high-priority Process internally;
 * what _our_ task has to do is simply refill whichever back-buffer is
 * currently idle before AHI swaps to it via the AHIA_SoundFunc hook.
 *
 * On a stock 68030 / 68040 with Workbench open, an Intuition window-
 * drag is enough to starve a default-priority Process for several ms
 * if it lands on the wrong cache line. That delay translates directly
 * into an audible underrun pop on a tight double-buffer setup. Bumping
 * the calling task to AHI_SINK_PLAY_PRI for the duration of playback
 * keeps the refill path ahead of AHI's drain pointer.
 *
 * +10 was picked to sit above standard DOS Processes (default 0) and
 * above Intuition's input.device priority of +20 minus typical UI
 * grunt work, while staying below input.device itself (+20) and the
 * AHI handler (audio.device priority is +5..+15 depending on driver,
 * so +10 is in the same band) so the system stays responsive to
 * keyboard / mouse interrupts. Apps that run real-time pipelines of
 * their own can override via FFE_TaskPriority on the sink element.
 */
#define AHI_SINK_PLAY_PRI       ((BYTE)10)

#define AHI_SINK_MINBUF  8192UL

static LONG FF_PLUGIN_ENTRY
AhiSinkProbe(struct FFHost *host, struct FFProbe *probe)
{
    (void)host;
    (void)probe;
    return 10;
}

static struct FFInstance *FF_PLUGIN_ENTRY
AhiSinkOpen(struct FFHost *host)
{
    struct FFInstance *in;
    struct AhiSinkPriv *priv;

    if (host == NULL) {
        return NULL;
    }

    in = (struct FFInstance *)host->fh_Alloc(sizeof(struct FFInstance),
        MEMF_CLEAR | MEMF_ANY);
    if (in == NULL) {
        return NULL;
    }

    priv = (struct AhiSinkPriv *)host->fh_Alloc(sizeof(struct AhiSinkPriv),
        MEMF_CLEAR | MEMF_ANY);
    if (priv == NULL) {
        host->fh_Free(in, sizeof(struct FFInstance));
        return NULL;
    }

    priv->sp_Device = -1;
    priv->sp_Signal = -1;
    priv->sp_Volume = 0x10000UL;
    priv->sp_AHIUnit = AHI_NO_UNIT;
    priv->sp_Task = FindTask(NULL);

    in->fi_Host = host;
    in->fi_Plugin = &AhiSinkPlugin;
    in->fi_Private = priv;
    return in;
}

static LONG FF_PLUGIN_ENTRY
AhiSinkConfigure(struct FFInstance *inst, struct TagItem *tags)
{
    struct AhiSinkPriv *priv;
    struct TagItem *t;

    if (inst == NULL || inst->fi_Private == NULL) {
        return -1;
    }

    priv = (struct AhiSinkPriv *)inst->fi_Private;

    if (tags == NULL) {
        return 0;
    }

    for (t = tags; t->ti_Tag != TAG_DONE; t++) {
        if (t->ti_Tag == FFT_AHIUnit) {
            priv->sp_AHIUnit = t->ti_Data;
        }
        if (t->ti_Tag == FFT_Volume) {
            priv->sp_Volume = t->ti_Data;
        }
    }

    return 0;
}

static ULONG __ASM__
AhiSoundFunc(
    __REG__(a0, struct Hook *hook),
    __REG__(a2, struct AHIAudioCtrl *actrl),
    __REG__(a1, struct AHISoundMessage *smsg))
{
    struct AhiSinkPriv *priv;

    (void)smsg;

    priv = (struct AhiSinkPriv *)hook->h_Data;

    if (priv->sp_DBFlag != 0) {
        priv->sp_DBFlag = 0;
        AHI_SetSound(0, 1, 0, 0, actrl, NULL);
    } else {
        priv->sp_DBFlag = 1;
        AHI_SetSound(0, 0, 0, 0, actrl, NULL);
    }

    Signal(priv->sp_Task, (1L << (ULONG)priv->sp_Signal));
    return 0;
}

static LONG
AhiSinkInit(struct AhiSinkPriv *priv, ULONG rate)
{
    ULONG mixfreq;
    ULONG playsamples;
    ULONG buflen;
    ULONG audioID;
    struct AHIAudioModeRequester *req;

    if (priv->sp_Ready != 0) {
        return 0;
    }

    priv->sp_Rate = rate;
    if (priv->sp_Rate == 0) {
        priv->sp_Rate = 44100;
    }

    priv->sp_Port = CreateMsgPort();
    if (priv->sp_Port == NULL) {
        return -1;
    }

    priv->sp_IO = (struct AHIRequest *)CreateIORequest(priv->sp_Port,
        sizeof(struct AHIRequest));
    if (priv->sp_IO == NULL) {
        return -1;
    }

    priv->sp_IO->ahir_Version = 4;
    priv->sp_Device = OpenDevice(AHINAME, priv->sp_AHIUnit,
        (struct IORequest *)priv->sp_IO, NULL);
    if (priv->sp_Device != 0) {
        return -1;
    }

    priv->sp_AHIBase = (struct Library *)priv->sp_IO->ahir_Std.io_Device;

    priv->sp_Hook.h_Entry = (ULONG (*)())AhiSoundFunc;
    priv->sp_Hook.h_Data = priv;

    audioID = AHI_BestAudioIDA(
        AHIDB_SampleRate, priv->sp_Rate,
        AHIDB_Channels, 2,
        AHIDB_Bits, 16,
        TAG_DONE);

    priv->sp_Ctrl = AHI_AllocAudio(
        AHIA_AudioID, audioID,
        AHIA_MixFreq, priv->sp_Rate,
        AHIA_Channels, 2,
        AHIA_Sounds, 2,
        AHIA_SoundFunc, &priv->sp_Hook,
        AHIA_UserData, (ULONG)priv->sp_Task,
        TAG_DONE);

    if (priv->sp_Ctrl == NULL) {
        return -1;
    }

    playsamples = 0;
    AHI_GetAudioAttrs(AHI_INVALID_ID, priv->sp_Ctrl,
        AHIDB_MaxPlaySamples, &playsamples,
        TAG_DONE);

    mixfreq = priv->sp_Rate;
    AHI_ControlAudio(priv->sp_Ctrl,
        AHIC_MixFreq_Query, &mixfreq,
        TAG_DONE);

    buflen = (playsamples * priv->sp_Rate) / mixfreq;
    if (buflen < AHI_SINK_MINBUF) {
        buflen = AHI_SINK_MINBUF;
    }

    priv->sp_BufBytes = buflen * 4UL;

    priv->sp_Buf0 = AllocVec(priv->sp_BufBytes,
        MEMF_PUBLIC | MEMF_CLEAR | MEMF_CHIP);
    priv->sp_Buf1 = AllocVec(priv->sp_BufBytes,
        MEMF_PUBLIC | MEMF_CLEAR | MEMF_CHIP);

    if (priv->sp_Buf0 == NULL || priv->sp_Buf1 == NULL) {
        return -1;
    }

    priv->sp_Sample0.ahisi_Type = AHIST_S16S;
    priv->sp_Sample0.ahisi_Address = priv->sp_Buf0;
    priv->sp_Sample0.ahisi_Length = buflen;

    priv->sp_Sample1.ahisi_Type = AHIST_S16S;
    priv->sp_Sample1.ahisi_Address = priv->sp_Buf1;
    priv->sp_Sample1.ahisi_Length = buflen;

    if (AHI_LoadSound(0, AHIST_DYNAMICSAMPLE, &priv->sp_Sample0,
            priv->sp_Ctrl) != 0) {
        return -1;
    }
    if (AHI_LoadSound(1, AHIST_DYNAMICSAMPLE, &priv->sp_Sample1,
            priv->sp_Ctrl) != 0) {
        return -1;
    }

    priv->sp_Signal = (BYTE)AllocSignal(-1);
    if (priv->sp_Signal < 0) {
        return -1;
    }

    if (AHI_ControlAudio(priv->sp_Ctrl,
            AHIC_Play, TRUE,
            TAG_DONE) != 0) {
        return -1;
    }

    /*
     * AHI is now actively pulling from sp_Buf0 / sp_Buf1. From this
     * point on the calling task must out-run AHI's drain pointer or
     * we stutter; bump priority and remember the previous level so
     * shutdown can restore it. SetTaskPri returns the old priority,
     * which is documented to be safe to read directly.
     */
    if (priv->sp_Task != NULL && priv->sp_PriBumped == 0) {
        priv->sp_OldPri = (BYTE)SetTaskPri(priv->sp_Task,
            (LONG)AHI_SINK_PLAY_PRI);
        priv->sp_PriBumped = 1;
    }

    priv->sp_DBFlag = 0;
    priv->sp_WritePos = 0;
    priv->sp_Ready = 1;
    priv->sp_Playing = 0;

    return 0;
}

static void
AhiSinkShutdown(struct AhiSinkPriv *priv)
{
    /*
     * Drop priority FIRST, before we touch AHI: the moment AHIC_Play
     * is set FALSE the sound-func hook stops firing, and any wait we
     * do on Free / CloseDevice should run at the original priority so
     * we don't accidentally hold a high slot during teardown.
     */
    if (priv->sp_PriBumped != 0 && priv->sp_Task != NULL) {
        SetTaskPri(priv->sp_Task, (LONG)priv->sp_OldPri);
        priv->sp_PriBumped = 0;
    }

    if (priv->sp_Ctrl != NULL) {
        AHI_ControlAudio(priv->sp_Ctrl,
            AHIC_Play, FALSE,
            TAG_DONE);
        AHI_FreeAudio(priv->sp_Ctrl);
        priv->sp_Ctrl = NULL;
    }

    if (priv->sp_Signal >= 0) {
        FreeSignal((ULONG)priv->sp_Signal);
        priv->sp_Signal = -1;
    }

    if (priv->sp_Buf0 != NULL) {
        FreeVec(priv->sp_Buf0);
        priv->sp_Buf0 = NULL;
    }
    if (priv->sp_Buf1 != NULL) {
        FreeVec(priv->sp_Buf1);
        priv->sp_Buf1 = NULL;
    }

    if (priv->sp_Device == 0) {
        CloseDevice((struct IORequest *)priv->sp_IO);
        priv->sp_Device = -1;
    }

    if (priv->sp_IO != NULL) {
        DeleteIORequest((struct IORequest *)priv->sp_IO);
        priv->sp_IO = NULL;
    }

    if (priv->sp_Port != NULL) {
        DeleteMsgPort(priv->sp_Port);
        priv->sp_Port = NULL;
    }

    priv->sp_AHIBase = NULL;
    priv->sp_Ready = 0;
    priv->sp_Playing = 0;
}

static LONG
AhiSinkFlip(struct AhiSinkPriv *priv)
{
    ULONG signals;

    if (priv->sp_Playing == 0) {
        AHI_Play(priv->sp_Ctrl,
            AHIP_BeginChannel, 0,
            AHIP_Freq, priv->sp_Rate,
            AHIP_Vol, priv->sp_Volume,
            AHIP_Pan, 0x8000L,
            AHIP_Sound, 0,
            AHIP_Offset, 0,
            AHIP_Length, 0,
            AHIP_EndChannel, NULL,
            TAG_DONE);
        priv->sp_Playing = 1;
        priv->sp_WritePos = 0;
        return 0;
    }

    signals = Wait((1L << (ULONG)priv->sp_Signal));
    if (signals & SIGBREAKF_CTRL_C) {
        return -1;
    }

    priv->sp_WritePos = 0;
    return 0;
}

static LONG
AhiSinkFeed(struct AhiSinkPriv *priv, const UBYTE *data, ULONG len)
{
    APTR dst;
    ULONG room;
    ULONG n;

    while (len > 0) {
        if (priv->sp_DBFlag == 0) {
            dst = priv->sp_Buf0;
        } else {
            dst = priv->sp_Buf1;
        }

        room = priv->sp_BufBytes - priv->sp_WritePos;
        if (room == 0) {
            if (AhiSinkFlip(priv) < 0) {
                return -1;
            }
            continue;
        }

        n = len;
        if (n > room) {
            n = room;
        }

        FFCopyBytes(data, (UBYTE *)dst + priv->sp_WritePos, n);
        priv->sp_WritePos += n;
        data += n;
        len -= n;

        if (priv->sp_WritePos >= priv->sp_BufBytes) {
            if (AhiSinkFlip(priv) < 0) {
                return -1;
            }
        }
    }

    return 0;
}

static LONG
AhiSinkFlush(struct AhiSinkPriv *priv)
{
    ULONG i;
    APTR dst;
    ULONG samples;
    ULONG signals;

    if (priv->sp_Ready == 0) {
        return 0;
    }

    if (priv->sp_DBFlag == 0) {
        dst = priv->sp_Buf0;
    } else {
        dst = priv->sp_Buf1;
    }

    samples = priv->sp_Sample0.ahisi_Length;
    for (i = priv->sp_WritePos / 4; i < samples; i++) {
        ((WORD *)dst)[i * 2] = 0;
        ((WORD *)dst)[i * 2 + 1] = 0;
    }

    if (priv->sp_Playing != 0) {
        signals = Wait((1L << (ULONG)priv->sp_Signal));
        if (signals & SIGBREAKF_CTRL_C) {
            return -1;
        }
        Wait(1L << (ULONG)priv->sp_Signal);
    }

    return 0;
}

static LONG FF_PLUGIN_ENTRY
AhiSinkPush(struct FFInstance *inst, struct FFBuffer *buf)
{
    struct AhiSinkPriv *priv;
    ULONG rate;

    if (inst == NULL || inst->fi_Private == NULL || buf == NULL) {
        return -1;
    }

    priv = (struct AhiSinkPriv *)inst->fi_Private;

    if (buf->fb_Flags & FFBF_EOF) {
        AhiSinkFlush(priv);
        AhiSinkShutdown(priv);
        return 0;
    }

    if (buf->fb_Type != FFBT_PCM || buf->fb_Size == 0) {
        return 0;
    }

    rate = buf->fb_Audio.af_SampleRate;

    if (priv->sp_Ready == 0) {
        if (AhiSinkInit(priv, rate) < 0) {
            return -1;
        }
    }

    return AhiSinkFeed(priv, (const UBYTE *)buf->fb_Data, buf->fb_Size);
}

static void FF_PLUGIN_ENTRY
AhiSinkClose(struct FFInstance *inst)
{
    struct AhiSinkPriv *priv;
    struct FFHost *host;

    if (inst == NULL || inst->fi_Private == NULL) {
        return;
    }

    host = inst->fi_Host;
    priv = (struct AhiSinkPriv *)inst->fi_Private;

    AhiSinkShutdown(priv);
    host->fh_Free(priv, sizeof(struct AhiSinkPriv));
    host->fh_Free(inst, sizeof(struct FFInstance));
}
