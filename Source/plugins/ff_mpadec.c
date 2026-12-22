/*
 * SPDX-License-Identifier: BSD-2-Clause
 * SPDX-FileCopyrightText: Copyright 2026 amigazen project
 *
 * ff_mpadec.c - the ffmpa_* API (ff_mpadec.h) over mpega.library, for
 * the native build of mpegaudio.codec
 *
 * mpega.library pulls the compressed bytes through a bitstream hook,
 * which reads from the codec's queue (struct FFMpaQueue). One MPEGA
 * stream stays open for the whole movie; a seek closes it and the codec
 * starts a new one at the new position. mpega treats a 0-byte read as
 * the end of the stream, which is why the codec only decodes while a
 * few KB are queued (or after the upstream EOF).
 *
 * The Wasm build links ff_mpadec_warp.c (minimp3) instead.
 *
 * LGPL stays at the mpega.library boundary - this file is BSD-2.
 */

#include <exec/types.h>
#include <exec/memory.h>
#include <proto/exec.h>
#include <utility/hooks.h>

/* clib/compiler-specific.h gives us the portable __ASM__ / __REG__
 * macros instead of writing raw SAS/C-only "__asm" and "register __a0"
 * qualifiers. mpega.library invokes the bitstream hook through the
 * standard m68k Hook calling convention (a0=hook, a2=object,
 * a1=message). Do NOT add __SAVE_DS__: plugins are built DATA=FARONLY
 * so there is no A4 base to restore, and SAS/C 6.58 then loaded A4 on
 * entry and lost the A1 message argument (the hook read garbage for
 * access->func and MPEGA_open always failed). */
#include <clib/compiler-specific.h>

#include <libraries/ffplugin.h>
#define FF_LOG_EXTERN   /* the bodies live in mpegaudio_codec.c */
#include <fastforward/ff_log.h>
#include <libraries/mpega.h>
#include <proto/mpega.h>

#include "ff_mpadec.h"

/*
 * Output rate cap passed to mpega. The divider (freqdiv) is set here
 * rather than left to mpega's automatic mode (freq_div 0), which
 * reported dec_frequency 24000 for a 44.1 kHz stream.
 */
#define MPA_DEC_FREQ_TOP    48000

const UBYTE FFMpaDecoderName[] = "MPEG audio decoder (mpega.library)";

struct Library *MPEGABase = NULL;
static UWORD MpaDecLibRefCount = 0;

/*
 * Layer III frame sizes in bytes without padding, [version][rate][bitrate
 * index]: MPEG-1 44.1/48/32 kHz, MPEG-2 22.05/24/16, MPEG-2.5
 * 11.025/12/8. A table, so no 32-bit divide (UtilityBase) is needed.
 */
static const UWORD MpaL3FrameBytes[3][3][15] = {
    {
        {0, 104, 130, 156, 182, 208, 261, 313, 365, 417, 522, 626, 731, 835, 1044},
        {0, 96, 120, 144, 168, 192, 240, 288, 336, 384, 480, 576, 672, 768, 960},
        {0, 144, 180, 216, 252, 288, 360, 432, 504, 576, 720, 864, 1008, 1152, 1440}
    },
    {
        {0, 26, 52, 78, 104, 130, 156, 182, 208, 261, 313, 365, 417, 470, 522},
        {0, 24, 48, 72, 96, 120, 144, 168, 192, 240, 288, 336, 384, 432, 480},
        {0, 36, 72, 108, 144, 180, 216, 252, 288, 360, 432, 504, 576, 648, 720}
    },
    {
        {0, 52, 104, 156, 208, 261, 313, 365, 417, 522, 626, 731, 835, 940, 1044},
        {0, 48, 96, 144, 192, 240, 288, 336, 384, 480, 576, 672, 768, 864, 960},
        {0, 72, 144, 216, 288, 360, 432, 504, 576, 720, 864, 1008, 1152, 1296, 1440}
    }
};

/*
 * If the queue starts with a Layer III Xing / Info (LAME) or VBRI header
 * frame, move mq_Head past it. That frame carries seek and gapless data
 * but no audio, and minimp3 and ffmpeg skip it. Fed to mpega.library as
 * the first frame of a stream it left the whole stream about 2-5x too
 * quiet (peaks ~6000-14000 instead of ~32000 on testfiles/guile.mp3),
 * while streams started after a seek, which never see it, were right.
 * Returns 1 if a frame was skipped.
 */
