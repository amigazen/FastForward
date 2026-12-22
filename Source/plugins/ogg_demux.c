/*
 * SPDX-License-Identifier: BSD-2-Clause
 * SPDX-FileCopyrightText: Copyright 2026 amigazen project
 *
 * ogg.demux - Ogg page demuxer using Tremor's libogg-equivalent
 *
 * Tremor's framing.c subsumes libogg, but its public API is
 * pointer-based (ogg_sync_create / ogg_stream_create / ...) instead
 * of classic libogg's stack-allocated *_init forms. This source
 * sticks to the Tremor API so we can reuse the same bitwise.o /
 * framing.o objects that vorbis.codec already needs.
 *
 * Include path note: the smakefile adds INCLUDEDIR=/3rdparty/tremor
 * to this object's compile line, which is why we can write a bare
 * "ogg.h" rather than a '..'-rooted path (SAS/C rejects '..' in
 * #include directives).
 */

#include <exec/types.h>
#include <exec/memory.h>
#include <proto/exec.h>
#include <proto/dos.h>
#include <proto/utility.h>

#include <libraries/ffplugin.h>
#include <libraries/fastforward.h>
#include <fastforward/ff_string.h>
#define FF_LOG_COMPONENT "ogg.demux"
#include <fastforward/ff_log.h>

#include "ogg.h"
#include "ff_tremor_alloc.h"
#include "ff_tags.h"

#define OGG_MIME_APP   "application/ogg"
#define OGG_MIME_AUD   "audio/ogg"
#define OGG_FOURCC_VORB 0x766F7262UL  /* 'vorb' */
#define OGG_FOURCC_OPUS 0x6F707573UL  /* 'opus' */
#define OGG_FOURCC_FLAC 0x666C6163UL  /* 'flac' */

struct OggDemuxPriv {
    BPTR              file;
    STRPTR            path;
    /* Tremor's API hands back pointers; we just keep them here.
     * NULL means "not yet created". The page / packet structs are
     * filled by ogg_sync_pageout / ogg_stream_packetout each call
     * and reference internal Tremor buffers (which live as long as
     * the matching sync/stream state). */
    ogg_sync_state   *oy;
    ogg_stream_state *os;
    ogg_page          og;
    ogg_packet        op;
    ULONG             serial;
    ULONG             fourcc;
    UBYTE             stream_init;
    UBYTE             configured;
    UBYTE             eof;
    UBYTE             track_filter;
    /*
     * Seek / duration. Granule positions are read as raw page bytes
     * (Tremor's ogg_int64_t is 32-bit under SAS/C) for the duration;
     * after a seek ogg_page_granulepos is enough to restamp.
     */
    ULONG             rate;         /* granule units per second        */
    ULONG             preskip;      /* Opus pre-skip (48 kHz samples)  */
    ULONG             file_size;
    ULONG             last_gran_hi; /* last page granule (end of file) */
    ULONG             last_gran_lo;
    UBYTE             dur_known;
    UBYTE             seek_skip;    /* drop packets of first page      */
    UBYTE             ts_pending;   /* stamp next packet with ts       */
    UBYTE             pad2;
    struct FFTime     ts;
    struct FFTags     tags;         /* comment header metadata         */
    struct FFTagPic   pic;          /* METADATA_BLOCK_PICTURE cover art */
};

#define OGG_TAIL_SCAN 65536UL

struct DosLibrary *DOSBase = NULL;

/*
 * OggConfigure() calls GetTagData() (utility.library); lazy-open
 * utility.library on the first instance, drop on the last close,
 * matching the other demuxers in this folder.
 */
struct Library *UtilityBase = NULL;
static UWORD OggUtilityRefCount = 0;
/*
 * What ff_TremorHost points at: a copy holding only the allocator entry
 * points (library code, valid while the library is loaded). Pointing it
 * at a movie's own host would dangle once that movie closes.
 */
static struct FFHost OggTremorHost;

static CONST_STRPTR OggTypes[] = { OGG_MIME_APP, OGG_MIME_AUD, NULL };
const UBYTE version[] = "$VER: ogg.demux 0.1 (FastForward)";

