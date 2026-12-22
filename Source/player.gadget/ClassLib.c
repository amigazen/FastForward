/*
 * ClassLib.c - player.gadget BOOPSI class library bootstrap.
 *
 * Plain C only. A BOOPSI class library needs the standard Exec shared
 * library plumbing - resident tag, auto-init data and function
 * tables, Open/Close/Expunge/ExtFunc entries - plus one extra LVO
 * (_GetEngine) that returns the public Class * for the player gadget.
 *
 * Register-argument and saveds attributes are taken from the NDK 3.2R4
 * <clib/compiler-specific.h> macros (__ASM__, __SAVE_DS__, __REG__)
 * so the source compiles unchanged under SAS/C, vbcc, StormC and the
 * AmigaOS GCC port. None of this requires a separate assembler pass.
 */

#define __USE_SYSBASE

#include <exec/types.h>
#include <exec/memory.h>
#include <exec/nodes.h>
#include <exec/libraries.h>
#include <exec/execbase.h>
#include <exec/resident.h>
#include <dos/dos.h>
#include <intuition/classes.h>

#include <proto/exec.h>

#include <clib/compiler-specific.h>

#define CLASSLIBVERSION  1
#define CLASSLIBREVISION 0

/* ------------------------------------------------------------------ */
/* Library identity strings live in PlayerGClass.c.                    */
/* ------------------------------------------------------------------ */
extern struct ExecBase *SysBase;
extern const UBYTE LibName[];
extern const UBYTE LibId[];

/* ------------------------------------------------------------------ */
/* Boopsi class entry points implemented in PlayerGClass.c.            */
/*                                                                     */
/* _UserLibInit / _UserLibCleanup are called from C inside LibInit /   */
/* LibExpunge below. They MUST be plain C `__SAVE_DS__` functions,    */
/* NOT `__ASM__ __REG__(a6, ...)` ones - the bodies do inline         */
/* OpenLibrary() calls which SAS/C compiles to                         */
/*                                                                     */
/*     move.l _SysBase,a6                                              */
/*     jsr    _LVOOpenLibrary(a6)                                      */
/*                                                                     */
/* If those functions also took mybase in A6 the compiler would have   */
/* to spill it across every library call, and the optimiser frequently */
/* gets that wrong - the symptom being "OpenLibrary(\"player.gadget\") */
/* hangs". The fastforward.library L_OpenLibs / L_CloseLibs pair uses  */
/* this same plain-C convention and has been bulletproof for months.   */
/*                                                                     */
/* _GetEngine IS a real LVO so it KEEPS __REG__(a6) - Exec puts the    */
/* class library base in A6 before calling through the FuncTab, and    */
/* the body of _GetEngine only reads a global and returns; no inline   */
/* library calls there so the A6 conflict cannot occur.                */
/* ------------------------------------------------------------------ */
struct ClassLibrary * __SAVE_DS__ _UserLibInit(
    struct ClassLibrary *mybase);
struct ClassLibrary * __SAVE_DS__ _UserLibCleanup(
    struct ClassLibrary *mybase);
Class *__ASM__ __SAVE_DS__ _GetEngine(
    __REG__(a6, struct ClassLibrary *mybase));

/* ------------------------------------------------------------------ */
/* Class library base. ClassLibrary embeds struct Library and exposes  */
/* the public Class *; we tack on the SegList slot so LibExpunge can   */
/* return it intact to Exec when the library is unloaded.              */
/* ------------------------------------------------------------------ */
struct PlayerClassBase {
    struct ClassLibrary  pcb_ClassLib;
    BPTR                 pcb_SegList;
};

/* ------------------------------------------------------------------ */
/* Forward declarations of the LVO entries.                            */
/* ------------------------------------------------------------------ */
static LONG __ASM__ LibStart(void);
static struct PlayerClassBase *__ASM__ __SAVE_DS__ LibInit(
    __REG__(d0, struct PlayerClassBase *base),
    __REG__(a0, BPTR seglist),
    __REG__(a6, struct ExecBase *sysbase));
static struct PlayerClassBase *__ASM__ __SAVE_DS__ LibOpen(
    __REG__(a6, struct PlayerClassBase *base));
static BPTR __ASM__ __SAVE_DS__ LibClose(
    __REG__(a6, struct PlayerClassBase *base));
static BPTR __ASM__ __SAVE_DS__ LibExpunge(
    __REG__(a6, struct PlayerClassBase *base));
static ULONG __ASM__ LibExtFunc(void);

