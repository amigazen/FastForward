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
 * proto/fastforward.h - thin shim over clib/fastforward_protos.h and
 * pragmas/fastforward_pragmas.h.
 *
 * This is the canonical NDK pattern (cf. <proto/exec.h>,
 * <proto/datatypes.h>, <proto/intuition.h>): proto pulls in the
 * function prototypes and the SAS/C #pragma libcall lines together,
 * so applications can simply
 *
 *     #include <proto/fastforward.h>
 *
 * and let the compiler resolve calls against the implicit library
 * base (FastForwardBase). Apps that want only the prototypes (e.g.
 * compiling under GCC with separate inline veneers elsewhere) can
 * include <clib/fastforward_protos.h> directly.
 */

#ifndef PROTO_FASTFORWARD_H
#define PROTO_FASTFORWARD_H

#ifndef CLIB_FASTFORWARD_PROTOS_H
#include <clib/fastforward_protos.h>
#endif

#ifdef __SASC
#ifndef PRAGMAS_FASTFORWARD_PRAGMAS_H
#include <pragmas/fastforward_pragmas.h>
#endif
#endif /* __SASC */

#endif /* PROTO_FASTFORWARD_H */
