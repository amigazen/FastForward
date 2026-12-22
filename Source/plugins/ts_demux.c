/*
 * SPDX-License-Identifier: BSD-2-Clause
 * SPDX-FileCopyrightText: Copyright 2026 amigazen project
 *
 * ts_demux.c - MPEG-2 Transport Stream demuxer (188-byte packets)
 *
 * ISO/IEC 13818-1. Configure() reads the start of the file to find the
 * PAT and PMT, so the streams (and their real codecs) are known before
 * any data flows. Push() splits 188-byte packets by PID, reassembles
 * whole PES packets per stream and queues their payloads; Pull() hands
 * them out one at a time, split to the caller's buffer size.
 *
 * Streams: the first video and the first audio elementary stream of
 * the first program. Index 0 is video when there is one.
 *
 *   stream_type 0x01/0x02  MPEG-1/2 video  'mpgv'
 *               0x10       MPEG-4 Part 2   'mp4v'
 *               0x1B       H.264           'avc1'
 *               0x03/0x04  MPEG audio      'mpga'
 *               0x0F       AAC in ADTS     'aac '
 *               0x81       AC-3            'ac-3'
 *
 * Timestamps: PES PTS, relative to the first PTS in the file. MPEG-1/2
 * video packets carry none: a PES there does not start on a picture
 * and the PTS is in display order, so mpegvideo.codec's own frame
 * counter is the better clock. The exception is the first one after a
 * seek, which re-bases that counter at the new position.
 *
 * Seeking: push-fed, so p_Seek returns FFSEEK_RC_SOURCE with a byte
 * position proportional to the duration found by scanning the PTS at
 * the file's head and tail during Configure.
 */

#include <exec/types.h>
#include <exec/memory.h>
#include <dos/dos.h>
#include <proto/exec.h>
#include <proto/dos.h>
#include <proto/utility.h>

#include <libraries/ffplugin.h>
#include <libraries/fastforward.h>
#include <fastforward/ff_string.h>

#define TS_MIME_MP2T   "video/mp2t"
#define TS_PACKET_SIZE 188UL
#define TS_SYNC        0x47

#define TS_FOURCC_MPGV 0x6D706776UL   /* 'mpgv' */
#define TS_FOURCC_MP4V 0x6D703476UL   /* 'mp4v' */
#define TS_FOURCC_AVC1 0x61766331UL   /* 'avc1' */
#define TS_FOURCC_MPGA 0x6D706761UL   /* 'mpga' */
#define TS_FOURCC_AAC  0x61616320UL   /* 'aac ' (ADTS) */
#define TS_FOURCC_AC3  0x61632D33UL   /* 'ac-3' */

#define TS_MAX_STREAMS 2
#define TS_PES_MAX     (1024UL * 1024UL)   /* one PES never exceeds this */
#define TS_SCAN_MAX    (2UL * 1024UL * 1024UL)
#define TS_SCAN_CHUNK  (TS_PACKET_SIZE * 128UL)
#define TS_PTS_SCAN    (TS_SCAN_CHUNK * 8UL)  /* head / tail PTS scan */

struct TsStream {
    UWORD   ts_Pid;
    UBYTE   ts_Kind;       /* FFTK_VIDEO / FFTK_AUDIO */
    UBYTE   ts_Started;    /* seen a payload_unit_start */
    ULONG   ts_FourCC;
    UBYTE  *ts_Pes;
    ULONG   ts_PesLen;
    ULONG   ts_PesCap;
};

/* A completed PES payload waiting for Pull(). Data follows the header. */
struct TsOut {
    struct TsOut  *to_Next;
    ULONG          to_Alloc;   /* bytes allocated, header included */
    ULONG          to_Len;
    ULONG          to_Pos;     /* bytes already handed out */
    struct FFTime  to_Ts;
    UBYTE          to_Stream;
    UBYTE          to_Pad[3];
};

struct TsDemuxPriv {
    struct FFHost   *td_Host;
    struct TsStream  td_Streams[TS_MAX_STREAMS];
    ULONG            td_StreamCount;
    UBYTE            td_PmtDone;
    UBYTE            td_Eof;
    UBYTE            td_HaveBase;
    UBYTE            td_Legacy;   /* no PMT at Configure: fixed layout */
    UWORD            td_PmtPid;
    UWORD            td_Pad;
    ULONG            td_BaseHi;   /* first PTS (33 bits: hi bit + lo) */
    ULONG            td_BaseLo;
    /* Partial 188-byte packet carried between Push() calls. */
    UBYTE            td_Carry[TS_PACKET_SIZE];
    ULONG            td_CarryLen;
    struct TsOut    *td_OutHead;
    struct TsOut    *td_OutTail;
    /* Seek / duration (Configure-time scan of head and tail PTS). */
    UBYTE            td_Scanned;
    UBYTE            td_VidTsPending; /* stamp next MPEG video PES */
    UBYTE            td_Pad3[2];
    ULONG            td_FileSize;  /* 0 = unknown */
    ULONG            td_DurMs;     /* 0 = unknown */
    ULONG            td_SeekPos;   /* FFT_SeekBytePos answer */
    struct FFTime    td_Duration;  /* FFTIME_NONE if unknown */
};

struct Library *UtilityBase = NULL;
struct DosLibrary *DOSBase = NULL;
static UWORD TsUtilityRefCount = 0;

