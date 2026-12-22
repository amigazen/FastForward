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
 * LibInit.c - ROMTag, library data table, version strings,
 *             and the L_OpenLibs / L_CloseLibs helpers used by
 *             StartUp.c's InitLib / ExpungeLib bodies.
 *
 * The split between StartUp.c and LibInit.c follows the CLib37x
 * convention (Andreas R. Kleinert's reference shared-library
 * skeleton): StartUp.c carries the LVO trap (LibStart, InitLib,
 * OpenLib, CloseLib, ExpungeLib, ExtFuncLib, FuncTab, InitTab),
 * LibInit.c carries the resident header (ROMTag), the auto-init
 * data initialisation table (DataTab), the version strings, and
 * the L_OpenLibs / L_CloseLibs pair that the trap calls into.
 *
 * Keeping these in separate translation units means a future
 * version-string bump or extra base-library open does not force
 * recompilation of StartUp.c (which otherwise rarely changes), and
 * matches the pattern shipped with example.library so anyone
 * reading the source already knows where things live.
 */

#define __USE_SYSBASE

#include <exec/types.h>
#include <exec/memory.h>
#include <exec/libraries.h>
#include <exec/execbase.h>
#include <graphics/gfx.h>
#include <exec/resident.h>
#include <exec/initializers.h>
#include <exec/lists.h>

#include <proto/exec.h>
#include <proto/dos.h>
#include <proto/utility.h>

#include <libraries/fastforward.h>
#include <fastforward/ff_internal.h>
#include <fastforward/compiler.h>

/* ------------------------------------------------------------------ */
/* Library version. Bump REVISION on every release; bump VERSION when */
/* the LVO surface or ABI changes in an incompatible way.             */
/* ------------------------------------------------------------------ */
#define FF_LIB_VERSION  1
#define FF_LIB_REVISION 0

/*
 * The $VER: tag is the standard AmigaDOS Version command marker.
 * `Version FastForward.library FULL` returns the matching string.
 * Keep the format exactly so AmigaDOS Version parses cleanly.
 */
#define EXLIBNAME "fastforward"
#define EXLIBVER  " 1.0 (30.5.2026)"

const char FF_LibName[] = EXLIBNAME ".library";
const char FF_LibID[]   = EXLIBNAME EXLIBVER;
const char FF_VerString[] = "\0$VER: " EXLIBNAME EXLIBVER;

/* ------------------------------------------------------------------ */
/* Base libraries we depend on at all times.                            */
/*                                                                      */
/*   dos.library     - file I/O, Process creation                      */
/*   utility.library - tag list manipulation, Stricmp                  */
/*                                                                      */
/* timer.device and realtime.library are deliberately NOT opened here. */
/* ff_clock.c opens them lazily the first time a clock of that kind is */
/* created, and ref-counts the open across all FFClock instances, so   */
/* a movie-playing Workbench tool never pays for realtime.library if   */
/* the file format does not need a Conductor.                          */
/* ------------------------------------------------------------------ */

extern struct ExecBase    *SysBase;
extern struct DosLibrary  *DOSBase;
extern struct Library     *UtilityBase;
extern struct GfxBase     *GfxBase;

ULONG __SAVE_DS__
L_OpenLibs(VOID)
{
    DOSBase = (struct DosLibrary *)OpenLibrary("dos.library", 37);
    if (DOSBase == NULL) {
        return 1;
    }
    UtilityBase = OpenLibrary("utility.library", 37);
    if (UtilityBase == NULL) {
        CloseLibrary((struct Library *)DOSBase);
        DOSBase = NULL;
        return 1;
    }
    GfxBase = (struct GfxBase *)OpenLibrary("graphics.library", 39);
    if (GfxBase == NULL) {
        CloseLibrary(UtilityBase);
        UtilityBase = NULL;
        CloseLibrary((struct Library *)DOSBase);
        DOSBase = NULL;
        return 1;
    }
    return 0;
}

VOID __SAVE_DS__
L_CloseLibs(VOID)
{
    if (GfxBase != NULL) {
        CloseLibrary((struct Library *)GfxBase);
        GfxBase = NULL;
    }
    if (UtilityBase != NULL) {
        CloseLibrary(UtilityBase);
        UtilityBase = NULL;
    }
    if (DOSBase != NULL) {
        CloseLibrary((struct Library *)DOSBase);
        DOSBase = NULL;
    }
}

/* ------------------------------------------------------------------ */
/* ROMTag and library data initialisation table.                        */
/*                                                                      */
/* The Resident structure is what Exec scans for at LoadSeg time. It   */
/* references InitTab (in StartUp.c) which carries the function table  */
/* and the data initialisation table (below). Exec applies DataTab to  */
/* freshly allocated FastForwardBase memory before passing control to  */
/* InitLib, so by the time InitLib runs the lib_Node, lib_Flags,       */
/* lib_Version, lib_Revision and lib_IdString fields are already       */
/* populated.                                                           */
/*                                                                      */
/* Keeping ROMTag in this file (rather than StartUp.c) follows         */
/* CLib37x: it makes "version stuff" a single locality of change, and  */
/* avoids needing to recompile StartUp.c on every release.             */
/* ------------------------------------------------------------------ */

extern struct InitTable InitTab;
extern APTR EndResident;

struct Resident ROMTag = {
    RTC_MATCHWORD,
    &ROMTag,
    &EndResident,
    RTF_AUTOINIT,
    FF_LIB_VERSION,
    NT_LIBRARY,
    0,
    (APTR)FF_LibName,
    (APTR)FF_LibID,
    (APTR)&InitTab
};

APTR EndResident;

/*
 * Auto-init data table. Exec walks this with InitStruct() and patches
 * the matching offsets into the freshly allocated library base. The
 * 0xE000 prefix marks an INITWORD slot; 0x80 marks an INITLONG-pointer
 * (used here for the name and id string fields).
 *
 * struct MyDataInit lives in <fastforward/ff_internal.h> because both
 * StartUp.c (which references &DataTab from InitTab) and LibInit.c
 * (where the storage actually lives) need to agree on the layout.
 */
struct MyDataInit DataTab = {
    0xE000, 8,  NT_LIBRARY,
    0x80,   10, (ULONG)FF_LibName,
    0xE000, 14, LIBF_SUMUSED | LIBF_CHANGED,
    0xE000, 20, FF_LIB_VERSION,
    0xE000, 22, FF_LIB_REVISION,
    0x80,   24, (ULONG)FF_LibID,
    (ULONG)0
};

/* ------------------------------------------------------------------ */
/* SAS/C abort-handling stubs.                                          */
/*                                                                      */
/* sc.lib pulls in CTRL-C / abort hooks for stand-alone executables;   */
/* a shared library cannot use them. Kleinert's example.library uses   */
/* the same trick - declare empty bodies for __chkabort / _CXBRK so    */
/* the linker is satisfied and never actually breaks the library on    */
/* a Ctrl-C in the calling app.                                         */
/* ------------------------------------------------------------------ */
#ifdef __SASC
void __regargs __chkabort(void) { }
void __regargs _CXBRK(void)     { }
#endif
