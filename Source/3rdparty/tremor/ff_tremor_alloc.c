/*
 * SPDX-License-Identifier: BSD-2-Clause
 * SPDX-FileCopyrightText: Copyright 2026 amigazen project
 *
 * ff_tremor_alloc.c - SAS/C stdlib glue for Tremor.
 *
 * Tremor's bitwise.c / framing.c / codebook.c / ... call _ogg_calloc
 * etc., which os_types.h would normally expand to the C runtime's
 * malloc / calloc / realloc / free. A LoadSeg'd FastForward plugin
 * does not pull sc.lib startup in, so those symbols would be
 * undefined at link time (slink: "Undefined symbol _calloc").
 *
 * Under __SASC, os_types.h instead expands the four _ogg_* macros to
 * the four wrappers below, which:
 *
 *   - prefix every block with a 4-byte size header so we can satisfy
 *     free() and realloc() given only the user pointer (FFHost's
 *     fh_Free needs the original size, exec.library's FreeMem needs
 *     it too);
 *   - prefer ff_TremorHost->fh_Alloc / fh_Free when a plugin has
 *     published its FFHost (it must be set before the first
 *     allocation - see ff_tremor_alloc.h);
 *   - fall through to exec.library AllocMem / FreeMem when no host
 *     is published, so the Tremor objects still link cleanly in
 *     stand-alone tests.
 *
 * Not implemented as a generic Amiga "tracking allocator" - the
 * size header is the only book-keeping kept and there is no free
 * list / arena. Tremor uses its own pool for buffer reuse, so the
 * raw allocator only sees a handful of long-lived objects per
 * stream (ogg_sync_state, ogg_buffer_state, ogg_stream_state and a
 * couple of small per-page reference fragments).
 *
 * This file also carries libc fill-ins for routines Tremor uses but
 * that live in sc.lib rather than SAS/C's inline set: memchr (Ogg sync
 * scan), abs / labs (codebook and floor math) and qsort (codebook /
 * floor setup sorts). Routines SAS/C *does* inline (memset, memcpy,
 * memcmp, strlen, strcpy, strcat, ...) need no help and are NOT
 * redefined here.
 */

#include <exec/types.h>
#include <exec/memory.h>
#include <proto/exec.h>

#include <libraries/ffplugin.h>

#include "ff_tremor_alloc.h"

struct FFHost *ff_TremorHost = NULL;

/* Header is one ULONG (4 bytes) carrying the total allocation size
 * including the header itself. Returned user pointer is just past
 * the header; on free we step back one ULONG to recover the size. */
#define FF_TREMOR_HEADER ((ULONG)sizeof(ULONG))

static APTR
ff_tremor_raw_alloc(ULONG bytes, ULONG flags)
{
    ULONG  total;
    ULONG *p;

    total = bytes + FF_TREMOR_HEADER;
    if (ff_TremorHost != NULL) {
        p = (ULONG *)ff_TremorHost->fh_Alloc(total, flags);
    } else {
        p = (ULONG *)AllocMem(total, flags);
    }
    if (p == NULL) {
        return NULL;
    }
    p[0] = total;
    return (APTR)(p + 1);
}

static void
ff_tremor_raw_free(APTR ptr)
{
    ULONG *p;
    ULONG  total;

    if (ptr == NULL) {
        return;
    }
    p = ((ULONG *)ptr) - 1;
    total = p[0];
    if (ff_TremorHost != NULL) {
        ff_TremorHost->fh_Free((APTR)p, total);
    } else {
        FreeMem((APTR)p, total);
    }
}

APTR
ff_tremor_malloc(ULONG bytes)
{
    if (bytes == 0) {
        return NULL;
    }
    return ff_tremor_raw_alloc(bytes, MEMF_ANY);
}

APTR
ff_tremor_calloc(ULONG count, ULONG size)
{
    ULONG total;

    if (count == 0 || size == 0) {
        return NULL;
    }
    /* Tremor never asks for huge allocations, but be defensive
     * anyway: if the multiplication overflows a ULONG, refuse. */
    total = count * size;
    if (count != 0 && (total / count) != size) {
        return NULL;
    }
    return ff_tremor_raw_alloc(total, MEMF_ANY | MEMF_CLEAR);
}

