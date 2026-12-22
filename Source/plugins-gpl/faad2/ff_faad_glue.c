/*
** ff_faad_glue.c - FastForward / SAS/C runtime shims for FAAD2.
**
** See ff_faad_glue.h. The plugin publishes its FFHost in ff_FaadHost
** before the first FAAD2 call that allocates (NeAACDecOpen); without a
** host the allocator falls back to exec.library (handy for tests).
**
** This file is part of the FAAD2 port and is distributed under the GPL.
*/

#include "common.h"

#ifdef FF_FAAD_GLUE

int ff_FaadSkipSbr = 0;

#ifdef __SASC
#include <exec/types.h>
#include <exec/memory.h>
#include <proto/exec.h>
#include <libraries/ffplugin.h>

struct FFHost *ff_FaadHost = NULL;
#endif

/*
 * Every block carries a 4-byte header holding its total size, so free
 * needs no size argument (FFHost / FreeMem do).
 */
void *ff_faad_malloc(uint32_t size)
{
    uint32_t total;
    uint32_t *p;

    if (size == 0) {
        return NULL;
    }
    total = size + (uint32_t)sizeof(uint32_t);
#ifdef __SASC
    if (ff_FaadHost != NULL) {
        p = (uint32_t *)ff_FaadHost->fh_Alloc(total, MEMF_ANY);
    } else {
        p = (uint32_t *)AllocMem(total, MEMF_ANY);
    }
#else
    p = (uint32_t *)malloc(total);
#endif
    if (p == NULL) {
        return NULL;
    }
    p[0] = total;
    return (void *)(p + 1);
}

void ff_faad_free(void *ptr)
{
    uint32_t *p;

    if (ptr == NULL) {
        return;
    }
    p = ((uint32_t *)ptr) - 1;
#ifdef __SASC
    if (ff_FaadHost != NULL) {
        ff_FaadHost->fh_Free((APTR)p, p[0]);
    } else {
        FreeMem((APTR)p, p[0]);
    }
#else
    free(p);
#endif
}

#ifdef __SASC

void *ff_faad_memcpy(void *dst, const void *src, size_t n)
{
    unsigned char *d;
    const unsigned char *s;

    d = (unsigned char *)dst;
    s = (const unsigned char *)src;
    if (n >= 4 && (((unsigned long)d | (unsigned long)s) & 3UL) == 0) {
        while (n >= 4) {
            *(unsigned long *)d = *(const unsigned long *)s;
            d += 4;
            s += 4;
            n -= 4;
        }
    }
    while (n != 0) {
        *d++ = *s++;
        n--;
    }
    return dst;
}

void *ff_faad_memset(void *dst, int c, size_t n)
{
    unsigned char *d;
    unsigned long v;

    d = (unsigned char *)dst;
    if (n >= 4 && ((unsigned long)d & 3UL) == 0) {
        v = (unsigned long)(unsigned char)c;
        v |= v << 8;
        v |= v << 16;
        while (n >= 4) {
            *(unsigned long *)d = v;
            d += 4;
            n -= 4;
        }
    }
    while (n != 0) {
        *d++ = (unsigned char)c;
        n--;
    }
    return dst;
}

void *memmove(void *dst, const void *src, size_t n)
{
    unsigned char *d;
    const unsigned char *s;

    d = (unsigned char *)dst;
    s = (const unsigned char *)src;
    if (d == s || n == 0) {
        return dst;
    }
    if (d < s) {
        while (n != 0) {
            *d++ = *s++;
            n--;
        }
    } else {
        d += n;
        s += n;
        while (n != 0) {
            *--d = *--s;
            n--;
        }
    }
    return dst;
}

/*
 * qsort: SBR frequency-band tables only (a few dozen 32-bit entries at
 * stream setup), so a simple insertion sort over element bytes is fine.
 */
void qsort(void *base, size_t nmemb, size_t size,
    int (*cmp)(const void *, const void *))
{
    unsigned char *b;
    unsigned char tmp[16];
    size_t i;
    size_t j;
    size_t k;

    if (base == NULL || nmemb < 2 || size == 0 || size > sizeof(tmp)) {
        return;
    }
    b = (unsigned char *)base;
    for (i = 1; i < nmemb; i++) {
        for (k = 0; k < size; k++) {
            tmp[k] = b[i * size + k];
        }
        j = i;
        while (j > 0 && cmp((const void *)(b + (j - 1) * size),
                (const void *)tmp) > 0) {
            for (k = 0; k < size; k++) {
                b[j * size + k] = b[(j - 1) * size + k];
            }
            j--;
        }
        for (k = 0; k < size; k++) {
            b[j * size + k] = tmp[k];
        }
    }
}

#endif /* __SASC */

#endif /* FF_FAAD_GLUE */
