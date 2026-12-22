/*
 * SPDX-License-Identifier: BSD-2-Clause
 * SPDX-FileCopyrightText: Copyright 2026 amigazen project
 *
 * asf_demux.c - Advanced Systems Format demuxer (.asf, .wma, .wmv)
 *
 * Clean-room parser from the public ASF specification (revision 01.20).
 *
 * Configure reads the Header Object: File Properties (packet size,
 * packet count, play duration, preroll), one Stream Properties object
 * per stream (audio: WAVEFORMATEX; video: BITMAPINFOHEADER), the audio
 * spread error-correction parameters, and the Content Description /
 * Extended Content Description metadata. The Data Object follows: fixed
 * size packets, each with optional error-correction data, the payload
 * parsing information and one or several payloads. Payloads are pieces
 * of media objects (frames), reassembled per stream across payloads and
 * packets; a replicated-data length of 1 marks a compressed payload
 * (several small whole objects with a presentation-time delta). Pull
 * returns one whole media object; fb_Stream is the stream's position in
 * the Stream Properties order.
 *
 * Codec ids: audio uses the 'WA' + WAVEFORMATEX tag convention of
 * avi.demux (WMA v1/v2 = 0x57410160 / 0x57410161, MP3 0x57410055, ...),
 * with the whole WAVEFORMATEX (18 bytes + cbSize extra) passed as
 * cs_ExtraData: wma.codec needs nAvgBytesPerSec and the extra flags.
 * Video uses the BITMAPINFOHEADER biCompression fourcc (MP4S, M4S2,
 * WMV3, ...), with any bytes after the 40-byte header as cs_ExtraData.
 *
 * Timestamps are the payload presentation times (ms) minus the preroll.
 * Seeking uses the Simple Index Object when the file has one (video),
 * else the packet number proportional to the time (packets are fixed
 * size, so packet n starts at data start + n * packet size).
 *
 * Offsets are 32-bit: files up to 4 GB. No 64-bit types (SAS/C).
 */

#include <exec/types.h>
#include <exec/memory.h>
#include <proto/exec.h>
#include <proto/dos.h>
#include <proto/utility.h>
#include <utility/tagitem.h>

#include <libraries/ffplugin.h>
#include <libraries/fastforward.h>

#define FF_USE_UTILITY
#include <fastforward/ff_string.h>
#define FF_LOG_COMPONENT "asf.demux"
#include <fastforward/ff_log.h>

#include "ff_tags.h"

#define ASF_MIME        "video/x-ms-asf"
#define ASF_MIME_WMV    "video/x-ms-wmv"
#define ASF_MIME_WMA    "audio/x-ms-wma"
#define ASF_PROBE_SCORE 92

#define ASF_MAX_STREAMS   8
#define ASF_RBUF_SIZE     32768UL
#define ASF_OBJ_MAX       (256UL * 1024UL)  /* header objects we load */
#define ASF_EXTRA_MAX     65536UL
#define ASF_MEDIA_MAX     (2UL * 1024UL * 1024UL)
#define ASF_PACKET_MAX    65536UL
#define ASF_MAX_INDEX     65536UL

#define ASF_KIND_AUDIO    1
#define ASF_KIND_VIDEO    2
#define ASF_NONE          0xFFFFFFFFUL

/* GUIDs as stored in the file (first three fields little-endian) */
static const UBYTE AsfGuidHeader[16] = {
    0x30, 0x26, 0xB2, 0x75, 0x8E, 0x66, 0xCF, 0x11,
    0xA6, 0xD9, 0x00, 0xAA, 0x00, 0x62, 0xCE, 0x6C };
static const UBYTE AsfGuidData[16] = {
    0x36, 0x26, 0xB2, 0x75, 0x8E, 0x66, 0xCF, 0x11,
    0xA6, 0xD9, 0x00, 0xAA, 0x00, 0x62, 0xCE, 0x6C };
static const UBYTE AsfGuidFileProps[16] = {
    0xA1, 0xDC, 0xAB, 0x8C, 0x47, 0xA9, 0xCF, 0x11,
    0x8E, 0xE4, 0x00, 0xC0, 0x0C, 0x20, 0x53, 0x65 };
static const UBYTE AsfGuidStreamProps[16] = {
    0x91, 0x07, 0xDC, 0xB7, 0xB7, 0xA9, 0xCF, 0x11,
    0x8E, 0xE6, 0x00, 0xC0, 0x0C, 0x20, 0x53, 0x65 };
static const UBYTE AsfGuidContentDesc[16] = {
    0x33, 0x26, 0xB2, 0x75, 0x8E, 0x66, 0xCF, 0x11,
    0xA6, 0xD9, 0x00, 0xAA, 0x00, 0x62, 0xCE, 0x6C };
static const UBYTE AsfGuidExtContentDesc[16] = {
    0x40, 0xA4, 0xD0, 0xD2, 0x07, 0xE3, 0xD2, 0x11,
    0x97, 0xF0, 0x00, 0xA0, 0xC9, 0x5E, 0xA8, 0x50 };
static const UBYTE AsfGuidSimpleIndex[16] = {
    0x90, 0x08, 0x00, 0x33, 0xB1, 0xE5, 0xCF, 0x11,
    0x89, 0xF4, 0x00, 0xA0, 0xC9, 0x03, 0x49, 0xCB };
static const UBYTE AsfGuidAudioMedia[16] = {
    0x40, 0x9E, 0x69, 0xF8, 0x4D, 0x5B, 0xCF, 0x11,
    0xA8, 0xFD, 0x00, 0x80, 0x5F, 0x5C, 0x44, 0x2B };
static const UBYTE AsfGuidVideoMedia[16] = {
    0xC0, 0xEF, 0x19, 0xBC, 0x4D, 0x5B, 0xCF, 0x11,
    0xA8, 0xFD, 0x00, 0x80, 0x5F, 0x5C, 0x44, 0x2B };
static const UBYTE AsfGuidAudioSpread[16] = {
    0x50, 0xCD, 0xC3, 0xBF, 0x8F, 0x61, 0xCF, 0x11,
    0x8B, 0xB2, 0x00, 0xAA, 0x00, 0xB4, 0xE2, 0x20 };

struct AsfStream {
    ULONG  number;          /* ASF stream number 1..127 */
    ULONG  kind;            /* ASF_KIND_* */
    ULONG  fourcc;
    UBYTE *extra;           /* audio: WAVEFORMATEX; video: BIH extra */
    ULONG  extra_len;
    ULONG  width;
    ULONG  height;
    ULONG  rate;
    UWORD  channels;
    UWORD  bits;
    UWORD  block_align;
    UWORD  ds_span;         /* audio spread descrambling, 1 = none */
    UWORD  ds_packet;
    UWORD  ds_chunk;
    /* media object being reassembled */
    UBYTE *obj;
    ULONG  obj_cap;
    ULONG  obj_size;
    ULONG  obj_got;
    ULONG  obj_num;
    ULONG  obj_pts;         /* ms, as stored */
    UBYTE  obj_key;
    UBYTE  obj_active;
    UBYTE  pad[2];
};

