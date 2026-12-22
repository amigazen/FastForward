/*
 * SPDX-License-Identifier: GPL-2.0
 * ff_aacdec_core.h - the part of the ffaac_* decoder (ff_aacdec.h) that
 * both builds share, on top of FAAD2
 *
 * Included (static functions) by:
 *   ff_aacdec.c               native aac.codec (SAS/C, 68k)
 *   wasm/aac/aac_kernel.c     the Wasm kernel aac.wasm (clang, wasm32)
 *
 * so the decoder configuration, the SBR switch, the downmix to stereo,
 * the decimation and the S16BE packing are one piece of code, and the
 * two builds produce the same bytes. Plain C89 with C types only: no
 * Amiga or Wasm headers. The includer has included FAAD2's neaacdec.h.
 *
 * FFAAC_PUT16(p, v) stores one big-endian 16-bit sample; the kernel
 * defines it as warpkernel.h's warp_store_be16 before including this.
 */

#ifndef FF_AACDEC_CORE_H
#define FF_AACDEC_CORE_H

/* faad2/ff_faad_glue.c: nonzero = ignore SBR, decode the AAC core only */
extern int ff_FaadSkipSbr;

#ifndef FFAAC_PUT16
#define FFAAC_PUT16(p, v) \
    do { \
        ((unsigned char *)(p))[0] = (unsigned char)(((v) >> 8) & 0xFF); \
        ((unsigned char *)(p))[1] = (unsigned char)((v) & 0xFF); \
    } while (0)
#endif

/* Sinks limited below this cannot play SBR's upper band: skip SBR. */
#define FFAAC_SBR_MIN_RATE  32000UL

/* Equal to ff_aacdec.h's FFAAC_OK, FFAAC_ERROR, FFAAC_NOROOM */
#define FFAAC_C_OK          0
#define FFAAC_C_ERROR       (-1)
#define FFAAC_C_NOROOM      (-2)

struct ffaac_core {
    NeAACDecHandle  fc_Hnd;
    unsigned long   fc_InRate;      /* rate of the last frame (or init) */
    unsigned long   fc_OutRate;     /* 0 until the first frame */
    unsigned int    fc_Shift;       /* decimation 1 << fc_Shift */
};

struct ffaac_core_frame {
    unsigned long   cf_Bytes;
    unsigned long   cf_Samples;
    unsigned long   cf_Channels;
    unsigned long   cf_SampleRate;
    unsigned long   cf_OutRate;
    unsigned long   cf_Error;
};

static int
ffaac_core_skipsbr(unsigned long maxrate)
{
    return (maxrate != 0 && maxrate < FFAAC_SBR_MIN_RATE);
}

/* FAAD2 decoder, 16-bit output, 5.1 downmixed to stereo. 0 or -1. */
static int
ffaac_core_open(struct ffaac_core *c)
{
    NeAACDecConfigurationPtr cfg;

    c->fc_InRate = 0;
    c->fc_OutRate = 0;
    c->fc_Shift = 0;
    c->fc_Hnd = NeAACDecOpen();
    if (c->fc_Hnd == NULL) {
        return -1;
    }
    cfg = NeAACDecGetCurrentConfiguration(c->fc_Hnd);
    if (cfg != NULL) {
        cfg->outputFormat = FAAD_FMT_16BIT;
        cfg->downMatrix = 1;
        NeAACDecSetConfiguration(c->fc_Hnd, cfg);
    }
    return 0;
}

static void
ffaac_core_close(struct ffaac_core *c)
{
    if (c->fc_Hnd != NULL) {
        NeAACDecClose(c->fc_Hnd);
        c->fc_Hnd = NULL;
    }
}

/*
 * From the AudioSpecificConfig when there is one (asclen >= 2), else
 * from the ADTS/ADIF header in data. FFAAC_C_OK or FFAAC_C_ERROR.
 */