static CONST_STRPTR TsTypes[] = {
    TS_MIME_MP2T,
    NULL
};

const UBYTE version[] = "$VER: ts.demux 0.2 (FastForward)";

static LONG FF_PLUGIN_ENTRY TsProbe(struct FFHost *host, struct FFProbe *probe);
static struct FFInstance *FF_PLUGIN_ENTRY TsOpen(struct FFHost *host);
static LONG FF_PLUGIN_ENTRY TsConfigure(struct FFInstance *inst,
    struct TagItem *tags);
static LONG FF_PLUGIN_ENTRY TsPush(struct FFInstance *inst, struct FFBuffer *buf);
static LONG FF_PLUGIN_ENTRY TsPull(struct FFInstance *inst, struct FFBuffer *buf);
static LONG FF_PLUGIN_ENTRY TsSeek(struct FFInstance *inst,
    const struct FFTime *time, ULONG flags);
static void FF_PLUGIN_ENTRY TsClose(struct FFInstance *inst);
static LONG FF_PLUGIN_ENTRY TsQueryDuration(struct FFInstance *inst,
    struct FFTime *duration);
static LONG FF_PLUGIN_ENTRY TsQueryFormat(struct FFInstance *inst,
    struct TagItem *tags);

struct FFPlugin TsDemuxPlugin = {
    FF_PLUGIN_HEADER("org.amigazen.ts.demux", FFK_DEMUX,
                     FFC_AUDIO | FFC_VIDEO | FFC_REENTRANT | FFC_SEEK, 0, 1),
    "MPEG-2 Transport Stream demuxer",
    TsTypes,
    TsProbe, TsOpen, TsConfigure,
    TsPush, TsPull, TsClose,
    NULL, TsSeek, TsQueryFormat, TsQueryDuration
};

/* ------------------------------------------------------------------ */
/* PSI: PAT and PMT                                                    */
/* ------------------------------------------------------------------ */

static void
TsMapStreamType(UBYTE st, UBYTE *kind, ULONG *fourcc)
{
    *kind = 0;
    *fourcc = 0;
    switch (st) {
    case 0x01:
    case 0x02:
        *kind = FFTK_VIDEO;
        *fourcc = TS_FOURCC_MPGV;
        break;
    case 0x10:
        *kind = FFTK_VIDEO;
        *fourcc = TS_FOURCC_MP4V;
        break;
    case 0x1B:
        *kind = FFTK_VIDEO;
        *fourcc = TS_FOURCC_AVC1;
        break;
    case 0x03:
    case 0x04:
        *kind = FFTK_AUDIO;
        *fourcc = TS_FOURCC_MPGA;
        break;
    case 0x0F:
        *kind = FFTK_AUDIO;
        *fourcc = TS_FOURCC_AAC;
        break;
    case 0x81:
        *kind = FFTK_AUDIO;
        *fourcc = TS_FOURCC_AC3;
        break;
    default:
        break;
    }
}

/*
 * One PSI section starting in this packet's payload (PAT and PMT fit
 * one packet in practice). pusi must be set: the first payload byte is
 * the pointer_field.
 */
static void
TsParsePsi(struct TsDemuxPriv *priv, UWORD pid, const UBYTE *p, ULONG len)
{
    const UBYTE *sec;
    ULONG secLen;
    ULONG i;
    ULONG end;
    ULONG pil;
    UBYTE kind;
    ULONG fourcc;
    UBYTE haveVideo;
    UBYTE haveAudio;
    struct TsStream v;
    struct TsStream a;

    if (len < 1 || 1UL + (ULONG)p[0] + 3UL > len) {
        return;
    }
    sec = p + 1 + p[0];
    len -= 1UL + (ULONG)p[0];
    secLen = (((ULONG)sec[1] & 0x0FUL) << 8) | (ULONG)sec[2];
    if (secLen + 3UL > len || secLen < 9UL) {
        return;
    }
    end = 3UL + secLen - 4UL;          /* stop before the CRC */

    if (pid == 0 && sec[0] == 0x00) {
        /* PAT: first program with a non-zero number. */
        for (i = 8; i + 4 <= end; i += 4) {
            if ((((ULONG)sec[i] << 8) | (ULONG)sec[i + 1]) != 0) {
                priv->td_PmtPid = (UWORD)((((ULONG)sec[i + 2] & 0x1FUL) << 8) |
                    (ULONG)sec[i + 3]);
                break;
            }
        }
        return;
    }
    if (priv->td_PmtDone || priv->td_PmtPid == 0 ||
        pid != priv->td_PmtPid || sec[0] != 0x02 || end < 12) {
        return;
    }
    pil = (((ULONG)sec[10] & 0x0FUL) << 8) | (ULONG)sec[11];
    haveVideo = 0;
    haveAudio = 0;
    for (i = 12 + pil; i + 5 <= end;
         i += 5 + ((((ULONG)sec[i + 3] & 0x0FUL) << 8) | (ULONG)sec[i + 4])) {
        TsMapStreamType(sec[i], &kind, &fourcc);
        if (kind == FFTK_VIDEO && !haveVideo) {
            haveVideo = 1;
            v.ts_Pid = (UWORD)((((ULONG)sec[i + 1] & 0x1FUL) << 8) |
                (ULONG)sec[i + 2]);
            v.ts_Kind = kind;
            v.ts_FourCC = fourcc;
        } else if (kind == FFTK_AUDIO && !haveAudio) {
            haveAudio = 1;
            a.ts_Pid = (UWORD)((((ULONG)sec[i + 1] & 0x1FUL) << 8) |
                (ULONG)sec[i + 2]);
            a.ts_Kind = kind;
            a.ts_FourCC = fourcc;
        }
    }
    priv->td_StreamCount = 0;
    if (haveVideo) {
        priv->td_Streams[0].ts_Pid = v.ts_Pid;
        priv->td_Streams[0].ts_Kind = v.ts_Kind;
        priv->td_Streams[0].ts_FourCC = v.ts_FourCC;
        priv->td_StreamCount = 1;
    }
    if (haveAudio) {
        priv->td_Streams[priv->td_StreamCount].ts_Pid = a.ts_Pid;
        priv->td_Streams[priv->td_StreamCount].ts_Kind = a.ts_Kind;
        priv->td_Streams[priv->td_StreamCount].ts_FourCC = a.ts_FourCC;
        priv->td_StreamCount++;
    }
    priv->td_PmtDone = 1;
}

