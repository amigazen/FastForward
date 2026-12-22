/*
 * SPDX-License-Identifier: BSD-2-Clause
 * SPDX-FileCopyrightText: Copyright 2026 amigazen project
 */

/*
 * h264video_codec.c - H.264 / AVC video decoder plugin
 *                     (libavc, Apache-2.0: Source/3rdparty/libavc)
 *
 * Decodes H.264 Baseline / Main / High (8-bit 4:2:0) from:
 *   - MP4/MOV 'avc1'/'avc3' and Matroska V_MPEG4/ISO/AVC: packets are
 *     length-prefixed NAL units, cs_ExtraData is the avcC record
 *     (SPS/PPS and the NAL length size);
 *   - MPEG-TS: packets are Annex B (start-code prefixed) PES payloads.
 * Everything is converted to Annex B and queued; each Pull decodes
 * until one picture comes out (libavc consumes one picture per call).
 *
 * Timestamps: every packet's timestamp is remembered in a small ring
 * keyed by its position in the queue, and the ring slot is handed to
 * libavc as the picture tag. Pictures come out in display order with
 * their tag, so each frame gets the presentation time of the packet it
 * was coded in (TS/MKV PTS, MP4 DTS+ctts). Packets without a timestamp
 * fall back to previous frame + frame period.
 *
 * QoS: while the pipeline marks packets FFBF_HURRY, libavc runs in its
 * degrade mode (deblocking off, whole-pixel motion on non-reference
 * pictures), and packets whose
 * first slice is a non-reference B slice (nal_ref_idc 0) are dropped
 * before decoding. Nothing refers to those pictures, so the rest of
 * the stream decodes unchanged (libavc's own SKIP_B mode is disabled
 * upstream: it swallows the rest of the input buffer).
 *
 * Output is YUV420P (I420, stride = width) written by libavc straight
 * into the pull buffer. Built CPU=68020 (inline 32-bit multiplies);
 * refuses to open on a 68000.
 */

#include <exec/types.h>
#include <exec/memory.h>
#include <exec/execbase.h>
#include <proto/exec.h>
#include <proto/dos.h>

#include <libraries/ffplugin.h>
#include <fastforward/ff_string.h>
#define FF_LOG_COMPONENT "h264video.codec"
#include <fastforward/ff_log.h>

#include "ff_avcdec.h"

#define AVC_Q_INITIAL   (128UL * 1024UL)
#define AVC_Q_MAX       (4UL * 1024UL * 1024UL)
#define AVC_Q_PAD       16UL
#define AVC_HDR_MAX     1024UL
/* Packet timestamps remembered for tagging (power of two). */
#define AVC_TS_RING     64UL
/* Frame period when the demuxer gives no rate (25 fps). */
#define AVC_DEFAULT_RATE_NUM    25UL
#define AVC_DEFAULT_RATE_DEN    1UL
/* Give up on a Pull after this many decode calls without a picture. */
#define AVC_MAX_CALLS   24

struct AvcTsSlot {
    ULONG         ts_Pos;       /* stream offset where the packet starts */
    struct FFTime ts_Time;
};

struct AvcCodecPriv {
    struct FFHost        *cp_Host;       /* the instance's host (logging) */
    struct FFVideoFormat  cp_In;
    ffavc_t              *cp_Dec;
    UBYTE                 cp_SetupDone;
    UBYTE                 cp_NalLen;     /* 0: Annex B input, else 1..4 */
    UBYTE                 cp_Eof;
    UBYTE                 cp_Flushing;
    UBYTE                 cp_Flushed;
    UBYTE                 cp_Hurry;
    UBYTE                 cp_HaveLast;
    UBYTE                 cp_Pad;
    UBYTE                *cp_Q;          /* Annex B bytes */
    ULONG                 cp_QCap;
    ULONG                 cp_QLen;
    ULONG                 cp_QPos;
    ULONG                 cp_QBase;      /* stream offset of cp_Q[0] */
    UBYTE                 cp_Hdr[AVC_HDR_MAX];   /* SPS/PPS, Annex B */
    ULONG                 cp_HdrLen;
    struct AvcTsSlot      cp_Ts[AVC_TS_RING];
    ULONG                 cp_TsNext;     /* next ring sequence number */
    ULONG                 cp_TsSearch;   /* oldest sequence still useful */
    struct FFTime         cp_LastTs;
    ULONG                 cp_Skipped;
    ULONG                 cp_BadRun;
};

