/*
 * SPDX-License-Identifier: BSD-2-Clause
 * SPDX-FileCopyrightText: Copyright 2026 amigazen project
 *
 * mace_dec.h - MACE 3:1 / 6:1 audio decoder core (QuickTime 'MAC3' /
 * 'MAC6'). Display-/host-independent C89 rewrite of the MACE decoder
 * from Thore Boeckelmann's CyberAVI / CyberQT QuickTime player (1999
 * free-software release; decoder/txt/DecodeMACE.c). The original wrote
 * 8-bit Paula samples (current >> 8); this rewrite emits full signed
 * 16-bit samples (matching the reference QuickTime / FFmpeg MACE output)
 * so the result feeds the standard audio.sink S16BE path.
 *
 * MACE is a fixed-ratio adaptive codec with per-channel running state.
 * State therefore persists across packets within a track (reset only at
 * stream open), so chunked demuxer delivery decodes continuously.
 */

#ifndef MACE_DEC_H
#define MACE_DEC_H

#include <exec/types.h>

/* Per-channel adaptive predictor state. */
struct MaceState {
    LONG index;     /* table row selector, self-limiting feedback */
    LONG lev;       /* 3:1 running level                          */
    LONG factor;    /* 6:1 adaptation factor                      */
    LONG prev2;     /* 6:1 sample history t-2                     */
    LONG previous;  /* 6:1 sample history t-1                     */
    LONG level;     /* 6:1 running level                          */
};

/* Reset a channel predictor to its stream-start state. */
void MaceInit(struct MaceState *st);

/*
 * Output sample frames (per channel) produced from inlen compressed
 * bytes for the given channel count. MACE input is interleaved at
 * 2-byte granularity for 3:1 and 1-byte granularity for 6:1.
 */
ULONG MaceFrames3(ULONG inlen, UWORD channels);
ULONG MaceFrames6(ULONG inlen, UWORD channels);

/*
 * Decode a whole packet. states[] holds one MaceState per channel.
 * out receives interleaved signed 16-bit native-endian samples (which
 * on the big-endian Amiga target is already S16BE). channels is 1 or 2.
 */
void MaceDecode3(struct MaceState *states, const UBYTE *in, ULONG inlen,
    WORD *out, UWORD channels);
void MaceDecode6(struct MaceState *states, const UBYTE *in, ULONG inlen,
    WORD *out, UWORD channels);

#endif /* MACE_DEC_H */
