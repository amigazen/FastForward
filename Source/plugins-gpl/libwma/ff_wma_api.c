/*
 * SPDX-License-Identifier: GPL-2.0-or-later
 * ff_wma_api.c - see ff_wma_api.h.
 */
#include <string.h>
#include <codecs/libwma/wmadec.h>
#include "ff_wma_api.h"

unsigned long
ffwma_ctx_size(void)
{
    return (unsigned long)sizeof(WMADecodeContext);
}

int
ffwma_init(void *ctx, unsigned int tag, unsigned int channels,
    unsigned long rate, unsigned long bitrate, unsigned int blockalign,
    const unsigned char *extra, unsigned int extralen)
{
    asf_waveformatex_t w;

    memset(&w, 0, sizeof(w));
    if (extralen > sizeof(w.data)) {
        extralen = sizeof(w.data);
    }
    w.codec_id = (uint16_t)tag;
    w.channels = (uint16_t)channels;
    w.rate = (uint32_t)rate;
    w.bitrate = (uint32_t)bitrate;
    w.blockalign = (uint16_t)blockalign;
    w.datalen = (uint16_t)extralen;
    if (extralen > 0) {
        memcpy(w.data, extra, extralen);
    }
    if (channels < 1 || channels > MAX_CHANNELS) {
        return -1;
    }
    return (wma_decode_init((WMADecodeContext *)ctx, &w) < 0) ? -1 : 0;
}

void
ffwma_reset(void *ctx)
{
    WMADecodeContext *s;

    s = (WMADecodeContext *)ctx;
    s->last_superframe_len = 0;
    s->last_bitoffset = 0;
    if (s->frame_out != NULL) {
        memset(*s->frame_out, 0, sizeof(*s->frame_out));
    }
}

int
ffwma_superframe(void *ctx, const unsigned char *buf, int size)
{
    WMADecodeContext *s;

    s = (WMADecodeContext *)ctx;
    wma_decode_superframe_init(s, buf, size);
    return s->nb_frames;
}

int
ffwma_frame(void *ctx, const unsigned char *buf, int size)
{
    return wma_decode_superframe_frame((WMADecodeContext *)ctx, buf, size);
}

void *
ffwma_output(void *ctx, int ch)
{
    WMADecodeContext *s;

    s = (WMADecodeContext *)ctx;
    return (void *)(*s->frame_out)[ch];
}

int
ffwma_channels(void *ctx)
{
    return ((WMADecodeContext *)ctx)->nb_channels;
}