/* Kept for any DOS call; diagnostics go through <fastforward/ff_log.h>. */
struct DosLibrary *DOSBase = NULL;

static CONST_STRPTR AvcCodecTypes[] = {
    "avc1", "AVC1", "avc3", "h264", "H264", "x264", "X264",
    NULL
};

const UBYTE version[] =
    "$VER: h264video.codec 0.1 (FastForward, libavc)";

static LONG FF_PLUGIN_ENTRY AvcProbe(struct FFHost *host,
    struct FFProbe *probe);
static struct FFInstance *FF_PLUGIN_ENTRY AvcOpen(struct FFHost *host);
static LONG FF_PLUGIN_ENTRY AvcPush(struct FFInstance *inst,
    struct FFBuffer *buf);
static LONG FF_PLUGIN_ENTRY AvcPull(struct FFInstance *inst,
    struct FFBuffer *buf);
static void FF_PLUGIN_ENTRY AvcClose(struct FFInstance *inst);

struct FFPlugin AvcCodecPlugin = {
    FF_PLUGIN_HEADER("org.amigazen.h264video.codec", FFK_CODEC,
                     FFC_VIDEO | FFC_DRAIN, 0, 1),
    "H.264 / AVC video decoder (libavc)",
    AvcCodecTypes,
    AvcProbe, AvcOpen, NULL,
    AvcPush, AvcPull, AvcClose,
    NULL, NULL, NULL, NULL
};

#ifdef __SASC
/*
 * sc.lib helpers pulled in by libavc reference the C-startup hooks
 * _XCEXIT and __chkabort / _CXBRK. A DATA=FARONLY LoadSeg plugin has no
 * startup to define them and never reaches them, so provide empty
 * stubs (as ra288_codec.c and LibInit.c do). Defining them here also
 * keeps sc.lib's startup units (_construct.c) out of the link.
 */
int _XCEXIT(void)
{
    return 0;
}
void __regargs __chkabort(void) { }
void __regargs _CXBRK(void)     { }
#endif

static LONG FF_PLUGIN_ENTRY
AvcProbe(struct FFHost *host, struct FFProbe *probe)
{
    (void)host;
    (void)probe;
    return 0;
}

/* libavc allocations (ff_avcdec aligns them itself). */
static void *
AvcAlloc(void *ctx, UWORD32 size)
{
    struct FFHost *host;

    host = (struct FFHost *)ctx;
    return host->fh_Alloc((ULONG)size, MEMF_ANY);
}

static void
AvcFree(void *ctx, void *ptr, UWORD32 size)
{
    struct FFHost *host;

    host = (struct FFHost *)ctx;
    if (ptr != NULL) {
        host->fh_Free(ptr, (ULONG)size);
    }
}

static struct FFInstance *FF_PLUGIN_ENTRY
AvcOpen(struct FFHost *host)
{
    struct FFInstance *in;
    struct AvcCodecPriv *priv;

    if (host == NULL) {
        return NULL;
    }
    if (((*(struct ExecBase **)4L)->AttnFlags & AFF_68020) == 0) {
        return NULL;
    }
    if (DOSBase == NULL) {
        DOSBase = (struct DosLibrary *)host->fh_DOSBase;
    }

    in = (struct FFInstance *)host->fh_Alloc(sizeof(struct FFInstance),
        MEMF_CLEAR | MEMF_ANY);
    if (in == NULL) {
        return NULL;
    }
    priv = (struct AvcCodecPriv *)host->fh_Alloc(
        sizeof(struct AvcCodecPriv), MEMF_CLEAR | MEMF_ANY);
    if (priv == NULL) {
        host->fh_Free(in, sizeof(struct FFInstance));
        return NULL;
    }
    priv->cp_Dec = ffavc_create(AvcAlloc, AvcFree, (void *)host);
    if (priv->cp_Dec == NULL) {
        FFPLogError(host, "decoder create failed");
        host->fh_Free(priv, sizeof(struct AvcCodecPriv));
        host->fh_Free(in, sizeof(struct FFInstance));
        return NULL;
    }
    FFTIME_SET_NONE(&priv->cp_LastTs);
    priv->cp_Host = host;

    in->fi_Plugin = &AvcCodecPlugin;
    in->fi_Host = host;
    in->fi_Private = priv;
    return in;
}

