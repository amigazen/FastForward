/*
 * SPDX-License-Identifier: GPL-2.0
 * ff_m4vdec.c - the ffm4v_* API (ff_m4vdec.h) over xvidcore as 68k
 * code, for the native build of mpeg4video.codec
 *
 * The Wasm build links ff_m4vdec_warp.c instead. The xvidcore calls
 * themselves are ff_m4vdec_core.h, shared with the Wasm kernel.
 *
 * xvid allocates through ff_xvid_glue.c, which uses the FFHost in
 * ff_XvidHost: every call here publishes the decoder's host first.
 * xvid_global (once per plugin load) installs the 68k helpers of
 * xvid/ff_xvid_fast.c; the Wasm kernel keeps xvid's plain C versions.
 */

#include <exec/types.h>
#include <exec/memory.h>
#include <libraries/ffplugin.h>

#include <string.h>

#include "xvid/xvid.h"
#include "ff_m4vdec.h"
#include "ff_m4vdec_core.h"

/* ff_xvid_glue.c: xvid allocations go through this host. */
extern struct FFHost *ff_XvidHost;

struct ffm4v_s {
    struct FFHost  *md_Host;
    void           *md_Handle;      /* xvid decoder */
};

ffm4v_t *
ffm4v_open(struct FFHost *host)
{
    ffm4v_t *md;

    if (host == NULL) {
        return NULL;
    }
    md = (ffm4v_t *)host->fh_Alloc(sizeof(ffm4v_t), MEMF_CLEAR | MEMF_ANY);
    if (md == NULL) {
        return NULL;
    }
    md->md_Host = host;
    ff_XvidHost = host;
    md->md_Handle = ffm4v_core_create();
    if (md->md_Handle == NULL) {
        host->fh_Free(md, sizeof(ffm4v_t));
        return NULL;
    }
    return md;
}

LONG
ffm4v_decode(ffm4v_t *md, const UBYTE *bits, LONG len, ULONG flags,
    UBYTE *out, ULONG width, ULONG height, struct FFM4vResult *res)
{
    unsigned long vw;
    unsigned long vh;
    int type;
    int r;

    (void)height;
    res->mr_Type = FFM4V_T_NOTHING;
    res->mr_Width = 0;
    res->mr_Height = 0;
    if (md == NULL) {
        return FFM4V_ERROR;
    }
    ff_XvidHost = md->md_Host;
    r = ffm4v_core_decode(md->md_Handle, (unsigned char *)bits, (int)len,
        (unsigned long)flags, (unsigned char *)out, (unsigned long)width,
        &type, &vw, &vh);
    res->mr_Type = (LONG)type;
    res->mr_Width = (ULONG)vw;
    res->mr_Height = (ULONG)vh;
    return (LONG)r;
}

void
ffm4v_close(ffm4v_t *md)
{
    struct FFHost *host;

    if (md == NULL) {
        return;
    }
    host = md->md_Host;
    ff_XvidHost = host;
    ffm4v_core_destroy(md->md_Handle);
    host->fh_Free(md, sizeof(ffm4v_t));
}
