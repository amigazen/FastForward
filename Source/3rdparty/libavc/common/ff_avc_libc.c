/*
 * ff_avc_libc.c - C library pieces libavc needs in a LoadSeg plugin.
 *
 * memcpy/memset/memmove/strlen/strcpy/abs come from sc.lib, which has
 * standalone versions. qsort is provided here so nothing pulls in the
 * C startup code; libavc only sorts short reference-picture lists
 * (ih264d_process_pslice.c / ih264d_process_bslice.c), so an insertion
 * sort is plenty.
 *
 * Written for FastForward; Apache License 2.0, like libavc.
 */

#include <stddef.h>
#include <string.h>

#if defined(__SASC) || defined(FF_AVC_GLUE)

void qsort(void *base, size_t nmemb, size_t size,
           int (*cmp)(const void *, const void *))
{
    unsigned char tmp[64];
    unsigned char *b;
    size_t i;
    size_t j;

    if(base == NULL || nmemb < 2 || size == 0 || size > sizeof(tmp))
        return;
    b = (unsigned char *)base;
    for(i = 1; i < nmemb; i++)
    {
        memcpy(tmp, b + i * size, size);
        j = i;
        while(j > 0 && cmp(b + (j - 1) * size, tmp) > 0)
        {
            memcpy(b + j * size, b + (j - 1) * size, size);
            j--;
        }
        memcpy(b + j * size, tmp, size);
    }
}

#endif