/* ---- queue -------------------------------------------------------- */

static void
AvcQueueReset(struct AvcCodecPriv *priv)
{
    priv->cp_QBase += priv->cp_QLen;
    priv->cp_QLen = 0;
    priv->cp_QPos = 0;
}

/* Make room for len more bytes (plus padding). */
static int
AvcQueueReserve(struct FFHost *host, struct AvcCodecPriv *priv, ULONG len)
{
    ULONG keep;
    ULONG cap;
    UBYTE *nq;

    if (priv->cp_QPos > 0) {
        keep = priv->cp_QLen - priv->cp_QPos;
        if (keep > 0) {
            FFCopyBytes(priv->cp_Q + priv->cp_QPos, priv->cp_Q, keep);
        }
        priv->cp_QBase += priv->cp_QPos;
        priv->cp_QLen = keep;
        priv->cp_QPos = 0;
    }
    if (priv->cp_QLen + len + AVC_Q_PAD <= priv->cp_QCap) {
        return 0;
    }
    cap = (priv->cp_QCap != 0) ? priv->cp_QCap : AVC_Q_INITIAL;
    while (cap < priv->cp_QLen + len + AVC_Q_PAD) {
        cap <<= 1;
    }
    if (cap > AVC_Q_MAX) {
        return -1;
    }
    nq = (UBYTE *)host->fh_Alloc(cap, MEMF_ANY);
    if (nq == NULL) {
        return -1;
    }
    if (priv->cp_Q != NULL) {
        FFCopyBytes(priv->cp_Q, nq, priv->cp_QLen);
        host->fh_Free(priv->cp_Q, priv->cp_QCap);
    }
    priv->cp_Q = nq;
    priv->cp_QCap = cap;
    return 0;
}

static void
AvcQueuePut(struct AvcCodecPriv *priv, const UBYTE *data, ULONG len)
{
    FFCopyBytes(data, priv->cp_Q + priv->cp_QLen, len);
    priv->cp_QLen += len;
}

static void
AvcQueuePutStart(struct AvcCodecPriv *priv)
{
    UBYTE *p;

    p = priv->cp_Q + priv->cp_QLen;
    p[0] = 0;
    p[1] = 0;
    p[2] = 0;
    p[3] = 1;
    priv->cp_QLen += 4;
}

static void
AvcQueuePad(struct AvcCodecPriv *priv)
{
    FFFillBytes(priv->cp_Q + priv->cp_QLen, AVC_Q_PAD, 0);
}

/*
 * Append one packet. Length-prefixed NAL units (cp_NalLen != 0) are
 * rewritten with 4-byte start codes; Annex B input is copied as is.
 */
static int
AvcQueuePacket(struct FFHost *host, struct AvcCodecPriv *priv,
    const UBYTE *data, ULONG len)
{
    ULONG pos;
    ULONG nal;
    ULONG n;
    ULONG i;
    ULONG count;
    ULONG need;

    if (priv->cp_NalLen == 0) {
        if (AvcQueueReserve(host, priv, len) != 0) {
            return -1;
        }
        AvcQueuePut(priv, data, len);
        AvcQueuePad(priv);
        return 0;
    }
    n = (ULONG)priv->cp_NalLen;
    /* Count NALs first: each grows by 4 - n bytes. */
    count = 0;
    pos = 0;
    while (pos + n <= len) {
        nal = 0;
        for (i = 0; i < n; i++) {
            nal = (nal << 8) | (ULONG)data[pos + i];
        }
        pos += n;
        if (nal > len - pos) {
            nal = len - pos;
        }
        pos += nal;
        count++;
    }
    need = len + count * 4UL;
    if (AvcQueueReserve(host, priv, need) != 0) {
        return -1;
    }
    pos = 0;
    while (pos + n <= len) {
        nal = 0;
        for (i = 0; i < n; i++) {
            nal = (nal << 8) | (ULONG)data[pos + i];
        }
        pos += n;
        if (nal > len - pos) {
            nal = len - pos;
        }
        if (nal > 0) {
            AvcQueuePutStart(priv);
            AvcQueuePut(priv, data + pos, nal);
        }
        pos += nal;
    }
    AvcQueuePad(priv);
    return 0;
}

