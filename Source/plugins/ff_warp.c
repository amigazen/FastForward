/*
 * SPDX-License-Identifier: BSD-2-Clause
 * SPDX-FileCopyrightText: Copyright 2026 amigazen project
 */

/*
 * ff_warp.c - see ff_warp.h.
 *
 * warp.library's handles are shared by every instance of the plugin
 * (the plugin's segment is loaded once), so opening and closing them is
 * serialised by a semaphore. Each instance's calls only touch its own
 * context and need no lock.
 */

#include <exec/types.h>
#include <exec/semaphores.h>
#include <proto/exec.h>

#include <libraries/fastforward.h>
#include <libraries/ffplugin.h>
#include <libraries/warp.h>
#include <clib/warp_protos.h>
#include <pragmas/warp_pragmas.h>

#include "ff_warp.h"

struct Library *WarpBase = NULL;

static ULONG FFWarpLibUsers = 0;
static struct SignalSemaphore FFWarpSem;
static UBYTE FFWarpSemReady = 0;

static void
FFWarpLock(void)
{
    Forbid();
    if (FFWarpSemReady == 0) {
        InitSemaphore(&FFWarpSem);
        FFWarpSemReady = 1;
    }
    Permit();
    ObtainSemaphore(&FFWarpSem);
}

static void
FFWarpUnlock(void)
{
    ReleaseSemaphore(&FFWarpSem);
}

/*
 * One diagnostic line through the instance's host, under the owning
 * plugin's name (wc_Owner) as component. This file is linked into
 * several plugins, so it calls fh_LogV directly rather than through the
 * <fastforward/ff_log.h> helpers each plugin emits for itself.
 */
void
FFWarpLog(struct FFWarpCtx *wc, ULONG level, CONST_STRPTR fmt, APTR args)
{
    struct FFHost *host;

    host = (wc != NULL) ? wc->wc_Host : NULL;
    if (host == NULL || fmt == NULL || host->fh_LogLevel < level) {
        return;
    }
    if (FF_HOST_HAS(host, fh_LogV) && host->fh_LogV != NULL) {
        host->fh_LogV(host, level, (wc->wc_Owner != NULL) ?
            wc->wc_Owner : (CONST_STRPTR)"warp", fmt, args);
    } else if (host->fh_Log != NULL) {
        host->fh_Log(host, level, fmt, args);
    }
}

static void
FFWarpLog2(struct FFWarpCtx *wc, ULONG level, CONST_STRPTR fmt, ULONG a,
    ULONG b)
{
    ULONG args[2];

    args[0] = a;
    args[1] = b;
    FFWarpLog(wc, level, fmt, (APTR)args);
}

/* Close the module and library references taken for one user. */
static void
FFWarpRelease(struct FFWarpKernel *k)
{
    if (k->wk_Users > 0) {
        k->wk_Users--;
        if (k->wk_Users == 0 && k->wk_Module != NULL) {
            CloseWasmModule(k->wk_Module);
            k->wk_Module = NULL;
        }
    }
    if (FFWarpLibUsers > 0) {
        FFWarpLibUsers--;
        if (FFWarpLibUsers == 0 && WarpBase != NULL) {
            CloseLibrary(WarpBase);
            WarpBase = NULL;
        }
    }
}

BOOL
FFWarpOpen(struct FFWarpCtx *wc, struct FFWarpKernel *k,
    struct TagItem *ctxtags, struct FFHost *host, CONST_STRPTR owner)
{
    ULONG i;

    if (wc == NULL || k == NULL) {
        return FALSE;
    }
    wc->wc_Kernel = k;
    wc->wc_Context = NULL;
    wc->wc_Host = host;
    wc->wc_Owner = (owner != NULL) ? owner : (CONST_STRPTR)"plugin";
    wc->wc_Errors = 0;

    FFWarpLock();

    if (FFWarpLibUsers == 0) {
        WarpBase = OpenLibrary((CONST_STRPTR)WARPNAME, WARP_VERSION);
        if (WarpBase == NULL) {
            FFWarpUnlock();
            FFWarpLog2(wc, FFLOG_ERROR, (CONST_STRPTR)"this is the Wasm"
                " build: it needs warp.library V%ld (install the native"
                " build otherwise)", WARP_VERSION, 0);
            return FALSE;
        }
    }
    FFWarpLibUsers++;

