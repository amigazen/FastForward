/*
 * assert.h for FastForward's freestanding Wasm kernels. Kernels are
 * built with NDEBUG, as the 68k plugins are: asserts compile to
 * nothing. Without NDEBUG a failed assert stops the call with
 * WATRAP_ABORT.
 *
 * SPDX-License-Identifier: BSD-2-Clause
 * SPDX-FileCopyrightText: Copyright 2026 amigazen project
 */

#ifndef FFW_SHIM_ASSERT_H
#define FFW_SHIM_ASSERT_H

#ifdef NDEBUG
#define assert(x) ((void)0)
#else
void abort(void);
#define assert(x) ((x) ? (void)0 : abort())
#endif

#endif
