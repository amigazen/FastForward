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
 * ff_loader.c - LoadSeg plugin scanner (derived from PluginDemo master.c)
 *
 * Plugin directory discovery is dynamic: FFLoaderResolveDir() picks
 * the path once at InitLib time and caches it on fb_PluginDir. There
 * is no compile-time path string; packagers control where plugins
 * live by setting the FastForward: assign or the FastForward/Plugins
 * ENV: variable, in the same spirit as datatypes.library descriptors.
 */

#include <exec/types.h>
#include <exec/memory.h>
#include <proto/exec.h>
#include <proto/dos.h>
#include <dos/dosextens.h>

#include <libraries/ffplugin.h>
#include <fastforward/ff_internal.h>

extern struct DosLibrary *DOSBase;

/*
 * ABI v1 admission check for one plugin record. Rejects records built
 * against a newer engine, records too short to hold the v1 entry points,
 * and records without an identity.
 */
#define FF_PLUGIN_MIN_SIZE ((UWORD)(ULONG)&(((struct FFPlugin *)0)->p_Reserved))

static BOOL
FFLoaderPluginIsValid(const struct FFPlugin *p)
{
    if (p->p_Version < 1 || p->p_EngineVersion > FFENGINE_VERSION) {
        return FALSE;
    }
    if (p->p_StructSize < FF_PLUGIN_MIN_SIZE) {
        return FALSE;
    }
    if (p->p_Name == NULL || p->p_Name[0] == '\0') {
        return FALSE;
    }
    return TRUE;
}

/* TRUE when candidate a should replace already-registered b. */
static BOOL
FFLoaderIsNewer(const struct FFPlugin *a, const struct FFPlugin *b)
{
    if (a->p_PluginVersion != b->p_PluginVersion) {
        return (BOOL)(a->p_PluginVersion > b->p_PluginVersion);
    }
    return (BOOL)(a->p_PluginRevision >= b->p_PluginRevision);
}

/*
 * Scan plugindir for LoadSeg segments containing FFPluginHead.
 * Appends matching FFPlugin records to the dummy list head (plugin->p_Next chain).
 * Records segment lists on head->ph_Next chain for later UnLoadSeg.
 */
static BOOL
FFLoaderHasKindExtension(CONST_STRPTR name)
{
    CONST_STRPTR p;
    CONST_STRPTR ext;

    if (name == NULL) {
        return FALSE;
    }

    ext = NULL;
    for (p = name; *p != '\0'; p++) {
        if (*p == '.') {
            ext = p + 1;
        }
    }

    if (ext == NULL) {
        return FALSE;
    }

    if (FFStrEqual(ext, "source") ||
        FFStrEqual(ext, "demux") ||
        FFStrEqual(ext, "codec") ||
        FFStrEqual(ext, "filter") ||
        FFStrEqual(ext, "mux") ||
        FFStrEqual(ext, "sink") ||
        FFStrEqual(ext, "visual")) {
        return TRUE;
    }

    return FALSE;
}

LONG
FFLoaderInitPlugins(CONST_STRPTR dir, struct FFPlugin *plugin,
    struct FFPluginHead *head)
{
    struct FileInfoBlock *fib;
    struct FFPlugin *list;
    BPTR lock;
    BPTR oldlock;
    LONG loaded;
    BPTR realsl;
    UBYTE *sl;
    ULONG size;
    ULONG i;
    ULONG need;
    struct FFPluginHead *h;
    UWORD w0;
    UWORD w1;
    struct FFPlugin *p;
    struct FFPlugin *p2;
    struct FFPlugin *list2;

    loaded = 0;

    if (dir == NULL || plugin == NULL || head == NULL) {
        return 0;
    }

    list = plugin;

    while (list->p_Next != NULL) {
        list = list->p_Next;
    }

    fib = (struct FileInfoBlock *)AllocDosObject(DOS_FIB, NULL);
    if (fib == NULL) {
        return 0;
    }

    lock = Lock((STRPTR)dir, SHARED_LOCK);
    if (lock == (BPTR)NULL) {
        FreeDosObject(DOS_FIB, fib);
        return 0;
    }