static LONG FF_PLUGIN_ENTRY OggProbe(struct FFHost *host, struct FFProbe *probe);
static struct FFInstance *FF_PLUGIN_ENTRY OggOpen(struct FFHost *host);
static LONG FF_PLUGIN_ENTRY OggConfigure(struct FFInstance *inst, struct TagItem *tags);
static LONG FF_PLUGIN_ENTRY OggPush(struct FFInstance *inst, struct FFBuffer *buf);
static LONG FF_PLUGIN_ENTRY OggPull(struct FFInstance *inst, struct FFBuffer *buf);
static LONG FF_PLUGIN_ENTRY OggSeek(struct FFInstance *inst,
    const struct FFTime *time, ULONG flags);
static void FF_PLUGIN_ENTRY OggClose(struct FFInstance *inst);

static ULONG OggSniffFourCC(const UBYTE *p, LONG len);
static LONG  OggCopyPacket(struct OggDemuxPriv *priv, struct FFBuffer *buf);
static LONG FF_PLUGIN_ENTRY OggQueryDuration(struct FFInstance *inst,
    struct FFTime *out);
static LONG FF_PLUGIN_ENTRY OggQueryFormat(struct FFInstance *inst,
    struct TagItem *tags);

struct FFPlugin OggDemuxPlugin = {
    FF_PLUGIN_HEADER("org.amigazen.ogg.demux", FFK_DEMUX,
                     FFC_AUDIO | FFC_REENTRANT | FFC_SEEK, 0, 1),
    "Ogg container demuxer",
    OggTypes,
    OggProbe, OggOpen, OggConfigure,
    OggPush, OggPull, OggClose,
    NULL, OggSeek, OggQueryFormat, OggQueryDuration
};

static ULONG
OggLE32(const UBYTE *p)
{
    return (ULONG)p[0] | ((ULONG)p[1] << 8) |
           ((ULONG)p[2] << 16) | ((ULONG)p[3] << 24);
}

/*
 * Granule rate (and Opus pre-skip) from the identification packet.
 * Vorbis: rate LE32 at 12. Opus: granules are always 48 kHz, pre-skip
 * LE16 at 10. Ogg FLAC: STREAMINFO follows a 13-byte mapping header
 * and 4-byte block header; its 20-bit rate sits 10 bytes in.
 */
static void
OggParseIdHeader(struct OggDemuxPriv *priv, const UBYTE *p, LONG len)
{
    if (p == NULL) {
        return;
    }
    if (len >= 16 && p[0] == 1 && p[1] == 'v') {
        priv->rate = OggLE32(p + 12);
    } else if (len >= 12 && p[0] == 'O' && p[1] == 'p') {
        priv->rate = 48000UL;
        priv->preskip = (ULONG)p[10] | ((ULONG)p[11] << 8);
    } else if (len >= 30 && p[0] == 0x7F && p[1] == 'F') {
        priv->rate = ((ULONG)p[27] << 12) | ((ULONG)p[28] << 4) |
            ((ULONG)p[29] >> 4);
    }
}

/*
 * Duration: granule of the last page of our stream, from the final
 * OGG_TAIL_SCAN bytes of the file (page header: "OggS", granule LE64
 * at 6, serial LE32 at 14). -1 granules (no packet ends) are skipped.
 */
static void
OggScanTail(struct FFHost *host, struct OggDemuxPriv *priv, BPTR fh)
{
    UBYTE *tail;
    LONG end;
    ULONG start;
    LONG got;
    LONG i;

    Seek(fh, 0, OFFSET_END);
    end = Seek(fh, 0, OFFSET_BEGINNING);
    if (end <= 0) {
        return;
    }
    priv->file_size = (ULONG)end;
    start = (priv->file_size > OGG_TAIL_SCAN) ?
        priv->file_size - OGG_TAIL_SCAN : 0UL;
    tail = (UBYTE *)host->fh_Alloc(OGG_TAIL_SCAN, MEMF_ANY);
    if (tail == NULL) {
        return;
    }
    Seek(fh, (LONG)start, OFFSET_BEGINNING);
    got = Read(fh, tail, (LONG)OGG_TAIL_SCAN);
    for (i = 0; i + 27 <= got; i++) {
        if (tail[i] == 'O' && tail[i + 1] == 'g' && tail[i + 2] == 'g' &&
            tail[i + 3] == 'S' &&
            OggLE32(tail + i + 14) == priv->serial &&
            !(OggLE32(tail + i + 6) == 0xFFFFFFFFUL &&
              OggLE32(tail + i + 10) == 0xFFFFFFFFUL)) {
            priv->last_gran_lo = OggLE32(tail + i + 6);
            priv->last_gran_hi = OggLE32(tail + i + 10);
            priv->dur_known = 1;
        }
    }
    host->fh_Free(tail, OGG_TAIL_SCAN);
}

