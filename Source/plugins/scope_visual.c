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
 * scope_visual.c - oscilloscope + stereo level meter visualiser
 *
 * FFK_VISUAL plugin: the engine opens it for files without video and
 * pushes ~25 PCM snapshots a second (S16BE stereo, FF_VIS_FRAMES
 * frames) from its visual Process. Drawn straight into the window's
 * layer with graphics.library (Move/Draw/RectFill): no chunky buffer,
 * no C2P, so it costs little on a planar screen.
 *
 * Layout: inside FFMT_DestX/Y/Width/Height when the host gives a box
 * (player.gadget passes its own box), otherwise inside the window
 * interior at the top, FFMT_VisualHeight tall:
 *   [ oscilloscope (mono mix) ......................... ] [L] [R]
 * The drawing itself lives in ff_scope_draw.h, shared with
 * albumart.visual (which draws this scope beside the cover art).
 *
 * Detach / reattach (iconify): a Configure with FFT_Detach drops the
 * window; a later one with a new FFMT_Window / FFMT_RastPort copies the
 * new RastPort and lays out again, clearing the box to pen 0.
 */

#include <exec/types.h>
#include <exec/memory.h>
#include <intuition/intuition.h>
#include <graphics/gfx.h>
#include <graphics/rastport.h>
#include <proto/exec.h>
#include <proto/graphics.h>
#include <proto/utility.h>

#include <libraries/ffplugin.h>
#include <libraries/fastforward.h>

#include "ff_scope_draw.h"

struct GfxBase *GfxBase = NULL;
struct Library *UtilityBase = NULL;
static UWORD ScopeLibRef = 0;

struct ScopePriv {
    struct Window  *sp_Window;
    struct RastPort sp_RP;          /* private copy: own pens / mode */
    UBYTE           sp_HaveRP;
    UBYTE           sp_Pad0;
    UWORD           sp_Height;      /* FFMT_VisualHeight (window layout) */
    WORD            sp_WinW;        /* window size the layout is for */
    WORD            sp_WinH;
    /* Host box (FFMT_Dest*); sp_HaveDest = 0 means "top of window". */
    UBYTE           sp_HaveDest;
    UBYTE           sp_Pad;
    WORD            sp_DestX;
    WORD            sp_DestY;
    WORD            sp_DestW;
    WORD            sp_DestH;
    /*
     * Bumped by Configure (any task) when the box moves; Push (visual
     * Process) re-runs the layout when it differs from sp_LaidSeq, so
     * only the visual Process draws.
     */
    volatile ULONG  sp_DestSeq;
    ULONG           sp_LaidSeq;
    struct FFScope  sp_Scope;
};

static CONST_STRPTR ScopeTypes[] = { "audio/pcm", NULL };

const UBYTE version[] = "$VER: scope.visual 0.1 (FastForward)";

static struct FFInstance *FF_PLUGIN_ENTRY ScopeOpen(struct FFHost *host);
static LONG FF_PLUGIN_ENTRY ScopeConfigure(struct FFInstance *inst,
    struct TagItem *tags);
static LONG FF_PLUGIN_ENTRY ScopePush(struct FFInstance *inst,
    struct FFBuffer *buf);
static void FF_PLUGIN_ENTRY ScopeClose(struct FFInstance *inst);
static void ScopeLayout(struct ScopePriv *priv);

struct FFPlugin ScopeVisualPlugin = {
    FF_PLUGIN_HEADER("org.amigazen.scope.visual", FFK_VISUAL,
                     FFC_AUDIO | FFC_REENTRANT, 0, 1),
    "Oscilloscope and level meter",
    ScopeTypes,
    NULL, ScopeOpen, ScopeConfigure,
    ScopePush, NULL, ScopeClose,
    NULL, NULL, NULL, NULL
};

static struct FFInstance *FF_PLUGIN_ENTRY
ScopeOpen(struct FFHost *host)
{
    struct FFInstance *in;
    struct ScopePriv *priv;

    if (host == NULL) {
        return NULL;
    }
    if (ScopeLibRef == 0) {
        GfxBase = (struct GfxBase *)host->fh_OpenLibrary(
            (CONST_STRPTR)"graphics.library", 37);
        UtilityBase = (struct Library *)host->fh_OpenLibrary(
            (CONST_STRPTR)"utility.library", 37);
        if (GfxBase == NULL || UtilityBase == NULL) {
            if (GfxBase != NULL) {
                host->fh_CloseLibrary((APTR)GfxBase);
                GfxBase = NULL;
            }
            if (UtilityBase != NULL) {
                host->fh_CloseLibrary((APTR)UtilityBase);
                UtilityBase = NULL;
            }
            return NULL;
        }
    }
    in = (struct FFInstance *)host->fh_Alloc(sizeof(struct FFInstance),
        MEMF_CLEAR | MEMF_ANY);
    priv = (struct ScopePriv *)host->fh_Alloc(sizeof(struct ScopePriv),
        MEMF_CLEAR | MEMF_ANY);
    if (in == NULL || priv == NULL) {
        if (in != NULL) {
            host->fh_Free(in, sizeof(struct FFInstance));
        }
        if (priv != NULL) {
            host->fh_Free(priv, sizeof(struct ScopePriv));
        }
        if (ScopeLibRef == 0) {
            host->fh_CloseLibrary((APTR)GfxBase);
            host->fh_CloseLibrary((APTR)UtilityBase);
            GfxBase = NULL;
            UtilityBase = NULL;
        }
        return NULL;
    }
    ScopeLibRef++;
    in->fi_Plugin = &ScopeVisualPlugin;
    in->fi_Host = host;
    in->fi_Private = priv;
    return in;
}

