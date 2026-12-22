/*
 * SPDX-License-Identifier: BSD-2-Clause
 * SPDX-FileCopyrightText: Copyright 2026 amigazen project
 *
 * flac_demux.c - native FLAC stream framer (no libFLAC dependency)
 */

#include <exec/types.h>
#include <exec/memory.h>
#include <proto/exec.h>
#include <proto/dos.h>
#include <proto/utility.h>
#include <utility/tagitem.h>

#include <libraries/ffplugin.h>
#include <libraries/fastforward.h>
#include <fastforward/ff_string.h>
#define FF_LOG_COMPONENT "flac.demux"
#include <fastforward/ff_log.h>
#include "ff_tags.h"

#define FLAC_MIME      "audio/flac"
#define FLAC_FOURCC    0x666C6163UL  /* 'flac' */

/* One SEEKTABLE point (sample / byte offsets truncated to 32 bits). */
struct FlacSeekPoint {
    ULONG sample;
    ULONG offset;     /* relative to the first frame */
};

#define FLAC_IBUF_MIN   65536UL
#define FLAC_SCAN_LEN   16384UL   /* bytes probed per bisection step */

struct FlacDemuxPriv {
    BPTR   file;
    STRPTR path;
    UBYTE  configured;
    UBYTE  eof;
    UBYTE  file_eof;          /* Read() returned short: no more input  */
    UBYTE  pad;
    ULONG  sample_rate;
    UWORD  channels;
    UWORD  bits;
    UWORD  min_block;         /* STREAMINFO block sizes                */
    UWORD  max_block;
    ULONG  total_hi;          /* STREAMINFO total samples (36 bits)    */
    ULONG  total_lo;
    ULONG  audio_offset;      /* first frame header                    */
    ULONG  file_size;
    struct FlacSeekPoint *seek;
    ULONG  seek_count;
    ULONG  seek_alloc;
    /*
     * Frame framer: FLAC frames carry no length, so a frame runs from
     * one valid header to the next. ibuf holds file bytes from the
     * current frame start; ilen bytes valid.
     */
    UBYTE *ibuf;
    ULONG  ibuf_size;
    ULONG  ilen;
    struct FFTags tags;       /* VORBIS_COMMENT metadata           */
    struct FFTagPic pic;      /* PICTURE block cover art           */
};

struct DosLibrary *DOSBase = NULL;

/*
 * FlacConfigure() calls GetTagData() (utility.library); lazy-open
 * utility.library on the first instance.
 */
struct Library *UtilityBase = NULL;
static UWORD FlacUtilityRefCount = 0;

static CONST_STRPTR FlacTypes[] = { FLAC_MIME, NULL };
const UBYTE version[] = "$VER: flac.demux 0.1 (FastForward)";

static LONG FF_PLUGIN_ENTRY FlacProbe(struct FFHost *host, struct FFProbe *probe);
static struct FFInstance *FF_PLUGIN_ENTRY FlacOpen(struct FFHost *host);
static LONG FF_PLUGIN_ENTRY FlacConfigure(struct FFInstance *inst, struct TagItem *tags);
static LONG FF_PLUGIN_ENTRY FlacPush(struct FFInstance *inst, struct FFBuffer *buf);
static LONG FF_PLUGIN_ENTRY FlacPull(struct FFInstance *inst, struct FFBuffer *buf);
static void FF_PLUGIN_ENTRY FlacClose(struct FFInstance *inst);
static LONG FF_PLUGIN_ENTRY FlacSeek(struct FFInstance *inst,
    const struct FFTime *time, ULONG flags);
static LONG FF_PLUGIN_ENTRY FlacQueryDuration(struct FFInstance *inst,
    struct FFTime *out);
static LONG FF_PLUGIN_ENTRY FlacQueryFormat(struct FFInstance *inst,
    struct TagItem *tags);

struct FFPlugin FlacDemuxPlugin = {
    FF_PLUGIN_HEADER("org.amigazen.flac.demux", FFK_DEMUX,
                     FFC_AUDIO | FFC_REENTRANT | FFC_SEEK, 0, 1),
    "FLAC native stream demuxer",
    FlacTypes,
    FlacProbe, FlacOpen, FlacConfigure,
    FlacPush, FlacPull, FlacClose,
    NULL, FlacSeek, FlacQueryFormat, FlacQueryDuration
};