/* ------------------------------------------------------------------ */
/* EndResident is a placeholder symbol marking the end of the resident */
/* range; the Exec loader only cares about its address, not its value. */
/*                                                                      */
/* IMPORTANT: EndResident MUST be placed AFTER the ROMTag definition   */
/* in this translation unit. Exec's resident scan uses                 */
/*                                                                      */
/*     ptr = rt_EndSkip                                                 */
/*                                                                      */
/* to advance past the resident structure when looking for the next    */
/* RTC_MATCHWORD in the segment. If &EndResident is less than &ROMTag  */
/* the scan walks BACKWARDS, hits the same MatchTag again and          */
/* OpenLibrary() never returns - exactly the silent hang we saw on the */
/* PlayerDemo run.                                                      */
/*                                                                      */
/* We forward-declare it here so ROMTag.rt_EndSkip can take its         */
/* address; the storage definition lives at the bottom of this file,   */
/* matching the layout used by fastforward.library/LibInit.c.          */
/* ------------------------------------------------------------------ */
extern APTR EndResident;

/* ------------------------------------------------------------------ */
/* Function (LVO) jump table. Order matches Exec's base-libraries     */
/* offsets: -30 OpenLib, -36 CloseLib, -42 ExpungeLib, -48 ExtFuncLib */
/* with our custom -54 _GetEngine on top, terminated by (APTR)-1.     */
/* ------------------------------------------------------------------ */
static APTR FuncTab[] = {
    (APTR)LibOpen,
    (APTR)LibClose,
    (APTR)LibExpunge,
    (APTR)LibExtFunc,
    (APTR)_GetEngine,
    (APTR)((LONG)-1)
};

/* ------------------------------------------------------------------ */
/* Auto-init data table.                                                */
/*                                                                      */
/* Exec walks this with InitStruct() after allocating the library base */
/* but before our LibInit() runs, so by the time LibInit() is invoked  */
/* the lib_Node, lib_Flags, lib_Version, lib_Revision and lib_IdString */
/* fields are already populated.                                        */
/*                                                                      */
/* Offsets are written out literally - matching the layouts in         */
/* <exec/nodes.h> and <exec/libraries.h> - rather than via STRUCTOFFSET,*/
/* because the NDK 3.2R4 <exec/initializers.h> no longer ships the     */
/* STRUCTOFFSET macro (it provides OFFSET() which expects struct tags  */
/* that some SAS/C revisions do not pre-typedef). The literal form is  */
/* identical to the pattern fastforward.library itself uses in         */
/* FastForward/Source/library/LibInit.c.                                */
/*                                                                      */
/*   0xE000 + UWORD(offset) + UWORD(value)      -> INITWORD             */
/*   0x80   + UBYTE(offset) + ULONG(value)      -> INITLONG (pointer)   */
/* ------------------------------------------------------------------ */
struct PlayerClassInitData {
    UWORD ln_Type_Init;
    UWORD ln_Type_Offset;
    UWORD ln_Type_Content;

    UBYTE ln_Name_Init;
    UBYTE ln_Name_Offset;
    ULONG ln_Name_Content;

    UWORD lib_Flags_Init;
    UWORD lib_Flags_Offset;
    UWORD lib_Flags_Content;

    UWORD lib_Version_Init;
    UWORD lib_Version_Offset;
    UWORD lib_Version_Content;

    UWORD lib_Revision_Init;
    UWORD lib_Revision_Offset;
    UWORD lib_Revision_Content;

    UBYTE lib_IdString_Init;
    UBYTE lib_IdString_Offset;
    ULONG lib_IdString_Content;

    ULONG EndMarker;
};

static struct PlayerClassInitData DataTab = {
    0xE000,  8, (UWORD)NT_LIBRARY,
    0x80,   10, (ULONG)LibName,
    0xE000, 14, (UWORD)(LIBF_SUMUSED | LIBF_CHANGED),
    0xE000, 20, (UWORD)CLASSLIBVERSION,
    0xE000, 22, (UWORD)CLASSLIBREVISION,
    0x80,   24, (ULONG)LibId,
    (ULONG)0
};

/* ------------------------------------------------------------------ */
/* Init table referenced by ROMTag.rt_Init.                            */
/* ------------------------------------------------------------------ */
static APTR InitTab[] = {
    (APTR)sizeof(struct PlayerClassBase),
    (APTR)FuncTab,
    (APTR)&DataTab,
    (APTR)LibInit
};

/* ------------------------------------------------------------------ */
/* Resident tag. The Exec loader picks this up at LoadSeg time when    */
/* RTF_AUTOINIT is set, applies InitTab/DataTab and calls LibInit.     */
/* ------------------------------------------------------------------ */
struct Resident ROMTag = {
    RTC_MATCHWORD,
    &ROMTag,
    (struct Resident *)&EndResident,
    RTF_AUTOINIT,
    CLASSLIBVERSION,
    NT_LIBRARY,
    0,
    (APTR)LibName,
    (APTR)LibId,
    (APTR)InitTab
};