static LONG FF_PLUGIN_ENTRY
ScopeConfigure(struct FFInstance *inst, struct TagItem *tags)
{
    struct ScopePriv *priv;
    struct Window *w;
    struct RastPort *rp;

    if (inst == NULL || inst->fi_Private == NULL) {
        return -1;
    }
    priv = (struct ScopePriv *)inst->fi_Private;
    if (tags == NULL) {
        return 0;
    }
    if (FindTagItem(FFMT_DestWidth, tags) != NULL &&
        FindTagItem(FFMT_DestHeight, tags) != NULL) {
        priv->sp_DestX = (WORD)GetTagData(FFMT_DestX, 0UL, tags);
        priv->sp_DestY = (WORD)GetTagData(FFMT_DestY, 0UL, tags);
        priv->sp_DestW = (WORD)GetTagData(FFMT_DestWidth, 0UL, tags);
        priv->sp_DestH = (WORD)GetTagData(FFMT_DestHeight, 0UL, tags);
        priv->sp_HaveDest = (UBYTE)(priv->sp_DestW > 0 &&
            priv->sp_DestH > 0);
        priv->sp_DestSeq++;
    }
    if (FindTagItem(FFMT_Window, tags) == NULL &&
        FindTagItem(FFMT_RastPort, tags) == NULL) {
        /* Box-only retarget: the next Push lays out again. */
        return 0;
    }
    if (GetTagData(FFT_Detach, FALSE, tags)) {
        /*
         * The window is closing (iconify). The engine stops calling
         * Push; forget the RastPort copy and window until a Configure
         * with a new target, which lays out and clears afresh.
         */
        priv->sp_HaveRP = 0;
        priv->sp_Window = NULL;
        priv->sp_Scope.sc_Drawn = 0;
        return 0;
    }
    w = (struct Window *)GetTagData(FFMT_Window, 0UL, tags);
    rp = (struct RastPort *)GetTagData(FFMT_RastPort, 0UL, tags);
    if (rp == NULL && w != NULL) {
        rp = w->RPort;
    }
    if (rp == NULL) {
        return -1;
    }
    priv->sp_Window = w;
    /* Own copy so pen / draw-mode changes never disturb the app. */
    CopyMem((APTR)rp, (APTR)&priv->sp_RP, sizeof(struct RastPort));
    priv->sp_HaveRP = 1;
    priv->sp_Height = (UWORD)GetTagData(FFMT_VisualHeight, 64UL, tags);
    if (priv->sp_Height < 16) {
        priv->sp_Height = 16;
    }
    ScopeLayout(priv);
    return 0;
}

/*
 * Place the scope from the window's current size and clear the area.
 * Re-run whenever the window changes size (the player shrinks it for
 * audio-only files after the visualiser is configured).
 */
static void
ScopeLayout(struct ScopePriv *priv)
{
    struct Window *w;

    w = priv->sp_Window;
    priv->sp_LaidSeq = priv->sp_DestSeq;
    if (w != NULL) {
        priv->sp_WinW = w->Width;
        priv->sp_WinH = w->Height;
    }
    if (priv->sp_HaveDest) {
        priv->sp_Height = (UWORD)(priv->sp_DestH < 16 ? 16 :
            priv->sp_DestH);
        /* Wider than the scope can draw: centre it in the box. */
        FFScopeSetBox(&priv->sp_Scope, &priv->sp_RP, priv->sp_DestX,
            priv->sp_DestY, (LONG)priv->sp_DestW, (LONG)priv->sp_DestH,
            TRUE);
    } else if (w != NULL) {
        FFScopeSetBox(&priv->sp_Scope, &priv->sp_RP,
            (WORD)(w->BorderLeft + 6), (WORD)(w->BorderTop + 4),
            (LONG)w->Width - (LONG)w->BorderLeft -
            (LONG)w->BorderRight - 12L, (LONG)priv->sp_Height, FALSE);
    } else {
        FFScopeSetBox(&priv->sp_Scope, &priv->sp_RP, 0, 0, 320L,
            (LONG)priv->sp_Height, FALSE);
    }
}

static LONG FF_PLUGIN_ENTRY
ScopePush(struct FFInstance *inst, struct FFBuffer *buf)
{
    struct ScopePriv *priv;
    ULONG frames;

    if (inst == NULL || inst->fi_Private == NULL || buf == NULL ||
        buf->fb_Data == NULL) {
        return 0;
    }
    priv = (struct ScopePriv *)inst->fi_Private;
    if (!priv->sp_HaveRP || buf->fb_Audio.af_Channels != 2) {
        return 0;
    }
    if (priv->sp_DestSeq != priv->sp_LaidSeq ||
        (priv->sp_Window != NULL &&
         (priv->sp_Window->Width != priv->sp_WinW ||
          priv->sp_Window->Height != priv->sp_WinH))) {
        ScopeLayout(priv);
    }
    frames = buf->fb_Size / 4UL;
    if (frames < 2) {
        return 0;
    }
    FFScopeDraw(&priv->sp_Scope, &priv->sp_RP, (const WORD *)buf->fb_Data,
        frames);
    return 0;
}

static void FF_PLUGIN_ENTRY
ScopeClose(struct FFInstance *inst)
{
    struct FFHost *host;

    if (inst == NULL) {
        return;
    }
    host = inst->fi_Host;
    if (inst->fi_Private != NULL) {
        host->fh_Free(inst->fi_Private, sizeof(struct ScopePriv));
    }
    host->fh_Free(inst, sizeof(struct FFInstance));
    if (ScopeLibRef > 0) {
        ScopeLibRef--;
        if (ScopeLibRef == 0) {
            host->fh_CloseLibrary((APTR)GfxBase);
            host->fh_CloseLibrary((APTR)UtilityBase);
            GfxBase = NULL;
            UtilityBase = NULL;
        }
    }
}