static ULONG
FlacBE32(const UBYTE *p)
{
    return ((ULONG)p[0] << 24) | ((ULONG)p[1] << 16) |
           ((ULONG)p[2] << 8) | (ULONG)p[3];
}

static ULONG
FlacBE24(const UBYTE *p)
{
    return ((ULONG)p[0] << 16) | ((ULONG)p[1] << 8) | (ULONG)p[2];
}

/* CRC-8, poly 0x07, as used by FLAC frame headers. */
static UBYTE
FlacCrc8(const UBYTE *p, ULONG n)
{
    UBYTE crc;
    ULONG i;
    UWORD b;

    crc = 0;
    for (i = 0; i < n; i++) {
        crc ^= p[i];
        for (b = 0; b < 8; b++) {
            crc = (UBYTE)((crc & 0x80) ? ((crc << 1) ^ 0x07) : (crc << 1));
        }
    }
    return crc;
}

/*
 * Validate a frame header at p (avail bytes) and decode where the frame
 * starts in the stream: *out = first sample number (as an FFTime used
 * as a plain 64-bit count). Fixed-blocksize streams code a frame number,
 * variable ones a sample number. Returns header length, 0 if not a valid
 * header (or not enough bytes to tell).
 */
static ULONG
FlacParseFrameHeader(struct FlacDemuxPriv *priv, const UBYTE *p,
    ULONG avail, struct FFHost *host, struct FFTime *out)
{
    ULONG len;
    ULONG hi;
    ULONG lo;
    ULONG extra;
    ULONG bs;
    UWORD bscode;
    UWORD rcode;
    UBYTE c;

    if (avail < 6 || p[0] != 0xFF || (p[1] & 0xFE) != 0xF8) {
        return 0;
    }
    bscode = (UWORD)(p[2] >> 4);
    rcode = (UWORD)(p[2] & 0x0F);
    if (bscode == 0 || rcode == 0x0F || (p[3] >> 4) >= 11 ||
        ((p[3] >> 1) & 7) == 3 || ((p[3] >> 1) & 7) == 7 || (p[3] & 1)) {
        return 0;
    }
    /* UTF-8 style coded number, up to 7 bytes / 36 bits. */
    c = p[4];
    if ((c & 0x80) == 0) {
        lo = c; extra = 0;
    } else if ((c & 0xE0) == 0xC0) {
        lo = c & 0x1F; extra = 1;
    } else if ((c & 0xF0) == 0xE0) {
        lo = c & 0x0F; extra = 2;
    } else if ((c & 0xF8) == 0xF0) {
        lo = c & 0x07; extra = 3;
    } else if ((c & 0xFC) == 0xF8) {
        lo = c & 0x03; extra = 4;
    } else if ((c & 0xFE) == 0xFC) {
        lo = c & 0x01; extra = 5;
    } else if (c == 0xFE) {
        lo = 0; extra = 6;
    } else {
        return 0;
    }
    hi = 0;
    len = 5;
    while (extra > 0) {
        if (len >= avail || (p[len] & 0xC0) != 0x80) {
            return 0;
        }
        hi = (hi << 6) | (lo >> 26);
        lo = (lo << 6) | (ULONG)(p[len] & 0x3F);
        len++;
        extra--;
    }
    bs = 0;
    if (bscode == 6) {
        if (len >= avail) return 0;
        bs = (ULONG)p[len] + 1UL;
        len++;
    } else if (bscode == 7) {
        if (len + 1 >= avail) return 0;
        bs = (((ULONG)p[len] << 8) | (ULONG)p[len + 1]) + 1UL;
        len += 2;
    } else if (bscode == 1) {
        bs = 192;
    } else if (bscode <= 5) {
        bs = 576UL << (bscode - 2);
    } else {
        bs = 256UL << (bscode - 8);
    }
    if (rcode == 12) {
        len += 1;
    } else if (rcode == 13 || rcode == 14) {
        len += 2;
    }
    if (len >= avail || FlacCrc8(p, len) != p[len]) {
        return 0;
    }
    len++;

    out->ft_Hi = (LONG)hi;
    out->ft_Lo = lo;
    if ((p[1] & 1) == 0) {
        /* Fixed blocksize: number is a frame index; every frame but the
         * last has STREAMINFO's block size. */
        if (priv->max_block != 0 && priv->min_block == priv->max_block) {
            bs = priv->max_block;
        }
        host->fh_MulDivTime(out, out, bs, 1UL);
    }
    return len;
}