/* Packet header: returns the payload, or NULL when there is none. */
static const UBYTE *
TsPayload(const UBYTE *pkt, UWORD *pid, UBYTE *pusi, ULONG *plen)
{
    ULONG hdr;
    UBYTE afc;

    if (pkt[0] != TS_SYNC || (pkt[1] & 0x80) != 0) {
        return NULL;                   /* lost sync / transport error */
    }
    *pid = (UWORD)((((ULONG)pkt[1] & 0x1FUL) << 8) | (ULONG)pkt[2]);
    *pusi = (UBYTE)((pkt[1] & 0x40) != 0);
    afc = (UBYTE)((pkt[3] >> 4) & 0x03);
    if ((afc & 1) == 0) {
        return NULL;                   /* adaptation field only */
    }
    hdr = 4;
    if (afc == 3) {
        hdr += 1UL + (ULONG)pkt[4];
    }
    if (hdr >= TS_PACKET_SIZE) {
        return NULL;
    }
    *plen = TS_PACKET_SIZE - hdr;
    return pkt + hdr;
}

/* ------------------------------------------------------------------ */
/* PES reassembly and the output queue                                 */
/* ------------------------------------------------------------------ */

/* PTS (33 bits) relative to the file's first PTS, in microseconds. */
static void
TsPtsToTime(struct TsDemuxPriv *priv, ULONG hi, ULONG lo, struct FFTime *t)
{
    ULONG d;
    ULONG q;
    ULONG r;
    ULONG qh;
    ULONG ql;

    if (!priv->td_HaveBase) {
        priv->td_BaseHi = hi;
        priv->td_BaseLo = lo;
        priv->td_HaveBase = 1;
    }
    /* 33-bit difference; anything before the base clamps to zero. */
    if (hi < priv->td_BaseHi ||
        (hi == priv->td_BaseHi && lo < priv->td_BaseLo)) {
        FFTIME_SET_ZERO(t);
        return;
    }
    d = lo - priv->td_BaseLo;          /* wraps correctly mod 2^32 */
    /* 90 kHz -> us: d * 100 / 9, kept inside 32-bit intermediates. */
    q = d / 9UL;
    r = d - q * 9UL;
    qh = q >> 16;
    ql = q & 0xFFFFUL;
    t->ft_Hi = (LONG)((qh * 100UL) >> 16);
    t->ft_Lo = (qh * 100UL) << 16;
    FFTIME_ADD_USEC(t, ql * 100UL + (r * 100UL) / 9UL);
}

static void
TsQueuePes(struct TsDemuxPriv *priv, ULONG idx)
{
    struct TsStream *s;
    const UBYTE *p;
    ULONG hlen;
    ULONG len;
    struct TsOut *o;
    struct FFTime ts;

    s = &priv->td_Streams[idx];
    p = s->ts_Pes;
    len = s->ts_PesLen;
    s->ts_PesLen = 0;
    if (p == NULL || len < 9 || p[0] != 0 || p[1] != 0 || p[2] != 1) {
        return;
    }
    hlen = 9UL + (ULONG)p[8];
    if (hlen >= len) {
        return;
    }
    FFTIME_SET_NONE(&ts);
    /*
     * MPEG video: only the first PES after a seek is stamped, so
     * mpegvideo.codec restarts its frame clock at the right media
     * time instead of at zero.
     */
    if ((p[7] & 0x80) != 0 &&
        (s->ts_FourCC != TS_FOURCC_MPGV || priv->td_VidTsPending)) {
        ULONG hi;
        ULONG lo;

        hi = ((ULONG)p[9] >> 3) & 1UL;
        lo = ((((ULONG)p[9] >> 1) & 3UL) << 30) |
            ((ULONG)p[10] << 22) |
            (((ULONG)p[11] >> 1) << 15) |
            ((ULONG)p[12] << 7) |
            ((ULONG)p[13] >> 1);
        TsPtsToTime(priv, hi, lo, &ts);
        if (s->ts_FourCC == TS_FOURCC_MPGV) {
            priv->td_VidTsPending = 0;
        }
    }
    len -= hlen;
    o = (struct TsOut *)priv->td_Host->fh_Alloc(sizeof(struct TsOut) + len,
        MEMF_ANY);
    if (o == NULL) {
        return;
    }
    o->to_Next = NULL;
    o->to_Alloc = sizeof(struct TsOut) + len;
    o->to_Len = len;
    o->to_Pos = 0;
    FFTIME_COPY(&o->to_Ts, &ts);
    o->to_Stream = (UBYTE)idx;
    CopyMem((APTR)(p + hlen), (APTR)(o + 1), len);
    if (priv->td_OutTail != NULL) {
        priv->td_OutTail->to_Next = o;
    } else {
        priv->td_OutHead = o;
    }
    priv->td_OutTail = o;
}

