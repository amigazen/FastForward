/*
 * string.h for FastForward's freestanding Wasm kernels.
 *
 * memcpy, memmove, memset, memcmp and strlen are not defined in any
 * kernel: calls clang does not inline become warp.library imports and
 * run natively on the host. strcpy/strncpy come from rt/ffw_rt.c.
 *
 * SPDX-License-Identifier: BSD-2-Clause
 * SPDX-FileCopyrightText: Copyright 2026 amigazen project
 */

#ifndef FFW_SHIM_STRING_H
#define FFW_SHIM_STRING_H

#include <stddef.h>

void *memcpy(void *dst, const void *src, unsigned long n);
void *memmove(void *dst, const void *src, unsigned long n);
void *memset(void *dst, int c, unsigned long n);
int memcmp(const void *a, const void *b, unsigned long n);
unsigned long strlen(const char *s);
char *strcpy(char *dst, const char *src);
char *strncpy(char *dst, const char *src, unsigned long n);

#endif