struct AsfDemuxPriv {
    struct FFHost *host;    /* the instance's host, for diagnostics */
    BPTR   file;
    ULONG  track_filter;
    ULONG  stream_count;
    struct AsfStream streams[ASF_MAX_STREAMS];
    ULONG  audio_idx;
    ULONG  video_idx;
    ULONG  packet_size;
    ULONG  packet_count;    /* 0 = unknown */
    ULONG  data_start;      /* first packet */
    ULONG  data_end;        /* end of the Data Object, ASF_NONE unknown */
    ULONG  play_hi;         /* play duration, 100 ns units */
    ULONG  play_lo;
    ULONG  preroll;         /* ms */
    UBYTE  configured;
    UBYTE  eof;
    UBYTE  index_loaded;
    UBYTE  seekable;
    ULONG *index_pkt;       /* Simple Index: packet number per interval */
    ULONG  index_count;
    ULONG  index_interval;  /* 100 ns units */
    /* current packet */
    UBYTE *pkt;
    ULONG  pkt_num;         /* next packet to read */
    ULONG  pkt_pos;
    ULONG  pkt_end;         /* end of payload data (padding excluded) */
    ULONG  pkt_left;        /* payloads left in the packet */
    UBYTE  pkt_multi;
    UBYTE  pkt_lentype;     /* payload length type (multiple payloads) */
    UBYTE  pkt_props;       /* property flags */
    UBYTE  comp_active;     /* compressed payload in progress */
    ULONG  comp_pos;
    ULONG  comp_end;
    ULONG  comp_stream;     /* stream index */
    ULONG  comp_pts;
    ULONG  comp_delta;
    ULONG  comp_n;
    UBYTE  comp_key;
    UBYTE  pad[3];
    /* buffered reader */
    UBYTE *rbuf;
    ULONG  rbuf_pos;
    ULONG  rbuf_len;
    ULONG  pos;
    struct FFTags tags;
};

struct DosLibrary *DOSBase = NULL;
struct Library *UtilityBase = NULL;
static UWORD AsfUtilityRefCount = 0;

static CONST_STRPTR AsfTypes[] = { ASF_MIME, ASF_MIME_WMV, ASF_MIME_WMA,
    NULL };

const UBYTE version[] = "$VER: asf.demux 0.1 (FastForward)";

static LONG FF_PLUGIN_ENTRY AsfProbe(struct FFHost *host, struct FFProbe *probe);
static struct FFInstance *FF_PLUGIN_ENTRY AsfOpen(struct FFHost *host);
static LONG FF_PLUGIN_ENTRY AsfConfigure(struct FFInstance *inst, struct TagItem *tags);
static LONG FF_PLUGIN_ENTRY AsfPush(struct FFInstance *inst, struct FFBuffer *buf);
static LONG FF_PLUGIN_ENTRY AsfPull(struct FFInstance *inst, struct FFBuffer *buf);
static void FF_PLUGIN_ENTRY AsfClose(struct FFInstance *inst);
static LONG FF_PLUGIN_ENTRY AsfSeek(struct FFInstance *inst,
    const struct FFTime *time, ULONG flags);
static LONG FF_PLUGIN_ENTRY AsfQueryFormat(struct FFInstance *inst,
    struct TagItem *tags);
static LONG FF_PLUGIN_ENTRY AsfQueryDuration(struct FFInstance *inst,
    struct FFTime *duration);

struct FFPlugin AsfDemuxPlugin = {
    FF_PLUGIN_HEADER("org.amigazen.asf.demux", FFK_DEMUX,
                     FFC_AUDIO | FFC_VIDEO | FFC_REENTRANT | FFC_SEEK, 0, 1),
    "ASF / WMA / WMV demuxer",
    AsfTypes,
    AsfProbe, AsfOpen, AsfConfigure,
    AsfPush, AsfPull, AsfClose,
    NULL, AsfSeek, AsfQueryFormat, AsfQueryDuration
};

/* ---- helpers --------------------------------------------------------- */

static ULONG
AsfLE16(const UBYTE *p)
{
    return (ULONG)p[0] | ((ULONG)p[1] << 8);
}

static ULONG
AsfLE32(const UBYTE *p)
{
    return (ULONG)p[0] | ((ULONG)p[1] << 8) | ((ULONG)p[2] << 16) |
        ((ULONG)p[3] << 24);
}

static ULONG
AsfBE32(const UBYTE *p)
{
    return ((ULONG)p[0] << 24) | ((ULONG)p[1] << 16) | ((ULONG)p[2] << 8) |
        (ULONG)p[3];
}

static int
AsfGuidIs(const UBYTE *p, const UBYTE *g)
{
    ULONG i;

    for (i = 0; i < 16; i++) {
        if (p[i] != g[i]) {
            return 0;
        }
    }
    return 1;
}

/*
 * (hi:lo) / d for d < 65536, by 16-bit long division (no 64-bit type).
 */
static void
AsfDiv64(ULONG hi, ULONG lo, ULONG d, ULONG *qhi, ULONG *qlo)
{
    ULONG r;
    ULONG t;
    ULONG q3;
    ULONG q2;
    ULONG q1;
    ULONG q0;

    t = hi >> 16;
    q3 = t / d;
    r = t % d;
    t = (r << 16) | (hi & 0xFFFFUL);
    q2 = t / d;
    r = t % d;
    t = (r << 16) | (lo >> 16);
    q1 = t / d;
    r = t % d;
    t = (r << 16) | (lo & 0xFFFFUL);
    q0 = t / d;
    *qhi = (q3 << 16) | q2;
    *qlo = (q1 << 16) | q0;
}

/* t = ms * 1000 usec (64-bit result in an FFTime) */
static void
AsfMsToTime(ULONG ms, struct FFTime *t)
{
    ULONG lo;
    ULONG hi;
    ULONG mid;

    lo = (ms & 0xFFFFUL) * 1000UL;
    mid = (ms >> 16) * 1000UL;          /* < 2^26 */
    hi = mid >> 16;
    mid = (mid & 0xFFFFUL) << 16;
    t->ft_Lo = lo + mid;
    t->ft_Hi = (LONG)(hi + ((t->ft_Lo < lo) ? 1UL : 0UL));
}

/* ---- buffered reader (as mkv.demux) --------------------------------- */