APTR
ff_tremor_realloc(APTR ptr, ULONG bytes)
{
    ULONG *p;
    ULONG  old_total;
    ULONG  old_user;
    ULONG  copy;
    APTR   np;
    UBYTE *src;
    UBYTE *dst;

    if (ptr == NULL) {
        return ff_tremor_malloc(bytes);
    }
    if (bytes == 0) {
        ff_tremor_raw_free(ptr);
        return NULL;
    }
    p         = ((ULONG *)ptr) - 1;
    old_total = p[0];
    old_user  = old_total - FF_TREMOR_HEADER;
    np = ff_tremor_raw_alloc(bytes, MEMF_ANY);
    if (np == NULL) {
        return NULL;
    }
    copy = (old_user < bytes) ? old_user : bytes;
    src  = (UBYTE *)ptr;
    dst  = (UBYTE *)np;
    /* CopyMem is fine here but we avoid pulling extra symbols when
     * the caller already linked exec.library; a tight byte loop is
     * small and safe. Tremor reallocations are infrequent. */
    while (copy != 0) {
        *dst++ = *src++;
        --copy;
    }
    ff_tremor_raw_free(ptr);
    return np;
}

void
ff_tremor_free(APTR ptr)
{
    ff_tremor_raw_free(ptr);
}

/* ------------------------------------------------------------------
 * libc fill-ins
 * ------------------------------------------------------------------
 *
 * SAS/C 6.58 emits inline pragmas for the very common string.h /
 * mem*() routines, but memchr() is not in that inline set, so a
 * LoadSeg'd plugin link fails with "Undefined symbol _memchr"
 * (Tremor's framing.c uses memchr to find the next 'O' (Ogg sync)
 * byte during pageseek). Provide a small C89 implementation so we
 * stay free of sc.lib at link time.
 *
 * Signature matches ISO C: void *memchr(const void *s, int c,
 * size_t n). On Amiga / SAS/C, size_t is typedef'd to unsigned long
 * so we accept ULONG; the compiler will accept either name.
 */
void *
memchr(const void *s, int c, ULONG n)
{
    const UBYTE *p;
    UBYTE        target;

    p = (const UBYTE *)s;
    target = (UBYTE)c;
    while (n != 0) {
        if (*p == target) {
            return (void *)p;
        }
        ++p;
        --n;
    }
    return NULL;
}

/* abs() / labs(): used by sharedbook.c (quantlist magnitudes) and the
 * floor decoders (floor0.c uses labs() in its LSP-to-curve math,
 * floor1.c uses abs() in its line renderer). SAS/C provides these via
 * sc.lib, which a LoadSeg'd plugin does not link, so supply trivial
 * branch-free-friendly C89 definitions here. */
int
abs(int n)
{
    return (n < 0) ? -n : n;
}

long
labs(long n)
{
    return (n < 0) ? -n : n;
}

/* qsort(): Tremor sorts codebook codewords (sharedbook.c) and floor1
 * X positions (floor1.c) at stream-setup time. The C runtime qsort is
 * in sc.lib (unavailable to a LoadSeg plugin), so provide a self
 * contained implementation. We use Shell sort with Knuth's
 * (3k+1) gap sequence: it is in-place (no scratch heap allocation,
 * important since this allocator's own free() relies on a size
 * header), non-recursive (bounded stack), and easily fast enough for
 * the few-hundred-element setup-time sorts Tremor performs. Element
 * exchange is a byte-wise swap so any element size is handled. */
void
qsort(void *base, ULONG nmemb, ULONG size,
      int (*compar)(const void *, const void *))
{
    UBYTE *arr;
    ULONG  gap;
    ULONG  i;
    ULONG  j;

    if (base == NULL || compar == NULL || size == 0 || nmemb < 2) {
        return;
    }
    arr = (UBYTE *)base;

    gap = 1;
    while (gap < nmemb / 3) {
        gap = gap * 3 + 1;
    }

    for (; gap >= 1; gap = (gap - 1) / 3) {
        for (i = gap; i < nmemb; i++) {
            for (j = i;
                 j >= gap &&
                 compar(arr + j * size, arr + (j - gap) * size) < 0;
                 j -= gap) {
                UBYTE *a;
                UBYTE *b;
                ULONG  k;

                a = arr + j * size;
                b = arr + (j - gap) * size;
                k = size;
                while (k != 0) {
                    UBYTE t;

                    t = *a;
                    *a = *b;
                    *b = t;
                    ++a;
                    ++b;
                    --k;
                }
            }
        }
    }
}
