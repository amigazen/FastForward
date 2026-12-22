/*
 * proto/exec.h for the mpv kernel: the three exec.library calls
 * mpegvideo_adapter.c makes, over the kernel heap (Source/wasm/rt).
 * AllocMem always clears (the adapter always asks for MEMF_CLEAR), and
 * stops the call if the heap cannot grow (mpv_kernel.c, MpvKernelAlloc):
 * the MSSG core does not check for NULL, and in Wasm address 0 is
 * ordinary memory, not a fault.
 *
 * SPDX-License-Identifier: BSD-2-Clause
 * SPDX-FileCopyrightText: Copyright 2026 amigazen project
 */

#ifndef PROTO_EXEC_H
#define PROTO_EXEC_H

#include <exec/types.h>
#include <string.h>

void *MpvKernelAlloc(ULONG size);
void MpvKernelFree(void *p);

#define AllocMem(size, flags)   MpvKernelAlloc(size)
#define FreeMem(p, size)        MpvKernelFree(p)
#define CopyMem(src, dst, n)    ((void)memcpy((dst), (src), (n)))

#endif