/* Fill ibuf to capacity from the file; sets file_eof on short read. */
static void
FlacFill(struct FlacDemuxPriv *priv)
{
    LONG n;

    if (priv->file_eof || priv->ilen >= priv->ibuf_size) {
        return;
    }
    n = Read(priv->file, priv->ibuf + priv->ilen,
        (LONG)(priv->ibuf_size - priv->ilen));
    if (n <= 0) {
        priv->file_eof = 1;
        return;
    }
    priv->ilen += (ULONG)n;
    if (priv->ilen < priv->ibuf_size) {
        priv->file_eof = 1;   /* short read only means EOF on a file */
    }
}

/* Drop the first n bytes of ibuf. */
static void
FlacConsume(struct FlacDemuxPriv *priv, ULONG n)
{
    if (n >= priv->ilen) {
        priv->ilen = 0;
        return;
    }
    FFCopyBytes(priv->ibuf + n, priv->ibuf, priv->ilen - n);
    priv->ilen -= n;
}

/* Restart the framer at an absolute file offset. */
static void
FlacRestartAt(struct FlacDemuxPriv *priv, ULONG pos)
{
    Seek(priv->file, (LONG)pos, OFFSET_BEGINNING);
    priv->ilen = 0;
    priv->file_eof = 0;
    priv->eof = 0;
}

/*
 * Find the first valid frame header at or after file offset pos.
 * Returns its offset and first sample, or -1 if none within
 * FLAC_SCAN_LEN. Uses ibuf as scratch (caller restarts afterwards).
 */
static LONG
FlacProbeFrame(struct FlacDemuxPriv *priv, struct FFHost *host, ULONG pos,
    ULONG *framepos, struct FFTime *sample)
{
    ULONG i;
    ULONG n;
    LONG got;

    /* Small read: bisection only needs the next header after pos. */
    FlacRestartAt(priv, pos);
    n = FLAC_SCAN_LEN + 32UL;
    if (n > priv->ibuf_size) {
        n = priv->ibuf_size;
    }
    got = Read(priv->file, priv->ibuf, (LONG)n);
    priv->ilen = (got > 0) ? (ULONG)got : 0UL;
    n = priv->ilen;
    if (n > FLAC_SCAN_LEN) {
        n = FLAC_SCAN_LEN;
    }
    for (i = 0; i + 1 < n; i++) {
        if (priv->ibuf[i] == 0xFF &&
            FlacParseFrameHeader(priv, priv->ibuf + i, priv->ilen - i,
                host, sample) != 0) {
            *framepos = pos + i;
            return 0;
        }
    }
    return -1;
}

static LONG FF_PLUGIN_ENTRY
FlacQueryDuration(struct FFInstance *inst, struct FFTime *out)
{
    struct FlacDemuxPriv *priv;
    struct FFTime t;

    if (inst == NULL || inst->fi_Private == NULL || out == NULL) {
        return -1;
    }
    priv = (struct FlacDemuxPriv *)inst->fi_Private;
    if (!priv->configured || priv->sample_rate == 0 ||
        (priv->total_hi == 0 && priv->total_lo == 0)) {
        return -1;   /* STREAMINFO total 0 = unknown */
    }
    t.ft_Hi = (LONG)priv->total_hi;
    t.ft_Lo = priv->total_lo;
    inst->fi_Host->fh_MulDivTime(out, &t, FF_USEC_PER_SEC,
        priv->sample_rate);
    return 0;
}

/*
 * Reads the file itself, so the seek is done here (no
 * FFSEEK_RC_SOURCE). With a SEEKTABLE, jump to the last point at or
 * before the target. Otherwise bisect on byte offset, probing the
 * frame header found after each midpoint, until the window is small;
 * land on the frame at or before the target. Timestamps come from
 * the frame headers, so they stay absolute after the jump.
 */
