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
 * ff_registry.c - plugin list and lookup
 *
 * The registry chains FFPlugin records reached via PluginDemo-style heads.
 * Built-in plugins (linked into the library) and external LoadSeg plugin files
 * coexist in the same list; identifier-based replacement upgrades older
 * plugins of the same identifier when newer ones are loaded.
 */

#include <exec/types.h>
#include <exec/memory.h>
#include <proto/exec.h>
#include <proto/dos.h>
#include <proto/utility.h>
#include <proto/alib.h>     /* NewList */

#include <libraries/ffplugin.h>
#include <fastforward/ff_internal.h>

static struct FFPluginHead RegistryHead;
static struct FFPlugin     RegistryList;

void
FFRegistryInit(struct FastForwardBase *base)
{
    if (base == NULL) {
        return;
    }

    NewList(&base->fb_Plugins);
    NewList(&base->fb_Heads);

    RegistryHead.ph_Next = NULL;
    RegistryHead.ph_SegList = 0;
    RegistryList.p_Next = NULL;

    base->fb_PluginCount = 0;
}

void
FFRegistryFree(struct FastForwardBase *base)
{
    struct FFPluginHead *h;
    struct FFPluginHead *h2;

    if (base == NULL) {
        return;
    }

    h = RegistryHead.ph_Next;
    while (h != NULL) {
        h2 = h->ph_Next;
        if (h->ph_SegList != 0) {
            UnLoadSeg(h->ph_SegList);
        }
        h = h2;
    }

    RegistryHead.ph_Next = NULL;
    RegistryList.p_Next = NULL;
    base->fb_PluginCount = 0;
}

LONG
FFRegistryLoadDir(struct FastForwardBase *base, CONST_STRPTR dir)
{
    LONG n;
    struct FFPlugin *p;

    if (base == NULL) {
        return 0;
    }

    n = FFLoaderInitPlugins(dir, &RegistryList, &RegistryHead);

    base->fb_PluginCount = 0;
    for (p = RegistryList.p_Next; p != NULL; p = p->p_Next) {
        base->fb_PluginCount++;
    }

    return n;
}

void
FFRegistryUnloadExternal(struct FastForwardBase *base)
{
    FFRegistryFree(base);
}

/*
 * caps != 0: only plugins whose p_Caps include every bit in caps are
 * candidates. The audio chain asks for FFK_SINK + FFC_AUDIO; without
 * that filter planar.sink (probe score 50) tied with audio.sink (50) and
 * won whenever it happened to be registered first - decoded audio was
 * sent to a video sink and the movie played silently.
 */
static struct FFPlugin *
FFRegistryWalk(struct FastForwardBase *base, UWORD kind, ULONG caps)
{
    struct FFPlugin *p;
    struct FFPlugin *best;
    struct FFProbe probe;
    ULONG bestScore;
    LONG score;
    UWORD candidates;

    best = NULL;
    bestScore = 0;
    candidates = 0;
    p = RegistryList.p_Next;
    while (p != NULL) {
        if (p->p_Kind == kind && (p->p_Caps & caps) == caps) {
            /*
             * Sink plugins are interchangeable output endpoints; choose
             * the best-scoring one so null.sink can remain installed as a
             * benchmark/debug target without stealing normal playback from
             * audio.sink or ahi.sink just because ExNext() returned it
             * first. Other kinds still use the historical first match here
             * unless they have a format-aware selector such as demux.
             */
            if (kind == FFK_SINK && p->p_Probe != NULL && base != NULL) {
                probe.fp_Path = NULL;
                probe.fp_Header = NULL;
                probe.fp_HeaderLen = 0;
                probe.fp_Score = 0;
                probe.fp_Mime = NULL;
                probe.fp_MediaTypesId = 0;
                score = p->p_Probe(&base->fb_Host, &probe);
                candidates++;
                FF_TRACE((base, "registry", "sink candidate '%s' score=%ld",
                    (ULONG)(p->p_Description != NULL ?
                        p->p_Description : (STRPTR)"<unnamed>"),
                    score));
                if (score > 0 && (ULONG)score > bestScore) {
                    bestScore = (ULONG)score;
                    best = p;
                }
            } else {
                return p;
            }
        }
        p = p->p_Next;
    }

    /*
     * Sink pick is the most important breadcrumb the registry emits
     * because it is the single moment that decides whether a movie
     * makes sound (the per-candidate scores are at TRACE).
     */
    if (kind == FFK_SINK) {
        FFLogDebug(base, "registry", "sink picked '%s' score=%lu"
            " candidates=%lu",
            (ULONG)(best != NULL && best->p_Description != NULL ?
                best->p_Description : (STRPTR)"<none>"),
            bestScore, (ULONG)candidates);
    }

    return best;
}