    if (k->wk_Users == 0) {
        k->wk_Module = OpenWasmModule(k->wk_Image, k->wk_Size);
        if (k->wk_Module == NULL) {
            FFWarpLibUsers--;
            if (FFWarpLibUsers == 0) {
                CloseLibrary(WarpBase);
                WarpBase = NULL;
            }
            FFWarpUnlock();
            FFWarpLog2(wc, FFLOG_ERROR, (CONST_STRPTR)"warp.library"
                " refused kernel=%s size=%ld", (ULONG)k->wk_Name,
                k->wk_Size);
            return FALSE;
        }
        for (i = 0; i < FF_WARP_MAXFUNCS; i++) {
            k->wk_Funcs[i] = WASM_NOFUNC;
        }
        for (i = 0; i < FF_WARP_MAXFUNCS && k->wk_FuncNames != NULL &&
            k->wk_FuncNames[i] != NULL; i++) {
            k->wk_Funcs[i] = GetWasmFunc(k->wk_Module,
                (STRPTR)k->wk_FuncNames[i]);
            if (k->wk_Funcs[i] == WASM_NOFUNC) {
                CloseWasmModule(k->wk_Module);
                k->wk_Module = NULL;
                FFWarpLibUsers--;
                if (FFWarpLibUsers == 0) {
                    CloseLibrary(WarpBase);
                    WarpBase = NULL;
                }
                FFWarpUnlock();
                FFWarpLog2(wc, FFLOG_ERROR, (CONST_STRPTR)"kernel=%s has no"
                    " export %s", (ULONG)k->wk_Name,
                    (ULONG)k->wk_FuncNames[i]);
                return FALSE;
            }
        }
    }
    k->wk_Users++;

    wc->wc_Context = CreateWasmContext(k->wk_Module, ctxtags);
    if (wc->wc_Context == NULL) {
        FFWarpRelease(k);
        FFWarpUnlock();
        FFWarpLog2(wc, FFLOG_ERROR, (CONST_STRPTR)"no Wasm context for"
            " kernel=%s", (ULONG)k->wk_Name, 0);
        return FALSE;
    }

    FFWarpUnlock();
    FFWarpLog2(wc, FFLOG_DEBUG, (CONST_STRPTR)"Wasm build: kernel=%s"
        " opened users=%lu", (ULONG)k->wk_Name, k->wk_Users);
    return TRUE;
}

void
FFWarpClose(struct FFWarpCtx *wc)
{
    if (wc == NULL || wc->wc_Kernel == NULL) {
        return;
    }
    FFWarpLock();
    if (wc->wc_Context != NULL) {
        DeleteWasmContext(wc->wc_Context);
        wc->wc_Context = NULL;
    }
    FFWarpRelease(wc->wc_Kernel);
    wc->wc_Kernel = NULL;
    FFWarpUnlock();
}

void
FFWarpArgs(struct FFWarpCtx *wc, struct WasmArgs *wa, ULONG func)
{
    ULONG *p;
    ULONG i;

    p = (ULONG *)wa;
    for (i = 0; i < sizeof(struct WasmArgs) / sizeof(ULONG); i++) {
        p[i] = 0;
    }
    wa->wa_Context = wc->wc_Context;
    wa->wa_Func = (func < FF_WARP_MAXFUNCS) ?
        wc->wc_Kernel->wk_Funcs[func] : WASM_NOFUNC;
}

void
FFWarpBuf(struct WasmArgs *wa, UWORD slot, APTR addr, ULONG len,
    UWORD dir, UWORD arg)
{
    if (slot >= WA_MAXBUFS) {
        return;
    }
    wa->wa_Buf[slot].wb_Addr = addr;
    wa->wa_Buf[slot].wb_Len = (addr != NULL) ? len : 0;
    wa->wa_Buf[slot].wb_Dir = dir;
    wa->wa_Buf[slot].wb_Arg = arg;
}

/* Report a failed call; the first few only, a broken stream repeats. */
static void
FFWarpFailed(struct FFWarpCtx *wc, struct WasmArgs *wa, LONG err)
{
    LONG code;

    wc->wc_Errors++;
    if (wc->wc_Errors > 4) {
        return;
    }
    code = (err == WAERR_TRAP) ? wa->wa_Trap : err;
    FFWarpLog2(wc, FFLOG_ERROR, (CONST_STRPTR)"Wasm call failed: %s (%ld)",
        (ULONG)WasmErrorString(code), (ULONG)code);
}

LONG
FFWarpCall(struct FFWarpCtx *wc, struct WasmArgs *wa)
{
    LONG err;

    if (wc == NULL || wc->wc_Context == NULL) {
        return WAERR_MODULE;
    }
    wa->wa_Flags = 0;
    err = RunWasm(wa);
    if (err != WAERR_SUCCESS) {
        FFWarpFailed(wc, wa, err);
    }
    return err;
}

LONG
FFWarpCallAsync(struct FFWarpCtx *wc, struct WasmArgs *wa)
{
    LONG err;

    if (wc == NULL || wc->wc_Context == NULL) {
        return WAERR_MODULE;
    }
    wa->wa_Flags = WAF_ASYNC;
    err = RunWasm(wa);
    if (err == WAERR_SUCCESS) {
        /* the host thread runs the call; this process sleeps */
        err = WaitForWasm(wa);
    } else if (err == WAERR_BADARGS) {
        /* the native library runs async calls only for processes */
        wa->wa_Flags = 0;
        err = RunWasm(wa);
    }
    if (err != WAERR_SUCCESS) {
        FFWarpFailed(wc, wa, err);
    }
    return err;
}
