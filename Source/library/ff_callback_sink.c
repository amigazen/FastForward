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
 * ff_callback_sink.c - built-in sink that delivers buffers to a host
 * application via FFCallbacks.
 *
 * Used for waveform displays, custom video output (RastPort/CGX/P96),
 * non-linear editor previews, and music sequencers that need to grab
 * decoded frames or samples for further processing. The plugin is
 * built into fastforward.library so apps don't need to install an
 * external LoadSeg plugin to use it.
 */

#include <exec/types.h>
#include <exec/memory.h>
#include <proto/exec.h>
#include <proto/utility.h>

#include <libraries/ffplugin.h>
#include <libraries/fastforward.h>
#include <fastforward/ff_internal.h>

extern struct Library *UtilityBase;

struct CallbackSinkPriv {
    struct FFCallbacks *cs_Cb;
    APTR                cs_UserData;
    UBYTE               cs_FormatNotified;
    UBYTE               cs_Pad[3];
    struct FFAudioFormat cs_LastAudio;
    struct FFVideoFormat cs_LastVideo;
};

static const UBYTE version[] =
    "$VER: ff_callback_sink 1.0 (FastForward)";

static LONG FF_PLUGIN_ENTRY CbsProbe(struct FFHost *host, struct FFProbe *probe);
static struct FFInstance * FF_PLUGIN_ENTRY CbsOpen(struct FFHost *host);
static LONG FF_PLUGIN_ENTRY CbsConfigure(struct FFInstance *inst, struct TagItem *tags);
static LONG FF_PLUGIN_ENTRY CbsPush(struct FFInstance *inst, struct FFBuffer *buf);
static void FF_PLUGIN_ENTRY CbsClose(struct FFInstance *inst);

struct FFPlugin FFCallbackSinkPlugin = {
    FF_PLUGIN_HEADER("org.amigazen.callback.sink", FFK_SINK,
                     FFC_AUDIO | FFC_VIDEO | FFC_REENTRANT, 1, 0),
    "App callback sink",
    NULL,
    CbsProbe, CbsOpen, CbsConfigure,
    CbsPush, NULL, CbsClose,
    NULL, NULL, NULL, NULL
};

static LONG FF_PLUGIN_ENTRY
CbsProbe(struct FFHost *host, struct FFProbe *probe)
{
    (void)host;
    (void)probe;
    return 5;
}

static struct FFInstance * FF_PLUGIN_ENTRY
CbsOpen(struct FFHost *host)
{
    struct FFInstance *in;
    struct CallbackSinkPriv *priv;

    if (host == NULL) {
        return NULL;
    }

    in = (struct FFInstance *)host->fh_Alloc(sizeof(struct FFInstance),
        MEMF_CLEAR | MEMF_ANY);
    if (in == NULL) {
        return NULL;
    }

    priv = (struct CallbackSinkPriv *)host->fh_Alloc(
        sizeof(struct CallbackSinkPriv), MEMF_CLEAR | MEMF_ANY);
    if (priv == NULL) {
        host->fh_Free(in, sizeof(struct FFInstance));
        return NULL;
    }

    in->fi_Host = host;
    in->fi_Plugin = &FFCallbackSinkPlugin;
    in->fi_Private = priv;
    return in;
}

static LONG FF_PLUGIN_ENTRY
CbsConfigure(struct FFInstance *inst, struct TagItem *tags)
{
    struct CallbackSinkPriv *priv;

    if (inst == NULL || inst->fi_Private == NULL) {
        return -1;
    }

    priv = (struct CallbackSinkPriv *)inst->fi_Private;

    if (tags == NULL) {
        return 0;
    }

    priv->cs_Cb = (struct FFCallbacks *)GetTagData(FFE_Callbacks,
        (ULONG)priv->cs_Cb, tags);
    priv->cs_UserData = (APTR)GetTagData(FFE_UserData,
        (ULONG)priv->cs_UserData, tags);

    if (priv->cs_Cb != NULL && priv->cs_UserData == NULL) {
        priv->cs_UserData = FF_CALLBACKS_HAS(priv->cs_Cb, cb_UserData) ?
            priv->cs_Cb->cb_UserData : NULL;
    }

    return 0;
}