static ULONG
AsfRead(struct AsfDemuxPriv *priv, UBYTE *dst, ULONG len)
{
    ULONG done;
    ULONG n;
    ULONG off;
    LONG got;

    done = 0;
    while (done < len) {
        if (priv->rbuf_len != 0 && priv->pos >= priv->rbuf_pos &&
            priv->pos < priv->rbuf_pos + priv->rbuf_len) {
            off = priv->pos - priv->rbuf_pos;
            n = priv->rbuf_len - off;
            if (n > len - done) {
                n = len - done;
            }
            CopyMem((APTR)(priv->rbuf + off), (APTR)(dst + done), n);
            done += n;
            priv->pos += n;
            continue;
        }
        if (Seek(priv->file, (LONG)priv->pos, OFFSET_BEGINNING) < 0) {
            break;
        }
        if (len - done >= ASF_RBUF_SIZE) {
            got = Read(priv->file, dst + done, (LONG)(len - done));
            if (got <= 0) {
                break;
            }
            done += (ULONG)got;
            priv->pos += (ULONG)got;
            continue;
        }
        got = Read(priv->file, priv->rbuf, (LONG)ASF_RBUF_SIZE);
        if (got <= 0) {
            priv->rbuf_len = 0;
            break;
        }
        priv->rbuf_pos = priv->pos;
        priv->rbuf_len = (ULONG)got;
    }
    return done;
}

/* ---- header parsing ------------------------------------------------- */

static void
AsfFileProps(struct AsfDemuxPriv *priv, const UBYTE *d, ULONG len)
{
    if (len < 80) {
        return;
    }
    priv->packet_count = (AsfLE32(d + 36) == 0) ? AsfLE32(d + 32) : 0;
    priv->play_lo = AsfLE32(d + 40);
    priv->play_hi = AsfLE32(d + 44);
    priv->preroll = (AsfLE32(d + 60) == 0) ? AsfLE32(d + 56) : 0;
    priv->seekable = (UBYTE)((AsfLE32(d + 64) & 2UL) != 0);
    /* min == max packet size for a seekable file */
    priv->packet_size = AsfLE32(d + 68);
    if (AsfLE32(d + 72) != priv->packet_size) {
        priv->packet_size = 0;
    }
}

/* WAVEFORMATEX tag -> codec fourcc, as avi.demux */
static void
AsfAudioFourCC(struct AsfStream *st, UWORD tag, UWORD bits)
{
    if (tag == 0x0001 || tag == 0x0003 || tag == 0x0006 || tag == 0x0007) {
        st->fourcc = 0x57410000UL | (ULONG)tag;
        if (tag == 0x0006 || tag == 0x0007) {
            bits = 8;
        }
        st->bits = (UWORD)((bits == 0) ? 16 : bits);
    } else if (tag == 0x2000) {
        st->fourcc = 0x61632D33UL;          /* 'ac-3' */
    } else if (tag == 0x1610) {
        st->fourcc = 0x61616320UL;          /* 'aac ' (ADTS) */
    } else {
        st->fourcc = 0x57410000UL | (ULONG)tag;
    }
}

static void
AsfStreamProps(struct AsfDemuxPriv *priv, const UBYTE *d, ULONG len)
{
    struct AsfStream *st;
    const UBYTE *ts;
    const UBYTE *ec;
    ULONG tslen;
    ULONG eclen;
    ULONG num;
    ULONG xlen;
    UWORD tag;

    if (len < 54 || priv->stream_count >= ASF_MAX_STREAMS) {
        return;
    }
    tslen = AsfLE32(d + 40);
    eclen = AsfLE32(d + 44);
    num = AsfLE16(d + 48) & 0x7FUL;
    if (tslen > len - 54 || eclen > len - 54 - tslen) {
        return;
    }
    ts = d + 54;
    ec = ts + tslen;
    st = &priv->streams[priv->stream_count];
    FFFillBytes(st, sizeof(struct AsfStream), 0);
    st->number = num;
    st->ds_span = 1;
    if (AsfGuidIs(d, AsfGuidAudioMedia) && tslen >= 16) {
        st->kind = ASF_KIND_AUDIO;
        tag = (UWORD)AsfLE16(ts);
        st->channels = (UWORD)AsfLE16(ts + 2);
        st->rate = AsfLE32(ts + 4);
        st->block_align = (UWORD)AsfLE16(ts + 12);
        st->bits = (UWORD)AsfLE16(ts + 14);
        if (tag == 0xFFFE && tslen >= 26) {
            tag = (UWORD)AsfLE16(ts + 24);      /* EXTENSIBLE SubFormat */
        }
        AsfAudioFourCC(st, tag, st->bits);
        xlen = (tslen > ASF_EXTRA_MAX) ? ASF_EXTRA_MAX : tslen;
        st->extra = (UBYTE *)AllocMem(xlen, MEMF_ANY);
        if (st->extra != NULL) {
            CopyMem((APTR)ts, (APTR)st->extra, xlen);
            st->extra_len = xlen;
        }
        if (AsfGuidIs(d + 16, AsfGuidAudioSpread) && eclen >= 5 &&
            ec[0] > 1) {
            st->ds_span = ec[0];
            st->ds_packet = (UWORD)AsfLE16(ec + 1);
            st->ds_chunk = (UWORD)AsfLE16(ec + 3);
            if (st->ds_chunk == 0 || st->ds_packet == 0 ||
                (st->ds_packet % st->ds_chunk) != 0) {
                st->ds_span = 1;
            }
        }
    } else if (AsfGuidIs(d, AsfGuidVideoMedia) && tslen >= 11 + 40) {
        st->kind = ASF_KIND_VIDEO;
        st->width = AsfLE32(ts);
        st->height = AsfLE32(ts + 4);
        /* BITMAPINFOHEADER at +11 */
        st->fourcc = AsfBE32(ts + 11 + 16);
        st->bits = (UWORD)AsfLE16(ts + 11 + 14);
        xlen = AsfLE32(ts + 11);              /* biSize */
        if (xlen > 40 && xlen <= tslen - 11 && xlen - 40 <= ASF_EXTRA_MAX) {
            st->extra = (UBYTE *)AllocMem(xlen - 40, MEMF_ANY);
            if (st->extra != NULL) {
                CopyMem((APTR)(ts + 11 + 40), (APTR)st->extra, xlen - 40);
                st->extra_len = xlen - 40;
            }
        }
    } else {
        return;                 /* command, image, ... streams ignored */
    }
    if (st->kind == ASF_KIND_AUDIO && priv->audio_idx == ASF_NONE) {
        priv->audio_idx = priv->stream_count;
    }
    if (st->kind == ASF_KIND_VIDEO && priv->video_idx == ASF_NONE) {
        priv->video_idx = priv->stream_count;
    }
    FFPLogDebug(priv->host, "stream num=%lu fourcc=%08lx", (ULONG)num,
        (ULONG)st->fourcc);
    priv->stream_count++;
}

/* Content Description: five lengths, then UTF-16LE strings. */
static void
AsfContentDesc(struct AsfDemuxPriv *priv, const UBYTE *d, ULONG len)
{
    static const int keys[5] = { FFTAG_TITLE, FFTAG_ARTIST,
        FFTAG_COPYRIGHT, FFTAG_COMMENT, -1 };
    ULONG off;
    ULONG n;
    ULONG i;

    if (len < 10) {
        return;
    }
    off = 10;
    for (i = 0; i < 5; i++) {
        n = AsfLE16(d + i * 2);
        if (n > len - off) {
            return;
        }
        if (keys[i] >= 0 && n > 0) {
            FFTagPut(&priv->tags, keys[i], d + off, n, FFTAG_ENC_UTF16LE, 0);
        }
        off += n;
    }
}