static int
MpaSkipInfoFrame(struct FFMpaQueue *q)
{
    const UBYTE *h;
    ULONG avail;
    ULONG fs;
    ULONG off;
    UWORD ver;
    UWORD sr;
    UWORD br;

    avail = q->mq_Used - q->mq_Head;
    if (avail < 4 + 36 + 4) {
        return 0;
    }
    h = q->mq_Data + q->mq_Head;
    /* Sync, Layer III ((h[1] & 6) == 2). */
    if (h[0] != 0xFF || (h[1] & 0xE0) != 0xE0 || (h[1] & 0x06) != 0x02) {
        return 0;
    }
    switch (h[1] & 0x18) {
    case 0x18: ver = 0; break;          /* MPEG-1 */
    case 0x10: ver = 1; break;          /* MPEG-2 */
    case 0x00: ver = 2; break;          /* MPEG-2.5 */
    default: return 0;
    }
    br = (UWORD)(h[2] >> 4);
    sr = (UWORD)((h[2] >> 2) & 3);
    if (br == 0 || br == 15 || sr == 3) {
        return 0;
    }
    fs = (ULONG)MpaL3FrameBytes[ver][sr][br] + ((h[2] >> 1) & 1);
    /* Xing/Info sits right after the side info (and the CRC, if any). */
    if (ver == 0) {
        off = ((h[3] & 0xC0) == 0xC0) ? 17 : 32;
    } else {
        off = ((h[3] & 0xC0) == 0xC0) ? 9 : 17;
    }
    off += 4;
    if ((h[1] & 1) == 0) {
        off += 2;
    }
    if (fs > avail || off + 4 > fs) {
        return 0;
    }
    if ((h[off] == 'X' && h[off + 1] == 'i' && h[off + 2] == 'n' &&
         h[off + 3] == 'g') ||
        (h[off] == 'I' && h[off + 1] == 'n' && h[off + 2] == 'f' &&
         h[off + 3] == 'o') ||
        (36 + 4 <= fs && h[36] == 'V' && h[37] == 'B' && h[38] == 'R' &&
         h[39] == 'I')) {
        q->mq_Head += fs;
        return 1;
    }
    return 0;
}

struct ffmpa_s {
    struct FFHost      *md_Host;
    struct FFMpaQueue  *md_Queue;
    MPEGA_STREAM       *md_Stream;
    struct Hook         md_Hook;
    ULONG               md_OutRate;
    WORD                md_FreqDiv;
    WORD                md_Pad;
    WORD                md_PcmLeft[MPEGA_PCM_SIZE];
    WORD                md_PcmRight[MPEGA_PCM_SIZE];
};

static ULONG __ASM__ MpaBsHookFunc(
    __REG__(a0, struct Hook *hook),
    __REG__(a2, APTR handle),
    __REG__(a1, MPEGA_ACCESS *access));

static ULONG __ASM__
MpaBsHookFunc(
    __REG__(a0, struct Hook *hook),
    __REG__(a2, APTR handle),
    __REG__(a1, MPEGA_ACCESS *access))
{
    ffmpa_t *md;
    struct FFMpaQueue *q;
    ULONG avail;
    ULONG size;

    md = (ffmpa_t *)handle;
    if (access == NULL) {
        return 0;
    }

    switch (access->func) {
    case MPEGA_BSFUNC_OPEN:
        /* The hook's h_Data carries md; mpega hands it back as handle. */
        md = (ffmpa_t *)hook->h_Data;
        access->data.open.stream_size = 0;   /* live stream: unknown */
        return (ULONG)md;

    case MPEGA_BSFUNC_CLOSE:
        return 0;

    case MPEGA_BSFUNC_READ:
        if (md == NULL || md->md_Queue == NULL ||
            access->data.read.buffer == NULL ||
            access->data.read.num_bytes <= 0) {
            return 0;
        }
        q = md->md_Queue;
        avail = q->mq_Used - q->mq_Head;
        size = (ULONG)access->data.read.num_bytes;
        if (size > avail) {
            size = avail;
        }
        if (size > 0) {
            CopyMem(q->mq_Data + q->mq_Head, access->data.read.buffer, size);
            q->mq_Head += size;
        }
        return size;

    case MPEGA_BSFUNC_SEEK:
        /*
         * mpega probes the first frames in MPEGA_open and then seeks
         * back; the hook must return 0 on success or the open fails.
         * Seeks are honoured within the bytes still queued.
         */
        if (md == NULL || md->md_Queue == NULL) {
            return 1;
        }
        q = md->md_Queue;
        size = (ULONG)access->data.seek.abs_byte_seek_pos;
        if (access->data.seek.abs_byte_seek_pos < 0 ||
            size < q->mq_Base || size > q->mq_Base + q->mq_Used) {
            return 1;
        }
        q->mq_Head = size - q->mq_Base;
        return 0;

    default:
        break;
    }
    return 0;
}