/* granule count -> media time (minus Opus pre-skip). */
static void
OggGranuleToTime(struct FFHost *host, struct OggDemuxPriv *priv,
    ULONG hi, ULONG lo, struct FFTime *out)
{
    struct FFTime g;

    g.ft_Hi = (LONG)hi;
    g.ft_Lo = lo;
    FFTIME_SUB_USEC(&g, priv->preskip);
    if (FFTIME_IS_NEG(&g)) {
        FFTIME_SET_ZERO(&g);
    }
    host->fh_MulDivTime(out, &g, FF_USEC_PER_SEC, priv->rate);
}

static LONG FF_PLUGIN_ENTRY
OggQueryDuration(struct FFInstance *inst, struct FFTime *out)
{
    struct OggDemuxPriv *priv;

    if (inst == NULL || inst->fi_Private == NULL || out == NULL) {
        return -1;
    }
    priv = (struct OggDemuxPriv *)inst->fi_Private;
    if (!priv->dur_known || priv->rate == 0) {
        return -1;
    }
    OggGranuleToTime(inst->fi_Host, priv, priv->last_gran_hi,
        priv->last_gran_lo, out);
    return 0;
}

static ULONG
OggSniffFourCC(const UBYTE *p, LONG len)
{
    if (p == NULL || len < 8) {
        return OGG_FOURCC_VORB;
    }
    if (p[0] == 'O' && p[1] == 'p' && p[2] == 'u' && p[3] == 's' &&
        p[4] == 'H' && p[5] == 'e' && p[6] == 'a' && p[7] == 'd') {
        return OGG_FOURCC_OPUS;
    }
    if (len >= 4 && p[0] == 'f' && p[1] == 'L' && p[2] == 'a' &&
        p[3] == 'C') {
        return OGG_FOURCC_FLAC;
    }
    if (len >= 7 && p[0] == 1 && p[1] == 'v' && p[2] == 'o' &&
        p[3] == 'r' && p[4] == 'b' && p[5] == 'i' && p[6] == 's') {
        return OGG_FOURCC_VORB;
    }
    return OGG_FOURCC_VORB;
}

static LONG FF_PLUGIN_ENTRY
OggProbe(struct FFHost *host, struct FFProbe *probe)
{
    const UBYTE *p;
    (void)host;
    if (probe == NULL || probe->fp_Header == NULL || probe->fp_HeaderLen < 4) {
        return 0;
    }
    p = (const UBYTE *)probe->fp_Header;
    if (p[0] == 'O' && p[1] == 'g' && p[2] == 'g' && p[3] == 'S') {
        probe->fp_Mime = (STRPTR)OGG_MIME_APP;
        return 82;
    }
    return 0;
}

