/*
 * mpa_kernel.c - minimp3 as a WARP Wasm kernel, for the Wasm build of
 * mpegaudio.codec (plugins/wasm/mpegaudio.codec)
 *
 * The 68k side is plugins/ff_mpadec_warp.c, which implements the
 * ffmpa_* API (plugins/ff_mpadec.h) that mpegaudio_codec.c calls; the
 * contract between the two is plugins/ff_mpa_kabi.h. The native build
 * decodes through mpega.library instead, so the two builds' PCM is close
 * but not identical.
 *
 * minimp3 (3rdparty/minimp3, CC0) decodes MPEG-1/2/2.5 layers I, II and
 * III to 16-bit PCM. It is built without SIMD (wasm32 MVP has none). One
 * Wasm context holds one decoder, so no handle crosses the boundary.
 * There is no heap: the decoder state and one frame of PCM are static,
 * minimp3's scratch space (about 16 KB) is on the Wasm stack.
 *
 * Each mpa_decode reads the codec's queued bytes in place (mapped
 * read-only), decodes the frame at their start, and writes it straight
 * into the caller's buffer as S16BE stereo: mono doubled, and 1 sample
 * in 2 or 4 kept as the average of its neighbours when the codec asks
 * for a lower rate (FFT_DecodeMaxRate, e.g. Paula's 22050 Hz).
 *
 * SPDX-License-Identifier: BSD-2-Clause
 * SPDX-FileCopyrightText: Copyright 2026 amigazen project
 */

#include "warpkernel.h"
#include "ff_mpa_kabi.h"

#define MINIMP3_IMPLEMENTATION
#define MINIMP3_NO_SIMD
#include "minimp3.h"

static mp3dec_t Dec;
static mp3d_sample_t Pcm[MINIMP3_MAX_SAMPLES_PER_FRAME];
static int Shift;

static void ClearFrameInfo(mp3dec_frame_info_t *fi)
{
    fi->frame_bytes = 0;
    fi->frame_offset = 0;
    fi->channels = 0;
    fi->hz = 0;
    fi->layer = 0;
    fi->bitrate_kbps = 0;
}

static void FillInfo(wk_u8 *info, wk_u32 consumed, wk_u32 bytes,
                     const mp3dec_frame_info_t *fi)
{
    if (!info)
        return;
    warp_store_be32(info + FFMPAK_I_CONSUMED, consumed);
    warp_store_be32(info + FFMPAK_I_BYTES, bytes);
    warp_store_be32(info + FFMPAK_I_CHANNELS, (wk_u32)fi->channels);
    warp_store_be32(info + FFMPAK_I_RATE, (wk_u32)fi->hz);
    warp_store_be32(info + FFMPAK_I_OUTRATE, (wk_u32)fi->hz >> Shift);
    warp_store_be32(info + FFMPAK_I_LAYER, (wk_u32)fi->layer);
    warp_store_be32(info + FFMPAK_I_BITRATE, (wk_u32)fi->bitrate_kbps);
    warp_store_be32(info + FFMPAK_I_RESERVED, 0);
}

/*
 * One frame of minimp3 PCM (samples per channel, interleaved when
 * stereo) to S16BE stereo in out, keeping 1 sample in 1 << Shift as the
 * average of the group. Returns the bytes written, or 0 if out is too
 * small.
 */
static wk_u32 Pack(int samples, int channels, wk_u8 *out, wk_u32 outcap)
{
    int step;
    int i;
    int k;
    int l;
    int r;
    wk_u8 *dst;

    step = 1 << Shift;
    if (!out || (wk_u32)(samples >> Shift) * 4u > outcap)
        return 0;
    dst = out;
    for (i = 0; i + step <= samples; i += step) {
        l = 0;
        r = 0;
        for (k = 0; k < step; k++) {
            if (channels >= 2) {
                l += Pcm[(i + k) * 2];
                r += Pcm[(i + k) * 2 + 1];
            } else {
                l += Pcm[i + k];
            }
        }
        l >>= Shift;
        r = (channels >= 2) ? (r >> Shift) : l;
        warp_store_be16(dst, (wk_u16)l);
        warp_store_be16(dst + 2, (wk_u16)r);
        dst += 4;
    }
    return (wk_u32)(dst - out);
}

WARP_EXPORT(mpa_open)
wk_s32 mpa_open(void)
{
    mp3dec_init(&Dec);
    Shift = 0;
    return 0;
}

WARP_EXPORT(mpa_start)
wk_s32 mpa_start(const wk_u8 *data, wk_u32 len, wk_u32 shift, wk_u8 *info)
{
    mp3dec_frame_info_t fi;

    Shift = (shift <= 2) ? (int)shift : 0;
    ClearFrameInfo(&fi);
    /* Describe the first frame (no PCM, so nothing is decoded), then
     * forget it: the stream starts afresh at the next mpa_decode. */
    mp3dec_init(&Dec);
    if (data && len > 0 && len < 0x7FFFFFFFu)
        mp3dec_decode_frame(&Dec, data, (int)len, 0, &fi);
    mp3dec_init(&Dec);
    if (fi.hz == 0)
        ClearFrameInfo(&fi);
    FillInfo(info, 0, 0, &fi);
    return 0;
}

WARP_EXPORT(mpa_decode)
wk_s32 mpa_decode(const wk_u8 *data, wk_u32 len, wk_u32 eof, wk_u8 *out,
                  wk_u32 outcap, wk_u8 *info)
{
    mp3dec_frame_info_t fi;
    wk_u32 consumed;
    wk_u32 bytes;
    int samples;

    ClearFrameInfo(&fi);
    if (!data || len == 0 || len >= 0x7FFFFFFFu) {
        FillInfo(info, 0, 0, &fi);
        return eof ? FFMPAK_R_EOF : FFMPAK_R_NEEDDATA;
    }
    samples = mp3dec_decode_frame(&Dec, data, (int)len, Pcm, &fi);
    consumed = (fi.frame_bytes > 0) ? (wk_u32)fi.frame_bytes : 0;
    if (consumed > len)
        consumed = len;

    if (samples > 0) {
        bytes = Pack(samples, fi.channels, out, outcap);
        FillInfo(info, consumed, bytes, &fi);
        return bytes ? FFMPAK_R_OK : FFMPAK_R_ERROR;
    }
    if (fi.hz != 0 && consumed > 0) {
        /* A frame, but no PCM from it: damaged, or its bit reservoir
         * is still empty after a seek. minimp3 has resynced. */
        FillInfo(info, consumed, 0, &fi);
        return FFMPAK_R_SKIP;
    }
    ClearFrameInfo(&fi);
    /* No whole frame at the start of data: consumed is the junk before
     * a frame that does not fit yet, or all of data if there was none. */
    if (eof) {
        FillInfo(info, len, 0, &fi);
        return FFMPAK_R_EOF;
    }
    if (consumed >= len)
        consumed = (len > FFMPAK_TAIL) ? len - FFMPAK_TAIL : 0;
    FillInfo(info, consumed, 0, &fi);
    return consumed ? FFMPAK_R_SKIP : FFMPAK_R_NEEDDATA;
}
