/*
 * SPDX-License-Identifier: GPL-2.0
 * aac_kernel.c - the FAAD2 AAC decoder as a WARP Wasm kernel
 *
 * Exports the ffaac_* decoder (plugins-gpl/ff_aacdec.h) one call per
 * function, for wasm/aac.codec. The 68k side is ff_aacdec_warp.c; the
 * contract between the two is ff_aac_kabi.h. What happens to the
 * decoded PCM (downmix, decimation, S16BE) is ff_aacdec_core.h, the
 * same code the native ff_aacdec.c runs, so both builds produce the
 * same bytes.
 *
 * FAAD2 is the vendored tree in plugins-gpl/faad2, built with
 * FF_FAAD_GLUE as on the Amiga (FIXED_POINT, FF_NO_INT64, NDEBUG): no
 * floating point and no libm. One Wasm context holds one decoder, so no
 * handle crosses the boundary. FAAD2's allocations come from the kernel
 * heap (wasm/rt/ffw_rt.c via ff_faad_glue.c); the packet bytes and the
 * caller's PCM buffer are mapped 68k memory, read and written in place.
 */

#include "warpkernel.h"
#include "ffw_rt.h"

#include "neaacdec.h"
#include "ff_aac_kabi.h"

#define FFAAC_PUT16(p, v) warp_store_be16((p), (wk_u16)(v))
#include "ff_aacdec_core.h"

static struct ffaac_core Dec;
static int DecOpen;

/*
 * qsort for FAAD2's SBR band tables (a few dozen longs at stream
 * setup): insertion sort, as faad2/ff_faad_glue.c has on the Amiga.
 */
void qsort(void *base, size_t nmemb, size_t size,
           int (*cmp)(const void *, const void *))
{
    unsigned char *b;
    unsigned char tmp[16];
    size_t i;
    size_t j;
    size_t k;

    if (!base || nmemb < 2 || size == 0 || size > sizeof(tmp))
        return;
    b = (unsigned char *)base;
    for (i = 1; i < nmemb; i++) {
        for (k = 0; k < size; k++)
            tmp[k] = b[i * size + k];
        j = i;
        while (j > 0 && cmp(b + (j - 1) * size, tmp) > 0) {
            for (k = 0; k < size; k++)
                b[j * size + k] = b[(j - 1) * size + k];
            j--;
        }
        for (k = 0; k < size; k++)
            b[j * size + k] = tmp[k];
    }
}

static void FillInfo(wk_u8 *info, const struct ffaac_core_frame *cf)
{
    if (!info)
        return;
    warp_store_be32(info + FFAACK_I_BYTES, cf ? cf->cf_Bytes : 0);
    warp_store_be32(info + FFAACK_I_SAMPLES, cf ? cf->cf_Samples : 0);
    warp_store_be32(info + FFAACK_I_CHANNELS, cf ? cf->cf_Channels : 0);
    warp_store_be32(info + FFAACK_I_RATE, cf ? cf->cf_SampleRate : 0);
    warp_store_be32(info + FFAACK_I_OUTRATE, cf ? cf->cf_OutRate : 0);
    warp_store_be32(info + FFAACK_I_ERROR, cf ? cf->cf_Error : 0);
    warp_store_be32(info + FFAACK_I_STATUS, FfwHeapFailed ? FFAACK_ST_NOMEM : 0);
    warp_store_be32(info + FFAACK_I_RESERVED, 0);
}

WARP_EXPORT(aac_open)
wk_s32 aac_open(void)
{
    if (DecOpen)
        return FFAAC_C_OK;
    FfwHeapFailed = 0;
    if (ffaac_core_open(&Dec) != 0)
        return FFAAC_C_ERROR;
    DecOpen = 1;
    return FFAAC_C_OK;
}

WARP_EXPORT(aac_init)
wk_s32 aac_init(const wk_u8 *asc, wk_u32 asclen, const wk_u8 *data,
                wk_u32 len, wk_u32 maxrate, wk_u8 *info)
{
    struct ffaac_core_frame cf;
    unsigned long rate;
    unsigned long ch;
    int rc;

    if (!DecOpen) {
        FillInfo(info, 0);
        return FFAACK_NOINIT;
    }
    rate = 0;
    ch = 0;
    rc = ffaac_core_init(&Dec, asc, asc ? asclen : 0, data, data ? len : 0,
                         maxrate, &rate, &ch);
    cf.cf_Bytes = 0;
    cf.cf_Samples = 0;
    cf.cf_Channels = ch;
    cf.cf_SampleRate = rate;
    cf.cf_OutRate = 0;
    cf.cf_Error = 0;
    FillInfo(info, &cf);
    return (rc == FFAAC_C_OK) ? FFAAC_C_OK : FFAAC_C_ERROR;
}

WARP_EXPORT(aac_decode)
wk_s32 aac_decode(const wk_u8 *data, wk_u32 len, wk_u8 *out, wk_u32 outcap,
                  wk_u32 maxrate, wk_u8 *info)
{
    NeAACDecFrameInfo fi;
    struct ffaac_core_frame cf;
    void *pcm;
    int rc;

    if (!DecOpen) {
        FillInfo(info, 0);
        return FFAACK_NOINIT;
    }
    if (!data) {
        FillInfo(info, 0);
        return FFAAC_C_ERROR;
    }
    ff_FaadSkipSbr = ffaac_core_skipsbr(maxrate);
    pcm = NeAACDecDecode(Dec.fc_Hnd, &fi, (unsigned char *)data, len);
    rc = ffaac_core_output(&Dec, &fi, (const short *)pcm, maxrate,
                           out, out ? outcap : 0, &cf);
    FillInfo(info, &cf);
    return rc;
}

WARP_EXPORT(aac_reset)
void aac_reset(void)
{
    if (DecOpen)
        ffaac_core_reset(&Dec);
}

WARP_EXPORT(aac_close)
void aac_close(void)
{
    if (DecOpen)
        ffaac_core_close(&Dec);
    DecOpen = 0;
}

/* Diagnostics: the heap's high-water mark in bytes */
WARP_EXPORT(aac_heap_peak)
wk_u32 aac_heap_peak(void)
{
    return FfwHeapPeak();
}