static LONG FF_PLUGIN_ENTRY
FlacSeek(struct FFInstance *inst, const struct FFTime *time, ULONG flags)
{
    struct FlacDemuxPriv *priv;
    struct FFHost *host;
    struct FFTime target;
    struct FFTime s;
    ULONG lo;
    ULONG hi;
    ULONG mid;
    ULONG fpos;
    ULONG best;
    ULONG i;
    UWORD iter;

    (void)flags;
    if (inst == NULL || inst->fi_Private == NULL || time == NULL) {
        return -1;
    }
    priv = (struct FlacDemuxPriv *)inst->fi_Private;
    host = inst->fi_Host;
    if (!priv->configured || priv->file == 0 || priv->ibuf == NULL) {
        return -1;
    }
    if (FFTIME_IS_ZERO(time) || FFTIME_IS_NEG(time)) {
        FlacRestartAt(priv, priv->audio_offset);
        return 0;
    }
    if (priv->sample_rate == 0) {
        return -1;
    }
    host->fh_MulDivTime(&target, time, priv->sample_rate, FF_USEC_PER_SEC);

    best = priv->audio_offset;
    if (priv->seek_count != 0) {
        for (i = 0; i < priv->seek_count; i++) {
            s.ft_Hi = 0;
            s.ft_Lo = priv->seek[i].sample;
            if (FFTIME_CMP(&s, &target) > 0) {
                break;
            }
            best = priv->audio_offset + priv->seek[i].offset;
        }
    } else if (priv->file_size > priv->audio_offset) {
        lo = priv->audio_offset;
        hi = priv->file_size;
        for (iter = 0; iter < 32 && hi - lo > FLAC_SCAN_LEN; iter++) {
            mid = lo + ((hi - lo) >> 1);
            if (FlacProbeFrame(priv, host, mid, &fpos, &s) != 0) {
                hi = mid;
                continue;
            }
            if (FFTIME_CMP(&s, &target) <= 0) {
                lo = fpos;
                best = fpos;
            } else {
                hi = mid;
            }
        }
        /* walk forward from lo to the last frame at/before the target */
        while (FlacProbeFrame(priv, host, best + 1UL, &fpos, &s) == 0 &&
               FFTIME_CMP(&s, &target) <= 0) {
            best = fpos;
        }
    }
    FlacRestartAt(priv, best);
    return 0;
}

static LONG FF_PLUGIN_ENTRY
FlacProbe(struct FFHost *host, struct FFProbe *probe)
{
    const UBYTE *p;
    (void)host;
    if (probe == NULL || probe->fp_Header == NULL || probe->fp_HeaderLen < 4) {
        return 0;
    }
    p = (const UBYTE *)probe->fp_Header;
    if (p[0] == 'f' && p[1] == 'L' && p[2] == 'a' && p[3] == 'C') {
        probe->fp_Mime = (STRPTR)FLAC_MIME;
        return 88;
    }
    return 0;
}

static struct FFInstance *FF_PLUGIN_ENTRY
FlacOpen(struct FFHost *host)
{
    struct FFInstance *in;
    struct FlacDemuxPriv *priv;

    if (host == NULL) {
        return NULL;
    }
    if (DOSBase == NULL) {
        DOSBase = (struct DosLibrary *)host->fh_DOSBase;
    }
    if (FlacUtilityRefCount == 0) {
        UtilityBase = (struct Library *)host->fh_OpenLibrary(
            (CONST_STRPTR)"utility.library", 37);
        if (UtilityBase == NULL) {
            return NULL;
        }
    }
    in = (struct FFInstance *)host->fh_Alloc(sizeof(struct FFInstance),
        MEMF_CLEAR | MEMF_ANY);
    if (in == NULL) {
        if (FlacUtilityRefCount == 0 && UtilityBase != NULL) {
            host->fh_CloseLibrary((APTR)UtilityBase);
            UtilityBase = NULL;
        }
        return NULL;
    }
    priv = (struct FlacDemuxPriv *)host->fh_Alloc(sizeof(struct FlacDemuxPriv),
        MEMF_CLEAR | MEMF_ANY);
    if (priv == NULL) {
        host->fh_Free(in, sizeof(struct FFInstance));
        if (FlacUtilityRefCount == 0 && UtilityBase != NULL) {
            host->fh_CloseLibrary((APTR)UtilityBase);
            UtilityBase = NULL;
        }
        return NULL;
    }
    in->fi_Plugin = &FlacDemuxPlugin;
    in->fi_Host = host;
    in->fi_Private = priv;
    FlacUtilityRefCount++;
    return in;
}

