/*
 * SPDX-License-Identifier: GPL-2.0
 * ff_aacdec.h - FastForward's AAC decoder API (FAAD2 behind it)
 *
 * aac_codec.c calls only this API, so aac_codec.o is the same object in
 * both builds of aac.codec:
 *
 *   native  ff_aacdec.c       FAAD2 linked as 68k code
 *   Wasm    ff_aacdec_warp.c  FAAD2 in a WARP Wasm kernel (aac.wasm),
 *                             run by warp.library V50
 *
 * A decoder turns one AAC access unit (raw, from an MP4/MOV demuxer, or
 * an ADTS frame) into S16BE interleaved stereo, written straight into
 * the caller's buffer. 5.1 is downmixed to stereo, mono is doubled. The
 * output rate follows FFT_DecodeMaxRate (maxrate, 0 = no limit): below
 * 32 kHz HE-AAC SBR is skipped (the half-rate core is decoded), and the
 * PCM is halved or quartered by averaging while the reduced rate still
 * reaches the limit. The decimation step is chosen when the first frame
 * is decoded and again whenever the stream's rate changes.
 */

#ifndef FF_AACDEC_H
#define FF_AACDEC_H

#include <exec/types.h>

struct FFHost;

/* Results */
#define FFAAC_OK        0
#define FFAAC_ERROR     (-1)    /* nothing decoded (damaged frame, no init) */
#define FFAAC_NOROOM    (-2)    /* decoded, but out was too small: dropped */

/*
 * Room to pass as outcap so that no frame is ever dropped: 2048 PCM
 * frames (1024 AAC samples doubled by SBR) plus one spare, 4 bytes each.
 */
#define FFAAC_MAXPCM    (2049UL * 4UL)

/* What one ffaac_decode produced */
struct FFAacFrame {
    ULONG   af_Bytes;       /* PCM bytes written to out */
    ULONG   af_Samples;     /* FAAD2 samples, all channels together */
    ULONG   af_Channels;    /* decoded channels (2 after a downmix) */
    ULONG   af_SampleRate;  /* decoded rate */
    ULONG   af_OutRate;     /* PCM rate after decimation */
    ULONG   af_Error;       /* FAAD2 error number, 0 = none */
};

typedef struct ffaac_s ffaac_t;

/*
 * A new decoder. host provides memory (and, in the Wasm build, the log
 * for warp.library failures). NULL if it cannot be made; the Wasm build
 * has logged why.
 */
ffaac_t *ffaac_open(struct FFHost *host);

/*
 * Configure from the AudioSpecificConfig (asc, asclen >= 2: esds
 * DecSpecificInfo) or, without one, from the ADTS/ADIF header at the
 * start of data. On success *rate and *channels are the stream's.
 * Returns FFAAC_OK or FFAAC_ERROR (call again with a later packet).
 */
LONG ffaac_init(ffaac_t *dec, const UBYTE *asc, ULONG asclen,
    const UBYTE *data, ULONG len, ULONG maxrate, ULONG *rate,
    ULONG *channels);

/*
 * Decode one access unit. PCM goes to out (outcap bytes; FFAAC_MAXPCM
 * always suffices). fr is filled in on every return. FFAAC_ERROR when
 * no PCM came out: FAAD2's first frame after init is always empty.
 */
LONG ffaac_decode(ffaac_t *dec, const UBYTE *data, ULONG len, ULONG maxrate,
    UBYTE *out, ULONG outcap, struct FFAacFrame *fr);

/* After a seek (FFBF_DISCONT): forget the state of the old position. */
void ffaac_reset(ffaac_t *dec);

void ffaac_close(ffaac_t *dec);

#endif /* FF_AACDEC_H */