static int
AsfExtKey(const UBYTE *name, ULONG nlen)
{
    UBYTE tmp[FFTAG_LEN];
    ULONG n;

    n = FFTagDecode(tmp, name, nlen, FFTAG_ENC_UTF16LE);
    if (FFTagKeyIs(tmp, n, "WM/AlbumTitle")) {
        return FFTAG_ALBUM;
    }
    if (FFTagKeyIs(tmp, n, "WM/Genre")) {
        return FFTAG_GENRE;
    }
    if (FFTagKeyIs(tmp, n, "WM/Year")) {
        return FFTAG_DATE;
    }
    if (FFTagKeyIs(tmp, n, "WM/Language")) {
        return FFTAG_LANGUAGE;
    }
    if (FFTagKeyIs(tmp, n, "WM/AlbumArtist") ||
        FFTagKeyIs(tmp, n, "Author")) {
        return FFTAG_ARTIST;
    }
    if (FFTagKeyIs(tmp, n, "Title")) {
        return FFTAG_TITLE;
    }
    if (FFTagKeyIs(tmp, n, "Description")) {
        return FFTAG_COMMENT;
    }
    if (FFTagKeyIs(tmp, n, "Copyright")) {
        return FFTAG_COPYRIGHT;
    }
    return -1;
}

static void
AsfExtContentDesc(struct AsfDemuxPriv *priv, const UBYTE *d, ULONG len)
{
    ULONG count;
    ULONG off;
    ULONG nlen;
    ULONG vtype;
    ULONG vlen;
    ULONG i;
    int key;

    if (len < 2) {
        return;
    }
    count = AsfLE16(d);
    off = 2;
    for (i = 0; i < count; i++) {
        if (len - off < 2) {
            return;
        }
        nlen = AsfLE16(d + off);
        off += 2;
        if (nlen > len - off || len - off - nlen < 4) {
            return;
        }
        key = AsfExtKey(d + off, nlen);
        off += nlen;
        vtype = AsfLE16(d + off);
        vlen = AsfLE16(d + off + 2);
        off += 4;
        if (vlen > len - off) {
            return;
        }
        if (key >= 0 && vtype == 0 && vlen > 0) {   /* Unicode string */
            FFTagPut(&priv->tags, key, d + off, vlen, FFTAG_ENC_UTF16LE, 0);
        }
        off += vlen;
    }
}

/*
 * Read the Header Object and locate the Data Object. Returns 0 if the
 * file has at least one audio or video stream and a usable packet size.
 */
static LONG
AsfScanHeaders(struct AsfDemuxPriv *priv)
{
    UBYTE h[50];
    UBYTE *body;
    ULONG hsize;
    ULONG count;
    ULONG off;
    ULONG osize;
    ULONG i;

    priv->pos = 0;
    if (AsfRead(priv, h, 30) != 30 || !AsfGuidIs(h, AsfGuidHeader) ||
        AsfLE32(h + 20) != 0) {
        return -1;
    }
    hsize = AsfLE32(h + 16);
    count = AsfLE32(h + 24);
    off = 30;
    for (i = 0; i < count && off + 24 <= hsize; i++) {
        priv->pos = off;
        if (AsfRead(priv, h, 24) != 24) {
            return -1;
        }
        osize = AsfLE32(h + 16);
        if (AsfLE32(h + 20) != 0 || osize < 24 || osize > hsize - off) {
            break;
        }
        if ((AsfGuidIs(h, AsfGuidFileProps) ||
             AsfGuidIs(h, AsfGuidStreamProps) ||
             AsfGuidIs(h, AsfGuidContentDesc) ||
             AsfGuidIs(h, AsfGuidExtContentDesc)) &&
            osize - 24 <= ASF_OBJ_MAX && osize > 24) {
            body = (UBYTE *)AllocMem(osize - 24, MEMF_ANY);
            if (body != NULL) {
                if (AsfRead(priv, body, osize - 24) == osize - 24) {
                    if (AsfGuidIs(h, AsfGuidFileProps)) {
                        AsfFileProps(priv, body, osize - 24);
                    } else if (AsfGuidIs(h, AsfGuidStreamProps)) {
                        AsfStreamProps(priv, body, osize - 24);
                    } else if (AsfGuidIs(h, AsfGuidContentDesc)) {
                        AsfContentDesc(priv, body, osize - 24);
                    } else {
                        AsfExtContentDesc(priv, body, osize - 24);
                    }
                }
                FreeMem(body, osize - 24);
            }
        }
        off += osize;
    }
    /* Data Object right after the Header Object */
    priv->pos = hsize;
    if (AsfRead(priv, h, 50) != 50 || !AsfGuidIs(h, AsfGuidData)) {
        return -1;
    }
    priv->data_start = hsize + 50;
    osize = AsfLE32(h + 16);
    if (AsfLE32(h + 20) != 0 || osize < 50 ||
        osize > 0xFFFFFFFFUL - hsize) {
        priv->data_end = ASF_NONE;      /* unknown / broadcast / > 4 GB */
    } else {
        priv->data_end = hsize + osize;
    }
    if (priv->packet_count == 0 && AsfLE32(h + 44) == 0) {
        priv->packet_count = AsfLE32(h + 40);
    }
    FFPLogDebug(priv->host, "packets size=%lu count=%lu", priv->packet_size,
        priv->packet_count);
    if (priv->packet_size < 16 || priv->packet_size > ASF_PACKET_MAX ||
        priv->stream_count == 0) {
        return -1;
    }
    return 0;
}

/* ---- packets and payloads ------------------------------------------ */

/* Value of a 2-bit length type field (0 = absent, 1/2/3 = 1/2/4 bytes) */
static int
AsfField(struct AsfDemuxPriv *priv, ULONG type, ULONG *val)
{
    const UBYTE *p;
    ULONG n;

    n = (type == 3) ? 4 : type;
    if (priv->pkt_pos + n > priv->packet_size) {
        return -1;
    }
    p = priv->pkt + priv->pkt_pos;
    switch (type) {
    case 1:
        *val = p[0];
        break;
    case 2:
        *val = AsfLE16(p);
        break;
    case 3:
        *val = AsfLE32(p);
        break;
    default:
        *val = 0;
        break;
    }
    priv->pkt_pos += n;
    return 0;
}