static int
ffaac_core_init(struct ffaac_core *c, const unsigned char *asc,
    unsigned long asclen, const unsigned char *data, unsigned long len,
    unsigned long maxrate, unsigned long *rate, unsigned long *channels)
{
    unsigned long r;
    unsigned char ch;

    r = 0;
    ch = 0;
    ff_FaadSkipSbr = ffaac_core_skipsbr(maxrate);
    if (asc != NULL && asclen >= 2) {
        if ((signed char)NeAACDecInit2(c->fc_Hnd, (unsigned char *)asc,
                asclen, &r, &ch) < 0) {
            return FFAAC_C_ERROR;
        }
    } else {
        if (data == NULL || NeAACDecInit(c->fc_Hnd, (unsigned char *)data,
                len, &r, &ch) < 0) {
            return FFAAC_C_ERROR;
        }
    }
    c->fc_InRate = r;
    *rate = r;
    *channels = (unsigned long)ch;
    return FFAAC_C_OK;
}

/* Choose the decimation for a new stream rate. */
static void
ffaac_core_setrate(struct ffaac_core *c, unsigned long rate,
    unsigned long maxrate)
{
    c->fc_InRate = rate;
    c->fc_Shift = 0;
    if (maxrate != 0) {
        if ((rate >> 2) >= maxrate) {
            c->fc_Shift = 2;
        } else if ((rate >> 1) >= maxrate) {
            c->fc_Shift = 1;
        }
    }
    c->fc_OutRate = rate >> c->fc_Shift;
}

/*
 * After NeAACDecDecode: pack its 16-bit output (pcm, described by info)
 * into out as S16BE stereo, decimated. FFAAC_C_OK, FFAAC_C_ERROR (no
 * PCM in this frame) or FFAAC_C_NOROOM (outcap too small: dropped).
 */
static int
ffaac_core_output(struct ffaac_core *c, const NeAACDecFrameInfo *info,
    const short *pcm, unsigned long maxrate, unsigned char *out,
    unsigned long outcap, struct ffaac_core_frame *fr)
{
    unsigned long frames;
    unsigned long chans;
    unsigned long step;
    unsigned long i;
    unsigned long k;
    long l;
    long r;
    unsigned char *dst;

    fr->cf_Bytes = 0;
    fr->cf_Samples = info->samples;
    fr->cf_Channels = (unsigned long)info->channels;
    fr->cf_SampleRate = info->samplerate;
    fr->cf_Error = (unsigned long)info->error;
    fr->cf_OutRate = c->fc_OutRate;
    if (info->error != 0 || pcm == NULL || info->samples == 0 ||
        info->channels == 0) {
        return FFAAC_C_ERROR;
    }
    if (info->samplerate != c->fc_InRate || c->fc_OutRate == 0) {
        ffaac_core_setrate(c, info->samplerate, maxrate);
    }
    fr->cf_OutRate = c->fc_OutRate;

    /* Interleaved: 1 channel, 2 (also after the 5.1 downmix), or more,
     * of which the first two are taken. */
    chans = (unsigned long)info->channels;
    frames = info->samples / chans;
    step = 1UL << c->fc_Shift;
    if (out == NULL || ((frames >> c->fc_Shift) + 1UL) * 4UL > outcap) {
        return FFAAC_C_NOROOM;
    }
    dst = out;
    for (i = 0; i + step <= frames; i += step) {
        l = 0;
        r = 0;
        for (k = 0; k < step; k++) {
            if (chans >= 2) {
                l += pcm[(i + k) * chans];
                r += pcm[(i + k) * chans + 1];
            } else {
                l += pcm[i + k];
            }
        }
        l >>= c->fc_Shift;
        r = (chans >= 2) ? (r >> c->fc_Shift) : l;
        FFAAC_PUT16(dst, l);
        FFAAC_PUT16(dst + 2, r);
        dst += 4;
    }
    fr->cf_Bytes = (unsigned long)(dst - out);
    return FFAAC_C_OK;
}

/* After a seek: SBR must not continue the old position's envelopes. */
static void
ffaac_core_reset(struct ffaac_core *c)
{
    if (c->fc_Hnd != NULL) {
        NeAACDecPostSeekReset(c->fc_Hnd, -1);
    }
}

#endif /* FF_AACDEC_CORE_H */