static struct FFInstance *FF_PLUGIN_ENTRY
OggOpen(struct FFHost *host)
{
    struct FFInstance *in;
    struct OggDemuxPriv *priv;

    if (host == NULL) {
        return NULL;
    }
    if (DOSBase == NULL) {
        DOSBase = (struct DosLibrary *)host->fh_DOSBase;
    }
    /* Tremor calls _ogg_calloc / _ogg_free deep inside ogg_sync_create
     * etc.; under SAS/C those expand to the ff_tremor_* wrappers,
     * which need an FFHost. Publish an allocator-only copy into the
     * global before any Tremor entry point runs (see OggTremorHost). */
    if (ff_TremorHost == NULL) {
        OggTremorHost.fh_Version = host->fh_Version;
        OggTremorHost.fh_Size = (UWORD)sizeof(struct FFHost);
        OggTremorHost.fh_SysBase = host->fh_SysBase;
        OggTremorHost.fh_DOSBase = host->fh_DOSBase;
        OggTremorHost.fh_Alloc = host->fh_Alloc;
        OggTremorHost.fh_Free = host->fh_Free;
        ff_TremorHost = &OggTremorHost;
    }
    if (OggUtilityRefCount == 0) {
        UtilityBase = (struct Library *)host->fh_OpenLibrary(
            (CONST_STRPTR)"utility.library", 37);
        if (UtilityBase == NULL) {
            return NULL;
        }
    }
    in = (struct FFInstance *)host->fh_Alloc(sizeof(struct FFInstance),
        MEMF_CLEAR | MEMF_ANY);
    if (in == NULL) {
        if (OggUtilityRefCount == 0 && UtilityBase != NULL) {
            host->fh_CloseLibrary((APTR)UtilityBase);
            UtilityBase = NULL;
        }
        return NULL;
    }
    priv = (struct OggDemuxPriv *)host->fh_Alloc(sizeof(struct OggDemuxPriv),
        MEMF_CLEAR | MEMF_ANY);
    if (priv == NULL) {
        host->fh_Free(in, sizeof(struct FFInstance));
        if (OggUtilityRefCount == 0 && UtilityBase != NULL) {
            host->fh_CloseLibrary((APTR)UtilityBase);
            UtilityBase = NULL;
        }
        return NULL;
    }
    /* Tremor allocates the sync-state (and its buffer pool) for us. */
    priv->oy = ogg_sync_create();
    if (priv->oy == NULL) {
        host->fh_Free(priv, sizeof(struct OggDemuxPriv));
        host->fh_Free(in, sizeof(struct FFInstance));
        if (OggUtilityRefCount == 0 && UtilityBase != NULL) {
            host->fh_CloseLibrary((APTR)UtilityBase);
            UtilityBase = NULL;
        }
        return NULL;
    }
    in->fi_Plugin = &OggDemuxPlugin;
    in->fi_Host = host;
    in->fi_Private = priv;
    OggUtilityRefCount++;
    return in;
}

/*
 * Metadata: reassemble the second packet of the first logical stream
 * page by page from the file (independent of the Tremor state) and
 * parse it as a Vorbis comment header ("\3vorbis"), OpusTags, or an
 * Ogg FLAC VORBIS_COMMENT metadata block. The packet is read whole up
 * to OGG_TAG_MAX so cover art (METADATA_BLOCK_PICTURE, base64) that
 * spans many pages is found too. Leaves the file position undefined
 * (OggConfigure seeks back to 0).
 */
#define OGG_TAG_SCAN 65536UL    /* >= one page: 27 + 255 + 255 * 255 */
#define OGG_TAG_MAX  (FFTAG_PIC_MAX / 3UL * 4UL + 65536UL)

/* Grow the packet buffer *pk (*cap bytes, plen used) to need bytes. */
static int
OggGrow(struct FFHost *host, UBYTE **pk, ULONG *cap, ULONG plen, ULONG need)
{
    UBYTE *nb;
    ULONG nc;

    if (need <= *cap) {
        return 1;
    }
    if (need > OGG_TAG_MAX) {
        return 0;
    }
    nc = *cap * 2;
    if (nc < need) {
        nc = need;
    }
    if (nc > OGG_TAG_MAX) {
        nc = OGG_TAG_MAX;
    }
    nb = (UBYTE *)host->fh_Alloc(nc, MEMF_ANY);
    if (nb == NULL) {
        return 0;
    }
    if (plen > 0) {
        CopyMem((APTR)*pk, (APTR)nb, plen);
    }
    host->fh_Free(*pk, *cap);
    *pk = nb;
    *cap = nc;
    return 1;
}