    if (Examine(lock, fib)) {
        if (fib->fib_DirEntryType > 0) {
            oldlock = CurrentDir(lock);

            while (ExNext(lock, fib)) {
                if (!FFLoaderHasKindExtension(fib->fib_FileName)) {
                    continue;
                }

                realsl = LoadSeg(fib->fib_FileName);
                if (realsl == (BPTR)NULL) {
                    continue;
                }

                sl = (UBYTE *)((ULONG)realsl << 2);
                size = *((ULONG *)(sl - 4));
                size -= sizeof(struct FFPluginHead);
                need = 0;
                h = NULL;

                for (i = 0; need == 0 && i < size; i += 2) {
                    w0 = *((UWORD *)(sl + 4 + i));
                    w1 = *((UWORD *)(sl + 6 + i));
                    if (w0 == (UWORD)(FFPLUGINHEAD_ID >> 16) &&
                        w1 == (UWORD)(FFPLUGINHEAD_ID & 0xFFFF)) {
                        h = (struct FFPluginHead *)(sl + 4 + i - 4);
                        for (p = h->ph_FirstPlugin; p != NULL; p = p2) {
                            p2 = p->p_Next;
                            p->p_Next = NULL;

                            if (FFLoaderPluginIsValid(p)) {
                                need = 1;
                                list2 = (struct FFPlugin *)plugin;
                                while (list2->p_Next != NULL &&
                                    !FFStrEqual(p->p_Name,
                                                list2->p_Next->p_Name)) {
                                    list2 = list2->p_Next;
                                }
                                if (list2->p_Next != NULL) {
                                    if (FFLoaderIsNewer(p, list2->p_Next)) {
                                        /*
                                         * Same p_Name, newer or equal
                                         * version: splice p in place of the
                                         * old record, keeping the old
                                         * record's successor so the rest of
                                         * the registry stays reachable.
                                         */
                                        p->p_Next = list2->p_Next->p_Next;
                                        if (list2->p_Next == list) {
                                            list = p;
                                        }
                                        list2->p_Next = p;
                                    }
                                } else {
                                    list->p_Next = p;
                                    list = p;
                                }
                                loaded++;
                            }
                        }
                    }
                }

                if (need == 0) {
                    UnLoadSeg(realsl);
                } else {
                    h->ph_SegList = realsl;
                    h->ph_Next = head->ph_Next;
                    head->ph_Next = h;
                }
            }

            SetIoErr(0);
            CurrentDir(oldlock);
        }
    }

    UnLock(lock);
    FreeDosObject(DOS_FIB, fib);

    return loaded;
}

/*
 * Resolve the default plugin directory at init time.
 *
 *   1. GetVar("FastForward/Plugins") - app or user override via ENV:
 *   2. Lock("FastForward:Plugins")   - assign-based install
 *   3. FF_PLUGIN_FALLBACK            - "LIBS:FastForward/Plugins"
 *
 * The result is cached on base->fb_PluginDir and used whenever the
 * application calls LoadFFPlugins(NULL). Apps that want to load from
 * a private bundle (e.g. an installer test build) still pass an
 * explicit directory; the cached default is the one the public
 * library presents to everyone else.
 */
LONG
FFLoaderResolveDir(struct FastForwardBase *base)
{
    STRPTR buf;
    LONG n;
    BPTR lock;
    struct Process *me;
    APTR oldWin;

    if (base == NULL) {
        return -1;
    }

    if (base->fb_PluginDir != NULL) {
        return 0;
    }

    buf = (STRPTR)AllocMem(FF_PLUGIN_DIR_MAX, MEMF_CLEAR | MEMF_ANY);
    if (buf == NULL) {
        return -1;
    }

    /* 1. ENV variable */
    n = GetVar((STRPTR)FF_PLUGIN_ENV, buf, FF_PLUGIN_DIR_MAX - 1, 0);
    if (n > 0) {
        buf[n] = '\0';
        base->fb_PluginDir = buf;
        base->fb_PluginDirLen = FF_PLUGIN_DIR_MAX;
        return 0;
    }

    /*
     * 2. Logical assign. Locking an assign that does not exist makes
     * AmigaDOS ask the user to "insert volume FastForward", in the
     * middle of OpenLibrary. Suppress requesters for the probe: a
     * missing assign just means "use the fallback".
     */
    me = (struct Process *)FindTask(NULL);
    oldWin = NULL;
    if (me->pr_Task.tc_Node.ln_Type == NT_PROCESS) {
        oldWin = me->pr_WindowPtr;
        me->pr_WindowPtr = (APTR)-1L;
    }
    lock = Lock((STRPTR)FF_PLUGIN_ASSIGN, SHARED_LOCK);
    if (me->pr_Task.tc_Node.ln_Type == NT_PROCESS) {
        me->pr_WindowPtr = oldWin;
    }
    if (lock != (BPTR)NULL) {
        UnLock(lock);
        FFStrCopy(buf, FF_PLUGIN_ASSIGN);
        base->fb_PluginDir = buf;
        base->fb_PluginDirLen = FF_PLUGIN_DIR_MAX;
        return 0;
    }

    /* 3. Fallback */
    FFStrCopy(buf, FF_PLUGIN_FALLBACK);
    base->fb_PluginDir = buf;
    base->fb_PluginDirLen = FF_PLUGIN_DIR_MAX;
    return 0;
}

VOID
FFLoaderFreeDir(struct FastForwardBase *base)
{
    if (base == NULL || base->fb_PluginDir == NULL) {
        return;
    }
    FreeMem(base->fb_PluginDir, base->fb_PluginDirLen);
    base->fb_PluginDir = NULL;
    base->fb_PluginDirLen = 0;
}
