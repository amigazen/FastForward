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
 * ff_scope_draw.h - oscilloscope + stereo level meter drawing, shared
 * by scope.visual and albumart.visual.
 *
 * Plugins are single LoadSeg binaries, so this is header-only: static
 * functions, included by exactly one source file of each plugin. The
 * includer provides GfxBase (graphics.library V37+).
 *
 * A struct FFScope is one scope box:
 *   [ oscilloscope (mono mix) ......................... ] [L] [R]
 * FFScopeSetBox places it and clears it to pen 0; FFScopeDraw draws
 * one S16BE stereo snapshot. The previous trace is erased by redrawing
 * it in the background pen rather than clearing the rectangle, which
 * keeps flicker down.
 */

#ifndef FF_SCOPE_DRAW_H
#define FF_SCOPE_DRAW_H

#include <exec/types.h>
#include <graphics/gfx.h>
#include <graphics/rastport.h>
#include <proto/graphics.h>

/* Widest trace: any window up to 2048 px fills its box. */
#define SCOPE_MAX_W   2048
#define SCOPE_BAR_W   8
#define SCOPE_GAP     4
#define SCOPE_PEN_BG  0
#define SCOPE_PEN_FG  1
#define SCOPE_PEN_HI  3
/* Width the bars and their gaps take to the right of the trace. */
#define SCOPE_BARS_W  (2 * (SCOPE_BAR_W + SCOPE_GAP))

struct FFScope {
    UBYTE   sc_Drawn;       /* sc_PrevY holds a trace on screen */
    UBYTE   sc_Pad;
    UWORD   sc_Height;
    WORD    sc_X0;
    WORD    sc_Y0;
    WORD    sc_W;           /* trace width, pixels */
    WORD    sc_PrevW;
    WORD    sc_PrevBarL;
    WORD    sc_PrevBarR;
    WORD    sc_PrevY[SCOPE_MAX_W];
};

/*
 * Place the scope in the box x, y, width (trace + bars), height and
 * clear it to pen 0. centre: when the box is wider than the scope can
 * draw, centre the scope in it (else it sits at the left).
 */
static void
FFScopeSetBox(struct FFScope *sc, struct RastPort *rp, WORD x, WORD y,
    LONG width, LONG height, BOOL centre)
{
    if (height < 16L) {
        height = 16L;
    }
    sc->sc_X0 = x;
    sc->sc_Y0 = y;
    sc->sc_Height = (UWORD)height;
    if (centre && width > SCOPE_MAX_W + (LONG)SCOPE_BARS_W) {
        sc->sc_X0 = (WORD)(sc->sc_X0 + (width - SCOPE_MAX_W -
            (LONG)SCOPE_BARS_W) / 2L);
    }
    width -= (LONG)SCOPE_BARS_W;
    if (width > SCOPE_MAX_W) {
        width = SCOPE_MAX_W;
    }
    if (width < 16L) {
        width = 16L;
    }
    sc->sc_W = (WORD)width;
    sc->sc_Drawn = 0;
    sc->sc_PrevBarL = 0;
    sc->sc_PrevBarR = 0;
    SetDrMd(rp, JAM1);
    SetAPen(rp, SCOPE_PEN_BG);
    RectFill(rp, sc->sc_X0, sc->sc_Y0,
        sc->sc_X0 + sc->sc_W + SCOPE_BARS_W - 1,
        sc->sc_Y0 + sc->sc_Height - 1);
}

/* Draw a level bar of height h (0..H) at x, updating only the change. */
static void
FFScopeBar(struct FFScope *sc, struct RastPort *rp, WORD x, WORD h,
    WORD *prev)
{
    WORD bottom;

    bottom = (WORD)(sc->sc_Y0 + sc->sc_Height - 1);
    if (h > *prev) {
        SetAPen(rp, SCOPE_PEN_HI);
        RectFill(rp, x, bottom - h + 1, x + SCOPE_BAR_W - 1,
            bottom - *prev);
    } else if (h < *prev) {
        SetAPen(rp, SCOPE_PEN_BG);
        RectFill(rp, x, bottom - *prev + 1, x + SCOPE_BAR_W - 1,
            bottom - h);
    }
    *prev = h;
}

/* One snapshot: frames S16BE stereo frames at pcm (frames >= 2). */
static void
FFScopeDraw(struct FFScope *sc, struct RastPort *rp, const WORD *pcm,
    ULONG frames)
{
    ULONG i;
    ULONG step;
    LONG v;
    LONG peakL;
    LONG peakR;
    LONG mid;
    LONG half;
    WORD x;
    WORD y;
    WORD n;
    WORD h;

    n = sc->sc_W;
    mid = (LONG)sc->sc_Y0 + (LONG)(sc->sc_Height / 2);
    half = (LONG)(sc->sc_Height / 2) - 1L;

    /* Erase the previous trace. */
    if (sc->sc_Drawn) {
        SetAPen(rp, SCOPE_PEN_BG);
        Move(rp, sc->sc_X0, sc->sc_PrevY[0]);
        for (x = 1; x < sc->sc_PrevW; x++) {
            Draw(rp, sc->sc_X0 + x, sc->sc_PrevY[x]);
        }
    }

    /* New trace: mono mix, frames spread across the width (16.16 step). */
    step = (frames << 16) / (ULONG)n;
    SetAPen(rp, SCOPE_PEN_FG);
    for (x = 0; x < n; x++) {
        i = ((ULONG)x * step) >> 16;
        if (i >= frames) {
            i = frames - 1;
        }
        v = ((LONG)pcm[i * 2] + (LONG)pcm[i * 2 + 1]) >> 1;
        y = (WORD)(mid - ((v * half) >> 15));
        sc->sc_PrevY[x] = y;
        if (x == 0) {
            Move(rp, sc->sc_X0, y);
        } else {
            Draw(rp, sc->sc_X0 + x, y);
        }
    }
    sc->sc_PrevW = n;
    sc->sc_Drawn = 1;

    /* Peak meters. */
    peakL = 0;
    peakR = 0;
    for (i = 0; i < frames; i++) {
        v = pcm[i * 2];
        if (v < 0) {
            v = -v;
        }
        if (v > peakL) {
            peakL = v;
        }
        v = pcm[i * 2 + 1];
        if (v < 0) {
            v = -v;
        }
        if (v > peakR) {
            peakR = v;
        }
    }
    x = (WORD)(sc->sc_X0 + sc->sc_W + SCOPE_GAP);
    h = (WORD)((peakL * (LONG)sc->sc_Height) >> 15);
    FFScopeBar(sc, rp, x, h, &sc->sc_PrevBarL);
    h = (WORD)((peakR * (LONG)sc->sc_Height) >> 15);
    FFScopeBar(sc, rp, (WORD)(x + SCOPE_BAR_W + SCOPE_GAP), h,
        &sc->sc_PrevBarR);
}

#endif /* FF_SCOPE_DRAW_H */