/* VORBIS_COMMENT block (file positioned at its body) -> priv->tags. */
static void
FlacReadComments(struct FlacDemuxPriv *priv, struct FFHost *host, BPTR fh,
    ULONG blen)
{
    UBYTE *b;

    if (blen > 65536UL) {
        blen = 65536UL;
    }
    b = (UBYTE *)host->fh_Alloc(blen, MEMF_ANY);
    if (b == NULL) {
        return;
    }
    if (Read(fh, b, (LONG)blen) == (LONG)blen) {
        FFTagVorbis(&priv->tags, b, blen);
    }
    host->fh_Free(b, blen);
}

/* FFMETA_* container metadata from the VORBIS_COMMENT block. */
static LONG FF_PLUGIN_ENTRY
FlacQueryFormat(struct FFInstance *inst, struct TagItem *tags)
{
    struct TagItem *iter;
    struct TagItem *t;

    if (inst == NULL || inst->fi_Private == NULL) {
        return -1;
    }
    iter = tags;
    while ((t = NextTagItem(&iter)) != NULL) {
        if (!FFTagPicQuery(&((struct FlacDemuxPriv *)inst->fi_Private)->pic,
                t)) {
            FFTagQuery(&((struct FlacDemuxPriv *)inst->fi_Private)->tags, t);
        }
    }
    return 0;
}

