/*
 * config.h - FastForward build configuration for the vendored,
 * decoder-only libopus 1.3.1 (not part of upstream; see
 * FASTFORWARD_CHANGES.md). Compile with HAVE_CONFIG_H defined.
 *
 * Fixed-point decoder, no float API, generic C only. Scratch memory
 * comes from libopus' NONTHREADSAFE_PSEUDOSTACK (one global block,
 * no VLAs / alloca), which opus.codec owns and serialises.
 *
 * FF_OPUS_GLUE selects the FastForward paths: allocation through
 * ff_opus_alloc / ff_opus_free (ff_opus_glue.h, supplied by the
 * plugin) and the 32-bit replacements for libopus' 64-bit integer
 * arithmetic (ff_opus64.c). __SASC turns it on; host test builds
 * define it on the command line so they take the same code.
 */
#ifndef FF_OPUS_CONFIG_H
#define FF_OPUS_CONFIG_H

#define OPUS_BUILD 1
#define FIXED_POINT 1
#define DISABLE_FLOAT_API 1
#define NONTHREADSAFE_PSEUDOSTACK 1

#ifdef __SASC
#ifndef FF_OPUS_GLUE
#define FF_OPUS_GLUE 1
#endif
#endif

#ifdef FF_OPUS_GLUE
#include "ff_opus_glue.h"
#define GLOBAL_STACK_SIZE FF_OPUS_SCRATCH_SIZE
#define OVERRIDE_OPUS_ALLOC 1
#define OVERRIDE_OPUS_ALLOC_SCRATCH 1
#define OVERRIDE_OPUS_FREE 1
#define opus_alloc(n) ff_opus_alloc((unsigned long)(n))
#define opus_alloc_scratch(n) ff_opus_alloc((unsigned long)(n))
#define opus_free(p) ff_opus_free(p)
#endif

#endif /* FF_OPUS_CONFIG_H */