/* ---- headers ------------------------------------------------------ */

static void
AvcHdrPut(struct AvcCodecPriv *priv, const UBYTE *nal, ULONG len)
{
    if (len == 0 || priv->cp_HdrLen + 4 + len > AVC_HDR_MAX) {
        return;
    }
    priv->cp_Hdr[priv->cp_HdrLen++] = 0;
    priv->cp_Hdr[priv->cp_HdrLen++] = 0;
    priv->cp_Hdr[priv->cp_HdrLen++] = 0;
    priv->cp_Hdr[priv->cp_HdrLen++] = 1;
    FFCopyBytes(nal, priv->cp_Hdr + priv->cp_HdrLen, len);
    priv->cp_HdrLen += len;
}

/*
 * cs_ExtraData: an avcC record (version byte 1) sets the NAL length
 * size and gives SPS/PPS; anything else is taken as Annex B headers.
 */
static void
AvcParseExtra(struct AvcCodecPriv *priv, const UBYTE *ex, ULONG len)
{
    ULONG pos;
    ULONG cnt;
    ULONG nl;
    ULONG k;
    int set;

    priv->cp_HdrLen = 0;
    if (len >= 7 && ex[0] == 1) {
        priv->cp_NalLen = (UBYTE)((ex[4] & 3) + 1);
        pos = 5;
        for (set = 0; set < 2; set++) {
            if (pos >= len) {
                break;
            }
            cnt = (set == 0) ? (ULONG)(ex[pos] & 0x1F) : (ULONG)ex[pos];
            pos++;
            for (k = 0; k < cnt && pos + 2 <= len; k++) {
                nl = ((ULONG)ex[pos] << 8) | (ULONG)ex[pos + 1];
                pos += 2;
                if (nl > len - pos) {
                    break;
                }
                AvcHdrPut(priv, ex + pos, nl);
                pos += nl;
            }
        }
        FFPLogDebug(priv->cp_Host, "avcC nallen=%lu hdr=%lu",
            (ULONG)priv->cp_NalLen, (ULONG)priv->cp_HdrLen);
        return;
    }
    priv->cp_NalLen = 0;
    if (len <= AVC_HDR_MAX) {
        FFCopyBytes(ex, priv->cp_Hdr, len);
        priv->cp_HdrLen = len;
    }
}

static void
AvcQueueHeaders(struct FFHost *host, struct AvcCodecPriv *priv)
{
    if (priv->cp_HdrLen == 0) {
        return;
    }
    if (AvcQueueReserve(host, priv, priv->cp_HdrLen) == 0) {
        AvcQueuePut(priv, priv->cp_Hdr, priv->cp_HdrLen);
        AvcQueuePad(priv);
    }
}

/* ---- B-picture skipping ------------------------------------------- */

/* Minimal Exp-Golomb reader over the first bytes of a slice header. */
struct AvcBits {
    const UBYTE *b_Data;
    ULONG        b_Len;
    ULONG        b_Bit;
};

static ULONG
AvcGetBit(struct AvcBits *bs)
{
    ULONG v;

    if ((bs->b_Bit >> 3) >= bs->b_Len) {
        return 1;               /* past the end: terminate any ue(v) */
    }
    v = (ULONG)(bs->b_Data[bs->b_Bit >> 3] >> (7 - (bs->b_Bit & 7))) & 1UL;
    bs->b_Bit++;
    return v;
}

static ULONG
AvcGetUe(struct AvcBits *bs)
{
    ULONG zeros;
    ULONG zeros0;
    ULONG v;

    zeros = 0;
    while (AvcGetBit(bs) == 0 && zeros < 31) {
        zeros++;
    }
    zeros0 = zeros;
    v = 0;
    while (zeros > 0) {
        v = (v << 1) | AvcGetBit(bs);
        zeros--;
    }
    return ((ULONG)1 << zeros0) - 1UL + v;
}

/*
 * Is this packet (length-prefixed or Annex B) a picture nobody refers
 * to whose first slice is a B slice? Only the first VCL NAL is checked.
 */
