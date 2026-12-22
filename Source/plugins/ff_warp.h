/*
 * SPDX-License-Identifier: BSD-2-Clause
 * SPDX-FileCopyrightText: Copyright 2026 amigazen project
 */

/*
 * ff_warp.h - running a plugin's hot path as a WARP Wasm kernel
 *
 * Shared by the plugins/wasm/ builds of FastForward's codecs. Each of
 * those is the same plugin as the native build (same name, same
 * fourccs), with its decoder core compiled to Wasm and embedded in the
 * plugin (vasm incbin, see ff_avc_wasm.s). warp.library V50 runs it:
 * under WinUAE / FS-UAE on the host PC, on a 68020+FPU Amiga in its own
 * interpreter. There is no fallback to 68k code and no selection at run
 * time: if warp.library V50 or the kernel cannot be opened, the codec
 * does not open. The user installs whichever build suits the machine.
 *
 * One kernel (struct FFWarpKernel, a static in the plugin) is opened
 * once per plugin and shared by every instance; each instance gets its
 * own Wasm context (struct FFWarpCtx), so streams never share decoder
 * state. warp.library is opened by the first instance and closed by the
 * last.
 *
 * Long calls (decoding a picture) go through FFWarpCallAsync: the call
 * runs on a host thread (WinUAE) or a worker process (native), and the
 * calling FastForward process sleeps in WaitForWasm meanwhile, so audio,
 * UI and the rest of the pipeline keep the Amiga CPU.
 *
 * warp.library is called directly, not through WARP's warpstub.lib:
 * plugins are LoadSeg'd with no C startup or autoterm, and each
 * instance needs a context of its own.
 */

#ifndef FF_WARP_H
#define FF_WARP_H

#include <exec/types.h>
#include <utility/tagitem.h>
#include <libraries/warp.h>

struct FFHost;

/* Embedded kernel images live in a code hunk: address them absolutely */
#ifdef __SASC
#define FF_WARP_FAR __far
#else
#define FF_WARP_FAR
#endif

/* Most exports a kernel may name in wk_FuncNames */
#define FF_WARP_MAXFUNCS 16

/* One per kernel, static in the plugin. Fill in the first four fields. */
struct FFWarpKernel {
    CONST_STRPTR         wk_Name;       /* for messages, e.g. "avc" */
    APTR                 wk_Image;      /* the embedded Wasm module */
    ULONG                wk_Size;       /* its length in bytes */
    CONST_STRPTR        *wk_FuncNames;  /* exports, NULL-terminated */
    /* private */
    struct WasmModule   *wk_Module;
    ULONG                wk_Users;
    ULONG                wk_Funcs[FF_WARP_MAXFUNCS];
};

/* One per plugin instance */
struct FFWarpCtx {
    struct FFWarpKernel *wc_Kernel;
    struct WasmContext  *wc_Context;
    struct FFHost       *wc_Host;       /* for messages; may be NULL */
    CONST_STRPTR         wc_Owner;      /* log component, e.g. "h264video.codec" */
    ULONG                wc_Errors;     /* failed calls so far */
};

/*
 * Open warp.library (V50+), the kernel's module (first user only, with
 * every export in wk_FuncNames resolved) and a context for this
 * instance. ctxtags go to CreateWasmContext (WA_MaxPages...), may be
 * NULL. Returns TRUE, or FALSE after logging why at FFLOG_ERROR.
 */
BOOL FFWarpOpen(struct FFWarpCtx *wc, struct FFWarpKernel *kernel,
    struct TagItem *ctxtags, struct FFHost *host, CONST_STRPTR owner);

/* Delete the context; close the module and library after the last user. */
void FFWarpClose(struct FFWarpCtx *wc);

/* Clear *wa and aim it at export number func (index into wk_FuncNames). */
void FFWarpArgs(struct FFWarpCtx *wc, struct WasmArgs *wa, ULONG func);

/*
 * Map a 68k buffer into the call: slot 0..WA_MAXBUFS-1, dir WAB_*,
 * arg the i32 parameter that receives its Wasm address. A NULL addr
 * leaves the slot unused (the kernel sees address 0).
 */
void FFWarpBuf(struct WasmArgs *wa, UWORD slot, APTR addr, ULONG len,
    UWORD dir, UWORD arg);

/* Run synchronously (short calls). Returns a WAERR_* code; logs failures. */
LONG FFWarpCall(struct FFWarpCtx *wc, struct WasmArgs *wa);

/*
 * Run on warp.library's own thread and sleep until it finishes
 * (WAF_ASYNC + WaitForWasm). Falls back to a synchronous call where the
 * implementation cannot run async calls for this task (the native
 * build needs a process). Returns a WAERR_* code; logs failures.
 */
LONG FFWarpCallAsync(struct FFWarpCtx *wc, struct WasmArgs *wa);

/*
 * One log line through wc_Host at level (FFLOG_*) under component
 * wc_Owner; fmt/args as RawDoFmt (array of LONGs), no trailing newline.
 */
void FFWarpLog(struct FFWarpCtx *wc, ULONG level, CONST_STRPTR fmt,
    APTR args);

#endif /* FF_WARP_H */