/* Read packet priv->pkt_num and parse its payload parsing information. */
static LONG
AsfNextPacket(struct AsfDemuxPriv *priv)
{
    ULONG off;
    ULONG flags;
    ULONG props;
    ULONG plen;
    ULONG seq;
    ULONG padding;
    ULONG b;

    priv->pkt_left = 0;
    if (priv->packet_count != 0 && priv->pkt_num >= priv->packet_count) {
        return -1;
    }
    off = priv->data_start + priv->pkt_num * priv->packet_size;
    if (priv->data_end != ASF_NONE &&
        off + priv->packet_size > priv->data_end) {
        return -1;
    }
    priv->pos = off;
    if (AsfRead(priv, priv->pkt, priv->packet_size) != priv->packet_size) {
        return -1;
    }
    priv->pkt_num++;
    priv->pkt_pos = 0;
    b = priv->pkt[0];
    if (b & 0x80) {
        /* error correction data: length in the low nibble */
        if ((b & 0x60) != 0) {
            return 1;                   /* unsupported layout: skip */
        }
        priv->pkt_pos = 1 + (b & 0x0F);
    }
    if (priv->pkt_pos + 2 > priv->packet_size) {
        return 1;
    }
    flags = priv->pkt[priv->pkt_pos];
    props = priv->pkt[priv->pkt_pos + 1];
    priv->pkt_pos += 2;
    if (AsfField(priv, (flags >> 5) & 3, &plen) != 0 ||
        AsfField(priv, (flags >> 1) & 3, &seq) != 0 ||
        AsfField(priv, (flags >> 3) & 3, &padding) != 0) {
        return 1;
    }
    priv->pkt_pos += 6;                 /* send time, duration */
    if (plen == 0 || plen > priv->packet_size) {
        plen = priv->packet_size;
    }
    if (padding > plen || priv->pkt_pos > plen - padding) {
        return 1;
    }
    priv->pkt_end = plen - padding;
    priv->pkt_props = (UBYTE)props;
    priv->pkt_multi = (UBYTE)(flags & 1);
    if (priv->pkt_multi) {
        if (priv->pkt_pos >= priv->pkt_end) {
            return 1;
        }
        b = priv->pkt[priv->pkt_pos++];
        priv->pkt_left = b & 0x3F;
        priv->pkt_lentype = (UBYTE)((b >> 6) & 3);
    } else {
        priv->pkt_left = 1;
    }
    (void)seq;
    return 0;
}

static ULONG
AsfStreamIndex(struct AsfDemuxPriv *priv, ULONG number)
{
    ULONG i;

    for (i = 0; i < priv->stream_count; i++) {
        if (priv->streams[i].number == number) {
            return i;
        }
    }
    return ASF_NONE;
}

static int
AsfWanted(struct AsfDemuxPriv *priv, ULONG idx)
{
    if (idx == ASF_NONE) {
        return 0;
    }
    if (priv->track_filter == 2) {
        return idx == priv->video_idx;
    }
    if (priv->track_filter == 1) {
        return idx == priv->audio_idx;
    }
    return 1;
}

/* Fill buf with a whole media object of stream idx. */
static LONG
AsfEmit(struct FFInstance *inst, struct AsfDemuxPriv *priv,
    struct FFBuffer *buf, ULONG idx, const UBYTE *data, ULONG size,
    ULONG pts, UBYTE key)
{
    struct AsfStream *st;

    st = &priv->streams[idx];
    if (buf->fb_Data == NULL || size > buf->fb_Size) {
        FFPLogWarn(priv->host, "object size=%lu > buffer=%lu", (ULONG)size,
            (ULONG)buf->fb_Size);
        return -1;
    }
    CopyMem((APTR)data, buf->fb_Data, size);
    buf->fb_Size = size;
    buf->fb_Type = FFBT_PACKET;
    buf->fb_Flags = (key || st->kind == ASF_KIND_AUDIO) ? FFBF_KEYFRAME : 0;
    buf->fb_Stream = (UWORD)idx;
    pts = (pts > priv->preroll) ? pts - priv->preroll : 0;
    AsfMsToTime(pts, &buf->fb_Timestamp);
    buf->fb_CodecSetup.cs_CodecFourCC = st->fourcc;
    buf->fb_CodecSetup.cs_CodecTag = st->fourcc;
    buf->fb_CodecSetup.cs_BlockAlign = st->block_align;
    buf->fb_CodecSetup.cs_Flags = 0;
    buf->fb_CodecSetup.cs_ExtraData = st->extra;
    buf->fb_CodecSetup.cs_ExtraDataLen = st->extra_len;
    if (st->kind == ASF_KIND_VIDEO) {
        FFFillBytes(&buf->fb_Video, sizeof(struct FFVideoFormat), 0);
        buf->fb_Video.vf_Width = st->width;
        buf->fb_Video.vf_Height = st->height;
        buf->fb_Video.vf_PixelFormat = FFVF_NONE;
    } else {
        FFFillBytes(&buf->fb_Audio, sizeof(struct FFAudioFormat), 0);
        buf->fb_Audio.af_SampleRate = st->rate;
        buf->fb_Audio.af_Channels = st->channels;
        buf->fb_Audio.af_Bits = (UWORD)((st->bits != 0) ? st->bits : 16);
        buf->fb_Audio.af_BlockAlign = st->block_align;
        if (st->fourcc == 0x57410001UL) {
            buf->fb_Audio.af_Format = (UWORD)((st->bits == 8) ? FFAF_U8 :
                FFAF_S16LE);
        }
    }
    return 0;
}

/* Undo audio spread interleaving in place (st->obj, obj_size bytes). */
static void
AsfDescramble(struct AsfDemuxPriv *priv, struct AsfStream *st)
{
    UBYTE *tmp;
    ULONG size;
    ULONG off;
    ULONG chunk;
    ULONG row;
    ULONG col;
    ULONG idx;

    (void)priv;
    size = st->obj_size;
    chunk = st->ds_chunk;
    if (st->ds_span <= 1 || size != (ULONG)st->ds_packet * st->ds_span) {
        return;
    }
    tmp = (UBYTE *)AllocMem(size, MEMF_ANY);
    if (tmp == NULL) {
        return;
    }
    for (off = 0; off + chunk <= size; off += chunk) {
        idx = off / chunk;
        row = idx / st->ds_span;
        col = idx % st->ds_span;
        idx = row + col * (st->ds_packet / chunk);
        CopyMem((APTR)(st->obj + idx * chunk), (APTR)(tmp + off), chunk);
    }
    CopyMem((APTR)tmp, (APTR)st->obj, size);
    FreeMem(tmp, size);
}

static int
AsfObjReserve(struct AsfStream *st, ULONG size)
{
    UBYTE *nb;
    ULONG cap;

    if (size <= st->obj_cap) {
        return 0;
    }
    if (size > ASF_MEDIA_MAX) {
        return -1;
    }
    cap = (st->obj_cap != 0) ? st->obj_cap : 8192UL;
    while (cap < size) {
        cap <<= 1;
    }
    nb = (UBYTE *)AllocMem(cap, MEMF_ANY);
    if (nb == NULL) {
        return -1;
    }
    if (st->obj != NULL) {
        FreeMem(st->obj, st->obj_cap);
    }
    st->obj = nb;
    st->obj_cap = cap;
    return 0;
}

