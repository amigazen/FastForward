/*
** ff_xvid_glue.c - FastForward / SAS/C runtime shims for xvidcore.
**
** See ff_xvid_glue.h. The plugin publishes its FFHost in ff_XvidHost
** before calling into xvid; without a host the allocator falls back to
** exec.library (or the C library on a host build).
**
** This file is part of the xvidcore port and is distributed under the GPL.
*/

#include "portab.h"

#ifdef FF_XVID_GLUE

#undef malloc
#undef free

#ifdef __SASC
#include <exec/types.h>
#include <exec/memory.h>
#include <proto/exec.h>
#include <libraries/ffplugin.h>

struct FFHost *ff_XvidHost = NULL;
#endif

/* Each block carries a 4-byte header with its total size. */
void *ff_xvid_malloc(size_t size)
{
    uint32_t total;
    uint32_t *p;

    if (size == 0) {
        return NULL;
    }
    total = (uint32_t)size + (uint32_t)sizeof(uint32_t);
#ifdef __SASC
    if (ff_XvidHost != NULL) {
        p = (uint32_t *)ff_XvidHost->fh_Alloc(total, MEMF_ANY);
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

void ff_xvid_free(void *ptr)
{
    uint32_t *p;

    if (ptr == NULL) {
        return;
    }
    p = ((uint32_t *)ptr) - 1;
#ifdef __SASC
    if (ff_XvidHost != NULL) {
        ff_XvidHost->fh_Free((APTR)p, p[0]);
    } else {
        FreeMem((APTR)p, p[0]);
    }
#else
    free(p);
#endif
}

#endif /* FF_XVID_GLUE */