static void
OggReadComments(struct FFHost *host, struct OggDemuxPriv *priv, BPTR fh)
{
    UBYTE *in;
    UBYTE *pk;
    UBYTE *b;
    LONG n;
    ULONG pos;
    ULONG nseg;
    ULONG body;
    ULONG data;
    ULONG i;
    ULONG lace;
    ULONG plen;
    ULONG cap;
    ULONG pkt;
    ULONG serial;
    int have_serial;
    int done;

    in = (UBYTE *)host->fh_Alloc(OGG_TAG_SCAN, MEMF_ANY);
    if (in == NULL) {
        return;
    }
    cap = OGG_TAG_SCAN;
    pk = (UBYTE *)host->fh_Alloc(cap, MEMF_ANY);
    if (pk == NULL) {
        host->fh_Free(in, OGG_TAG_SCAN);
        return;
    }
    pos = 0;
    pkt = 0;
    plen = 0;
    serial = 0;
    have_serial = 0;
    done = 0;
    while (!done) {
        if (Seek(fh, (LONG)pos, OFFSET_BEGINNING) == -1) {
            break;
        }
        n = Read(fh, in, 27);
        if (n != 27) {
            break;
        }
        if (in[0] != 'O' || in[1] != 'g' || in[2] != 'g' || in[3] != 'S') {
            /* resync: only within the first OGG_TAG_SCAN bytes */
            if (pos >= OGG_TAG_SCAN || Seek(fh, (LONG)pos,
                    OFFSET_BEGINNING) == -1) {
                break;
            }
            n = Read(fh, in, (LONG)OGG_TAG_SCAN);
            for (i = 1; n > 4 && i + 4 <= (ULONG)n; i++) {
                if (in[i] == 'O' && in[i + 1] == 'g' && in[i + 2] == 'g' &&
                    in[i + 3] == 'S') {
                    break;
                }
            }
            if (n <= 4 || i + 4 > (ULONG)n) {
                break;
            }
            pos += i;
            continue;
        }
        nseg = in[26];
        if (Read(fh, in + 27, (LONG)nseg) != (LONG)nseg) {
            break;
        }
        body = 0;
        for (i = 0; i < nseg; i++) {
            body += in[27 + i];
        }
        if (!have_serial) {
            serial = OggLE32(in + 14);
            have_serial = 1;
        }
        if (OggLE32(in + 14) != serial) {
            pos += 27 + nseg + body;
            continue;
        }
        b = in + 27 + nseg;
        if (Read(fh, b, (LONG)body) != (LONG)body) {
            break;
        }
        data = 0;
        for (i = 0; i < nseg && !done; i++) {
            lace = in[27 + i];
            if (pkt == 1) {
                if (OggGrow(host, &pk, &cap, plen, plen + lace)) {
                    CopyMem(b + data, pk + plen, lace);
                    plen += lace;
                } else {
                    done = 1;           /* too big: parse what we have */
                }
            }
            data += lace;
            if (lace < 255) {
                if (pkt == 1) {
                    done = 2;
                }
                pkt++;
            }
        }
        pos += 27 + nseg + body;
    }
    if (plen > 0) {
        if (plen > 7 && pk[0] == 3 && pk[1] == 'v' && pk[2] == 'o' &&
            pk[3] == 'r' && pk[4] == 'b' && pk[5] == 'i' && pk[6] == 's') {
            FFTagVorbis(&priv->tags, pk + 7, plen - 7);
            FFTagVorbisPic(host, &priv->pic, pk + 7, plen - 7);
        } else if (plen > 8 && pk[0] == 'O' && pk[1] == 'p' &&
            pk[2] == 'u' && pk[3] == 's' && pk[4] == 'T' && pk[5] == 'a' &&
            pk[6] == 'g' && pk[7] == 's') {
            FFTagVorbis(&priv->tags, pk + 8, plen - 8);
            FFTagVorbisPic(host, &priv->pic, pk + 8, plen - 8);
        } else if (plen > 4 && (pk[0] & 0x7F) == 4) {
            FFTagVorbis(&priv->tags, pk + 4, plen - 4);
        }
    }
    host->fh_Free(pk, cap);
    host->fh_Free(in, OGG_TAG_SCAN);
    if (priv->pic.tp_Buf != NULL) {
        FFPLogDebug(host, "cover art: %s %lu bytes type %lu",
            (ULONG)(priv->pic.tp_Pic.fp_Mime != NULL ?
                priv->pic.tp_Pic.fp_Mime : (STRPTR)"?"),
            priv->pic.tp_Pic.fp_Size, priv->pic.tp_Pic.fp_Type);
    }
}