static void
AsfResetState(struct AsfDemuxPriv *priv)
{
    ULONG i;

    for (i = 0; i < priv->stream_count; i++) {
        priv->streams[i].obj_active = 0;
    }
    priv->pkt_left = 0;
    priv->comp_active = 0;
    priv->eof = 0;
}

/* ---- plugin entry points ------------------------------------------- */

static LONG FF_PLUGIN_ENTRY
AsfProbe(struct FFHost *host, struct FFProbe *probe)
{
    const UBYTE *p;
    ULONG i;
    int audio;

    (void)host;
    if (probe == NULL || probe->fp_Header == NULL ||
        probe->fp_HeaderLen < 16) {
        return 0;
    }
    p = (const UBYTE *)probe->fp_Header;
    if (!AsfGuidIs(p, AsfGuidHeader)) {
        return 0;
    }
    /* video or audio stream properties within the probe bytes? */
    probe->fp_Mime = (STRPTR)ASF_MIME;
    audio = 0;
    for (i = 30; i + 16 <= probe->fp_HeaderLen; i++) {
        if (p[i] == 0xC0 && AsfGuidIs(p + i, AsfGuidVideoMedia)) {
            probe->fp_Mime = (STRPTR)ASF_MIME_WMV;
            return ASF_PROBE_SCORE;
        }
        if (p[i] == 0x40 && AsfGuidIs(p + i, AsfGuidAudioMedia)) {
            audio = 1;
        }
    }
    if (audio) {
        probe->fp_Mime = (STRPTR)ASF_MIME_WMA;
    }
    return ASF_PROBE_SCORE;
}

static void
AsfUtilityClose(struct FFHost *host)
{
    if (AsfUtilityRefCount == 0 && UtilityBase != NULL) {
        host->fh_CloseLibrary((APTR)UtilityBase);
        UtilityBase = NULL;
    }
}

static struct FFInstance *FF_PLUGIN_ENTRY
AsfOpen(struct FFHost *host)
{
    struct FFInstance *in;
    struct AsfDemuxPriv *priv;

    if (host == NULL) {
        return NULL;
    }
    if (DOSBase == NULL) {
        DOSBase = (struct DosLibrary *)host->fh_DOSBase;
    }
    if (AsfUtilityRefCount == 0) {
        UtilityBase = (struct Library *)host->fh_OpenLibrary(
            (CONST_STRPTR)"utility.library", 37);
        if (UtilityBase == NULL) {
            return NULL;
        }
    }
    in = (struct FFInstance *)host->fh_Alloc(sizeof(struct FFInstance),
        MEMF_CLEAR | MEMF_ANY);
    priv = (struct AsfDemuxPriv *)host->fh_Alloc(
        sizeof(struct AsfDemuxPriv), MEMF_CLEAR | MEMF_ANY);
    if (priv != NULL) {
        priv->rbuf = (UBYTE *)AllocMem(ASF_RBUF_SIZE, MEMF_ANY);
    }
    if (in == NULL || priv == NULL || priv->rbuf == NULL) {
        if (priv != NULL) {
            host->fh_Free(priv, sizeof(struct AsfDemuxPriv));
        }
        if (in != NULL) {
            host->fh_Free(in, sizeof(struct FFInstance));
        }
        AsfUtilityClose(host);
        return NULL;
    }
    priv->host = host;
    priv->audio_idx = ASF_NONE;
    priv->video_idx = ASF_NONE;
    in->fi_Plugin = &AsfDemuxPlugin;
    in->fi_Host = host;
    in->fi_Private = priv;
    AsfUtilityRefCount++;
    return in;
}

static void
AsfFreeStreams(struct AsfDemuxPriv *priv)
{
    struct AsfStream *st;
    ULONG i;

    for (i = 0; i < priv->stream_count; i++) {
        st = &priv->streams[i];
        if (st->extra != NULL) {
            FreeMem(st->extra, st->extra_len);
        }
        if (st->obj != NULL) {
            FreeMem(st->obj, st->obj_cap);
        }
    }
    priv->stream_count = 0;
    priv->audio_idx = ASF_NONE;
    priv->video_idx = ASF_NONE;
    if (priv->pkt != NULL) {
        FreeMem(priv->pkt, priv->packet_size);
        priv->pkt = NULL;
    }
    if (priv->index_pkt != NULL) {
        FreeMem(priv->index_pkt, priv->index_count * sizeof(ULONG));
        priv->index_pkt = NULL;
    }
    priv->index_count = 0;
    priv->index_loaded = 0;
    FFFillBytes(&priv->tags, sizeof(struct FFTags), 0);
}

static LONG FF_PLUGIN_ENTRY
AsfConfigure(struct FFInstance *inst, struct TagItem *tags)
{
    struct AsfDemuxPriv *priv;
    STRPTR path;
    ULONG *outfourcc;
    struct FFCodecSetup *outsetup;
    struct AsfStream *sel;

    if (inst == NULL || inst->fi_Private == NULL) {
        return -1;
    }
    priv = (struct AsfDemuxPriv *)inst->fi_Private;
    path = (STRPTR)GetTagData(FFT_Path, 0UL, tags);
    priv->track_filter = GetTagData(FFT_TrackKind, 0UL, tags);
    if (path == NULL) {
        return -1;
    }
    if (priv->file != 0) {
        Close(priv->file);
        priv->file = 0;
    }
    AsfFreeStreams(priv);
    priv->configured = 0;
    priv->file = Open(path, MODE_OLDFILE);
    if (priv->file == 0) {
        return -1;
    }
    priv->rbuf_len = 0;
    priv->packet_size = 0;
    priv->packet_count = 0;
    if (AsfScanHeaders(priv) != 0) {
        AsfFreeStreams(priv);
        return -1;
    }
    priv->pkt = (UBYTE *)AllocMem(priv->packet_size, MEMF_ANY);
    if (priv->pkt == NULL) {
        return -1;
    }
    priv->pkt_num = 0;
    AsfResetState(priv);
    priv->configured = 1;

    sel = NULL;
    if (priv->track_filter == 2) {
        sel = (priv->video_idx != ASF_NONE) ?
            &priv->streams[priv->video_idx] : NULL;
    } else if (priv->track_filter == 1) {
        sel = (priv->audio_idx != ASF_NONE) ?
            &priv->streams[priv->audio_idx] : NULL;
    } else {
        sel = &priv->streams[0];
    }
    outfourcc = (ULONG *)GetTagData(FFT_TrackCodecFourCC, 0UL, tags);
    if (outfourcc != NULL) {
        *outfourcc = (sel != NULL) ? sel->fourcc : 0;
    }
    outsetup = (struct FFCodecSetup *)GetTagData(FFT_TrackCodecSetup,
        0UL, tags);
    if (outsetup != NULL) {
        FFFillBytes(outsetup, sizeof(struct FFCodecSetup), 0);
        if (sel != NULL) {
            outsetup->cs_CodecFourCC = sel->fourcc;
            outsetup->cs_CodecTag = sel->fourcc;
            outsetup->cs_BlockAlign = sel->block_align;
            outsetup->cs_ExtraData = sel->extra;
            outsetup->cs_ExtraDataLen = sel->extra_len;
        }
    }
    return 0;
}