static int
AvcIsDisposableB(struct AvcCodecPriv *priv, const UBYTE *d, ULONG len)
{
    ULONG pos;
    ULONG nal;
    ULONG n;
    ULONG i;
    ULONG start;
    ULONG type;
    ULONG st;
    struct AvcBits bs;

    pos = 0;
    n = (ULONG)priv->cp_NalLen;
    while (pos < len) {
        if (n != 0) {
            if (pos + n > len) {
                return 0;
            }
            nal = 0;
            for (i = 0; i < n; i++) {
                nal = (nal << 8) | (ULONG)d[pos + i];
            }
            start = pos + n;
            pos = start + nal;
        } else {
            /* next 00 00 01 */
            while (pos + 3 <= len &&
                !(d[pos] == 0 && d[pos + 1] == 0 && d[pos + 2] == 1)) {
                pos++;
            }
            if (pos + 3 > len) {
                return 0;
            }
            start = pos + 3;
            pos = start;
        }
        if (start >= len) {
            return 0;
        }
        type = (ULONG)(d[start] & 0x1F);
        if (type == 1 || type == 5) {
            if ((d[start] & 0x60) != 0 || type == 5) {
                return 0;               /* reference picture */
            }
            bs.b_Data = d + start + 1;
            bs.b_Len = len - start - 1;
            if (bs.b_Len > 16) {
                bs.b_Len = 16;
            }
            bs.b_Bit = 0;
            (void)AvcGetUe(&bs);        /* first_mb_in_slice */
            st = AvcGetUe(&bs);         /* slice_type */
            return (st == 1 || st == 6);
        }
    }
    return 0;
}

/* ---- push / pull -------------------------------------------------- */

static void
AvcTsReset(struct AvcCodecPriv *priv)
{
    priv->cp_TsSearch = priv->cp_TsNext;
    FFTIME_SET_NONE(&priv->cp_LastTs);
    priv->cp_HaveLast = 0;
}

static LONG FF_PLUGIN_ENTRY
AvcPush(struct FFInstance *inst, struct FFBuffer *buf)
{
    struct AvcCodecPriv *priv;
    struct FFHost *host;
    struct AvcTsSlot *slot;

    if (inst == NULL || inst->fi_Private == NULL || buf == NULL) {
        return -1;
    }
    priv = (struct AvcCodecPriv *)inst->fi_Private;
    host = inst->fi_Host;

    if (buf->fb_Type == FFBT_PACKET) {
        CopyMem((APTR)&buf->fb_Video, (APTR)&priv->cp_In,
            sizeof(struct FFVideoFormat));
    }
    if (priv->cp_SetupDone == 0) {
        priv->cp_SetupDone = 1;
        if (buf->fb_CodecSetup.cs_ExtraData != NULL &&
            buf->fb_CodecSetup.cs_ExtraDataLen > 0) {
            AvcParseExtra(priv,
                (const UBYTE *)buf->fb_CodecSetup.cs_ExtraData,
                buf->fb_CodecSetup.cs_ExtraDataLen);
        }
        AvcQueueHeaders(host, priv);
    }
    if ((buf->fb_Flags & FFBF_DISCONT) != 0) {
        /* Seek: drop everything but the stream headers. */
        AvcQueueReset(priv);
        ffavc_reset(priv->cp_Dec);
        priv->cp_Eof = 0;
        priv->cp_Flushing = 0;
        priv->cp_Flushed = 0;
        AvcTsReset(priv);
        AvcQueueHeaders(host, priv);
    }
    if ((buf->fb_Flags & FFBF_EOF) != 0) {
        priv->cp_Eof = 1;
    }
    if (buf->fb_Data == NULL || buf->fb_Size == 0) {
        return 0;
    }
    priv->cp_Hurry = (UBYTE)((buf->fb_Flags & FFBF_HURRY) != 0);
    /*
     * Behind: libavc degrade mode (no deblocking, whole-pixel motion for
     * non-reference pictures). Host count: 11-25% less decode work.
     * Back to full quality as soon as the pipeline stops hurrying.
     */
    ffavc_set_degrade(priv->cp_Dec, (priv->cp_Hurry != 0) ?
        FFAVC_DEGRADE_ALL : FFAVC_DEGRADE_NONE);
    if (priv->cp_Hurry != 0 && priv->cp_Dec->u4_header_done != 0 &&
        AvcIsDisposableB(priv, (const UBYTE *)buf->fb_Data,
            buf->fb_Size)) {
        priv->cp_Skipped++;
        return 0;
    }

    if (AvcQueuePacket(host, priv, (const UBYTE *)buf->fb_Data,
            buf->fb_Size) != 0) {
        /* Oversized: drop it rather than stall the stream. */
        return 0;
    }
    slot = &priv->cp_Ts[priv->cp_TsNext & (AVC_TS_RING - 1UL)];
    slot->ts_Pos = priv->cp_QBase + priv->cp_QLen;      /* packet end */
    FFTIME_COPY(&slot->ts_Time, &buf->fb_Timestamp);
    priv->cp_TsNext++;
    if (priv->cp_TsNext - priv->cp_TsSearch > AVC_TS_RING) {
        priv->cp_TsSearch = priv->cp_TsNext - AVC_TS_RING;
    }
    return 0;
}

