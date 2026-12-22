/*
 * SPDX-License-Identifier: GPL-2.0
 * ff_m4vdec_core.h - the xvidcore calls both builds of mpeg4video.codec
 * make
 *
 * Included (once) by ff_m4vdec.c, the native build (SAS/C), and by
 * wasm/m4v/m4v_kernel.c, the Wasm kernel (clang), after "xvid.h" and
 * <string.h>. It needs no Amiga headers, so the flag and type values of
 * ff_m4vdec.h are repeated here as FFM4V_C_*; keep the two in step.
 *
 * Plain C89: SAS/C compiles it too.
 */

#ifndef FF_M4VDEC_CORE_H
#define FF_M4VDEC_CORE_H

/* ff_m4vdec.h's FFM4V_F_* */
#define FFM4V_C_F_DISCONT   0x0001UL
#define FFM4V_C_F_SKIPB     0x0002UL

/* ff_m4vdec.h's FFM4V_T_* are xvid's stats types */
#define FFM4V_C_T_VOL       XVID_TYPE_VOL
#define FFM4V_C_T_NOTHING   XVID_TYPE_NOTHING

static int ffm4v_core_global_done = 0;

/* xvid_global(XVID_GBL_INIT) once: plain C, no CPU detection. */
static void
ffm4v_core_global(void)
{
    xvid_gbl_init_t gi;

    if (ffm4v_core_global_done != 0) {
        return;
    }
    memset(&gi, 0, sizeof(gi));
    gi.version = XVID_VERSION;
    gi.cpu_flags = XVID_CPU_FORCE;
    xvid_global(NULL, XVID_GBL_INIT, &gi, NULL);
    ffm4v_core_global_done = 1;
}

/* A new xvid decoder; its size comes from the first VOL header. */
static void *
ffm4v_core_create(void)
{
    xvid_dec_create_t dc;

    ffm4v_core_global();
    memset(&dc, 0, sizeof(dc));
    dc.version = XVID_VERSION;
    if (xvid_decore(NULL, XVID_DEC_CREATE, &dc, NULL) < 0) {
        return NULL;
    }
    return dc.handle;
}

static void
ffm4v_core_destroy(void *handle)
{
    if (handle != NULL) {
        xvid_decore(handle, XVID_DEC_DESTROY, NULL, NULL);
    }
}

/*
 * One XVID_DEC_DECODE (see ffm4v_decode in ff_m4vdec.h). *type gets the
 * stats type, *volw / *volh the size after a VOL header (else 0).
 */
static int
ffm4v_core_decode(void *handle, unsigned char *bits, int len,
    unsigned long flags, unsigned char *out, unsigned long width,
    int *type, unsigned long *volw, unsigned long *volh)
{
    xvid_dec_frame_t f;
    xvid_dec_stats_t st;
    int r;

    memset(&f, 0, sizeof(f));
    memset(&st, 0, sizeof(st));
    f.version = XVID_VERSION;
    st.version = XVID_VERSION;
    f.bitstream = bits;
    f.length = len;
    if ((flags & FFM4V_C_F_DISCONT) != 0) {
        f.general |= XVID_DISCONTINUITY;
    }
    if ((flags & FFM4V_C_F_SKIPB) != 0) {
        f.general |= XVID_FF_SKIPB;     /* behind: skip B-VOPs */
    }
    if (out != NULL) {
        f.output.csp = XVID_CSP_I420;
        f.output.plane[0] = out;
        f.output.stride[0] = (int)width;
    } else {
        f.output.csp = XVID_CSP_NULL;
    }
    r = xvid_decore(handle, XVID_DEC_DECODE, &f, &st);
    *type = st.type;
    *volw = 0;
    *volh = 0;
    if (r >= 0 && st.type == XVID_TYPE_VOL) {
        *volw = (unsigned long)st.data.vol.width;
        *volh = (unsigned long)st.data.vol.height;
    }
    return r;
}

#endif /* FF_M4VDEC_CORE_H */