static void
TsPesAppend(struct TsDemuxPriv *priv, struct TsStream *s,
    const UBYTE *data, ULONG len)
{
    ULONG cap;
    UBYTE *nb;

    if (s->ts_PesLen + len > s->ts_PesCap) {
        if (s->ts_PesLen + len > TS_PES_MAX) {
            s->ts_PesLen = 0;          /* corrupt or unbounded: resync */
            s->ts_Started = 0;
            return;
        }
        cap = (s->ts_PesCap != 0) ? s->ts_PesCap : 16384UL;
        while (cap < s->ts_PesLen + len) {
            cap <<= 1;
        }
        nb = (UBYTE *)priv->td_Host->fh_Alloc(cap, MEMF_ANY);
        if (nb == NULL) {
            s->ts_PesLen = 0;
            s->ts_Started = 0;
            return;
        }
        if (s->ts_Pes != NULL) {
            CopyMem((APTR)s->ts_Pes, (APTR)nb, s->ts_PesLen);
            priv->td_Host->fh_Free(s->ts_Pes, s->ts_PesCap);
        }
        s->ts_Pes = nb;
        s->ts_PesCap = cap;
    }
    CopyMem((APTR)data, (APTR)(s->ts_Pes + s->ts_PesLen), len);
    s->ts_PesLen += len;
}

static void
TsHandlePacket(struct TsDemuxPriv *priv, const UBYTE *pkt)
{
    const UBYTE *pl;
    UWORD pid;
    UBYTE pusi;
    ULONG plen;
    ULONG k;
    struct TsStream *s;

    pl = TsPayload(pkt, &pid, &pusi, &plen);
    if (pl == NULL) {
        return;
    }
    if (!priv->td_PmtDone) {
        if (pusi) {
            TsParsePsi(priv, pid, pl, plen);
        }
        return;
    }
    for (k = 0; k < priv->td_StreamCount; k++) {
        s = &priv->td_Streams[k];
        if (s->ts_Pid != pid) {
            continue;
        }
        if (pusi) {
            if (s->ts_Started && s->ts_PesLen > 0) {
                TsQueuePes(priv, k);
            }
            s->ts_Started = 1;
            s->ts_PesLen = 0;
        }
        if (s->ts_Started) {
            TsPesAppend(priv, s, pl, plen);
        }
        return;
    }
}

static void
TsFreeOut(struct TsDemuxPriv *priv)
{
    struct TsOut *o;
    struct TsOut *n;

    for (o = priv->td_OutHead; o != NULL; o = n) {
        n = o->to_Next;
        priv->td_Host->fh_Free(o, o->to_Alloc);
    }
    priv->td_OutHead = NULL;
    priv->td_OutTail = NULL;
}

/* ------------------------------------------------------------------ */
/* Configure-time scan of the file for PAT/PMT                         */
/* ------------------------------------------------------------------ */

static void
TsScanFile(struct TsDemuxPriv *priv, CONST_STRPTR path)
{
    BPTR fh;
    UBYTE *buf;
    LONG n;
    ULONG total;
    ULONG off;
    const UBYTE *pl;
    UWORD pid;
    UBYTE pusi;
    ULONG plen;

    if (path == NULL || DOSBase == NULL) {
        return;
    }
    buf = (UBYTE *)priv->td_Host->fh_Alloc(TS_SCAN_CHUNK, MEMF_ANY);
    if (buf == NULL) {
        return;
    }
    fh = Open((STRPTR)path, MODE_OLDFILE);
    if (fh != 0) {
        total = 0;
        while (!priv->td_PmtDone && total < TS_SCAN_MAX) {
            n = Read(fh, buf, (LONG)TS_SCAN_CHUNK);
            if (n < (LONG)TS_PACKET_SIZE) {
                break;
            }
            for (off = 0; off + TS_PACKET_SIZE <= (ULONG)n;
                 off += TS_PACKET_SIZE) {
                pl = TsPayload(buf + off, &pid, &pusi, &plen);
                if (pl != NULL && pusi) {
                    TsParsePsi(priv, pid, pl, plen);
                }
            }
            total += (ULONG)n;
        }
        Close(fh);
    }
    priv->td_Host->fh_Free(buf, TS_SCAN_CHUNK);
}

/*
 * PTS of the PES starting in this packet payload (pusi set), or 0.
 * Marker bits are checked to reject garbage.
 */
static LONG
TsPayloadPts(const UBYTE *pl, ULONG plen, ULONG *hi, ULONG *lo)
{
    if (plen < 14 || pl[0] != 0 || pl[1] != 0 || pl[2] != 1 ||
        (pl[7] & 0x80) == 0 || (pl[9] & 0xE0) != 0x20 ||
        (pl[9] & 1) == 0 || (pl[11] & 1) == 0 || (pl[13] & 1) == 0) {
        return 0;
    }
    *hi = ((ULONG)pl[9] >> 3) & 1UL;
    *lo = ((((ULONG)pl[9] >> 1) & 3UL) << 30) |
        ((ULONG)pl[10] << 22) |
        (((ULONG)pl[11] >> 1) << 15) |
        ((ULONG)pl[12] << 7) |
        ((ULONG)pl[13] >> 1);
    return 1;
}

