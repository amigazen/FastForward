/*
 * SPDX-License-Identifier: GPL-2.0-or-later
 * ff_wma_api.h - FastForward's narrow interface to the vendored Rockbox
 * libwma, so wma_codec.c needs none of libwma's headers or include
 * paths. Implemented in ff_wma_api.c (built with the libwma paths).
 */
#ifndef FF_WMA_API_H
#define FF_WMA_API_H

/* Largest superframe the decoder takes; input buffers need 16 more
 * zero bytes after the data (the bit reader looks ahead). */
#define FFWMA_MAX_SUPERFRAME 16384
#define FFWMA_PAD            16
#define FFWMA_MAX_CHANNELS   2

/* Bytes for one decoder context (caller allocates, cleared). */
unsigned long ffwma_ctx_size(void);

/* tag 0x160 / 0x161; extra = WAVEFORMATEX cbSize bytes. 0 = ok. */
int ffwma_init(void *ctx, unsigned int tag, unsigned int channels,
    unsigned long rate, unsigned long bitrate, unsigned int blockalign,
    const unsigned char *extra, unsigned int extralen);

/* Forget the bit reservoir and the overlap (after a seek). */
void ffwma_reset(void *ctx);

/* Start a superframe; returns the number of frames in it. */
int ffwma_superframe(void *ctx, const unsigned char *buf, int size);

/* Decode the next frame of the superframe: samples per channel, or -1. */
int ffwma_frame(void *ctx, const unsigned char *buf, int size);

/* Decoded samples of channel ch (32-bit, 29 fractional bits). */
void *ffwma_output(void *ctx, int ch);

int ffwma_channels(void *ctx);

#endif