static LONG FF_PLUGIN_ENTRY
AsfPush(struct FFInstance *inst, struct FFBuffer *buf)
{
    (void)inst;
    (void)buf;
    return 0;
}

static LONG FF_PLUGIN_ENTRY
AsfPull(struct FFInstance *inst, struct FFBuffer *buf)
{
    struct AsfDemuxPriv *priv;
    struct AsfStream *st;
    ULONG sb;
    ULONG idx;
    ULONG objnum;
    ULONG objoff;
    ULONG replen;
    ULONG plen;
    ULONG size;
    ULONG pts;
    ULONG len;
    const UBYTE *rep;
    const UBYTE *data;
    UBYTE key;
    LONG rc;

    if (inst == NULL || inst->fi_Private == NULL || buf == NULL) {
        return -1;
    }
    priv = (struct AsfDemuxPriv *)inst->fi_Private;
    if (priv->configured == 0 || priv->eof != 0) {
        buf->fb_Size = 0;
        buf->fb_Flags = FFBF_EOF;
        return 0;
    }
    for (;;) {
        /* sub-payloads of a compressed payload */
        if (priv->comp_active) {
            if (priv->comp_pos >= priv->comp_end) {
                priv->comp_active = 0;
                continue;
            }
            len = priv->pkt[priv->comp_pos];
            if (len == 0 || len > priv->comp_end - priv->comp_pos - 1) {
                priv->comp_active = 0;
                continue;
            }
            data = priv->pkt + priv->comp_pos + 1;
            priv->comp_pos += 1 + len;
            pts = priv->comp_pts + priv->comp_n * priv->comp_delta;
            priv->comp_n++;
            if (AsfEmit(inst, priv, buf, priv->comp_stream, data, len, pts,
                    priv->comp_key) == 0) {
                return 0;
            }
            continue;
        }
        if (priv->pkt_left == 0) {
            rc = AsfNextPacket(priv);
            if (rc < 0) {
                break;
            }
            continue;
        }
        /* one payload header */
        priv->pkt_left--;
        if (priv->pkt_pos >= priv->pkt_end) {
            priv->pkt_left = 0;
            continue;
        }
        sb = priv->pkt[priv->pkt_pos++];
        key = (UBYTE)((sb & 0x80) != 0);
        if (AsfField(priv, (priv->pkt_props >> 4) & 3, &objnum) != 0 ||
            AsfField(priv, (priv->pkt_props >> 2) & 3, &objoff) != 0 ||
            AsfField(priv, priv->pkt_props & 3, &replen) != 0 ||
            replen > priv->pkt_end - priv->pkt_pos) {
            priv->pkt_left = 0;
            continue;
        }
        rep = priv->pkt + priv->pkt_pos;
        priv->pkt_pos += replen;
        if (priv->pkt_multi) {
            if (AsfField(priv, priv->pkt_lentype, &plen) != 0) {
                priv->pkt_left = 0;
                continue;
            }
        } else {
            plen = priv->pkt_end - priv->pkt_pos;
        }
        if (plen > priv->pkt_end - priv->pkt_pos) {
            priv->pkt_left = 0;
            continue;
        }
        data = priv->pkt + priv->pkt_pos;
        priv->pkt_pos += plen;
        idx = AsfStreamIndex(priv, sb & 0x7FUL);
        if (!AsfWanted(priv, idx)) {
            continue;
        }
        st = &priv->streams[idx];
        if (replen == 1) {
            /* compressed: objoff is the presentation time */
            priv->comp_active = 1;
            priv->comp_pos = (ULONG)(data - priv->pkt);
            priv->comp_end = priv->comp_pos + plen;
            priv->comp_stream = idx;
            priv->comp_pts = objoff;
            priv->comp_delta = rep[0];
            priv->comp_n = 0;
            priv->comp_key = key;
            continue;
        }
        if (objoff == 0) {
            size = (replen >= 8) ? AsfLE32(rep) : plen;
            pts = (replen >= 8) ? AsfLE32(rep + 4) : 0;
            if (AsfObjReserve(st, size) != 0) {
                st->obj_active = 0;
                continue;
            }
            st->obj_active = 1;
            st->obj_size = size;
            st->obj_got = 0;
            st->obj_num = objnum;
            st->obj_pts = pts;
            st->obj_key = key;
        } else if (!st->obj_active || objnum != st->obj_num ||
                   objoff != st->obj_got) {
            st->obj_active = 0;         /* lost a fragment */
            continue;
        }
        if (plen > st->obj_size - st->obj_got) {
            st->obj_active = 0;
            continue;
        }
        CopyMem((APTR)data, (APTR)(st->obj + st->obj_got), plen);
        st->obj_got += plen;
        if (st->obj_got < st->obj_size) {
            continue;
        }
        st->obj_active = 0;
        if (st->kind == ASF_KIND_AUDIO) {
            AsfDescramble(priv, st);
        }
        if (AsfEmit(inst, priv, buf, idx, st->obj, st->obj_size,
                st->obj_pts, st->obj_key) == 0) {
            return 0;
        }
    }
    priv->eof = 1;
    buf->fb_Size = 0;
    buf->fb_Flags = FFBF_EOF;
    return 0;
}

static void FF_PLUGIN_ENTRY
AsfClose(struct FFInstance *inst)
{
    struct FFHost *host;
    struct AsfDemuxPriv *priv;

    if (inst == NULL) {
        return;
    }
    host = inst->fi_Host;
    priv = (struct AsfDemuxPriv *)inst->fi_Private;
    if (priv != NULL) {
        if (priv->file != 0) {
            Close(priv->file);
        }
        AsfFreeStreams(priv);
        if (priv->rbuf != NULL) {
            FreeMem(priv->rbuf, ASF_RBUF_SIZE);
        }
        host->fh_Free(priv, sizeof(struct AsfDemuxPriv));
    }
    host->fh_Free(inst, sizeof(struct FFInstance));
    if (AsfUtilityRefCount > 0) {
        AsfUtilityRefCount--;
        AsfUtilityClose(host);
    }
}

