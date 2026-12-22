/*
 * SPDX-License-Identifier: BSD-2-Clause
 * SPDX-FileCopyrightText: Copyright 2026 amigazen project
 *
 * flac_dec.h - compact FLAC frame decoder (FastForward native code)
 *
 * Decodes one complete FLAC frame (header .. CRC-16) into 32-bit
 * per-channel sample planes. Integer only, 32-bit arithmetic only (no
 * 64-bit types: the rare "wide" LPC case is done with a hi/lo pair).
 * No allocation: the caller owns the sample planes and grows them when
 * FlacDecodeFrame() returns FLACDEC_NEEDBUF.
 */
#ifndef FF_FLAC_DEC_H
#define FF_FLAC_DEC_H

#define FLACDEC_MAXCH    8

/* a 32-bit integer type (long on SAS/C; hosts with 64-bit long set it) */
#ifndef FLACDEC_S32
#define FLACDEC_S32 long
#endif

#define FLACDEC_OK       0
#define FLACDEC_ERROR    (-1)     /* corrupt / unsupported frame       */
#define FLACDEC_NEEDBUF  (-2)     /* fd_Need samples/channel required  */

struct FlacDecState {
    /* caller-provided sample planes, fd_Cap samples each */
    FLACDEC_S32   *fd_Ch[FLACDEC_MAXCH];
    unsigned long  fd_Cap;
    /* defaults for header codes that defer to STREAMINFO (0 = unknown) */
    unsigned long  fd_DefRate;
    unsigned int   fd_DefBits;
    /* results of the last decoded frame */
    unsigned long  fd_Need;       /* block size when FLACDEC_NEEDBUF   */
    unsigned int   fd_NeedCh;     /* channels when FLACDEC_NEEDBUF     */
    unsigned long  fd_Samples;    /* samples per channel               */
    unsigned long  fd_Used;       /* bytes of the frame consumed       */
    unsigned int   fd_Channels;
    unsigned int   fd_Bits;
    unsigned long  fd_Rate;
};

/* Parse a 34-byte STREAMINFO body into fd_DefRate / fd_DefBits. */
void FlacDecStreamInfo(struct FlacDecState *st, const unsigned char *si);

/*
 * Locate STREAMINFO in codec setup data as passed by the demuxers
 * (raw 34 bytes, metadata block, "fLaC" + blocks as in Matroska
 * CodecPrivate, or an MP4 'dfLa' body). Returns NULL if absent.
 */
const unsigned char *FlacDecFindStreamInfo(const unsigned char *p,
    unsigned long len);

int FlacDecodeFrame(struct FlacDecState *st, const unsigned char *data,
    unsigned long len);

#endif