struct FFPlugin *
FFRegistryFindSource(struct FastForwardBase *base, struct FFProbe *probe)
{
    struct FFPlugin *p;
    struct FFPlugin *best;
    ULONG bestScore;
    LONG score;

    best = NULL;
    bestScore = 0;

    if (base == NULL || probe == NULL) {
        return FFRegistryFindByKind(base, FFK_SOURCE);
    }

    p = RegistryList.p_Next;
    while (p != NULL) {
        if (p->p_Kind == FFK_SOURCE && p->p_Probe != NULL) {
            probe->fp_Score = 0;
            score = p->p_Probe(&base->fb_Host, probe);
            if (score > 0 && (ULONG)score > bestScore) {
                bestScore = (ULONG)score;
                best = p;
            }
        }
        p = p->p_Next;
    }

    if (best != NULL) {
        return best;
    }
    return FFRegistryFindByKind(base, FFK_SOURCE);
}

struct FFPlugin *
FFRegistryFindDemux(struct FastForwardBase *base, struct FFProbe *probe)
{
    struct FFPlugin *p;
    struct FFPlugin *best;
    ULONG bestScore;
    LONG score;

    best = NULL;
    bestScore = 0;

    p = RegistryList.p_Next;
    while (p != NULL) {
        if (p->p_Kind == FFK_DEMUX && p->p_Probe != NULL) {
            probe->fp_Score = 0;
            score = p->p_Probe(&base->fb_Host, probe);
            if (score > 0 && (ULONG)score > bestScore) {
                bestScore = (ULONG)score;
                best = p;
            }
        }
        p = p->p_Next;
    }

    return best;
}

static LONG
FFHexNibble(UBYTE c)
{
    if (c >= '0' && c <= '9') {
        return (LONG)(c - '0');
    }
    if (c >= 'a' && c <= 'f') {
        return (LONG)(c - 'a' + 10);
    }
    if (c >= 'A' && c <= 'F') {
        return (LONG)(c - 'A' + 10);
    }
    return -1;
}

static LONG
FFCodecTypeMatchesFourCC(CONST_STRPTR type, ULONG fourcc, STRPTR tag)
{
    ULONG value;
    ULONG i;
    LONG nib;

    if (type == NULL) {
        return 0;
    }

    /*
     * Handled type strings are normally printable fourccs ("CVID",
     * "mp3 ", ...). Some container-native codec ids are not printable,
     * notably WAVE wFormatTag values carried as 'WA' + raw LE16 bytes
     * (0x57410002 for MS ADPCM). Those cannot be represented as a C
     * string fourcc, so plugins may advertise an exact raw numeric form:
     *
     *     "0x57410002"
     *
     * This avoids the old lossy '?' folding that made WAVE 0x0002 and
     * 0x0011 both look like "WA??".
     */
    if (type[0] == '0' && (type[1] == 'x' || type[1] == 'X')) {
        value = 0;
        for (i = 0; i < 8; i++) {
            nib = FFHexNibble((UBYTE)type[i + 2]);
            if (nib < 0) {
                return 0;
            }
            value = (value << 4) | (ULONG)nib;
        }
        return (type[10] == '\0' && value == fourcc);
    }

    return FFStrEqualNoCase(type, tag);
}

struct FFPlugin *
FFRegistryFindCodecByFourCC(struct FastForwardBase *base, ULONG fourcc)
{
    struct FFPlugin *p;
    CONST_STRPTR *types;
    UBYTE tag[5];
    ULONG i;

    (void)base;
    tag[0] = (UBYTE)((fourcc >> 24) & 0xFF);
    tag[1] = (UBYTE)((fourcc >> 16) & 0xFF);
    tag[2] = (UBYTE)((fourcc >> 8) & 0xFF);
    tag[3] = (UBYTE)(fourcc & 0xFF);
    tag[4] = '\0';
    for (i = 0; i < 4; i++) {
        if (tag[i] < 32 || tag[i] > 126) {
            tag[i] = '?';
        }
    }

    p = RegistryList.p_Next;
    while (p != NULL) {
        if (p->p_Kind == FFK_CODEC && p->p_HandledTypes != NULL) {
            for (types = p->p_HandledTypes; *types != NULL; types++) {
                if (FFCodecTypeMatchesFourCC(*types, fourcc, (STRPTR)tag)) {
                    return p;
                }
            }
        }
        p = p->p_Next;
    }
    return NULL;
}