/*
 * Scan len bytes from off for PES timestamps. The head pass sets the
 * timestamp base the way TsQueuePes would (first PTS of a stream that
 * is stamped: not MPEG video); every pass raises *maxHi:*maxLo.
 */
static void
TsScanPts(struct TsDemuxPriv *priv, BPTR fh, UBYTE *buf, ULONG off,
    ULONG len, UBYTE head, UBYTE *haveMax, ULONG *maxHi, ULONG *maxLo)
{
    LONG n;
    ULONG i;
    ULONG done;
    ULONG k;
    const UBYTE *pl;
    UWORD pid;
    UBYTE pusi;
    ULONG plen;
    ULONG hi;
    ULONG lo;
    UBYTE stamped;

    /* Packet-align on three consecutive sync bytes. */
    if (Seek(fh, (LONG)off, OFFSET_BEGINNING) == -1) {
        return;
    }
    n = Read(fh, buf, (LONG)TS_SCAN_CHUNK);
    if (n < (LONG)(TS_PACKET_SIZE * 3)) {
        return;
    }
    for (i = 0; i + TS_PACKET_SIZE * 2 < (ULONG)n; i++) {
        if (buf[i] == TS_SYNC && buf[i + TS_PACKET_SIZE] == TS_SYNC &&
            buf[i + TS_PACKET_SIZE * 2] == TS_SYNC) {
            break;
        }
    }
    if (i + TS_PACKET_SIZE * 2 >= (ULONG)n ||
        Seek(fh, (LONG)(off + i), OFFSET_BEGINNING) == -1) {
        return;
    }
    done = 0;
    while (done < len) {
        n = Read(fh, buf, (LONG)TS_SCAN_CHUNK);
        if (n < (LONG)TS_PACKET_SIZE) {
            break;
        }
        for (i = 0; i + TS_PACKET_SIZE <= (ULONG)n; i += TS_PACKET_SIZE) {
            pl = TsPayload(buf + i, &pid, &pusi, &plen);
            if (pl == NULL || !pusi || !TsPayloadPts(pl, plen, &hi, &lo)) {
                continue;
            }
            if (priv->td_PmtDone) {
                for (k = 0; k < priv->td_StreamCount; k++) {
                    if (priv->td_Streams[k].ts_Pid == pid) {
                        break;
                    }
                }
                if (k >= priv->td_StreamCount) {
                    continue;
                }
                stamped = (UBYTE)(priv->td_Streams[k].ts_FourCC !=
                    TS_FOURCC_MPGV);
            } else {
                /* Legacy layout: audio PES ids are stamped. */
                if (pl[3] < 0xC0 || pl[3] > 0xEF) {
                    continue;
                }
                stamped = (UBYTE)(pl[3] <= 0xDF);
            }
            if (head && stamped && !priv->td_HaveBase) {
                priv->td_BaseHi = hi;
                priv->td_BaseLo = lo;
                priv->td_HaveBase = 1;
            }
            if (!*haveMax || hi > *maxHi || (hi == *maxHi && lo > *maxLo)) {
                *maxHi = hi;
                *maxLo = lo;
                *haveMax = 1;
            }
        }
        done += (ULONG)n;
    }
}

/*
 * Duration for p_QueryDuration and the seek estimate: the demuxer is
 * push-fed, so read the file's head and tail once at Configure. Duration
 * = largest PTS near the end - timestamp base.
 */
static void
TsScanDuration(struct TsDemuxPriv *priv, CONST_STRPTR path)
{
    BPTR fh;
    UBYTE *buf;
    LONG size;
    UBYTE haveMax;
    ULONG maxHi;
    ULONG maxLo;
    struct FFTime t;

    FFTIME_SET_NONE(&priv->td_Duration);
    if (path == NULL || DOSBase == NULL) {
        return;
    }
    buf = (UBYTE *)priv->td_Host->fh_Alloc(TS_SCAN_CHUNK, MEMF_ANY);
    if (buf == NULL) {
        return;
    }
    fh = Open((STRPTR)path, MODE_OLDFILE);
    if (fh == 0) {
        priv->td_Host->fh_Free(buf, TS_SCAN_CHUNK);
        return;
    }
    Seek(fh, 0, OFFSET_END);
    size = Seek(fh, 0, OFFSET_BEGINNING);
    priv->td_FileSize = (size > 0) ? (ULONG)size : 0UL;
    haveMax = 0;
    maxHi = 0;
    maxLo = 0;
    TsScanPts(priv, fh, buf, 0UL, TS_PTS_SCAN, 1, &haveMax, &maxHi, &maxLo);
    if (priv->td_FileSize > TS_PTS_SCAN) {
        TsScanPts(priv, fh, buf, priv->td_FileSize - TS_PTS_SCAN,
            TS_PTS_SCAN, 0, &haveMax, &maxHi, &maxLo);
    }
    Close(fh);
    priv->td_Host->fh_Free(buf, TS_SCAN_CHUNK);

    if (priv->td_HaveBase && haveMax) {
        /* TsPtsToTime with the base already set: a pure difference. */
        TsPtsToTime(priv, maxHi, maxLo, &t);
        if (!FFTIME_IS_ZERO(&t)) {
            FFTIME_COPY(&priv->td_Duration, &t);
            priv->td_Host->fh_MulDivTime(&t, &priv->td_Duration, 1UL, 1000UL);
            priv->td_DurMs = (t.ft_Hi != 0) ? 0xFFFFFFFFUL : t.ft_Lo;
        }
    }
}

