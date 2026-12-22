/*
 * SPDX-License-Identifier: BSD-2-Clause
 * SPDX-FileCopyrightText: Copyright 2026 amigazen project
 *
 * ff_tremor_alloc.h - SAS/C glue for Tremor's libc allocator calls.
 *
 * Tremor's os_types.h normally maps _ogg_malloc / _ogg_calloc /
 * _ogg_realloc / _ogg_free to the C runtime's malloc / calloc /
 * realloc / free. FastForward plugins are LoadSeg'd objects without
 * a hosted C runtime, so under __SASC os_types.h instead routes
 * those four names to the wrappers declared here, which in turn ask
 * the FFHost to allocate via its plugin-side allocator.
 *
 * The plugin opening Tremor must publish its FFHost into the global
 * ff_TremorHost pointer before any Tremor call that allocates - in
 * practice, set it as the first thing in OggOpen() / VorbisOpen().
 * If two Tremor-using plugins live in one process they share the
 * pointer; that is fine because every FFHost provided by the engine
 * routes to the same shared allocator.
 *
 * If ff_TremorHost is NULL when an allocation happens the wrapper
 * falls through to exec.library AllocMem / FreeMem so unit tests of
 * the Tremor objects still link and run without a host.
 */

#ifndef FF_TREMOR_ALLOC_H
#define FF_TREMOR_ALLOC_H

#include <exec/types.h>
#include <libraries/ffplugin.h>

extern struct FFHost *ff_TremorHost;

APTR ff_tremor_malloc(ULONG bytes);
APTR ff_tremor_calloc(ULONG count, ULONG size);
APTR ff_tremor_realloc(APTR ptr, ULONG bytes);
void ff_tremor_free(APTR ptr);

#endif /* FF_TREMOR_ALLOC_H */
