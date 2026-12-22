/*
 * stdlib.h for FastForward's freestanding Wasm kernels. The allocator
 * and abort() are in rt/ffw_rt.c; abs() is a Wasm instruction
 * sequence via the builtin. qsort, where a decoder needs it, is the
 * decoder's own (libavc: common/ff_avc_libc.c).
 *
 * SPDX-License-Identifier: BSD-2-Clause
 * SPDX-FileCopyrightText: Copyright 2026 amigazen project
 */

#ifndef FFW_SHIM_STDLIB_H
#define FFW_SHIM_STDLIB_H

#include <stddef.h>

void *malloc(unsigned long n);
void free(void *p);
void *calloc(unsigned long n, unsigned long size);
void *realloc(void *p, unsigned long n);
void abort(void);
/* Not in the runtime: a kernel whose decoder calls it defines it
 * (mpv/mpv_kernel.c: it stops the call, like abort). */
void exit(int status);
void qsort(void *base, size_t nmemb, size_t size,
           int (*cmp)(const void *, const void *));

#define abs(x)  __builtin_abs(x)
#define labs(x) __builtin_labs(x)

#endif
