/* Copied unchanged from WARP (github/WARP/include/libraries/warp.h, amigazen project)
 * for FastForward's wasm/ plugin builds. Update by copying again. */
#ifndef LIBRARIES_WARP_H
#define LIBRARIES_WARP_H
/*
**  $VER: warp.h 50.1 (21.12.2026)
**
**  WARP - WebAssembly compute kernels for AmigaOS
**
**  Public definitions for warp.library V50.
**
**  warp.library runs WebAssembly functions on behalf of 68k code, in the
**  style of WarpOS RunPPC(): fill in a struct WasmArgs, call RunWasm(),
**  optionally asynchronously with WaitForWasm(). Different builds of
**  warp.library (native 68k interpreter, WinUAE host resident, ...) are
**  separate implementations of exactly this ABI.
**
**  NOTE: the WarpOS PowerPC HAL is also called warp.library (V5.1 at most).
**  This library is V50+; always open it with version 50 or higher.
**
**  Copyright (C) 2026 amigazen project
*/

#ifndef EXEC_TYPES_H
#include <exec/types.h>
#endif

#ifndef UTILITY_TAGITEM_H
#include <utility/tagitem.h>
#endif

#define WARPNAME        "warp.library"
#define WARP_VERSION    50

/* Opaque handles */
struct WasmModule;
struct WasmContext;

/* ---- Call structure ----------------------------------------------------- */

#define WA_MAXARGS      16
#define WA_MAXBUFS      4

/* A block of 68k memory made visible to the Wasm function for one call.
 *
 * The buffer is mapped for the duration of the call: the linear-memory
 * address written into wa_Args[wb_Arg] refers to wb_Addr itself, so the
 * kernel reads and writes the caller's bytes with no copy. wb_Arg must
 * be an i32 parameter. WAB_IN is read-only (a store traps). WAB_OUT is
 * cleared in place before the call. Unused entries have wb_Addr NULL. */
struct WasmBuffer
{
    APTR    wb_Addr;
    ULONG   wb_Len;
    UWORD   wb_Dir;         /* WAB_IN, WAB_OUT or WAB_INOUT */
    UWORD   wb_Arg;         /* index into wa_Args receiving the Wasm address */
};

#define WAB_IN          1
#define WAB_OUT         2
#define WAB_INOUT       3

/* Arguments are packed into wa_Args by the Wasm signature of wa_Func:
 *
 *    i32, f32      one cell (f32 as its IEEE single bit pattern)
 *    i64, f64      two cells, high word first (f64 as IEEE double bits)
 *
 * The result follows the same rule in wa_Result: 32-bit results in
 * wa_Result[0], 64-bit results high word in [0], low word in [1]. */
struct WasmArgs
{
    struct WasmContext *wa_Context; /* from CreateWasmContext() */
    ULONG   wa_Func;                /* from GetWasmFunc() */
    ULONG   wa_Flags;               /* WAF_* */
    ULONG   wa_Args[WA_MAXARGS];
    struct WasmBuffer wa_Buf[WA_MAXBUFS];
    ULONG   wa_Result[2];
    LONG    wa_Trap;                /* WATRAP_* after WAERR_TRAP, else 0 */
    ULONG   wa_Reserved[4];         /* must be 0 */
};

/* wa_Flags */
#define WAF_ASYNC       (1L<<0)     /* RunWasm() returns at once; call
                                       WaitForWasm() for the result */

/* ---- Error codes (RunWasm / WaitForWasm) -------------------------------- */

#define WAERR_SUCCESS   0   /* call finished, results valid */
#define WAERR_ASYNCERR  1   /* context already has an asynchronous call running */
#define WAERR_WAITERR   2   /* WaitForWasm() without a running async call */
#define WAERR_MODULE    3   /* bad context, function index or signature */
#define WAERR_TRAP      4   /* the Wasm code trapped; see wa_Trap */
#define WAERR_NOMEM     5   /* out of memory, or a buffer could not be mapped */
#define WAERR_BADARGS   6   /* buffer too large, bad wb_Arg, reserved fields set */

/* ---- Trap codes (wa_Trap) ----------------------------------------------- */

/* WasmErrorString() accepts both WAERR_* and WATRAP_* codes */
#define WATRAP_BASE             0x100
#define WATRAP_UNREACHABLE      (WATRAP_BASE+1)
#define WATRAP_MEMORY           (WATRAP_BASE+2)  /* out of bounds memory access */
#define WATRAP_DIVZERO          (WATRAP_BASE+3)
#define WATRAP_OVERFLOW         (WATRAP_BASE+4)  /* integer overflow */
#define WATRAP_INDIRECT         (WATRAP_BASE+5)  /* call_indirect type mismatch */
#define WATRAP_TABLE            (WATRAP_BASE+6)  /* undefined table element */
#define WATRAP_UNIMPLEMENTED    (WATRAP_BASE+7)
#define WATRAP_BUDGET           (WATRAP_BASE+8)  /* WA_Budget exhausted */
#define WATRAP_STACK            (WATRAP_BASE+9)  /* call depth exhausted */
#define WATRAP_HOST             (WATRAP_BASE+10)
#define WATRAP_CONVERSION       (WATRAP_BASE+11) /* NaN to integer */
#define WATRAP_ABORT            (WATRAP_BASE+12) /* module called warp.abort */
#define WATRAP_BREAK            (WATRAP_BASE+13) /* stopped by Ctrl-C on the
                                                    running task, or by
                                                    DeleteWasmContext() */