/* FFMETA_* container metadata from the comment header. */
static LONG FF_PLUGIN_ENTRY
OggQueryFormat(struct FFInstance *inst, struct TagItem *tags)
{
    struct TagItem *iter;
    struct TagItem *t;

    if (inst == NULL || inst->fi_Private == NULL) {
        return -1;
    }
    iter = tags;
    while ((t = NextTagItem(&iter)) != NULL) {
        if (!FFTagPicQuery(&((struct OggDemuxPriv *)inst->fi_Private)->pic,
                t)) {
            FFTagQuery(&((struct OggDemuxPriv *)inst->fi_Private)->tags, t);
        }
    }
    return 0;
}

static LONG FF_PLUGIN_ENTRY
OggConfigure(struct FFInstance *inst, struct TagItem *tags)
{
    struct OggDemuxPriv *priv;
    STRPTR path;
    BPTR fh;
    UBYTE chunk[4096];
    unsigned char *buf;
    LONG n;
    ULONG *outfourcc;
    struct FFCodecSetup *outsetup;

    if (inst == NULL || inst->fi_Private == NULL) {
        return -1;
    }
    priv = (struct OggDemuxPriv *)inst->fi_Private;
    path = (STRPTR)GetTagData(FFT_Path, 0UL, tags);
    priv->track_filter = (UBYTE)GetTagData(FFT_TrackKind, 0UL, tags);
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
    priv->fourcc = OGG_FOURCC_VORB;

    /* Peek at the first page to discover the bitstream codec. We read
     * a chunk, hand it to Tremor's sync, pull a page, capture the
     * serial number, and inspect the first packet's signature. */
    n = Read(fh, chunk, 4096);
    if (n > 0) {
        buf = ogg_sync_bufferin(priv->oy, n);
        if (buf != NULL) {
            CopyMem(chunk, buf, (ULONG)n);
            ogg_sync_wrote(priv->oy, n);
        }
        if (ogg_sync_pageout(priv->oy, &priv->og) == 1) {
            priv->serial = ogg_page_serialno(&priv->og);
            priv->os = ogg_stream_create((int)priv->serial);
            if (priv->os != NULL) {
                priv->stream_init = 1;
                ogg_stream_pagein(priv->os, &priv->og);
                if (ogg_stream_packetout(priv->os, &priv->op) == 1) {
                    /* op.packet is an ogg_reference *. We need the
                     * actual bytes, so walk the reference's first
                     * buffer to get a contiguous prefix. The first
                     * fragment is always large enough for the codec
                     * signature (8 bytes at most). */
                    if (priv->op.packet != NULL &&
                        priv->op.packet->buffer != NULL) {
                        priv->fourcc = OggSniffFourCC(
                            priv->op.packet->buffer->data +
                            priv->op.packet->begin,
                            priv->op.bytes);
                        OggParseIdHeader(priv,
                            priv->op.packet->buffer->data +
                            priv->op.packet->begin,
                            priv->op.packet->length);
                    }
                    ogg_packet_release(&priv->op);
                }
            }
        }
    }
    if (priv->stream_init != 0) {
        OggScanTail(inst->fi_Host, priv, fh);
        OggReadComments(inst->fi_Host, priv, fh);
    }
    /* Reset back to the start so OggPull begins from the first page. */
    Seek(fh, 0, OFFSET_BEGINNING);
    ogg_sync_reset(priv->oy);
    if (priv->stream_init != 0 && priv->os != NULL) {
        ogg_stream_reset(priv->os);
    }
    priv->configured = 1;
    priv->eof = 0;

    outfourcc = (ULONG *)GetTagData(FFT_TrackCodecFourCC, 0UL, tags);
    if (outfourcc != NULL) {
        *outfourcc = priv->fourcc;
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
        outsetup->cs_CodecFourCC = priv->fourcc;
        outsetup->cs_CodecTag = priv->fourcc;
    }
    return 0;
}

static LONG FF_PLUGIN_ENTRY
OggPush(struct FFInstance *inst, struct FFBuffer *buf)
{
    (void)inst;
    (void)buf;
    return 0;
}

