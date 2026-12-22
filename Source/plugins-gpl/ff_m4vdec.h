/*
 * SPDX-License-Identifier: GPL-2.0
 * ff_m4vdec.h - FastForward's MPEG-4 ASP decoder API (xvidcore behind it)
 *
 * mpeg4video_codec.c calls only this API, so mpeg4video_codec.o is the
 * same object in both builds of mpeg4video.codec:
 *
 *   native  ff_m4vdec.c       xvidcore linked as 68k code (with the
 *                             68k helpers of xvid/ff_xvid_fast.c)
 *   Wasm    ff_m4vdec_warp.c  xvidcore in a WARP Wasm kernel (m4v.wasm),
 *                             run by warp.library V50
 *
 * One call decodes from the start of a bitstream until a VOL header, a
 * VOP or nothing usable has been read, as xvid_decore(XVID_DEC_DECODE)
 * does. A decoded picture is written as YUV420P (I420, Y stride =
 * width, chroma stride = width / 2) straight into the caller's buffer.
 * ff_m4vdec_core.h is the part both builds share.
 */

#ifndef FF_M4VDEC_H
#define FF_M4VDEC_H

#include <exec/types.h>

struct FFHost;

/* Decode flags */
#define FFM4V_F_DISCONT     0x0001  /* stream break (seek): restart the frame history */
#define FFM4V_F_SKIPB       0x0002  /* behind: skip B-VOPs (FFM4V_T_SKIPPED) */

/* What a call decoded (mr_Type); xvid's XVID_TYPE_* values */
#define FFM4V_T_VOL         (-1)    /* a VOL header: mr_Width / mr_Height */
#define FFM4V_T_NOTHING     0
#define FFM4V_T_IVOP        1       /* > 0: a picture was written to out */
#define FFM4V_T_PVOP        2
#define FFM4V_T_BVOP        3
#define FFM4V_T_SVOP        4
#define FFM4V_T_SKIPPED     16      /* a B-VOP skipped under FFM4V_F_SKIPB */

/* Result besides the byte count */
#define FFM4V_ERROR         (-1)    /* xvid error, or the Wasm decoder failed */

/*
 * Bytes the caller keeps readable after the bitstream: xvid's bit
 * reader loads aligned longwords up to 8 bytes past the end.
 */
#define FFM4V_PAD           16UL

struct FFM4vResult {
    LONG    mr_Type;        /* FFM4V_T_* */
    ULONG   mr_Width;       /* the VOL's size (FFM4V_T_VOL), else 0 */
    ULONG   mr_Height;
};

/* Bytes of one YUV420P picture of width x height */
#define FFM4V_FRAMESIZE(w, h) \
    ((ULONG)(w) * (ULONG)(h) + (((ULONG)(w) >> 1) * ((ULONG)(h) >> 1)) * 2UL)

typedef struct ffm4v_s ffm4v_t;

/*
 * A new decoder. host provides memory (and, in the Wasm build, the log
 * for warp.library failures). NULL if it cannot be made; the Wasm build
 * has logged why.
 */
ffm4v_t *ffm4v_open(struct FFHost *host);

/*
 * Decode from bits (len bytes, FFM4V_PAD more readable). bits NULL and
 * len < 0 flushes the reference frame xvid holds back for B-VOPs (at
 * EOF). out NULL decodes without output (before the first VOL, or for
 * extradata); otherwise it takes FFM4V_FRAMESIZE(width, height) bytes,
 * width x height being the last VOL's size. flags: FFM4V_F_*.
 *
 * Returns the bytes consumed (>= 0) or a negative error; res is filled
 * in on every return.
 */
LONG ffm4v_decode(ffm4v_t *dec, const UBYTE *bits, LONG len, ULONG flags,
    UBYTE *out, ULONG width, ULONG height, struct FFM4vResult *res);

void ffm4v_close(ffm4v_t *dec);

#endif /* FF_M4VDEC_H */