/* ---- CreateWasmContext() tags ------------------------------------------- */

#define WA_Dummy        (TAG_USER + 0x57410000)  /* 'WA' */
#define WA_Budget       (WA_Dummy + 1)  /* ULONG instructions per call, 0 = unlimited */
#define WA_MaxPages     (WA_Dummy + 2)  /* ULONG max linear memory pages (64K each) */
#define WA_MaxFrames    (WA_Dummy + 3)  /* ULONG max Wasm call depth */

/* ---- GetWasmInfo() attributes ------------------------------------------- */

#define WAINFO_Implementation   1   /* WAIMPL_* */
#define WAINFO_Version          2   /* (version << 16) | revision */
#define WAINFO_Float            3   /* TRUE if f32/f64 are supported */
#define WAINFO_Host             4   /* STRPTR describing the engine and host */

#define WAIMPL_NATIVE68K        1   /* interpreter on the Amiga CPU */
#define WAIMPL_UAE              2   /* WinUAE resident, runs on the emulator host */
#define WAIMPL_OS4              3   /* reserved */
#define WAIMPL_EMU68            4   /* reserved */
#define WAIMPL_MORPHOS          5   /* reserved */

/* ---- GetWasmFunc() ------------------------------------------------------ */

#define WASM_NOFUNC     0xFFFFFFFFUL

/* ---- WARP blob ----------------------------------------------------------
 *
 * The container warpbind produces and fat binaries carry in a data hunk.
 * OpenWasmModule() accepts either a blob or a raw "\0asm" module.
 * All fields are big-endian; all offsets are from the start of the blob.
 * The Wasm module is always the last thing in the blob so it can be
 * replaced in place (warppatch) without moving anything else.
 */

#define WARPBLOB_MAGIC      0x57415250UL    /* 'WARP' */
#define WARPBLOB_VERSION    1

struct WarpBlobHeader
{
    ULONG   wbh_Magic;          /* WARPBLOB_MAGIC */
    UWORD   wbh_Version;        /* WARPBLOB_VERSION */
    UWORD   wbh_Flags;          /* 0 */
    ULONG   wbh_HeaderSize;     /* sizeof(struct WarpBlobHeader) */
    ULONG   wbh_WasmOffset;
    ULONG   wbh_WasmLength;
    ULONG   wbh_NumFuncs;
    ULONG   wbh_DescOffset;     /* array of struct WarpFuncDesc */
    ULONG   wbh_StrOffset;      /* NUL-terminated names */
    ULONG   wbh_TotalSize;
};

/* How a 68k caller passes arguments to the generated stub */
#define WFD_ABI_STACK       0   /* C stack, SAS/C/vbcc/gcc cdecl layout */
#define WFD_ABI_REGS        1   /* registers given in wfd_Reg[] */

/* Argument and result kinds */
#define WFD_KIND_NONE       0
#define WFD_KIND_I32        1
#define WFD_KIND_I64        2
#define WFD_KIND_F32        3
#define WFD_KIND_F64        4
#define WFD_KIND_BUF        5   /* 68k pointer to a buffer (see wfd_Buf) */

/* wfd_Flags */
#define WFDF_FP0            (1<<0)  /* float result is returned in fp0,
                                       not d0/d1 (FPU calling convention) */

#define WFD_MAXARGS         16
#define WFD_MAXBUFS         4
#define WFD_SIZE_CONST      0xFF    /* wfb_SizeArg: use wfb_SizeConst */

struct WarpFuncBuf
{
    UBYTE   wfb_Arg;            /* argument index holding the 68k pointer */
    UBYTE   wfb_Dir;            /* WAB_IN / WAB_OUT / WAB_INOUT, 0 = unused */
    UBYTE   wfb_SizeArg;        /* argument index holding the byte length,
                                   or WFD_SIZE_CONST */
    UBYTE   wfb_Pad;
    ULONG   wfb_SizeConst;      /* byte length when wfb_SizeArg is const;
                                   otherwise multiplier applied to the
                                   size argument (element size, >= 1) */
};

struct WarpFuncDesc
{
    ULONG   wfd_NameOffset;     /* export name of the Wasm function */
    UBYTE   wfd_ABI;            /* WFD_ABI_* */
    UBYTE   wfd_NumArgs;
    UBYTE   wfd_Result;         /* WFD_KIND_* (BUF not allowed) */
    UBYTE   wfd_Flags;          /* WFDF_* */
    UBYTE   wfd_Kind[WFD_MAXARGS];  /* WFD_KIND_* per argument */
    UBYTE   wfd_Reg[WFD_MAXARGS];   /* WFD_ABI_REGS: 0-7 = d0-d7, 8-14 = a0-a6 */
    struct WarpFuncBuf wfd_Buf[WFD_MAXBUFS];
};                              /* 72 bytes */

#endif /* LIBRARIES_WARP_H */