static LONG FF_PLUGIN_ENTRY
CbsPush(struct FFInstance *inst, struct FFBuffer *buf)
{
    struct CallbackSinkPriv *priv;
    struct FFCallbacks *cb;
    LONG audio_changed;
    LONG video_changed;

    if (inst == NULL || inst->fi_Private == NULL || buf == NULL) {
        return -1;
    }

    priv = (struct CallbackSinkPriv *)inst->fi_Private;
    cb = priv->cs_Cb;
    if (cb == NULL) {
        return 0;
    }

    if (buf->fb_Flags & FFBF_EOF) {
        return 0;
    }

    audio_changed = 0;
    video_changed = 0;

    if (buf->fb_Type == FFBT_PCM) {
        if (priv->cs_LastAudio.af_SampleRate !=
                buf->fb_Audio.af_SampleRate ||
            priv->cs_LastAudio.af_Channels != buf->fb_Audio.af_Channels ||
            priv->cs_LastAudio.af_Format != buf->fb_Audio.af_Format) {
            priv->cs_LastAudio = buf->fb_Audio;
            audio_changed = 1;
        }
    }
    if (buf->fb_Type == FFBT_VIDEO) {
        if (priv->cs_LastVideo.vf_Width != buf->fb_Video.vf_Width ||
            priv->cs_LastVideo.vf_Height != buf->fb_Video.vf_Height ||
            priv->cs_LastVideo.vf_PixelFormat !=
                buf->fb_Video.vf_PixelFormat) {
            priv->cs_LastVideo = buf->fb_Video;
            video_changed = 1;
        }
    }

    if ((audio_changed || video_changed || !priv->cs_FormatNotified) &&
        FF_CALLBACKS_HAS(cb, cb_OnFormat) && cb->cb_OnFormat != NULL) {
        cb->cb_OnFormat(priv->cs_UserData,
            buf->fb_Type == FFBT_PCM ? &priv->cs_LastAudio : NULL,
            buf->fb_Type == FFBT_VIDEO ? &priv->cs_LastVideo : NULL);
        priv->cs_FormatNotified = 1;
    }

    if (buf->fb_Type == FFBT_PCM && FF_CALLBACKS_HAS(cb, cb_OnAudio) &&
        cb->cb_OnAudio != NULL) {
        cb->cb_OnAudio(priv->cs_UserData, buf->fb_Data, buf->fb_Size,
            &buf->fb_Audio, &buf->fb_Timestamp);
    }
    if (buf->fb_Type == FFBT_VIDEO && FF_CALLBACKS_HAS(cb, cb_OnVideo) &&
        cb->cb_OnVideo != NULL) {
        cb->cb_OnVideo(priv->cs_UserData, buf->fb_Data, buf->fb_Size,
            &buf->fb_Video, &buf->fb_Timestamp);
    }
    if (buf->fb_Type == FFBT_SUBTITLE && FF_CALLBACKS_HAS(cb, cb_OnSubtitle) &&
        cb->cb_OnSubtitle != NULL) {
        cb->cb_OnSubtitle(priv->cs_UserData,
            (UBYTE *)buf->fb_Data + buf->fb_Subtitle.sf_TextOffset,
            buf->fb_Subtitle.sf_TextLen,
            &buf->fb_Subtitle.sf_Start, &buf->fb_Subtitle.sf_Duration);
    }
    if (buf->fb_Type == FFBT_EVENT && FF_CALLBACKS_HAS(cb, cb_OnEvent) &&
        cb->cb_OnEvent != NULL &&
        buf->fb_Event != NULL) {
        cb->cb_OnEvent(priv->cs_UserData, (struct FFEvent *)buf->fb_Event);
    }

    return 0;
}

static void FF_PLUGIN_ENTRY
CbsClose(struct FFInstance *inst)
{
    struct FFHost *host;

    if (inst == NULL) {
        return;
    }

    host = inst->fi_Host;
    if (inst->fi_Private != NULL) {
        host->fh_Free(inst->fi_Private, sizeof(struct CallbackSinkPriv));
    }
    host->fh_Free(inst, sizeof(struct FFInstance));
}