static LONG FF_PLUGIN_ENTRY
AsfQueryFormat(struct FFInstance *inst, struct TagItem *tags)
{
    struct AsfDemuxPriv *priv;
    struct AsfStream *st;
    struct TagItem *iter;
    struct TagItem *t;
    ULONG *p;

    if (inst == NULL || inst->fi_Private == NULL) {
        return -1;
    }
    priv = (struct AsfDemuxPriv *)inst->fi_Private;
    if (!priv->configured) {
        return -1;
    }
    if (tags == NULL) {
        return 0;
    }
    st = (priv->stream_count > 0) ? &priv->streams[0] : NULL;
    iter = tags;
    while ((t = NextTagItem(&iter)) != NULL) {
        if (t->ti_Tag == FFT_StreamIndex) {
            st = (t->ti_Data < priv->stream_count) ?
                &priv->streams[t->ti_Data] : NULL;
            continue;
        }
        if (FFTagQuery(&priv->tags, t)) {
            continue;
        }
        p = (ULONG *)t->ti_Data;
        if (p == NULL) {
            continue;
        }
        switch (t->ti_Tag) {
        case FFT_StreamCount:
            *p = priv->stream_count;
            break;
        case FFT_StreamKind:
            if (st != NULL) {
                *p = (st->kind == ASF_KIND_VIDEO) ? FFTK_VIDEO : FFTK_AUDIO;
            }
            break;
        case FFT_StreamFourCC:
            if (st != NULL) {
                *p = st->fourcc;
            }
            break;
        default:
            break;
        }
    }
    return 0;
}

/* ---- seeking -------------------------------------------------------- */

/* Find and load the Simple Index Object after the Data Object. */
static void
AsfLoadIndex(struct AsfDemuxPriv *priv)
{
    UBYTE h[56];
    UBYTE e[6];
    ULONG off;
    ULONG osize;
    ULONG count;
    ULONG step;
    ULONG i;
    ULONG n;

    priv->index_loaded = 1;
    if (priv->data_end == ASF_NONE) {
        return;
    }
    off = priv->data_end;
    for (i = 0; i < 16; i++) {
        priv->pos = off;
        if (AsfRead(priv, h, 24) != 24) {
            return;
        }
        osize = AsfLE32(h + 16);
        if (AsfLE32(h + 20) != 0 || osize < 24) {
            return;
        }
        if (AsfGuidIs(h, AsfGuidSimpleIndex)) {
            break;
        }
        if (osize > 0xFFFFFFFFUL - off) {
            return;
        }
        off += osize;
    }
    if (i == 16 || osize < 56 || AsfRead(priv, h + 24, 32) != 32) {
        return;
    }
    /* interval (QWORD, 100 ns) at 40, entry count at 52 */
    if (AsfLE32(h + 44) != 0 || AsfLE32(h + 40) == 0) {
        return;
    }
    priv->index_interval = AsfLE32(h + 40);
    count = AsfLE32(h + 52);
    if (count == 0 || count > (osize - 56) / 6) {
        return;
    }
    /* decimate very long indexes */
    step = 1;
    while (count / step > ASF_MAX_INDEX) {
        step <<= 1;
    }
    n = (count + step - 1) / step;
    priv->index_pkt = (ULONG *)AllocMem(n * sizeof(ULONG), MEMF_ANY);
    if (priv->index_pkt == NULL) {
        return;
    }
    for (i = 0; i < n; i++) {
        priv->pos = off + 56 + i * step * 6;
        if (AsfRead(priv, e, 6) != 6) {
            break;
        }
        priv->index_pkt[i] = AsfLE32(e);
    }
    if (i == 0) {
        FreeMem(priv->index_pkt, n * sizeof(ULONG));
        priv->index_pkt = NULL;
        return;
    }
    /* keep the allocation size: free with n entries */
    for (; i < n; i++) {
        priv->index_pkt[i] = priv->index_pkt[i - 1];
    }
    priv->index_count = n;
    priv->index_interval *= step;       /* may wrap only for absurd files */
    FFPLogDebug(priv->host, "simple index entries=%lu interval=%lu x100ns",
        (ULONG)n, priv->index_interval);
}

static LONG FF_PLUGIN_ENTRY
AsfSeek(struct FFInstance *inst, const struct FFTime *time, ULONG flags)
{
    struct AsfDemuxPriv *priv;
    struct FFHost *host;
    struct FFTime t;
    ULONG pkt;
    ULONG ms;
    ULONG dhi;
    ULONG dlo;
    ULONG durms;
    ULONG i;

    (void)flags;
    if (inst == NULL || inst->fi_Private == NULL || time == NULL) {
        return -1;
    }
    priv = (struct AsfDemuxPriv *)inst->fi_Private;
    host = inst->fi_Host;
    if (priv->file == 0 || priv->configured == 0) {
        return -1;
    }
    pkt = 0;
    if (!FFTIME_IS_NONE(time) && !FFTIME_IS_NEG(time) &&
        !FFTIME_IS_ZERO(time)) {
        if (host == NULL || host->fh_MulDivTime == NULL) {
            return -1;
        }
        if (!priv->index_loaded) {
            AsfLoadIndex(priv);
        }
        if (priv->index_count > 0) {
            /* (usec + preroll ms * 1000) * 10 / interval */
            AsfMsToTime(priv->preroll, &t);
            FFTIME_ADD(&t, &t, time);
            host->fh_MulDivTime(&t, &t, 10UL, priv->index_interval);
            i = FFTIME_USEC_SAT(&t);
            if (i >= priv->index_count) {
                i = priv->index_count - 1;
            }
            pkt = priv->index_pkt[i];
        } else {
            /* proportional: duration in ms without the preroll */
            AsfDiv64(priv->play_hi, priv->play_lo, 10000UL, &dhi, &dlo);
            durms = (dhi != 0) ? 0xFFFFFFFFUL : dlo;
            durms = (durms > priv->preroll) ? durms - priv->preroll : 0;
            if (durms == 0 || priv->packet_count == 0) {
                return -1;
            }
            host->fh_MulDivTime(&t, time, 1UL, 1000UL);
            ms = FFTIME_USEC_SAT(&t);
            FFTIME_SET_USEC(&t, ms);
            host->fh_MulDivTime(&t, &t, priv->packet_count, durms);
            pkt = FFTIME_USEC_SAT(&t);
        }
        if (priv->packet_count != 0 && pkt >= priv->packet_count) {
            pkt = priv->packet_count - 1;
        }
    }
    FFPLogDebug(priv->host, "seek packet=%lu index=%lu", (ULONG)pkt,
        priv->index_count);
    priv->pkt_num = pkt;
    AsfResetState(priv);
    return 0;
}

static LONG FF_PLUGIN_ENTRY
AsfQueryDuration(struct FFInstance *inst, struct FFTime *duration)
{
    struct AsfDemuxPriv *priv;
    struct FFTime pre;
    ULONG hi;
    ULONG lo;

    if (inst == NULL || inst->fi_Private == NULL || duration == NULL) {
        return -1;
    }
    priv = (struct AsfDemuxPriv *)inst->fi_Private;
    if (!priv->configured || (priv->play_hi == 0 && priv->play_lo == 0)) {
        return -1;
    }
    /* 100 ns -> usec, minus the preroll */
    AsfDiv64(priv->play_hi, priv->play_lo, 10UL, &hi, &lo);
    duration->ft_Hi = (LONG)hi;
    duration->ft_Lo = lo;
    AsfMsToTime(priv->preroll, &pre);
    FFTIME_SUB(duration, duration, &pre);
    if (FFTIME_IS_NEG(duration)) {
        FFTIME_SET_ZERO(duration);
    }
    return 0;
}
