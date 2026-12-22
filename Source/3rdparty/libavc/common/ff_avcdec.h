/*
 * ff_avcdec.h - small, portable front end to the libavc H.264 decoder.
 *
 * Used by h264video.codec on the Amiga and by the host / big-endian
 * test harnesses, so both exercise the same calls. C89, no C runtime
 * beyond what libavc itself needs (memcpy, memset, qsort).
 *
 * Input is H.264 Annex B: start-code prefixed NAL units. The first
 * decode calls consume SPS/PPS (header mode); once the picture size is
 * known the decoder switches to frame mode and writes each output
 * picture as packed I420 (Y, then U, then V, stride = width) into the
 * caller's buffer.
 *
 * Written for FastForward; distributed under the Apache License 2.0,
 * like libavc.
 */

#ifndef FF_AVCDEC_H
#define FF_AVCDEC_H

#include "ih264_typedefs.h"

/* Return codes */
#define FFAVC_OK          0
#define FFAVC_ERROR      (-1)   /* nothing could be consumed */
#define FFAVC_NOMEM      (-2)

/* Skip modes for ffavc_set_skip() */
#define FFAVC_SKIP_NONE   0
#define FFAVC_SKIP_B      1     /* drop non-reference B pictures */
#define FFAVC_SKIP_PB     2     /* decode I (IDR) pictures only */

typedef void *(*ffavc_alloc_fn)(void *ctx, UWORD32 size);
typedef void  (*ffavc_free_fn)(void *ctx, void *ptr, UWORD32 size);

typedef struct ffavc_s {
    void           *pv_codec;       /* libavc iv_obj_t */
    ffavc_alloc_fn  pf_alloc;
    ffavc_free_fn   pf_free;
    void           *pv_ctx;
    UWORD32         u4_width;       /* display size, 0 until known */
    UWORD32         u4_height;
    UWORD32         u4_header_done;
    UWORD32         u4_skip;
    UWORD32         u4_flushing;
    UWORD32         u4_last_error;  /* libavc error code of the last call */
    UWORD32         u4_ts_in;       /* caller's tag for the next picture */
    UWORD32         u4_ts_out;      /* tag of the picture just output */
    UWORD32         u4_degrade;     /* FFAVC_DEGRADE_* in force */
} ffavc_t;

/* Create a decoder. NULL on failure. */
ffavc_t *ffavc_create(ffavc_alloc_fn pf_alloc, ffavc_free_fn pf_free,
                      void *pv_ctx);

/*
 * Decode from data[0..len). *pu4_consumed receives the bytes used
 * (always > 0 on FFAVC_OK unless len is 0). Before the picture size is
 * known, only headers are parsed and out may be NULL. After that, out
 * must hold ffavc_frame_size() bytes; *pu4_got is set to 1 when a
 * picture was written there. While flushing (after ffavc_flush), call
 * with len 0 until *pu4_got stays 0.
 *
 * Tags: ps->u4_ts_in is attached to the picture that starts in this
 * call's data; when a picture is output, ps->u4_ts_out holds the tag
 * given with it (output is in display order, so this maps pictures
 * back to their container timestamps).
 */
WORD32 ffavc_decode(ffavc_t *ps, UWORD8 *data, UWORD32 len, UWORD8 *out,
                    UWORD32 *pu4_consumed, UWORD32 *pu4_got);

/* Bytes of one I420 output picture (0 until the size is known). */
UWORD32 ffavc_frame_size(ffavc_t *ps);

/* FFAVC_SKIP_*: takes effect from the next picture. */
void ffavc_set_skip(ffavc_t *ps, UWORD32 u4_mode);

/*
 * Degrade modes (libavc's IH264D_CMD_CTL_DEGRADE), trading picture
 * quality for speed while playback is behind:
 *   FFAVC_DEGRADE_NONE   full quality
 *   FFAVC_DEGRADE_NONREF non-reference pictures: no deblocking, whole-pixel
 *                        motion (no drift: nothing refers to them)
 *   FFAVC_DEGRADE_ALL    as NONREF, plus no deblocking on any picture
 *                        (blockier until the next IDR)
 * Takes effect from the next picture; kept across ffavc_reset().
 */
#define FFAVC_DEGRADE_NONE    0
#define FFAVC_DEGRADE_NONREF  1
#define FFAVC_DEGRADE_ALL     2
void ffavc_set_degrade(ffavc_t *ps, UWORD32 u4_mode);

/* End of stream: return the pictures still held for reordering. */
void ffavc_flush(ffavc_t *ps);

/* Seek: drop all state except the parsed headers. */
void ffavc_reset(ffavc_t *ps);

void ffavc_destroy(ffavc_t *ps);

#endif /* FF_AVCDEC_H */
