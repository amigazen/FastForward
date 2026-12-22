/*
 * stdio.h for FastForward's freestanding Wasm kernels: there is no
 * stdio. Decoders include it for debug prints that their glue compiles
 * out; any call that survives fails the warpbind import check, which
 * is the point.
 *
 * SPDX-License-Identifier: BSD-2-Clause
 * SPDX-FileCopyrightText: Copyright 2026 amigazen project
 */

#ifndef FFW_SHIM_STDIO_H
#define FFW_SHIM_STDIO_H

#include <stddef.h>

#endif