/* Copy the current packet's bytes into buf->fb_Data. Tremor packets
 * are reference-based and may span multiple ogg_buffer fragments, so
 * we walk priv->op.packet's chain. Returns 0 on success, -1 if the
 * caller's buffer is too small. */
static LONG
OggCopyPacket(struct OggDemuxPriv *priv, struct FFBuffer *buf)
{
    ogg_reference *r;
    UBYTE *dst;
    LONG total;

    total = (LONG)priv->op.bytes;
    if (buf->fb_Data == NULL || buf->fb_Size < (ULONG)total) {
        buf->fb_Flags |= FFBF_ERROR;
        return -1;
    }
    dst = (UBYTE *)buf->fb_Data;
    r = priv->op.packet;
    while (r != NULL && total > 0) {
        LONG n;

        n = r->length;
        if (n > total) n = total;
        if (r->buffer != NULL && r->buffer->data != NULL) {
            CopyMem(r->buffer->data + r->begin, dst, (ULONG)n);
        }
        dst += n;
        total -= n;
        r = r->next;
    }
    buf->fb_Size = (ULONG)priv->op.bytes;
    buf->fb_Type = FFBT_PACKET;
    buf->fb_Stream = 0;
    buf->fb_Flags = (priv->op.b_o_s != 0) ? FFBF_HEADER : 0;
    /* Only the first packet after a seek carries a time (from the
     * granule of the page before it); the codec counts from there. */
    if (priv->ts_pending) {
        FFTIME_COPY(&buf->fb_Timestamp, &priv->ts);
        buf->fb_Flags |= FFBF_DISCONT;
        priv->ts_pending = 0;
    } else {
        FFTIME_SET_NONE(&buf->fb_Timestamp);
    }
    buf->fb_Audio.af_SampleRate = 44100;
    buf->fb_Audio.af_Channels = 2;
    buf->fb_Audio.af_Format = FFAF_S16BE;
    buf->fb_Audio.af_Bits = 16;
    return 0;
}

static LONG FF_PLUGIN_ENTRY
OggPull(struct FFInstance *inst, struct FFBuffer *buf)
{
    struct OggDemuxPriv *priv;
    UBYTE chunk[4096];
    unsigned char *ob;
    LONG n;
    LONG got;
    LONG rc;

    if (inst == NULL || inst->fi_Private == NULL || buf == NULL) {
        return -1;
    }
    priv = (struct OggDemuxPriv *)inst->fi_Private;
    if (priv->configured == 0) {
        return -1;
    }

    while (1) {
        if (priv->os != NULL && !priv->seek_skip) {
            got = ogg_stream_packetout(priv->os, &priv->op);
            if (got == 1) {
                rc = OggCopyPacket(priv, buf);
                ogg_packet_release(&priv->op);
                return rc;
            }
        }

        n = Read(priv->file, chunk, 4096);
        if (n <= 0) {
            buf->fb_Size = 0;
            buf->fb_Flags |= FFBF_EOF;
            return 0;
        }
        ob = ogg_sync_bufferin(priv->oy, n);
        if (ob == NULL) {
            return -1;
        }
        CopyMem(chunk, ob, (ULONG)n);
        ogg_sync_wrote(priv->oy, n);

        /* Loop: after a seek pageout returns -1 while it resyncs on
         * "OggS", and one read may complete several pages. */
        while ((rc = ogg_sync_pageout(priv->oy, &priv->og)) != 0) {
            if (rc < 0) {
                continue;
            }
            if (priv->stream_init == 0) {
                priv->serial = ogg_page_serialno(&priv->og);
                priv->os = ogg_stream_create((int)priv->serial);
                if (priv->os == NULL) {
                    return -1;
                }
                priv->stream_init = 1;
            }
            if (priv->seek_skip) {
                /*
                 * After a seek, drop pages up to and including the
                 * first one of our stream with a granule: their
                 * packets may start mid-way. That granule is the
                 * exact time of the first packet that follows.
                 */
                if ((ULONG)ogg_page_serialno(&priv->og) == priv->serial &&
                    ogg_page_granulepos(&priv->og) != -1) {
                    OggGranuleToTime(inst->fi_Host, priv, 0UL,
                        (ULONG)ogg_page_granulepos(&priv->og), &priv->ts);
                    priv->ts_pending = 1;
                    priv->seek_skip = 0;
                }
                ogg_page_release(&priv->og);
                continue;
            }
            ogg_stream_pagein(priv->os, &priv->og);
            ogg_page_release(&priv->og);
        }
    }
}

