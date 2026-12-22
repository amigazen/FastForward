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
 * compiler.h - thin shim over the official NDK compiler-specific.h.
 *
 * Provides:
 *   __ASM__              register calling convention marker
 *   __REG__(reg, param)  per-argument register placement
 *   __SAVE_DS__          re-establishes A4 small-data on entry
 *   __STDARGS__          C stack-based calling convention
 *   __INTERRUPT__        sets condition codes from D0 on return
 *   __CHIP__ / __FAR__ / __FAST__   memory placement attributes
 *
 * Use these in every library entry point and every callback hook so the
 * code compiles cleanly under SAS/C, GCC, VBCC, StormC, MaxonC and DCC
 * without touching the source.
 */

#ifndef FASTFORWARD_COMPILER_H
#define FASTFORWARD_COMPILER_H

#include <clib/compiler-specific.h>

/*
 * FF_ABI - the one calling convention for every function that crosses
 * the plugin ABI (FFPlugin entry points, FFHost callbacks, FFCallbacks,
 * FFIOCallbacks). Arguments are passed on the stack in C order and the
 * result comes back in D0, whatever PARMS= / -mregparm the engine, the
 * plugin or the application was built with. It must appear on the
 * function-pointer declarations in the public headers *and* on every
 * implementation, so a mismatch is a compile error rather than
 * silently scrambled arguments at run time.
 *
 *   SAS/C   __stdargs
 *   VBCC    (stack is the default)
 *   GCC     (stack is the default without -mregparm)
 */
#define FF_ABI __STDARGS__

#endif /* FASTFORWARD_COMPILER_H */
