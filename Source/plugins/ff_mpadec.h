/*
 * SPDX-License-Identifier: BSD-2-Clause
 * SPDX-FileCopyrightText: Copyright 2026 amigazen project
 *
 * ff_mpadec.h - FastForward's MPEG audio (layer I/II/III) decoder API
 *
 * mpegaudio_codec.c calls only this API, so mpegaudio_codec.o is the
 * same object in both builds of mpegaudio.codec:
 *
 *   native  ff_mpadec.c       mpega.library (opened at run time)
 *   Wasm    ff_mpadec_warp.c  minimp3 in a WARP Wasm kernel (mpa.wasm),
 *                             run by warp.library V50
 *
 * The two builds use different decoders, so their PCM is close but not
 * identical.
 *
 * The compressed bytes stay in the codec's queue (struct FFMpaQueue).
 * The decoder reads them from mq_Head and moves mq_Head past what it
 * consumed. mpega.library pulls bytes through a hook and reads ahead;
 * minimp3 consumes exactly one frame per call. In both cases the codec
 * keeps at least 4 KB unread (more than one frame and the next header)
 * before each call, until the end of the stream.
 *
 * Each decode writes one frame as S16BE interleaved stereo into the
 * caller's buffer. Mono is doubled. The frame is decimated by freqdiv
 * (1, 2 or 4), which the codec chooses from FFT_DecodeMaxRate: mpega
 * synthesises at the lower rate, and the minimp3 kernel averages
 * neighbouring samples.
 */

#ifndef FF_MPADEC_H
#define FF_MPADEC_H

#include <exec/types.h>

struct FFHost;

/* Results of ffmpa_decode */
#define FFMPA_OK        0       /* a frame of PCM was written */
#define FFMPA_SKIP      1       /* input consumed, no PCM yet: call again */
#define FFMPA_NEEDDATA  2       /* nothing decodable until more input */
#define FFMPA_ERROR     (-1)    /* damaged frame (the decoder resyncs) */
#define FFMPA_EOF       (-2)    /* no more frames in the input */

/* Output room that always holds one frame: 1152 samples, 4 bytes each */
#define FFMPA_MAXPCM    (1152UL * 4UL)

/* The codec's compressed byte queue */
struct FFMpaQueue {
    UBYTE  *mq_Data;
    ULONG   mq_Size;        /* allocated bytes */
    ULONG   mq_Used;        /* bytes in the queue */
    ULONG   mq_Head;        /* first unread byte */
    ULONG   mq_Base;        /* stream offset of mq_Data[0] */
};

/* What ffmpa_start found out about the stream (0 = unknown) */
struct FFMpaStream {
    ULONG   ms_Rate;        /* stream rate, Hz */
    ULONG   ms_OutRate;     /* PCM rate after freqdiv */
    ULONG   ms_Layer;
    ULONG   ms_Bitrate;     /* kbit/s */
    ULONG   ms_DecRate;     /* decoder's own idea of the output rate */
    ULONG   ms_DecChannels;
};

/* What one ffmpa_decode produced */
struct FFMpaFrame {
    ULONG   mf_Bytes;       /* PCM bytes written to out */
    ULONG   mf_Channels;    /* decoded channels, 0 = unknown */
    ULONG   mf_OutRate;     /* PCM rate, 0 = unknown */
    LONG    mf_Error;       /* the decoder's error code (FFMPA_ERROR) */
};

typedef struct ffmpa_s ffmpa_t;

/* The plugin's description, naming the decoder this build uses */
extern const UBYTE FFMpaDecoderName[];

/*
 * A new decoder. NULL if it cannot be made: mpega.library V2 missing
 * (native), or warp.library V50 or the kernel missing (Wasm, which logs
 * why at FFLOG_ERROR).
 */
ffmpa_t *ffmpa_open(struct FFHost *host);

/*
 * Start a stream at q->mq_Head with output divider freqdiv (1, 2, 4).
 * The decoder keeps q and reads it on every ffmpa_decode. 0 on success,
 * -1 if the stream cannot be opened.
 */
LONG ffmpa_start(ffmpa_t *dec, struct FFMpaQueue *q, UWORD freqdiv,
    struct FFMpaStream *st);

/*
 * Decode the next frame into out (outcap >= FFMPA_MAXPCM). eof is
 * non-zero once the codec has queued the last byte of the stream.
 * Returns FFMPA_*; fr is filled in on every return.
 */
LONG ffmpa_decode(ffmpa_t *dec, struct FFMpaQueue *q, UBYTE eof,
    UBYTE *out, ULONG outcap, struct FFMpaFrame *fr);

/* End the stream (after a seek, or before close). */
void ffmpa_stop(ffmpa_t *dec);

void ffmpa_close(ffmpa_t *dec);

#endif /* FF_MPADEC_H */
