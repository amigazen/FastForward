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
 * StartUp.c - fastforward.library LVO trap, function table, and the
 *             InitLib / OpenLib / CloseLib / ExpungeLib / ExtFuncLib
 *             handlers that Exec calls through the auto-init pattern.
 *
 * The split between StartUp.c and LibInit.c follows the CLib37x
 * convention. StartUp.c carries:
 *   - LibStart trap (returns -1 if someone runs us as an executable)
 *   - the FuncTab[] in LVO order, terminated by (APTR)-1
 *   - the InitTab the ROMTag points at
 *   - InitLib / OpenLib / CloseLib / ExpungeLib / ExtFuncLib
 *   - the long list of __ASM__ / __REG__ declarations for every LVO
 *
 * LibInit.c carries everything that may legitimately change between
 * releases (ROMTag, DataTab, version strings, base-library opens), so
 * version bumps do not force a StartUp.c rebuild.
 */

#include <exec/types.h>
#include <exec/libraries.h>
#include <exec/execbase.h>
#include <exec/resident.h>
#include <exec/initializers.h>
#include <proto/exec.h>
#include <proto/dos.h>
#include <proto/alib.h>     /* NewList, AddTail / AddHead, etc. */

#include <libraries/fastforward.h>
#include <fastforward/ff_internal.h>
#include <fastforward/compiler.h>
#include <fastforward/ff_c2p.h>

extern ULONG L_OpenLibs(void);
extern void L_CloseLibs(void);

/* Symbols supplied by LibInit.c. */
extern struct Resident ROMTag;
extern const char FF_LibName[];
extern const char FF_LibID[];

struct FastForwardBase *FastForwardBase = NULL;

struct ExecBase   *SysBase = NULL;
struct DosLibrary *DOSBase = NULL;
struct Library    *UtilityBase = NULL;

#define FF_LIB_VERSION  1
#define FF_LIB_REVISION 0

LONG __ASM__ LibStart(void);
struct FastForwardBase * __ASM__ __SAVE_DS__ InitLib(
    __REG__(a6, struct ExecBase *sysbase),
    __REG__(a0, BPTR seglist),
    __REG__(d0, struct FastForwardBase *base));
struct FastForwardBase * __ASM__ __SAVE_DS__ OpenLib(
    __REG__(a6, struct FastForwardBase *base));
BPTR __ASM__ __SAVE_DS__ CloseLib(
    __REG__(a6, struct FastForwardBase *base));
BPTR __ASM__ __SAVE_DS__ ExpungeLib(
    __REG__(a6, struct FastForwardBase *base));
ULONG __ASM__ ExtFuncLib(void);

APTR FuncTab[];

/*
 * Public LVO entry points (implemented in ff_lib.c) and their vector
 * order are generated from include/sfd/fastforward_lib.sfd into
 * ff_lvo.h by tools/genlvo.py. Never hand-edit the order.
 */
#include "ff_lvo.h"

extern struct Resident ROMTag;
extern APTR EndResident;

extern struct MyDataInit DataTab;

struct InitTable InitTab = {
    (ULONG)sizeof(struct FastForwardBase),
    (APTR *)FuncTab,
    (APTR)&DataTab,
    (APTR)InitLib
};

APTR FuncTab[] = {
    (APTR)OpenLib,
    (APTR)CloseLib,
    (APTR)ExpungeLib,
    (APTR)ExtFuncLib,

    FF_LVO_VECTORS
    (APTR)((LONG)-1)
};

/*
 * StartUp.c needs FreeMem; ensure proto/exec is included earlier (it is).
 */

LONG
__ASM__ LibStart(void)
{
    return -1;
}

struct FastForwardBase *
__ASM__ __SAVE_DS__ InitLib(
    __REG__(a6, struct ExecBase *sysbase),
    __REG__(a0, BPTR seglist),
    __REG__(d0, struct FastForwardBase *base))
{
    FastForwardBase = base;

    base->lib.lib_Node.ln_Type = NT_LIBRARY;
    base->lib.lib_Flags = LIBF_SUMUSED | LIBF_CHANGED;
    base->lib.lib_Version = FF_LIB_VERSION;
    base->lib.lib_Revision = FF_LIB_REVISION;
    base->lib.lib_IdString = (STRPTR)FF_LibID;

    SysBase = sysbase;
    base->fb_SegList = seglist;

    if (L_OpenLibs() != 0) {
        return (struct FastForwardBase *)NULL;
    }

    NewList(&base->fb_Movies);
    NewList(&base->fb_Graphs);
    NewList(&base->fb_Clocks);

    InitSemaphore(&base->fb_Lock);
    NewList((struct List *)&base->fb_Clients);
    /*
     * Public, so an application or class tracing to the same Output()
     * as the engine can serialise with it (FF_LOG_SEMAPHORE in
     * <libraries/fastforward.h>). AddSemaphore initialises it.
     */
    base->fb_LogLock.ss_Link.ln_Name = (char *)FF_LOG_SEMAPHORE;
    base->fb_LogLock.ss_Link.ln_Pri = 0;
    AddSemaphore(&base->fb_LogLock);

    FFRegistryInit(base);
    FFHostInit(base);

    /* Resolve the default plugin search path now so the cached value
     * is available the first time an app calls LoadFFPlugins(NULL).
     * Failures are non-fatal: built-in plugins still register and the
     * library remains usable. */
    FFLoaderResolveDir(base);

    return base;
}

struct FastForwardBase *
__ASM__ __SAVE_DS__ OpenLib(__REG__(a6, struct FastForwardBase *base))
{
    base->lib.lib_OpenCnt++;
    base->lib.lib_Flags &= ~LIBF_DELEXP;
    /* Runs on the opener's task (under Exec's Forbid): one record per app. */
    FFClientOpen(base);
    return base;
}

BPTR
__ASM__ __SAVE_DS__ CloseLib(__REG__(a6, struct FastForwardBase *base))
{
    FFClientClose(base);
    base->lib.lib_OpenCnt--;

    if (base->lib.lib_OpenCnt == 0) {
        if (base->lib.lib_Flags & LIBF_DELEXP) {
            return ExpungeLib(base);
        }
    }

    return 0;
}

BPTR
__ASM__ __SAVE_DS__ ExpungeLib(__REG__(a6, struct FastForwardBase *base))
{
    BPTR seg;

    if (base->lib.lib_OpenCnt != 0) {
        base->lib.lib_Flags |= LIBF_DELEXP;
        return 0;
    }

    FFRegistryFree(base);
    FFLoaderFreeDir(base);
    FFC2PFreeSharedTable(base);
    FFLogExpunge(base);
    RemSemaphore(&base->fb_LogLock);
    L_CloseLibs();

    seg = base->fb_SegList;

    Remove(&base->lib.lib_Node);
    FreeMem((APTR)((BYTE *)base - base->lib.lib_NegSize),
        base->lib.lib_NegSize + base->lib.lib_PosSize);

    return seg;
}

ULONG
__ASM__ ExtFuncLib(void)
{
    return 0;
}
