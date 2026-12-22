/*
 * SPDX-License-Identifier: GPL-2.0
 * m4v_kernel.c - the xvidcore MPEG-4 ASP decoder as a WARP Wasm kernel
 *
 * Exports the ffm4v_* decoder (plugins-gpl/ff_m4vdec.h) one call per
 * function, for wasm/mpeg4video.codec. The 68k side is
 * ff_m4vdec_warp.c; the contract between the two is ff_m4v_kabi.h. The
 * xvid calls are ff_m4vdec_core.h, the same code the native
 * ff_m4vdec.c runs, so both builds produce the same pictures.
 *
 * xvidcore is the vendored tree in plugins-gpl/xvid, built with
 * FF_XVID_GLUE (as on the Amiga: no C runtime, single-threaded, generic
 * C) and FF_XVID_NO_FAST, which keeps xvid's own C block helpers in
 * place of the 68k-tuned ones of xvid/ff_xvid_fast.c (bit-exact
 * either way). One Wasm context holds one decoder, so no handle crosses
 * the boundary. xvid's allocations come from the kernel heap
 * (wasm/rt/ffw_rt.c through ff_xvid_glue.c's malloc).
 *
 * The bitstream is copied into the kernel heap: xvid reads it as
 * aligned longwords and checks no bounds inside a VOP, so a damaged
 * packet can make it read past the end. Read from the mapped window,
 * that would trap and end the decoder; read from the heap, it reads
 * junk and decodes junk, as on the 68k. The copy is a memcpy import,
 * which runs as host code. The picture is written straight into the
 * caller's mapped frame.
 */

#include "warpkernel.h"
#include "ffw_rt.h"

#include <string.h>

#include "xvid.h"
#include "ff_m4v_kabi.h"
#include "ff_m4vdec_core.h"

static void *Dec;
static int DecOpen;
static unsigned long VolW;
static unsigned long VolH;

static unsigned char *InBuf;
static unsigned long InCap;

/* For bitstream.c's user-data checks ("DivX", "Build", "XviD") */
int strncmp(const char *a, const char *b, unsigned long n)
{
    unsigned char ca;
    unsigned char cb;

    while (n-- > 0) {
        ca = (unsigned char)*a++;
        cb = (unsigned char)*b++;
        if (ca != cb)
            return (int)ca - (int)cb;
        if (ca == 0)
            break;
    }
    return 0;
}

static void FillInfo(wk_u8 *info, int type, unsigned long w, unsigned long h)
{
    if (!info)
        return;
    warp_store_be32(info + FFM4VK_I_TYPE, (wk_u32)type);
    warp_store_be32(info + FFM4VK_I_WIDTH, (wk_u32)w);
    warp_store_be32(info + FFM4VK_I_HEIGHT, (wk_u32)h);
    warp_store_be32(info + FFM4VK_I_STATUS, FfwHeapFailed ? FFM4VK_ST_NOMEM : 0);
}

/* Room for len bytes and FFM4VK_SLACK after them; NULL if the heap is full */
static unsigned char *InRoom(unsigned long len)
{
    unsigned long cap;

    if (InBuf && len + FFM4VK_SLACK <= InCap)
        return InBuf;
    cap = InCap ? InCap : 2 * FFM4VK_SLACK;
    while (cap < len + FFM4VK_SLACK)
        cap <<= 1;
    free(InBuf);
    InBuf = (unsigned char *)malloc(cap);
    InCap = InBuf ? cap : 0;
    if (InBuf)
        memset(InBuf, 0, cap);
    return InBuf;
}

WARP_EXPORT(m4v_open)
wk_s32 m4v_open(void)
{
    if (DecOpen)
        return 0;
    FfwHeapFailed = 0;
    /* The input buffer first: it then sits low in the heap, below xvid's
       pictures, so its slack never ends at the top of linear memory. */
    if (!InRoom(FFM4VK_SLACK))
        return FFM4VK_NOMEM;
    Dec = ffm4v_core_create();
    if (!Dec)
        return FfwHeapFailed ? FFM4VK_NOMEM : -1;
    DecOpen = 1;
    VolW = 0;
    VolH = 0;
    return 0;
}

WARP_EXPORT(m4v_decode)
wk_s32 m4v_decode(const wk_u8 *bits, wk_s32 len, wk_u32 flags, wk_u8 *out,
                  wk_u32 width, wk_u32 height, wk_u8 *info)
{
    unsigned char *in;
    unsigned long vw;
    unsigned long vh;
    int type;
    int r;

    if (!DecOpen) {
        FillInfo(info, FFM4V_C_T_NOTHING, 0, 0);
        return FFM4VK_NOINIT;
    }
    in = 0;
    if (len >= 0) {
        if (!bits)
            len = 0;
        in = InRoom((unsigned long)len);
        if (!in) {
            FillInfo(info, FFM4V_C_T_NOTHING, 0, 0);
            return XVID_ERR_MEMORY;
        }
        if (len > 0)
            memcpy(in, bits, (unsigned long)len);
        /* as the 68k side's queue: zeros after the data */
        memset(in + len, 0, 64);
    }
    /* A frame of another size would be overrun: write no picture */
    if (out && (width != VolW || height != VolH || width == 0 || height == 0))
        out = 0;
    r = ffm4v_core_decode(Dec, in, (int)len, flags, out, width, &type,
                          &vw, &vh);
    if (r >= 0 && type == FFM4V_C_T_VOL) {
        VolW = vw;
        VolH = vh;
    }
    FillInfo(info, type, vw, vh);
    return r;
}

WARP_EXPORT(m4v_close)
void m4v_close(void)
{
    if (DecOpen)
        ffm4v_core_destroy(Dec);
    Dec = 0;
    DecOpen = 0;
    free(InBuf);
    InBuf = 0;
    InCap = 0;
}

/* Diagnostics: the heap's high-water mark in bytes */
WARP_EXPORT(m4v_heap_peak)
wk_u32 m4v_heap_peak(void)
{
    return FfwHeapPeak();
}