static LONG FF_PLUGIN_ENTRY
FlacConfigure(struct FFInstance *inst, struct TagItem *tags)
{
    struct FlacDemuxPriv *priv;
    STRPTR path;
    BPTR fh;
    UBYTE hdr[42];
    LONG n;
    ULONG *outfourcc;
    struct FFCodecSetup *outsetup;
    UBYTE mh[4];
    UBYTE pt[18];
    ULONG pos;
    ULONG blen;
    ULONG npts;
    ULONG i;
    ULONG maxframe;

    if (inst == NULL || inst->fi_Private == NULL) {
        return -1;
    }
    priv = (struct FlacDemuxPriv *)inst->fi_Private;
    path = (STRPTR)GetTagData(FFT_Path, 0UL, tags);
    if (path == NULL) {
        return -1;
    }
    if (priv->path != NULL) {
        FreeMem(priv->path, FFStrLen(priv->path) + 1);
    }
    priv->path = (STRPTR)AllocMem(FFStrLen(path) + 1, MEMF_ANY);
    if (priv->path == NULL) {
        return -1;
    }
    FFStrCopy(priv->path, path);
    if (priv->file != 0) {
        Close(priv->file);
    }
    fh = Open(path, MODE_OLDFILE);
    if (fh == 0) {
        return -1;
    }
    priv->file = fh;
    n = Read(fh, hdr, 42);
    if (n < 42 || hdr[0] != 'f') {
        return -1;
    }
    priv->sample_rate = ((ULONG)hdr[18] << 12) | ((ULONG)hdr[19] << 4) |
        ((ULONG)hdr[20] >> 4);
    priv->channels = (UWORD)(((hdr[20] >> 1) & 0x07) + 1);
    priv->bits = (UWORD)(((hdr[20] & 1) << 4) | ((hdr[21] >> 4) & 0x0F) + 1);
    priv->min_block = (UWORD)(((UWORD)hdr[8] << 8) | hdr[9]);
    priv->max_block = (UWORD)(((UWORD)hdr[10] << 8) | hdr[11]);
    priv->total_hi = (ULONG)(hdr[21] & 0x0F);
    priv->total_lo = FlacBE32(hdr + 22);
    maxframe = FlacBE24(hdr + 15);

    /*
     * Walk the metadata blocks for the first frame offset and an
     * optional SEEKTABLE (type 3, 18-byte points; placeholder points
     * have sample number all ones and are skipped).
     */
    pos = 4;
    while (1) {
        Seek(fh, (LONG)pos, OFFSET_BEGINNING);
        if (Read(fh, mh, 4) != 4) {
            return -1;
        }
        blen = FlacBE24(mh + 1);
        if ((mh[0] & 0x7F) == 3 && priv->seek == NULL && blen >= 18) {
            npts = blen / 18UL;
            priv->seek = (struct FlacSeekPoint *)inst->fi_Host->fh_Alloc(
                npts * sizeof(struct FlacSeekPoint), MEMF_ANY);
            if (priv->seek != NULL) {
                priv->seek_alloc = npts;
                for (i = 0; i < npts; i++) {
                    if (Read(fh, pt, 18) != 18) {
                        break;
                    }
                    /* skip placeholders and points beyond 32 bits */
                    if (FlacBE32(pt) != 0 || FlacBE32(pt + 8) != 0) {
                        continue;
                    }
                    priv->seek[priv->seek_count].sample = FlacBE32(pt + 4);
                    priv->seek[priv->seek_count].offset = FlacBE32(pt + 12);
                    priv->seek_count++;
                }
            }
        }
        if ((mh[0] & 0x7F) == 4 && blen >= 8) {
            FlacReadComments(priv, inst->fi_Host, fh, blen);
        }
        if ((mh[0] & 0x7F) == 6) {
            FFTagFlacPicFile(inst->fi_Host, &priv->pic, fh, blen);
        }
        pos += 4UL + blen;
        if (mh[0] & 0x80) {
            break;
        }
    }
    priv->audio_offset = pos;
    if (priv->pic.tp_Buf != NULL) {
        FFPLogDebug(inst->fi_Host, "cover art: %s %lu bytes type %lu",
            (ULONG)(priv->pic.tp_Pic.fp_Mime != NULL ?
                priv->pic.tp_Pic.fp_Mime : (STRPTR)"?"),
            priv->pic.tp_Pic.fp_Size, priv->pic.tp_Pic.fp_Type);
    }
    Seek(fh, 0, OFFSET_END);
    n = Seek(fh, 0, OFFSET_BEGINNING);
    priv->file_size = (n > 0) ? (ULONG)n : 0UL;

    /* Framer buffer must hold two whole frames' worth to find the next
     * header; STREAMINFO's max frame size bounds it when known. */
    if (priv->ibuf == NULL) {
        priv->ibuf_size = FLAC_IBUF_MIN;
        if (maxframe != 0 && maxframe * 2UL + 64UL > priv->ibuf_size) {
            priv->ibuf_size = maxframe * 2UL + 64UL;
        }
        priv->ibuf = (UBYTE *)inst->fi_Host->fh_Alloc(priv->ibuf_size,
            MEMF_ANY);
        if (priv->ibuf == NULL) {
            return -1;
        }
    }
    priv->configured = 1;
    FlacRestartAt(priv, priv->audio_offset);

    outfourcc = (ULONG *)GetTagData(FFT_TrackCodecFourCC, 0UL, tags);
    if (outfourcc != NULL) {
        *outfourcc = FLAC_FOURCC;
    }
    outsetup = (struct FFCodecSetup *)GetTagData(FFT_TrackCodecSetup,
        0UL, tags);
    if (outsetup != NULL) {
        outsetup->cs_CodecFourCC = 0;
        outsetup->cs_CodecTag = 0;
        outsetup->cs_BlockAlign = 0;
        outsetup->cs_ExtraData = NULL;
        outsetup->cs_ExtraDataLen = 0;
        outsetup->cs_Flags = 0;
        outsetup->cs_CodecFourCC = FLAC_FOURCC;
        outsetup->cs_CodecTag = FLAC_FOURCC;
    }
    return 0;
}

static LONG FF_PLUGIN_ENTRY
FlacPush(struct FFInstance *inst, struct FFBuffer *buf)
{
    (void)inst;
    (void)buf;
    return 0;
}