/* ------------------------------------------------------------------ */
/* Plugin entry points                                                 */
/* ------------------------------------------------------------------ */

static LONG FF_PLUGIN_ENTRY
TsProbe(struct FFHost *host, struct FFProbe *probe)
{
    const UBYTE *p;

    (void)host;
    if (probe == NULL || probe->fp_Header == NULL ||
        probe->fp_HeaderLen < TS_PACKET_SIZE * 2) {
        return 0;
    }
    p = (const UBYTE *)probe->fp_Header;
    if (probe->fp_HeaderLen >= TS_PACKET_SIZE * 3 &&
        p[0] == TS_SYNC && p[188] == TS_SYNC && p[376] == TS_SYNC) {
        probe->fp_Mime = (STRPTR)TS_MIME_MP2T;
        return 90;
    }
    if (p[0] == TS_SYNC && p[TS_PACKET_SIZE] == TS_SYNC) {
        probe->fp_Mime = (STRPTR)TS_MIME_MP2T;
        return 85;
    }
    return 0;
}

static struct FFInstance *FF_PLUGIN_ENTRY
TsOpen(struct FFHost *host)
{
    struct FFInstance *in;
    struct TsDemuxPriv *priv;

    if (host == NULL) {
        return NULL;
    }
    if (DOSBase == NULL) {
        DOSBase = (struct DosLibrary *)host->fh_DOSBase;
    }
    if (TsUtilityRefCount == 0) {
        UtilityBase = (struct Library *)host->fh_OpenLibrary(
            (CONST_STRPTR)"utility.library", 37);
        if (UtilityBase == NULL) {
            return NULL;
        }
    }
    in = (struct FFInstance *)host->fh_Alloc(sizeof(struct FFInstance),
        MEMF_CLEAR | MEMF_ANY);
    priv = (struct TsDemuxPriv *)host->fh_Alloc(sizeof(struct TsDemuxPriv),
        MEMF_CLEAR | MEMF_ANY);
    if (in == NULL || priv == NULL) {
        if (in != NULL) {
            host->fh_Free(in, sizeof(struct FFInstance));
        }
        if (priv != NULL) {
            host->fh_Free(priv, sizeof(struct TsDemuxPriv));
        }
        if (TsUtilityRefCount == 0 && UtilityBase != NULL) {
            host->fh_CloseLibrary((APTR)UtilityBase);
            UtilityBase = NULL;
        }
        return NULL;
    }
    priv->td_Host = host;
    in->fi_Plugin = &TsDemuxPlugin;
    in->fi_Host = host;
    in->fi_Private = priv;
    TsUtilityRefCount++;
    return in;
}

static LONG FF_PLUGIN_ENTRY
TsConfigure(struct FFInstance *inst, struct TagItem *tags)
{
    struct TsDemuxPriv *priv;
    ULONG *outfourcc;
    struct FFCodecSetup *outsetup;
    ULONG want;
    ULONG fourcc;
    ULONG k;

    if (inst == NULL || inst->fi_Private == NULL) {
        return -1;
    }
    priv = (struct TsDemuxPriv *)inst->fi_Private;
    if (!priv->td_PmtDone) {
        TsScanFile(priv, (CONST_STRPTR)GetTagData(FFT_Path, 0UL, tags));
    }
    if (!priv->td_Scanned) {
        priv->td_Scanned = 1;
        TsScanDuration(priv, (CONST_STRPTR)GetTagData(FFT_Path, 0UL, tags));
    }
    if (!priv->td_PmtDone) {
        /*
         * No path or no PMT in the first 2 MB: fall back to MPEG-1/2
         * video + MPEG audio and learn the PIDs from the stream.
         */
        priv->td_Legacy = 1;
    }
    want = GetTagData(FFT_TrackKind, 0UL, tags);
    fourcc = 0;
    if (priv->td_Legacy) {
        fourcc = (want == FFTK_AUDIO) ? TS_FOURCC_MPGA : TS_FOURCC_MPGV;
    } else {
        for (k = 0; k < priv->td_StreamCount; k++) {
            if (want == 0 || priv->td_Streams[k].ts_Kind == want) {
                fourcc = priv->td_Streams[k].ts_FourCC;
                break;
            }
        }
    }
    outfourcc = (ULONG *)GetTagData(FFT_TrackCodecFourCC, 0UL, tags);
    if (outfourcc != NULL) {
        *outfourcc = fourcc;
    }
    outsetup = (struct FFCodecSetup *)GetTagData(FFT_TrackCodecSetup,
        0UL, tags);
    if (outsetup != NULL) {
        outsetup->cs_CodecFourCC = fourcc;
        outsetup->cs_CodecTag = fourcc;
        outsetup->cs_BlockAlign = 0;
        outsetup->cs_ExtraData = NULL;
        outsetup->cs_ExtraDataLen = 0;
        outsetup->cs_Flags = 0;
    }
    return 0;
}