ffmpa_t *
ffmpa_open(struct FFHost *host)
{
    ffmpa_t *md;

    if (host == NULL) {
        return NULL;
    }
    if (MpaDecLibRefCount == 0) {
        MPEGABase = (struct Library *)host->fh_OpenLibrary(
            (CONST_STRPTR)"mpega.library", 2);
        if (MPEGABase == NULL) {
            return NULL;
        }
    }
    md = (ffmpa_t *)host->fh_Alloc(sizeof(ffmpa_t), MEMF_CLEAR | MEMF_ANY);
    if (md == NULL) {
        if (MpaDecLibRefCount == 0 && MPEGABase != NULL) {
            host->fh_CloseLibrary((APTR)MPEGABase);
            MPEGABase = NULL;
        }
        return NULL;
    }
    md->md_Host = host;
    md->md_FreqDiv = 1;
    MpaDecLibRefCount++;
    return md;
}

LONG
ffmpa_start(ffmpa_t *md, struct FFMpaQueue *q, UWORD freqdiv,
    struct FFMpaStream *st)
{
    MPEGA_CTRL ctrl;

    st->ms_Rate = 0;
    st->ms_OutRate = 0;
    st->ms_Layer = 0;
    st->ms_Bitrate = 0;
    st->ms_DecRate = 0;
    st->ms_DecChannels = 0;
    if (md == NULL || q == NULL) {
        return -1;
    }
    ffmpa_stop(md);
    md->md_Queue = q;
    md->md_FreqDiv = (WORD)((freqdiv == 4 || freqdiv == 2) ? freqdiv : 1);

    md->md_Hook.h_Entry = (ULONG (*)())MpaBsHookFunc;
    md->md_Hook.h_SubEntry = NULL;
    md->md_Hook.h_Data = (APTR)md;

    ctrl.bs_access = &md->md_Hook;
    ctrl.layer_1_2.mono.freq_div = md->md_FreqDiv;
    ctrl.layer_1_2.mono.quality = MPEGA_QUALITY_HIGH;
    ctrl.layer_1_2.mono.freq_max = MPA_DEC_FREQ_TOP;
    ctrl.layer_1_2.stereo.freq_div = md->md_FreqDiv;
    ctrl.layer_1_2.stereo.quality = MPEGA_QUALITY_HIGH;
    ctrl.layer_1_2.stereo.freq_max = MPA_DEC_FREQ_TOP;
    ctrl.layer_1_2.force_mono = 0;
    ctrl.layer_3.mono.freq_div = md->md_FreqDiv;
    ctrl.layer_3.mono.quality = MPEGA_QUALITY_HIGH;
    ctrl.layer_3.mono.freq_max = MPA_DEC_FREQ_TOP;
    ctrl.layer_3.stereo.freq_div = md->md_FreqDiv;
    ctrl.layer_3.stereo.quality = MPEGA_QUALITY_HIGH;
    ctrl.layer_3.stereo.freq_max = MPA_DEC_FREQ_TOP;
    ctrl.layer_3.force_mono = 0;
    ctrl.check_mpeg = 0;
    ctrl.stream_buffer_size = 0;