/*
 * Tag for a decode call starting at stream offset pos: the sequence
 * number of the packet containing that byte. Ring slots hold each
 * packet's end offset, so the packet is the first whose end > pos.
 */
static ULONG
AvcTagFor(struct AvcCodecPriv *priv, ULONG pos)
{
    ULONG seq;
    struct AvcTsSlot *slot;

    for (seq = priv->cp_TsSearch; seq != priv->cp_TsNext; seq++) {
        slot = &priv->cp_Ts[seq & (AVC_TS_RING - 1UL)];
        if ((LONG)(slot->ts_Pos - pos) > 0) {
            priv->cp_TsSearch = seq;
            return seq;
        }
    }
    return 0xFFFFFFFFUL;
}

static void
AvcStampFrame(struct AvcCodecPriv *priv, struct FFHost *host,
    struct FFBuffer *buf, ULONG tag)
{
    struct FFTime off;
    struct AvcTsSlot *slot;
    ULONG num;
    ULONG den;
    ULONG w;
    ULONG h;

    w = priv->cp_Dec->u4_width;
    h = priv->cp_Dec->u4_height;
    buf->fb_Size = ffavc_frame_size(priv->cp_Dec);
    buf->fb_Type = FFBT_VIDEO;
    buf->fb_Flags = 0;
    CopyMem((APTR)&priv->cp_In, (APTR)&buf->fb_Video,
        sizeof(struct FFVideoFormat));
    buf->fb_Video.vf_Width = w;
    buf->fb_Video.vf_Height = h;
    buf->fb_Video.vf_PixelFormat = FFVF_YUV420P;
    buf->fb_Video.vf_Stride = w;

    num = priv->cp_In.vf_FrameRateNum;
    den = priv->cp_In.vf_FrameRateDen;
    if (num == 0 || den == 0) {
        num = AVC_DEFAULT_RATE_NUM;
        den = AVC_DEFAULT_RATE_DEN;
        buf->fb_Video.vf_FrameRateNum = num;
        buf->fb_Video.vf_FrameRateDen = den;
    }

    FFTIME_SET_NONE(&buf->fb_Timestamp);
    /* Tag still inside the ring window (not overwritten)? */
    if (tag != 0xFFFFFFFFUL && priv->cp_TsNext - tag <= AVC_TS_RING) {
        slot = &priv->cp_Ts[tag & (AVC_TS_RING - 1UL)];
        FFTIME_COPY(&buf->fb_Timestamp, &slot->ts_Time);
    }
    if (FFTIME_IS_NONE(&buf->fb_Timestamp)) {
        if (priv->cp_HaveLast != 0) {
            /* previous + one frame period (den / num seconds) */
            FFTIME_SET_USEC(&off, den);
            if (host->fh_MulDivTime != NULL) {
                host->fh_MulDivTime(&off, &off, FF_USEC_PER_SEC, num);
            }
            FFTIME_ADD(&buf->fb_Timestamp, &priv->cp_LastTs, &off);
        } else {
            FFTIME_SET_ZERO(&buf->fb_Timestamp);
        }
    }
    FFTIME_COPY(&priv->cp_LastTs, &buf->fb_Timestamp);
    priv->cp_HaveLast = 1;
}