static LONG FF_PLUGIN_ENTRY
TsPush(struct FFInstance *inst, struct FFBuffer *buf)
{
    struct TsDemuxPriv *priv;
    const UBYTE *d;
    ULONG n;
    ULONG take;
    ULONG k;

    if (inst == NULL || inst->fi_Private == NULL || buf == NULL) {
        return -1;
    }
    priv = (struct TsDemuxPriv *)inst->fi_Private;
    if (priv->td_Legacy && !priv->td_PmtDone) {
        /* Learn the layout from the PSI in the data itself. */
        priv->td_StreamCount = 0;
    }
    d = (const UBYTE *)buf->fb_Data;
    n = (d != NULL) ? buf->fb_Size : 0UL;
    /* Finish a packet split across two Push() calls. */
    if (priv->td_CarryLen > 0 && n > 0) {
        take = TS_PACKET_SIZE - priv->td_CarryLen;
        if (take > n) {
            take = n;
        }
        CopyMem((APTR)d, (APTR)(priv->td_Carry + priv->td_CarryLen), take);
        priv->td_CarryLen += take;
        d += take;
        n -= take;
        if (priv->td_CarryLen == TS_PACKET_SIZE) {
            TsHandlePacket(priv, priv->td_Carry);
            priv->td_CarryLen = 0;
        }
    }
    while (n >= TS_PACKET_SIZE) {
        if (d[0] != TS_SYNC) {
            d++;                       /* resync byte by byte */
            n--;
            continue;
        }
        TsHandlePacket(priv, d);
        d += TS_PACKET_SIZE;
        n -= TS_PACKET_SIZE;
    }
    if (n > 0) {
        CopyMem((APTR)d, (APTR)priv->td_Carry, n);
        priv->td_CarryLen = n;
    }
    if (buf->fb_Flags & FFBF_EOF) {
        /* The last PES of each stream has no successor to close it. */
        for (k = 0; k < priv->td_StreamCount; k++) {
            if (priv->td_Streams[k].ts_Started &&
                priv->td_Streams[k].ts_PesLen > 0) {
                TsQueuePes(priv, k);
            }
        }
        priv->td_Eof = 1;
    }
    return 0;
}

static LONG FF_PLUGIN_ENTRY
TsPull(struct FFInstance *inst, struct FFBuffer *buf)
{
    struct TsDemuxPriv *priv;
    struct TsOut *o;
    ULONG len;
    struct TsStream *s;

    if (inst == NULL || inst->fi_Private == NULL || buf == NULL) {
        return -1;
    }
    priv = (struct TsDemuxPriv *)inst->fi_Private;
    o = priv->td_OutHead;
    if (o == NULL) {
        buf->fb_Size = 0;
        buf->fb_Flags = priv->td_Eof ? FFBF_EOF : 0;
        return 0;
    }
    if (buf->fb_Data == NULL || buf->fb_Size == 0) {
        buf->fb_Flags |= FFBF_ERROR;
        return -1;
    }
    /* A PES larger than the buffer goes out in pieces; only the first
     * carries the timestamp. */
    len = o->to_Len - o->to_Pos;
    if (len > buf->fb_Size) {
        len = buf->fb_Size;
    }
    CopyMem((APTR)((UBYTE *)(o + 1) + o->to_Pos), buf->fb_Data, len);
    buf->fb_Size = len;
    buf->fb_Type = FFBT_PACKET;
    buf->fb_Flags = 0;
    buf->fb_Stream = (UWORD)o->to_Stream;
    if (o->to_Pos == 0) {
        FFTIME_COPY(&buf->fb_Timestamp, &o->to_Ts);
    } else {
        FFTIME_SET_NONE(&buf->fb_Timestamp);
    }
    s = &priv->td_Streams[o->to_Stream];
    if (s->ts_Kind == FFTK_VIDEO) {
        buf->fb_Video.vf_Width = 0;
        buf->fb_Video.vf_Height = 0;
        buf->fb_Video.vf_PixelFormat = FFVF_NONE;
        buf->fb_Video.vf_FrameRateNum = 0;
        buf->fb_Video.vf_FrameRateDen = 0;
    } else {
        /* Compressed: the codec reads the real format from the stream. */
        buf->fb_Audio.af_SampleRate = 0;
        buf->fb_Audio.af_Channels = 0;
        buf->fb_Audio.af_Format = 0;
        buf->fb_Audio.af_Bits = 0;
    }
    o->to_Pos += len;
    if (o->to_Pos >= o->to_Len) {
        priv->td_OutHead = o->to_Next;
        if (priv->td_OutHead == NULL) {
            priv->td_OutTail = NULL;
        }
        priv->td_Host->fh_Free(o, o->to_Alloc);
    }
    return 0;
}

static void FF_PLUGIN_ENTRY
TsClose(struct FFInstance *inst)
{
    struct FFHost *host;
    struct TsDemuxPriv *priv;
    ULONG k;

    if (inst == NULL) {
        return;
    }
    host = inst->fi_Host;
    priv = (struct TsDemuxPriv *)inst->fi_Private;
    if (priv != NULL) {
        TsFreeOut(priv);
        for (k = 0; k < TS_MAX_STREAMS; k++) {
            if (priv->td_Streams[k].ts_Pes != NULL) {
                host->fh_Free(priv->td_Streams[k].ts_Pes,
                    priv->td_Streams[k].ts_PesCap);
            }
        }
        host->fh_Free(priv, sizeof(struct TsDemuxPriv));
    }
    host->fh_Free(inst, sizeof(struct FFInstance));

    if (TsUtilityRefCount > 0) {
        TsUtilityRefCount--;
        if (TsUtilityRefCount == 0 && UtilityBase != NULL) {
            host->fh_CloseLibrary((APTR)UtilityBase);
            UtilityBase = NULL;
        }
    }
}