    if (MpaSkipInfoFrame(q)) {
        FFPLogDebug(md->md_Host, "skipped Xing/Info header frame");
    }
    md->md_Stream = MPEGA_open((char *)"FastForward", &ctrl);
    if (md->md_Stream == NULL) {
        return -1;
    }
    /* The stream header is authoritative for the input rate. */
    if (md->md_Stream->frequency > 0) {
        /* md_FreqDiv is 1, 2 or 4: shift, so no UtilityBase divide. */
        md->md_OutRate = (ULONG)md->md_Stream->frequency >>
            ((md->md_FreqDiv == 4) ? 2 : (md->md_FreqDiv == 2) ? 1 : 0);
    } else {
        md->md_OutRate = (ULONG)md->md_Stream->dec_frequency;
    }
    st->ms_Rate = (md->md_Stream->frequency > 0) ?
        (ULONG)md->md_Stream->frequency : 0;
    st->ms_OutRate = md->md_OutRate;
    st->ms_Layer = (ULONG)md->md_Stream->layer;
    st->ms_Bitrate = (ULONG)md->md_Stream->bitrate;
    st->ms_DecRate = (ULONG)md->md_Stream->dec_frequency;
    st->ms_DecChannels = (ULONG)md->md_Stream->dec_channels;
    return 0;
}

LONG
ffmpa_decode(ffmpa_t *md, struct FFMpaQueue *q, UBYTE eof, UBYTE *out,
    ULONG outcap, struct FFMpaFrame *fr)
{
    LONG samples;
    WORD *pcm[2];
    ULONG i;
    ULONG used;
    WORD left;
    WORD right;
    UBYTE stereo;

    (void)q;
    (void)eof;
    fr->mf_Bytes = 0;
    fr->mf_Channels = 0;
    fr->mf_OutRate = 0;
    fr->mf_Error = 0;
    if (md == NULL || md->md_Stream == NULL) {
        return FFMPA_ERROR;
    }
    pcm[0] = md->md_PcmLeft;
    pcm[1] = md->md_PcmRight;
    samples = MPEGA_decode_frame(md->md_Stream, pcm);
    if (samples == MPEGA_ERR_EOF) {
        return FFMPA_EOF;
    }
    if (samples < 0) {
        /* Bad frame: mpega resyncs on the next call. */
        fr->mf_Error = samples;
        return FFMPA_ERROR;
    }
    if (samples == 0) {
        return FFMPA_NEEDDATA;
    }
    if ((ULONG)samples > MPEGA_PCM_SIZE) {
        samples = MPEGA_PCM_SIZE;
    }
    if (out == NULL || (ULONG)samples * 4UL > outcap) {
        fr->mf_Error = MPEGA_ERR_BADVALUE;
        return FFMPA_ERROR;
    }
    fr->mf_OutRate = md->md_OutRate;
    if (md->md_Stream->dec_channels > 0) {
        fr->mf_Channels = (ULONG)md->md_Stream->dec_channels;
    }
    stereo = (UBYTE)(md->md_Stream->dec_channels >= 2);
    used = 0;
    for (i = 0; i < (ULONG)samples; i++) {
        left = md->md_PcmLeft[i];
        right = stereo ? md->md_PcmRight[i] : left;
        out[used + 0] = (UBYTE)((left >> 8) & 0xFF);
        out[used + 1] = (UBYTE)(left & 0xFF);
        out[used + 2] = (UBYTE)((right >> 8) & 0xFF);
        out[used + 3] = (UBYTE)(right & 0xFF);
        used += 4;
    }
    fr->mf_Bytes = used;
    return FFMPA_OK;
}

void
ffmpa_stop(ffmpa_t *md)
{
    if (md == NULL) {
        return;
    }
    if (md->md_Stream != NULL) {
        MPEGA_close(md->md_Stream);
        md->md_Stream = NULL;
    }
    md->md_Queue = NULL;
}

void
ffmpa_close(ffmpa_t *md)
{
    struct FFHost *host;

    if (md == NULL) {
        return;
    }
    host = md->md_Host;
    ffmpa_stop(md);
    host->fh_Free(md, sizeof(ffmpa_t));
    if (MpaDecLibRefCount > 0) {
        MpaDecLibRefCount--;
        if (MpaDecLibRefCount == 0 && MPEGABase != NULL) {
            host->fh_CloseLibrary((APTR)MPEGABase);
            MPEGABase = NULL;
        }
    }
}