static LONG FF_PLUGIN_ENTRY
AvcPull(struct FFInstance *inst, struct FFBuffer *buf)
{
    struct AvcCodecPriv *priv;
    struct FFHost *host;
    ffavc_t *dec;
    ULONG need;
    UBYTE *out;
    UWORD32 used;
    UWORD32 got;
    ULONG left;
    ULONG tag;
    WORD32 r;
    int calls;

    if (inst == NULL || inst->fi_Private == NULL || buf == NULL) {
        return -1;
    }
    priv = (struct AvcCodecPriv *)inst->fi_Private;
    host = inst->fi_Host;
    dec = priv->cp_Dec;
    got = 0;
    tag = 0xFFFFFFFFUL;

    for (calls = 0; calls < AVC_MAX_CALLS && got == 0; calls++) {
        out = NULL;
        need = ffavc_frame_size(dec);
        if (need != 0) {
            if (buf->fb_Data == NULL || buf->fb_Size < need) {
                FFPLogError(inst->fi_Host, "output buffer=%lu < need=%lu",
                    (ULONG)((buf->fb_Data != NULL) ? buf->fb_Size : 0),
                    (ULONG)need);
                buf->fb_Flags |= FFBF_ERROR;
                return -1;
            }
            out = (UBYTE *)buf->fb_Data;
        }
        left = priv->cp_QLen - priv->cp_QPos;
        if (left > 0 && priv->cp_Flushing == 0) {
            dec->u4_ts_in = AvcTagFor(priv, priv->cp_QBase + priv->cp_QPos);
            r = ffavc_decode(dec, priv->cp_Q + priv->cp_QPos, left, out,
                &used, &got);
            if (dec->u4_header_done != 0 && need == 0) {
                FFPLogDebug(inst->fi_Host, "SPS size=%lux%lu",
                    (ULONG)dec->u4_width, (ULONG)dec->u4_height);
            }
            if (r != FFAVC_OK || used == 0) {
                if (priv->cp_BadRun < 4) {
                    FFPLogWarn(inst->fi_Host, "decode error=%lx bytes=%lu",
                        (ULONG)dec->u4_last_error, (ULONG)left);
                }
                priv->cp_BadRun++;
                /* Nothing consumed: drop the rest of the queue. */
                used = (used != 0) ? used : left;
            } else {
                priv->cp_BadRun = 0;
            }
            if (used > left) {
                used = left;
            }
            priv->cp_QPos += used;
            /* Fewer than 4 bytes left cannot hold a NAL unit. */
            if (priv->cp_QLen - priv->cp_QPos < 4UL) {
                priv->cp_QPos = priv->cp_QLen;
            }
        } else if (priv->cp_Eof != 0 && priv->cp_Flushed == 0 &&
            out != NULL) {
            if (priv->cp_Flushing == 0) {
                priv->cp_Flushing = 1;
                ffavc_flush(dec);
            }
            r = ffavc_decode(dec, priv->cp_Q, 0, out, &used, &got);
            if (r != FFAVC_OK || got == 0) {
                priv->cp_Flushed = 1;
                got = 0;
                break;
            }
        } else {
            break;
        }
        if (got != 0) {
            tag = dec->u4_ts_out;
        }
    }

    if (got == 0) {
        buf->fb_Size = 0;
        buf->fb_Flags = 0;
        return 0;
    }
    AvcStampFrame(priv, host, buf, tag);
    if (priv->cp_QPos < priv->cp_QLen ||
        (priv->cp_Eof != 0 && priv->cp_Flushed == 0)) {
        buf->fb_Flags |= FFBF_MORE;
    }
    return 0;
}

static void FF_PLUGIN_ENTRY
AvcClose(struct FFInstance *inst)
{
    struct FFHost *host;
    struct AvcCodecPriv *priv;

    if (inst == NULL) {
        return;
    }
    host = inst->fi_Host;
    priv = (struct AvcCodecPriv *)inst->fi_Private;
    if (priv != NULL) {
        if (priv->cp_Dec != NULL) {
            ffavc_destroy(priv->cp_Dec);
        }
        if (priv->cp_Q != NULL) {
            host->fh_Free(priv->cp_Q, priv->cp_QCap);
        }
        if (priv->cp_Skipped != 0) {
            FFPLogDebug(host, "close skipped_b=%lu", priv->cp_Skipped);
        }
        host->fh_Free(priv, sizeof(struct AvcCodecPriv));
    }
    host->fh_Free(inst, sizeof(struct FFInstance));
}