/* ------------------------------------------------------------------ */
/* Storage for the EndResident marker. Must be defined AFTER ROMTag    */
/* so the linker places it at a higher address: Exec's resident scan  */
/* uses rt_EndSkip to advance past us, and a backwards EndSkip locks  */
/* OpenLibrary() up. Mirrors LibInit.c in fastforward.library.        */
/* ------------------------------------------------------------------ */
APTR EndResident;

/* ------------------------------------------------------------------ */
/* If the user runs the library as a normal CLI command, return -1 so  */
/* AmigaDOS prints the standard "command failed" message rather than   */
/* trying to execute garbage from the start of the segment.            */
/* ------------------------------------------------------------------ */
static LONG
__ASM__ LibStart(void)
{
    return -1;
}

/* ------------------------------------------------------------------ */
/* LibInit - first call after Exec allocates the library base.        */
/* InitStruct() has already populated the auto-init fields, so we     */
/* only stash SysBase + SegList and hand off to PlayerGClass.c's      */
/* _UserLibInit which opens supporting libraries and registers the   */
/* player.gadget / playback.gadget BOOPSI classes.                    */
/* ------------------------------------------------------------------ */
static struct PlayerClassBase *
__ASM__ __SAVE_DS__ LibInit(
    __REG__(d0, struct PlayerClassBase *base),
    __REG__(a0, BPTR seglist),
    __REG__(a6, struct ExecBase *sysbase))
{
    struct ClassLibrary *result;

    SysBase = sysbase;
    base->pcb_SegList = seglist;

    result = _UserLibInit(&base->pcb_ClassLib);
    if (result == NULL) {
        /* User init refused - free our base and abort the LoadSeg. */
        FreeMem(
            (APTR)((BYTE *)base - base->pcb_ClassLib.cl_Lib.lib_NegSize),
            base->pcb_ClassLib.cl_Lib.lib_NegSize +
            base->pcb_ClassLib.cl_Lib.lib_PosSize);
        return NULL;
    }
    return base;
}

static struct PlayerClassBase *
__ASM__ __SAVE_DS__ LibOpen(__REG__(a6, struct PlayerClassBase *base))
{
    base->pcb_ClassLib.cl_Lib.lib_OpenCnt++;
    base->pcb_ClassLib.cl_Lib.lib_Flags &= ~LIBF_DELEXP;
    return base;
}

static BPTR
__ASM__ __SAVE_DS__ LibClose(__REG__(a6, struct PlayerClassBase *base))
{
    base->pcb_ClassLib.cl_Lib.lib_OpenCnt--;
    if (base->pcb_ClassLib.cl_Lib.lib_OpenCnt == 0) {
        if (base->pcb_ClassLib.cl_Lib.lib_Flags & LIBF_DELEXP) {
            return LibExpunge(base);
        }
    }
    return (BPTR)NULL;
}

/* ------------------------------------------------------------------ */
/* LibExpunge - last chance before Exec frees the library memory.    */
/* _UserLibCleanup returns NULL if any of our BOOPSI classes still   */
/* has live objects; in that case we re-arm LIBF_DELEXP and refuse  */
/* the expunge so a later CloseLib can retry.                       */
/* ------------------------------------------------------------------ */
static BPTR
__ASM__ __SAVE_DS__ LibExpunge(__REG__(a6, struct PlayerClassBase *base))
{
    BPTR                 seglist;
    struct ClassLibrary *result;

    if (base->pcb_ClassLib.cl_Lib.lib_OpenCnt != 0) {
        base->pcb_ClassLib.cl_Lib.lib_Flags |= LIBF_DELEXP;
        return (BPTR)NULL;
    }

    result = _UserLibCleanup(&base->pcb_ClassLib);
    if (result == NULL) {
        base->pcb_ClassLib.cl_Lib.lib_Flags |= LIBF_DELEXP;
        return (BPTR)NULL;
    }

    seglist = base->pcb_SegList;
    Remove(&base->pcb_ClassLib.cl_Lib.lib_Node);
    FreeMem(
        (APTR)((BYTE *)base - base->pcb_ClassLib.cl_Lib.lib_NegSize),
        base->pcb_ClassLib.cl_Lib.lib_NegSize +
        base->pcb_ClassLib.cl_Lib.lib_PosSize);
    return seglist;
}

static ULONG
__ASM__ LibExtFunc(void)
{
    return 0;
}

/* ------------------------------------------------------------------ */
/* SAS/C abort-handling stubs. sc.lib pulls in __chkabort / _CXBRK    */
/* for stand-alone executables; a shared library must never be torn  */
/* down by Ctrl-C in the calling application, so we stub these out.  */
/* ------------------------------------------------------------------ */
#ifdef __SASC
void __regargs __chkabort(void) { }
void __regargs _CXBRK(void)     { }
#endif