static LONG FF_PLUGIN_ENTRY
FlacPull(struct FFInstance *inst, struct FFBuffer *buf)
{
    struct FlacDemuxPriv *priv;
    struct FFHost *host;
    struct FFTime first;
    struct FFTime dummy;
    ULONG i;
    ULONG flen;

    if (inst == NULL || inst->fi_Private == NULL || buf == NULL) {
        return -1;
    }
    priv = (struct FlacDemuxPriv *)inst->fi_Private;
    host = inst->fi_Host;
    if (priv->configured == 0 || priv->eof != 0 || priv->ibuf == NULL) {
        buf->fb_Size = 0;
        buf->fb_Flags |= FFBF_EOF;
        return 0;
    }

    /*
     * Resync: drop bytes until ibuf starts with a valid frame header
     * (after a byte-ratio seek, or past garbage / ID3 at the end).
     */
    while (1) {
        FlacFill(priv);
        if (priv->ilen == 0) {
            priv->eof = 1;
            buf->fb_Size = 0;
            buf->fb_Flags |= FFBF_EOF;
            return 0;
        }
        if (FlacParseFrameHeader(priv, priv->ibuf, priv->ilen, host,
                &first) != 0) {
            break;
        }
        /* skip to the next 0xFF (always progresses: i >= 1) */
        for (i = 1; i < priv->ilen && priv->ibuf[i] != 0xFF; i++) {
        }
        FlacConsume(priv, i);
    }

    /* The frame ends where the next valid header starts (or at EOF). */
    flen = 0;
    for (i = 2; i + 1 < priv->ilen; i++) {
        if (priv->ibuf[i] == 0xFF && (priv->ibuf[i + 1] & 0xFE) == 0xF8 &&
            FlacParseFrameHeader(priv, priv->ibuf + i, priv->ilen - i,
                host, &dummy) != 0) {
            flen = i;
            break;
        }
    }
    if (flen == 0) {
        if (!priv->file_eof) {
            /* frame bigger than ibuf: cannot frame it */
            buf->fb_Flags |= FFBF_ERROR;
            return -1;
        }
        flen = priv->ilen;
    }

    if (buf->fb_Data == NULL || buf->fb_Size < flen) {
        buf->fb_Flags |= FFBF_ERROR;
        return -1;
    }
    FFCopyBytes(priv->ibuf, buf->fb_Data, flen);
    FlacConsume(priv, flen);

    buf->fb_Size = flen;
    buf->fb_Type = FFBT_PACKET;
    buf->fb_Flags = FFBF_KEYFRAME;
    /* Absolute media time from the header's sample / frame number. */
    host->fh_MulDivTime(&buf->fb_Timestamp, &first, FF_USEC_PER_SEC,
        priv->sample_rate != 0 ? priv->sample_rate : 44100UL);
    buf->fb_Audio.af_SampleRate = priv->sample_rate;
    buf->fb_Audio.af_Channels = priv->channels;
    buf->fb_Audio.af_Bits = priv->bits;
    buf->fb_Audio.af_Format = FFAF_S16BE;
    return 0;
}

static void FF_PLUGIN_ENTRY
FlacClose(struct FFInstance *inst)
{
    struct FFHost *host;
    struct FlacDemuxPriv *priv;

    if (inst == NULL) {
        return;
    }
    host = inst->fi_Host;
    priv = (struct FlacDemuxPriv *)inst->fi_Private;
    if (priv != NULL) {
        if (priv->file != 0) {
            Close(priv->file);
        }
        if (priv->path != NULL) {
            FreeMem(priv->path, FFStrLen(priv->path) + 1);
        }
        if (priv->seek != NULL) {
            host->fh_Free(priv->seek,
                priv->seek_alloc * sizeof(struct FlacSeekPoint));
        }
        if (priv->ibuf != NULL) {
            host->fh_Free(priv->ibuf, priv->ibuf_size);
        }
        FFTagPicFree(host, &priv->pic);
        host->fh_Free(priv, sizeof(struct FlacDemuxPriv));
    }
    host->fh_Free(inst, sizeof(struct FFInstance));

    if (FlacUtilityRefCount > 0) {
        FlacUtilityRefCount--;
        if (FlacUtilityRefCount == 0 && UtilityBase != NULL) {
            host->fh_CloseLibrary((APTR)UtilityBase);
            UtilityBase = NULL;
        }
    }
}