struct FFPlugin *
FFRegistryFindByKind(struct FastForwardBase *base, UWORD kind)
{
    return FFRegistryWalk(base, kind, 0UL);
}

struct FFPlugin *
FFRegistryFindSink(struct FastForwardBase *base, ULONG caps)
{
    return FFRegistryWalk(base, FFK_SINK, caps);
}

struct FFPlugin *
FFRegistryFindByMime(struct FastForwardBase *base, UWORD kind,
    CONST_STRPTR mime)
{
    struct FFPlugin *p;
    CONST_STRPTR *types;

    (void)base;

    if (mime == NULL) {
        return NULL;
    }

    p = RegistryList.p_Next;
    while (p != NULL) {
        if (p->p_Kind == kind && p->p_HandledTypes != NULL) {
            for (types = p->p_HandledTypes; *types != NULL; types++) {
                if (FFStrEqualNoCase(*types, mime)) {
                    return p;
                }
            }
        }
        p = p->p_Next;
    }

    return NULL;
}

struct FFPlugin *
FFRegistryFindByPluginName(struct FastForwardBase *base, CONST_STRPTR pname)
{
    struct FFPlugin *p;

    (void)base;

    if (pname == NULL) {
        return NULL;
    }
    p = RegistryList.p_Next;
    while (p != NULL) {
        if (p->p_Name != NULL && FFStrEqual(p->p_Name, pname)) {
            return p;
        }
        p = p->p_Next;
    }

    return NULL;
}

struct FFPlugin *
FFRegistryFindByName(struct FastForwardBase *base, CONST_STRPTR name)
{
    struct FFPlugin *p;

    (void)base;

    if (name == NULL) {
        return NULL;
    }

    p = RegistryList.p_Next;
    while (p != NULL) {
        if (p->p_Description != NULL &&
            FFStrEqualNoCase(p->p_Description, name)) {
            return p;
        }
        p = p->p_Next;
    }

    return NULL;
}

/*
 * An FFK_VISUAL plugin by identity (p_Name) or description; an empty
 * name picks the first visualiser installed.
 */
struct FFPlugin *
FFRegistryFindVisual(struct FastForwardBase *base, CONST_STRPTR name)
{
    struct FFPlugin *p;

    (void)base;
    p = RegistryList.p_Next;
    while (p != NULL) {
        if (p->p_Kind == FFK_VISUAL &&
            (name == NULL || name[0] == '\0' ||
             (p->p_Name != NULL && FFStrEqualNoCase(p->p_Name, name)) ||
             (p->p_Description != NULL &&
              FFStrEqualNoCase(p->p_Description, name)))) {
            return p;
        }
        p = p->p_Next;
    }
    return NULL;
}

/*
 * FFRegistryFirstPlugin: head-of-list accessor for the public
 * NextFFPlugin LVO. Callers walk subsequent records via the public
 * p_Next field of struct FFPlugin (declared in <libraries/ffplugin.h>),
 * so a single LVO is enough to expose the whole registry. Returns
 * NULL when no plugins are registered (built-ins or LoadSeg'd).
 */
struct FFPlugin *
FFRegistryFirstPlugin(struct FastForwardBase *base)
{
    (void)base;
    return RegistryList.p_Next;
}

void
FFRegistryAddPlugin(struct FFPlugin *plugin)
{
    struct FFPlugin *p;

    if (plugin == NULL) {
        return;
    }
    /*
     * LoadFFPlugins re-registers the built-ins on every call. Adding one
     * that is already listed would link it to itself (it is usually the
     * head) and every later walk of the registry would loop forever.
     */
    for (p = RegistryList.p_Next; p != NULL; p = p->p_Next) {
        if (p == plugin) {
            return;
        }
    }

    plugin->p_Next = RegistryList.p_Next;
    RegistryList.p_Next = plugin;
}