static void FF_PLUGIN_ENTRY
OggClose(struct FFInstance *inst)
{
    struct FFHost *host;
    struct OggDemuxPriv *priv;

    if (inst == NULL) {
        return;
    }
    host = inst->fi_Host;
    priv = (struct OggDemuxPriv *)inst->fi_Private;
    if (priv != NULL) {
        if (priv->os != NULL) {
            ogg_stream_destroy(priv->os);
            priv->os = NULL;
        }
        if (priv->oy != NULL) {
            ogg_sync_destroy(priv->oy);
            priv->oy = NULL;
        }
        if (priv->file != 0) {
            Close(priv->file);
        }
        if (priv->path != NULL) {
            FreeMem(priv->path, FFStrLen(priv->path) + 1);
        }
        FFTagPicFree(host, &priv->pic);
        host->fh_Free(priv, sizeof(struct OggDemuxPriv));
    }
    host->fh_Free(inst, sizeof(struct FFInstance));

    if (OggUtilityRefCount > 0) {
        OggUtilityRefCount--;
        if (OggUtilityRefCount == 0 && UtilityBase != NULL) {
            host->fh_CloseLibrary((APTR)UtilityBase);
            UtilityBase = NULL;
        }
    }
}

/*
 * Reads the file itself, so the seek happens here (no
 * FFSEEK_RC_SOURCE). Target 0 rewinds (headers are re-sent). Any other
 * target estimates the byte position as target/duration * file size,
 * backed off a little so we tend to land before the target; Tremor's
 * sync then resyncs on the next "OggS" capture pattern, and Pull drops
 * the first whole page and stamps the next packet from its granule.
 */
static LONG FF_PLUGIN_ENTRY
OggSeek(struct FFInstance *inst, const struct FFTime *time, ULONG flags)
{
    struct OggDemuxPriv *priv;
    struct FFTime dur;
    struct FFTime t;
    ULONG tms;
    ULONG dms;
    ULONG pos;

    (void)flags;
    if (inst == NULL || inst->fi_Private == NULL || time == NULL) {
        return -1;
    }
    priv = (struct OggDemuxPriv *)inst->fi_Private;
    if (priv->file == 0 || priv->oy == NULL) {
        return -1;
    }
    pos = 0;
    if (!FFTIME_IS_ZERO(time) && !FFTIME_IS_NEG(time)) {
        if (OggQueryDuration(inst, &dur) != 0 || priv->file_size == 0) {
            return -1;
        }
        if (FFTIME_CMP(time, &dur) >= 0) {
            return -1;
        }
        /* ms keeps both operands in a ULONG for the ratio */
        inst->fi_Host->fh_MulDivTime(&t, time, 1UL, FF_USEC_PER_MSEC);
        tms = FFTIME_USEC_SAT(&t);
        inst->fi_Host->fh_MulDivTime(&t, &dur, 1UL, FF_USEC_PER_MSEC);
        dms = FFTIME_USEC_SAT(&t);
        if (dms == 0) {
            return -1;
        }
        FFTIME_SET_USEC(&t, priv->file_size);
        inst->fi_Host->fh_MulDivTime(&t, &t, tms, dms);
        pos = FFTIME_USEC_SAT(&t);
        /* back off ~8 KB (a page or two) to land at/before target */
        pos = (pos > 8192UL) ? pos - 8192UL : 0UL;
    }
    Seek(priv->file, (LONG)pos, OFFSET_BEGINNING);
    ogg_sync_reset(priv->oy);
    if (priv->stream_init != 0 && priv->os != NULL) {
        ogg_stream_reset(priv->os);
    }
    priv->eof = 0;
    priv->ts_pending = 0;
    priv->seek_skip = (UBYTE)(pos != 0 ? 1 : 0);
    return 0;
}