/*
 * Stream enumeration (ABI v1): the streams found in the PMT at
 * Configure, video first. Without a PMT, the fixed legacy layout:
 * stream 0 MPEG video, stream 1 MPEG audio.
 */
static LONG FF_PLUGIN_ENTRY
TsQueryFormat(struct FFInstance *inst, struct TagItem *tags)
{
    struct TsDemuxPriv *priv;
    struct TagItem *iter;
    struct TagItem *t;
    ULONG *p;
    ULONG stream;
    ULONG count;

    if (inst == NULL || inst->fi_Private == NULL) {
        return -1;
    }
    priv = (struct TsDemuxPriv *)inst->fi_Private;
    if (tags == NULL) {
        return 0;
    }
    count = priv->td_Legacy ? 2UL : priv->td_StreamCount;
    stream = 0;
    iter = tags;
    while ((t = NextTagItem(&iter)) != NULL) {
        if (t->ti_Tag == FFT_StreamIndex) {
            stream = t->ti_Data;
            continue;
        }
        p = (ULONG *)t->ti_Data;
        if (p == NULL) {
            continue;
        }
        switch (t->ti_Tag) {
        case FFT_StreamCount:
            *p = count;
            break;
        case FFT_StreamKind:
            if (stream < count) {
                if (priv->td_Legacy) {
                    *p = (stream == 0) ? (ULONG)FFTK_VIDEO : (ULONG)FFTK_AUDIO;
                } else {
                    *p = (ULONG)priv->td_Streams[stream].ts_Kind;
                }
            }
            break;
        case FFT_StreamFourCC:
            if (stream < count) {
                if (priv->td_Legacy) {
                    *p = (stream == 0) ? TS_FOURCC_MPGV : TS_FOURCC_MPGA;
                } else {
                    *p = priv->td_Streams[stream].ts_FourCC;
                }
            }
            break;
        case FFT_SeekBytePos:
            *p = priv->td_SeekPos;
            break;
        default:
            break;
        }
    }
    return 0;
}

/*
 * Push-fed: reset the parser, compute a byte position and return
 * FFSEEK_RC_SOURCE so the engine byte-seeks the source there (it reads
 * FFT_SeekBytePos through TsQueryFormat). Time 0 is byte 0 (the replay
 * path rewinds the source itself as well). Other targets are placed
 * proportionally to the scanned duration, on a packet boundary; Push
 * resyncs on 0x47 anyway and each stream waits for a PES start.
 */
static LONG FF_PLUGIN_ENTRY
TsSeek(struct FFInstance *inst, const struct FFTime *time, ULONG flags)
{
    struct TsDemuxPriv *priv;
    ULONG k;
    struct FFTime t;
    struct FFTime b;
    ULONG ms;

    (void)flags;
    if (inst == NULL || inst->fi_Private == NULL || time == NULL) {
        return -1;
    }
    priv = (struct TsDemuxPriv *)inst->fi_Private;
    if (FFTIME_IS_ZERO(time) || FFTIME_IS_NEG(time)) {
        priv->td_SeekPos = 0;
        priv->td_VidTsPending = 0;
    } else {
        if (priv->td_DurMs == 0 || priv->td_FileSize == 0) {
            return -1;
        }
        priv->td_Host->fh_MulDivTime(&t, time, 1UL, 1000UL);
        ms = (t.ft_Hi != 0) ? 0xFFFFFFFFUL : t.ft_Lo;
        if (ms > priv->td_DurMs) {
            ms = priv->td_DurMs;
        }
        t.ft_Hi = 0;
        t.ft_Lo = ms;
        priv->td_Host->fh_MulDivTime(&b, &t, priv->td_FileSize,
            priv->td_DurMs);
        if (b.ft_Hi != 0 || b.ft_Lo > priv->td_FileSize) {
            b.ft_Lo = priv->td_FileSize;
        }
        priv->td_SeekPos = b.ft_Lo - (b.ft_Lo % TS_PACKET_SIZE);
        priv->td_VidTsPending = 1;
    }
    TsFreeOut(priv);
    for (k = 0; k < TS_MAX_STREAMS; k++) {
        priv->td_Streams[k].ts_PesLen = 0;
        priv->td_Streams[k].ts_Started = 0;
    }
    priv->td_CarryLen = 0;
    priv->td_Eof = 0;
    return FFSEEK_RC_SOURCE;
}

/* Duration from the Configure-time scan (see TsScanDuration). */
static LONG FF_PLUGIN_ENTRY
TsQueryDuration(struct FFInstance *inst, struct FFTime *duration)
{
    struct TsDemuxPriv *priv;

    if (inst == NULL || inst->fi_Private == NULL || duration == NULL) {
        return -1;
    }
    priv = (struct TsDemuxPriv *)inst->fi_Private;
    if (!priv->td_Scanned || FFTIME_IS_NONE(&priv->td_Duration)) {
        return -1;
    }
    FFTIME_COPY(duration, &priv->td_Duration);
    return 0;
}
