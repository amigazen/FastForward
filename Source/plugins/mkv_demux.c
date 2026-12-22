/*
 * SPDX-License-Identifier: BSD-2-Clause
 * SPDX-FileCopyrightText: Copyright 2026 amigazen project
 *
 * mkv_demux.c - Matroska / WebM demuxer (EBML read side)
 *
 * Clean-room EBML/Matroska parser from the public specification.
 *
 * Configure walks the Segment up to its first Cluster: Info gives the
 * TimecodeScale, Tracks gives each track's number, type, CodecID,
 * CodecPrivate (cs_ExtraData: avcC, AudioSpecificConfig, ...), video
 * size, audio rate/channels and DefaultDuration. Pull then walks the
 * Clusters flat: Cluster and BlockGroup are stepped into, Timecode sets
 * the cluster time, SimpleBlock / Block become packets, everything else
 * is skipped by its size. Unknown-size Clusters (live streams) work.
 * Laced blocks (Xiph, fixed, EBML) give one packet per frame.
 *
 * File access goes through a 32 KB read buffer: EBML headers are a few
 * bytes each, and an unbuffered dos Read() per byte is far too slow.
 * Offsets are 32-bit: files up to 4 GB.
 */

#include <exec/types.h>
#include <exec/memory.h>
#include <proto/exec.h>
#include <proto/dos.h>
#include <proto/utility.h>
#include <utility/tagitem.h>

#include <libraries/ffplugin.h>
#include <libraries/fastforward.h>

/* utility.library is opened per instance (see MkvOpen); Stricmp backs
 * FFStrEqualNoCase. Must be defined before ff_string.h. */
#define FF_USE_UTILITY
#include <fastforward/ff_string.h>
#define FF_LOG_COMPONENT "mkv.demux"
#include <fastforward/ff_log.h>
#include "ff_tags.h"

#define MKV_MIME        "video/x-matroska"
#define MKV_PROBE_SCORE 92

/* Element IDs, length-marker bits included (as written in the spec) */
#define MKV_ID_EBML          0x1A45DFA3UL
#define MKV_ID_SEGMENT       0x18538067UL
#define MKV_ID_INFO          0x1549A966UL
#define MKV_ID_TIMECODESCALE 0x2AD7B1UL
#define MKV_ID_TRACKS        0x1654AE6BUL
#define MKV_ID_TRACKENTRY    0xAEUL
#define MKV_ID_TRACKNUM      0xD7UL
#define MKV_ID_TRACKTYPE     0x83UL
#define MKV_ID_CODECID       0x86UL
#define MKV_ID_CODECPRIV     0x63A2UL
#define MKV_ID_DEFDURATION   0x23E383UL
#define MKV_ID_VIDEO         0xE0UL
#define MKV_ID_PIXWIDTH      0xB0UL
#define MKV_ID_PIXHEIGHT     0xBAUL
#define MKV_ID_AUDIO         0xE1UL
#define MKV_ID_SAMPLERATE    0xB5UL
#define MKV_ID_CHANNELS      0x9FUL
#define MKV_ID_BITDEPTH      0x6264UL
#define MKV_ID_CLUSTER       0x1F43B675UL
#define MKV_ID_TIMECODE      0xE7UL
#define MKV_ID_SIMPLEBLOCK   0xA3UL
#define MKV_ID_BLOCKGROUP    0xA0UL
#define MKV_ID_BLOCK         0xA1UL
#define MKV_ID_BLOCKDURATION 0x9BUL
#define MKV_ID_REFBLOCK      0xFBUL
#define MKV_ID_DURATION      0x4489UL
#define MKV_ID_SEEKHEAD      0x114D9B74UL
#define MKV_ID_SEEK          0x4DBBUL
#define MKV_ID_SEEKID        0x53ABUL
#define MKV_ID_SEEKPOS       0x53ACUL
#define MKV_ID_CUES          0x1C53BB6BUL
#define MKV_ID_CUEPOINT      0xBBUL
#define MKV_ID_CUETIME       0xB3UL
#define MKV_ID_CUETRACKPOS   0xB7UL
#define MKV_ID_CUETRACK      0xF7UL
#define MKV_ID_CUECLUSTERPOS 0xF1UL
#define MKV_ID_TITLE         0x7BA9UL
#define MKV_ID_LANGUAGE      0x22B59CUL
#define MKV_ID_LANGBCP47     0x22B59DUL
#define MKV_ID_TAGS          0x1254C367UL
#define MKV_ID_TAG           0x7373UL
#define MKV_ID_TARGETS       0x63C0UL
#define MKV_ID_TARGETTYPEVAL 0x68CAUL
#define MKV_ID_TAGTRACKUID   0x63C5UL
#define MKV_ID_TAGEDITIONUID 0x63C9UL
#define MKV_ID_TAGCHAPTERUID 0x63C4UL
#define MKV_ID_TAGATTACHUID  0x63C6UL
#define MKV_ID_SIMPLETAG     0x67C8UL
#define MKV_ID_TAGNAME       0x45A3UL
#define MKV_ID_TAGSTRING     0x4487UL

#define MKV_SIZE_UNKNOWN  0xFFFFFFFFUL

#define MKV_TRACK_VIDEO   1
#define MKV_TRACK_AUDIO   2
#define MKV_TRACK_SUBTITLE 0x11
#define MKV_MAX_TRACKS    8

#define MKV_RBUF_SIZE     32768UL
#define MKV_PRIV_MAX      65536UL
#define MKV_MAX_LACE      64
#define MKV_MAX_CUES      4096UL   /* decimated beyond this */

#define MKV_FOURCC_MPGV   0x6D706776UL   /* 'mpgv' */
#define MKV_FOURCC_MP3    0x6D703320UL   /* 'mp3 ' */
#define MKV_FOURCC_MP2    0x6D703220UL   /* 'mp2 ' */
#define MKV_FOURCC_MP1    0x6D703120UL   /* 'mp1 ' */
#define MKV_FOURCC_VORB   0x766F7262UL   /* 'vorb' */
#define MKV_FOURCC_OPUS   0x6F707573UL   /* 'opus' */
#define MKV_FOURCC_FLAC   0x666C6163UL   /* 'flac' */
#define MKV_FOURCC_AC3    0x61632D33UL   /* 'ac-3' */
#define MKV_FOURCC_AAC    0x61616320UL   /* 'aac ' */
#define MKV_FOURCC_TWOS   0x74776F73UL   /* 'twos' */
#define MKV_FOURCC_SOWT   0x736F7774UL   /* 'sowt' */
#define MKV_FOURCC_AVC1   0x61766331UL   /* 'avc1' */
#define MKV_FOURCC_MP4V   0x6D703476UL   /* 'mp4v' */
#define MKV_FOURCC_NONE   0x3F3F3F3FUL   /* '????' */

struct MkvTrack {
    ULONG  number;
    ULONG  type;
    ULONG  fourcc;
    STRPTR codec_id;
    UBYTE *priv_data;       /* CodecPrivate */
    ULONG  priv_len;
    ULONG  def_duration;    /* ns per frame, 0 if unknown */
    ULONG  width;
    ULONG  height;
    ULONG  rate;
    ULONG  channels;
    ULONG  bits;
    UBYTE  lang[12];        /* Language / LanguageBCP47, "" if absent */
};

struct MkvDemuxPriv {
    struct FFHost *host;    /* the instance's host, for diagnostics */
    ULONG  big_blocks;      /* blocks skipped as larger than the buffer */
    BPTR   file;
    STRPTR path;
    ULONG  track_filter;
    ULONG  track_count;
    struct MkvTrack tracks[MKV_MAX_TRACKS];
    ULONG  audio_track;
    ULONG  video_track;
    ULONG  timecode_scale;
    ULONG  cluster_time;
    ULONG  first_cluster;   /* file offset of the first Cluster */
    ULONG  seg_start;       /* file offset of Segment data: SeekHead and
                             * Cue positions are relative to it */
    ULONG  cues_pos;        /* file offset of Cues, 0 if unknown */
    ULONG  tags_pos;        /* file offset of Tags (SeekHead), 0 if none */
    ULONG  tags_done;       /* file offset of the Tags already parsed */
    UBYTE  tags_lowlevel;   /* a Tag below TargetTypeValue 50 was seen */
    UBYTE  tags_albtitle;   /* ALBUM came from a level >= 50 TITLE */
    UBYTE  pad2[2];
    struct FFTags tags;     /* FFMETA_* container metadata */
    ULONG  duration_tc;     /* Info Duration in TimecodeScale units */
    UBYTE  has_duration;
    UBYTE  cues_loaded;     /* 1 = tried (cue_count may still be 0) */
    UBYTE  pad1[2];
    ULONG *cue_time;        /* cue points of the seek track: timecode */
    ULONG *cue_off;         /* ... and Cluster file offset */
    ULONG  cue_count;
    UBYTE  configured;
    UBYTE  eof;
    UBYTE  lace_key;
    UBYTE  pad;
    /* buffered reader */
    UBYTE *rbuf;
    ULONG  rbuf_pos;        /* file offset of rbuf[0] */
    ULONG  rbuf_len;
    ULONG  pos;             /* current file offset */
    /* pending laced frames */
    UBYTE *lace_buf;
    ULONG  lace_cap;
    ULONG  lace_count;
    ULONG  lace_next;
    ULONG  lace_track;
    LONG   lace_tc;
    ULONG  lace_size[MKV_MAX_LACE];
    ULONG  lace_off[MKV_MAX_LACE];
};

struct DosLibrary *DOSBase = NULL;
struct Library *UtilityBase = NULL;
static UWORD MkvUtilityRefCount = 0;


static CONST_STRPTR MkvTypes[] = { MKV_MIME, "video/webm", NULL };

const UBYTE version[] = "$VER: mkv.demux 0.2 (FastForward)";

static LONG FF_PLUGIN_ENTRY MkvProbe(struct FFHost *host, struct FFProbe *probe);
static struct FFInstance *FF_PLUGIN_ENTRY MkvOpen(struct FFHost *host);
static LONG FF_PLUGIN_ENTRY MkvConfigure(struct FFInstance *inst, struct TagItem *tags);
static LONG FF_PLUGIN_ENTRY MkvPush(struct FFInstance *inst, struct FFBuffer *buf);
static LONG FF_PLUGIN_ENTRY MkvPull(struct FFInstance *inst, struct FFBuffer *buf);
static void FF_PLUGIN_ENTRY MkvClose(struct FFInstance *inst);
static LONG FF_PLUGIN_ENTRY MkvSeek(struct FFInstance *inst,
    const struct FFTime *time, ULONG flags);
static LONG FF_PLUGIN_ENTRY MkvQueryFormat(struct FFInstance *inst,
    struct TagItem *tags);
static LONG FF_PLUGIN_ENTRY MkvQueryDuration(struct FFInstance *inst,
    struct FFTime *duration);
static void MkvFreeCues(struct MkvDemuxPriv *priv);
static struct MkvTrack *MkvFindTrack(struct MkvDemuxPriv *priv, ULONG number,
    ULONG *index);

struct FFPlugin MkvDemuxPlugin = {
    FF_PLUGIN_HEADER("org.amigazen.mkv.demux", FFK_DEMUX,
                     FFC_AUDIO | FFC_VIDEO | FFC_REENTRANT | FFC_SEEK, 0, 1),
    "Matroska / WebM demuxer",
    MkvTypes,
    MkvProbe, MkvOpen, MkvConfigure,
    MkvPush, MkvPull, MkvClose,
    NULL, MkvSeek, MkvQueryFormat, MkvQueryDuration
};

/* ---- buffered reader ----------------------------------------------- */

static void
MkvSeekTo(struct MkvDemuxPriv *priv, ULONG pos)
{
    priv->pos = pos;
}

/* Read len bytes at the current position. Returns the bytes read. */
static ULONG
MkvRead(struct MkvDemuxPriv *priv, UBYTE *dst, ULONG len)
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
        /* Large reads go straight to the destination. */
        if (len - done >= MKV_RBUF_SIZE) {
            got = Read(priv->file, dst + done, (LONG)(len - done));
            if (got <= 0) {
                break;
            }
            done += (ULONG)got;
            priv->pos += (ULONG)got;
            continue;
        }
        got = Read(priv->file, priv->rbuf, (LONG)MKV_RBUF_SIZE);
        if (got <= 0) {
            priv->rbuf_len = 0;
            break;
        }
        priv->rbuf_pos = priv->pos;
        priv->rbuf_len = (ULONG)got;
    }
    return done;
}

static LONG
MkvByte(struct MkvDemuxPriv *priv, UBYTE *b)
{
    return (MkvRead(priv, b, 1) == 1) ? 0 : -1;
}

/* Element ID: 1-4 bytes, length marker kept (spec form). */
static LONG
MkvReadId(struct MkvDemuxPriv *priv, ULONG *id)
{
    UBYTE b;
    ULONG val;
    ULONG len;
    ULONG i;

    if (MkvByte(priv, &b) != 0) {
        return -1;
    }
    if (b & 0x80) {
        len = 1;
    } else if (b & 0x40) {
        len = 2;
    } else if (b & 0x20) {
        len = 3;
    } else if (b & 0x10) {
        len = 4;
    } else {
        return -1;                      /* not an element: corrupt */
    }
    val = (ULONG)b;
    for (i = 1; i < len; i++) {
        if (MkvByte(priv, &b) != 0) {
            return -1;
        }
        val = (val << 8) | (ULONG)b;
    }
    *id = val;
    return 0;
}

/*
 * Data size / vint: 1-8 bytes, marker removed. All value bits set means
 * unknown size (MKV_SIZE_UNKNOWN); values over 32 bits are treated so too.
 */
static LONG
MkvReadSize(struct MkvDemuxPriv *priv, ULONG *value)
{
    UBYTE b;
    UBYTE mask;
    ULONG len;
    ULONG i;
    ULONG val;
    ULONG hi;
    int allones;

    if (MkvByte(priv, &b) != 0) {
        return -1;
    }
    mask = 0x80;
    len = 1;
    while (len <= 8 && (b & mask) == 0) {
        mask >>= 1;
        len++;
    }
    if (len > 8) {
        return -1;
    }
    val = (ULONG)(b & (UBYTE)(mask - 1));
    allones = (val == (ULONG)(UBYTE)(mask - 1));
    hi = 0;
    for (i = 1; i < len; i++) {
        if (MkvByte(priv, &b) != 0) {
            return -1;
        }
        if (b != 0xFF) {
            allones = 0;
        }
        hi |= val >> 24;
        val = (val << 8) | (ULONG)b;
    }
    *value = (allones || hi != 0) ? MKV_SIZE_UNKNOWN : val;
    return 0;
}

/* Unsigned integer element of size bytes. */
static ULONG
MkvReadUInt(struct MkvDemuxPriv *priv, ULONG size)
{
    UBYTE b;
    ULONG v;

    v = 0;
    while (size > 0) {
        if (MkvByte(priv, &b) != 0) {
            break;
        }
        v = (v << 8) | (ULONG)b;
        size--;
    }
    return v;
}

/*
 * Float element (4 or 8 byte IEEE) to an integer without the FPU:
 * enough for SamplingFrequency.
 */
static ULONG
MkvReadFloatInt(struct MkvDemuxPriv *priv, ULONG size)
{
    UBYTE d[8];
    ULONG hi;
    ULONG lo;
    LONG ex;
    ULONG mant;

    if (size != 4 && size != 8) {
        MkvSeekTo(priv, priv->pos + size);
        return 0;
    }
    if (MkvRead(priv, d, size) != size) {
        return 0;
    }
    hi = ((ULONG)d[0] << 24) | ((ULONG)d[1] << 16) | ((ULONG)d[2] << 8) |
        (ULONG)d[3];
    if (size == 4) {
        ex = (LONG)((hi >> 23) & 0xFF) - 127;
        mant = (hi & 0x7FFFFFUL) | 0x800000UL;
        if (ex < 0 || ex > 31) {
            return 0;
        }
        return (ex >= 23) ? (mant << (ex - 23)) : (mant >> (23 - ex));
    }
    lo = ((ULONG)d[4] << 24) | ((ULONG)d[5] << 16) | ((ULONG)d[6] << 8) |
        (ULONG)d[7];
    ex = (LONG)((hi >> 20) & 0x7FF) - 1023;
    /* top 32 mantissa bits: implicit 1, 20 bits of hi, 11 of lo */
    mant = 0x80000000UL | ((hi & 0xFFFFFUL) << 11) | (lo >> 21);
    if (ex < 0 || ex > 31) {
        return 0;
    }
    return mant >> (31 - ex);
}

static STRPTR
MkvReadString(struct MkvDemuxPriv *priv, ULONG size)
{
    STRPTR s;

    if (size > 256) {
        MkvSeekTo(priv, priv->pos + size);
        return NULL;
    }
    s = (STRPTR)AllocMem(size + 1, MEMF_ANY | MEMF_CLEAR);
    if (s != NULL) {
        MkvRead(priv, (UBYTE *)s, size);
    } else {
        MkvSeekTo(priv, priv->pos + size);
    }
    return s;
}

/*
 * Read up to cap bytes of a size-byte element into dst and skip the
 * rest. Returns the bytes stored (not NUL-terminated).
 */
static ULONG
MkvReadText(struct MkvDemuxPriv *priv, ULONG size, UBYTE *dst, ULONG cap)
{
    ULONG end;
    ULONG n;

    end = priv->pos + size;
    n = (size < cap) ? size : cap;
    n = MkvRead(priv, dst, n);
    MkvSeekTo(priv, end);
    return n;
}

/* ---- track headers ------------------------------------------------ */

static ULONG
MkvCodecIdToFourCC(CONST_STRPTR cid)
{
    if (cid == NULL) {
        return MKV_FOURCC_NONE;
    }
    if (FFStrEqualNoCase(cid, (STRPTR)"V_MPEG4/ISO/AVC")) {
        return MKV_FOURCC_AVC1;
    }
    if (FFStrEqualNoCase(cid, (STRPTR)"V_MPEG4/ISO/ASP") ||
        FFStrEqualNoCase(cid, (STRPTR)"V_MPEG4/ISO/SP") ||
        FFStrEqualNoCase(cid, (STRPTR)"V_MPEG4/ISO/AP")) {
        return MKV_FOURCC_MP4V;
    }
    if (FFStrEqualNoCase(cid, (STRPTR)"V_MPEG1") ||
        FFStrEqualNoCase(cid, (STRPTR)"V_MPEG2")) {
        return MKV_FOURCC_MPGV;
    }
    if (FFStrEqualNoCase(cid, (STRPTR)"A_MPEG/L3")) {
        return MKV_FOURCC_MP3;
    }
    if (FFStrEqualNoCase(cid, (STRPTR)"A_MPEG/L2")) {
        return MKV_FOURCC_MP2;
    }
    if (FFStrEqualNoCase(cid, (STRPTR)"A_MPEG/L1")) {
        return MKV_FOURCC_MP1;
    }
    if (FFStrEqualNoCase(cid, (STRPTR)"A_VORBIS")) {
        return MKV_FOURCC_VORB;
    }
    if (FFStrEqualNoCase(cid, (STRPTR)"A_OPUS")) {
        return MKV_FOURCC_OPUS;
    }
    if (FFStrEqualNoCase(cid, (STRPTR)"A_FLAC")) {
        return MKV_FOURCC_FLAC;
    }
    if (FFStrEqualNoCase(cid, (STRPTR)"A_ALAC")) {
        return 0x616C6163UL;                    /* 'alac' (cookie in CodecPrivate) */
    }
    if (FFStrEqualNoCase(cid, (STRPTR)"A_AC3")) {
        return MKV_FOURCC_AC3;
    }
    /* A_AAC, A_AAC/MPEG4/LC, A_AAC/MPEG2/LC/SBR, ... */
    if (cid[0] == 'A' && cid[1] == '_' && cid[2] == 'A' && cid[3] == 'A' &&
        cid[4] == 'C') {
        return MKV_FOURCC_AAC;
    }
    if (FFStrEqualNoCase(cid, (STRPTR)"A_PCM/INT/LIT")) {
        /*
         * Matroska little-endian PCM follows the WAVE rules (8-bit is
         * unsigned, wider is signed), which is what pcm.codec does for
         * the WAVE PCM tag; 'sowt' would read 8-bit as signed.
         */
        return 0x57410001UL;
    }
    if (FFStrEqualNoCase(cid, (STRPTR)"A_PCM/INT/BIG")) {
        return MKV_FOURCC_TWOS;
    }
    /*
     * Matroska float PCM is little-endian IEEE (BitDepth 32 or 64);
     * the WAVE float tag fourcc tells pcm.codec exactly that. The
     * integer variants above cover 8/16/24/32-bit via af_Bits.
     */
    if (FFStrEqualNoCase(cid, (STRPTR)"A_PCM/FLOAT/IEEE")) {
        return 0x57410003UL;
    }
    /* Text subtitles: decoded by the engine itself (ff_subtitle.c). */
    if (FFStrEqualNoCase(cid, (STRPTR)"S_TEXT/UTF8") ||
        FFStrEqualNoCase(cid, (STRPTR)"S_TEXT/ASCII")) {
        return FFSUB_SRT;
    }
    if (FFStrEqualNoCase(cid, (STRPTR)"S_TEXT/ASS") ||
        FFStrEqualNoCase(cid, (STRPTR)"S_TEXT/SSA") ||
        FFStrEqualNoCase(cid, (STRPTR)"S_ASS") ||
        FFStrEqualNoCase(cid, (STRPTR)"S_SSA")) {
        return FFSUB_ASS;
    }
    return MKV_FOURCC_NONE;
}

/* Children of Video (E0) / Audio (E1) inside a TrackEntry. */
static void
MkvParseTrackSub(struct MkvDemuxPriv *priv, struct MkvTrack *tr, ULONG end)
{
    ULONG id;
    ULONG size;

    while (priv->pos < end) {
        if (MkvReadId(priv, &id) != 0 || MkvReadSize(priv, &size) != 0 ||
            size == MKV_SIZE_UNKNOWN) {
            break;
        }
        switch (id) {
        case MKV_ID_PIXWIDTH:
            tr->width = MkvReadUInt(priv, size);
            break;
        case MKV_ID_PIXHEIGHT:
            tr->height = MkvReadUInt(priv, size);
            break;
        case MKV_ID_SAMPLERATE:
            tr->rate = MkvReadFloatInt(priv, size);
            break;
        case MKV_ID_CHANNELS:
            tr->channels = MkvReadUInt(priv, size);
            break;
        case MKV_ID_BITDEPTH:
            tr->bits = MkvReadUInt(priv, size);
            break;
        default:
            MkvSeekTo(priv, priv->pos + size);
            break;
        }
    }
    MkvSeekTo(priv, end);
}

static void
MkvParseTrackEntry(struct MkvDemuxPriv *priv, struct MkvTrack *tr, ULONG end)
{
    ULONG id;
    ULONG size;
    ULONG n;

    while (priv->pos < end) {
        if (MkvReadId(priv, &id) != 0 || MkvReadSize(priv, &size) != 0 ||
            size == MKV_SIZE_UNKNOWN) {
            break;
        }
        switch (id) {
        case MKV_ID_TRACKNUM:
            tr->number = MkvReadUInt(priv, size);
            break;
        case MKV_ID_TRACKTYPE:
            tr->type = MkvReadUInt(priv, size);
            break;
        case MKV_ID_DEFDURATION:
            tr->def_duration = MkvReadUInt(priv, size);
            break;
        case MKV_ID_CODECID:
            if (tr->codec_id == NULL) {
                tr->codec_id = MkvReadString(priv, size);
            } else {
                MkvSeekTo(priv, priv->pos + size);
            }
            break;
        case MKV_ID_CODECPRIV:
            if (tr->priv_data == NULL && size > 0 && size <= MKV_PRIV_MAX) {
                tr->priv_data = (UBYTE *)AllocMem(size, MEMF_ANY);
                if (tr->priv_data != NULL) {
                    if (MkvRead(priv, tr->priv_data, size) == size) {
                        tr->priv_len = size;
                    } else {
                        FreeMem(tr->priv_data, size);
                        tr->priv_data = NULL;
                    }
                    break;
                }
            }
            MkvSeekTo(priv, priv->pos + size);
            break;
        case MKV_ID_VIDEO:
        case MKV_ID_AUDIO:
            MkvParseTrackSub(priv, tr, priv->pos + size);
            break;
        case MKV_ID_LANGUAGE:
        case MKV_ID_LANGBCP47:
            /* BCP47 wins over the legacy ISO 639-2 element */
            if (tr->lang[0] == 0 || id == MKV_ID_LANGBCP47) {
                n = MkvReadText(priv, size, tr->lang, sizeof(tr->lang) - 1);
                tr->lang[n] = 0;
            } else {
                MkvSeekTo(priv, priv->pos + size);
            }
            break;
        default:
            MkvSeekTo(priv, priv->pos + size);
            break;
        }
    }
    MkvSeekTo(priv, end);
}

static void
MkvParseTracks(struct MkvDemuxPriv *priv, ULONG end)
{
    ULONG id;
    ULONG size;
    struct MkvTrack *tr;

    while (priv->pos < end) {
        if (MkvReadId(priv, &id) != 0 || MkvReadSize(priv, &size) != 0 ||
            size == MKV_SIZE_UNKNOWN) {
            break;
        }
        if (id != MKV_ID_TRACKENTRY || priv->track_count >= MKV_MAX_TRACKS) {
            MkvSeekTo(priv, priv->pos + size);
            continue;
        }
        tr = &priv->tracks[priv->track_count];
        FFFillBytes(tr, sizeof(struct MkvTrack), 0);
        MkvParseTrackEntry(priv, tr, priv->pos + size);
        tr->fourcc = MkvCodecIdToFourCC(tr->codec_id);
        if (tr->type == MKV_TRACK_AUDIO && priv->audio_track == 0) {
            priv->audio_track = tr->number;
        }
        if (tr->type == MKV_TRACK_VIDEO && priv->video_track == 0) {
            priv->video_track = tr->number;
        }
        FFPLogDebug(priv->host, "track num=%lu fourcc=%08lx",
            (ULONG)tr->number, (ULONG)tr->fourcc);
        priv->track_count++;
    }
    MkvSeekTo(priv, end);
}

/*
 * SeekHead: only the Cues and Tags entries matter - both usually sit
 * after the last Cluster, and the SeekHead is the cheap way to find them.
 */
static void
MkvParseSeekHead(struct MkvDemuxPriv *priv, ULONG end)
{
    ULONG id;
    ULONG size;
    ULONG send;
    ULONG seekid;
    ULONG seekpos;
    UBYTE havepos;

    while (priv->pos < end) {
        if (MkvReadId(priv, &id) != 0 || MkvReadSize(priv, &size) != 0 ||
            size == MKV_SIZE_UNKNOWN) {
            break;
        }
        if (id != MKV_ID_SEEK) {
            MkvSeekTo(priv, priv->pos + size);
            continue;
        }
        send = priv->pos + size;
        seekid = 0;
        seekpos = 0;
        havepos = 0;
        while (priv->pos < send) {
            if (MkvReadId(priv, &id) != 0 || MkvReadSize(priv, &size) != 0 ||
                size == MKV_SIZE_UNKNOWN) {
                break;
            }
            if (id == MKV_ID_SEEKID && size <= 4) {
                /* binary element ID, marker bits included: as MkvReadId */
                seekid = MkvReadUInt(priv, size);
            } else if (id == MKV_ID_SEEKPOS && size <= 4) {
                seekpos = MkvReadUInt(priv, size);
                havepos = 1;
            } else {
                MkvSeekTo(priv, priv->pos + size);
            }
        }
        MkvSeekTo(priv, send);
        if (seekid == MKV_ID_CUES && havepos && priv->cues_pos == 0) {
            priv->cues_pos = priv->seg_start + seekpos;
        }
        if (seekid == MKV_ID_TAGS && havepos && priv->tags_pos == 0) {
            priv->tags_pos = priv->seg_start + seekpos;
        }
    }
    MkvSeekTo(priv, end);
}

/* ---- container metadata (Info Title, Tags) ------------------------- */

/*
 * One SimpleTag: TagName + TagString. Nested SimpleTags (sort names
 * and the like) are skipped. ttv is the Tag's TargetTypeValue, hasttv
 * set when Targets carried one (absent means 50, but writers that leave
 * it out mean "the whole file", so a TITLE there is the file's title).
 */
static void
MkvParseSimpleTag(struct MkvDemuxPriv *priv, ULONG end, ULONG ttv,
    int hasttv)
{
    ULONG id;
    ULONG size;
    UBYTE name[32];
    UBYTE val[2 * FFTAG_LEN];
    ULONG nlen;
    ULONG vlen;
    int key;
    int force;

    nlen = 0;
    vlen = 0;
    while (priv->pos < end) {
        if (MkvReadId(priv, &id) != 0 || MkvReadSize(priv, &size) != 0 ||
            size == MKV_SIZE_UNKNOWN) {
            break;
        }
        if (id == MKV_ID_TAGNAME) {
            nlen = MkvReadText(priv, size, name, sizeof(name));
        } else if (id == MKV_ID_TAGSTRING) {
            vlen = MkvReadText(priv, size, val, sizeof(val));
        } else {
            MkvSeekTo(priv, priv->pos + size);
        }
    }
    MkvSeekTo(priv, end);
    if (nlen == 0 || vlen == 0) {
        return;
    }
    key = -1;
    if (FFTagKeyIs(name, nlen, "TITLE")) {
        if (hasttv && ttv >= 50) {
            key = FFTAG_ALBUM;
            if (priv->tags.tg_Str[FFTAG_ALBUM][0] == 0) {
                priv->tags_albtitle = 1;
            }
        } else {
            key = FFTAG_TITLE;
        }
    } else if (FFTagKeyIs(name, nlen, "ARTIST") ||
               FFTagKeyIs(name, nlen, "PERFORMER")) {
        key = FFTAG_ARTIST;
    } else if (FFTagKeyIs(name, nlen, "ALBUM")) {
        key = FFTAG_ALBUM;
    } else if (FFTagKeyIs(name, nlen, "DATE_RELEASED") ||
               FFTagKeyIs(name, nlen, "DATE_RECORDED") ||
               FFTagKeyIs(name, nlen, "DATE")) {
        key = FFTAG_DATE;
    } else if (FFTagKeyIs(name, nlen, "GENRE")) {
        key = FFTAG_GENRE;
    } else if (FFTagKeyIs(name, nlen, "COMMENT") ||
               FFTagKeyIs(name, nlen, "DESCRIPTION")) {
        key = FFTAG_COMMENT;
    } else if (FFTagKeyIs(name, nlen, "COPYRIGHT")) {
        key = FFTAG_COPYRIGHT;
    } else if (FFTagKeyIs(name, nlen, "LANGUAGE")) {
        key = FFTAG_LANGUAGE;
    }
    if (key < 0) {
        return;
    }
    /* Track-level (below 50) values are the specific ones: they win
     * over album / movie level ones and the Info Title. */
    force = (hasttv && ttv < 50 && key != FFTAG_ALBUM);
    FFTagPut(&priv->tags, key, val, vlen, FFTAG_ENC_UTF8, force);
}

/*
 * One Tag: Targets first (wherever it sits), then the SimpleTags. Tags
 * aimed at a track, edition, chapter or attachment are skipped: only
 * segment-level metadata describes the file.
 */
static void
MkvParseTag(struct MkvDemuxPriv *priv, ULONG end)
{
    ULONG id;
    ULONG size;
    ULONG start;
    ULONG tend;
    ULONG ttv;
    int hasttv;
    int skip;

    start = priv->pos;
    ttv = 50;
    hasttv = 0;
    skip = 0;
    while (priv->pos < end) {
        if (MkvReadId(priv, &id) != 0 || MkvReadSize(priv, &size) != 0 ||
            size == MKV_SIZE_UNKNOWN) {
            break;
        }
        if (id != MKV_ID_TARGETS) {
            MkvSeekTo(priv, priv->pos + size);
            continue;
        }
        tend = priv->pos + size;
        while (priv->pos < tend) {
            if (MkvReadId(priv, &id) != 0 || MkvReadSize(priv, &size) != 0 ||
                size == MKV_SIZE_UNKNOWN) {
                break;
            }
            if (id == MKV_ID_TARGETTYPEVAL) {
                ttv = MkvReadUInt(priv, size);
                hasttv = 1;
            } else if (id == MKV_ID_TAGTRACKUID ||
                       id == MKV_ID_TAGEDITIONUID ||
                       id == MKV_ID_TAGCHAPTERUID ||
                       id == MKV_ID_TAGATTACHUID) {
                /* UID 0 means "all of them": still segment level */
                if (MkvReadUInt(priv, size) != 0) {
                    skip = 1;
                }
            } else {
                MkvSeekTo(priv, priv->pos + size);
            }
        }
        MkvSeekTo(priv, tend);
    }
    if (skip) {
        MkvSeekTo(priv, end);
        return;
    }
    if (hasttv && ttv < 50) {
        priv->tags_lowlevel = 1;
    }
    MkvSeekTo(priv, start);
    while (priv->pos < end) {
        if (MkvReadId(priv, &id) != 0 || MkvReadSize(priv, &size) != 0 ||
            size == MKV_SIZE_UNKNOWN) {
            break;
        }
        if (id == MKV_ID_SIMPLETAG) {
            MkvParseSimpleTag(priv, priv->pos + size, ttv, hasttv);
        } else {
            MkvSeekTo(priv, priv->pos + size);
        }
    }
    MkvSeekTo(priv, end);
}

/* Tags element body [pos, end); start is the Tags element's offset. */
static void
MkvParseTags(struct MkvDemuxPriv *priv, ULONG start, ULONG end)
{
    ULONG id;
    ULONG size;

    priv->tags_done = start;
    while (priv->pos < end) {
        if (MkvReadId(priv, &id) != 0 || MkvReadSize(priv, &size) != 0 ||
            size == MKV_SIZE_UNKNOWN) {
            break;
        }
        if (id == MKV_ID_TAG) {
            MkvParseTag(priv, priv->pos + size);
        } else {
            MkvSeekTo(priv, priv->pos + size);
        }
    }
    MkvSeekTo(priv, end);
}

/*
 * After the header walk: Tags the SeekHead points past the Clusters,
 * then fallbacks - a lone album-level TITLE (a movie's) is the title,
 * and the audio (else video) track's language stands in for LANGUAGE.
 */
static void
MkvFinishTags(struct MkvDemuxPriv *priv)
{
    ULONG id;
    ULONG size;
    ULONG i;
    struct MkvTrack *tr;
    UBYTE *l;

    if (priv->tags_pos != 0 && priv->tags_pos != priv->tags_done) {
        MkvSeekTo(priv, priv->tags_pos);
        if (MkvReadId(priv, &id) == 0 && id == MKV_ID_TAGS &&
            MkvReadSize(priv, &size) == 0 && size != MKV_SIZE_UNKNOWN) {
            MkvParseTags(priv, priv->tags_pos, priv->pos + size);
        }
    }
    if (priv->tags_albtitle && !priv->tags_lowlevel &&
        priv->tags.tg_Str[FFTAG_TITLE][0] == 0) {
        for (i = 0; i < FFTAG_LEN; i++) {
            priv->tags.tg_Str[FFTAG_TITLE][i] =
                priv->tags.tg_Str[FFTAG_ALBUM][i];
        }
        priv->tags.tg_Str[FFTAG_ALBUM][0] = 0;
    }
    if (priv->tags.tg_Str[FFTAG_LANGUAGE][0] == 0) {
        tr = MkvFindTrack(priv, priv->audio_track, NULL);
        if (tr == NULL || tr->lang[0] == 0) {
            tr = MkvFindTrack(priv, priv->video_track, NULL);
        }
        if (tr != NULL && tr->lang[0] != 0) {
            l = tr->lang;
            if (!(l[0] == 'u' && l[1] == 'n' && l[2] == 'd' && l[3] == 0)) {
                FFTagPut(&priv->tags, FFTAG_LANGUAGE, l,
                    (ULONG)FFStrLen((STRPTR)l), FFTAG_ENC_LATIN1, 0);
            }
        }
    }
}

/*
 * EBML header, then the Segment's children up to the first Cluster,
 * whose offset is left in first_cluster.
 */
static LONG
MkvScanHeaders(struct MkvDemuxPriv *priv)
{
    ULONG id;
    ULONG size;
    ULONG start;
    ULONG end;
    ULONG tlen;
    UBYTE tbuf[2 * FFTAG_LEN];
    int guard;

    MkvSeekTo(priv, 0);
    priv->track_count = 0;
    priv->audio_track = 0;
    priv->video_track = 0;
    priv->timecode_scale = 1000000UL;
    priv->first_cluster = 0;
    priv->seg_start = 0;
    priv->cues_pos = 0;
    priv->has_duration = 0;
    priv->duration_tc = 0;
    priv->tags_pos = 0;
    priv->tags_done = 0;
    priv->tags_lowlevel = 0;
    priv->tags_albtitle = 0;
    FFFillBytes(&priv->tags, sizeof(struct FFTags), 0);

    if (MkvReadId(priv, &id) != 0 || id != MKV_ID_EBML ||
        MkvReadSize(priv, &size) != 0 || size == MKV_SIZE_UNKNOWN) {
        return -1;
    }
    MkvSeekTo(priv, priv->pos + size);
    /* The Segment (skipping anything else at top level). */
    for (guard = 0; guard < 16; guard++) {
        if (MkvReadId(priv, &id) != 0 || MkvReadSize(priv, &size) != 0) {
            return -1;
        }
        if (id == MKV_ID_SEGMENT) {
            break;
        }
        if (size == MKV_SIZE_UNKNOWN) {
            return -1;
        }
        MkvSeekTo(priv, priv->pos + size);
    }
    if (id != MKV_ID_SEGMENT) {
        return -1;
    }
    priv->seg_start = priv->pos;
    /* Segment children until the first Cluster */
    for (guard = 0; guard < 4096; guard++) {
        start = priv->pos;
        if (MkvReadId(priv, &id) != 0 || MkvReadSize(priv, &size) != 0) {
            break;
        }
        if (id == MKV_ID_CLUSTER) {
            priv->first_cluster = start;
            break;
        }
        if (size == MKV_SIZE_UNKNOWN) {
            break;
        }
        end = priv->pos + size;
        if (id == MKV_ID_TRACKS) {
            MkvParseTracks(priv, end);
        } else if (id == MKV_ID_CUES) {
            /* Cues ahead of the Clusters (some muxers put them here) */
            priv->cues_pos = start;
        } else if (id == MKV_ID_SEEKHEAD) {
            MkvParseSeekHead(priv, end);
        } else if (id == MKV_ID_TAGS) {
            MkvParseTags(priv, start, end);
        } else if (id == MKV_ID_INFO) {
            while (priv->pos < end) {
                if (MkvReadId(priv, &id) != 0 ||
                    MkvReadSize(priv, &size) != 0 ||
                    size == MKV_SIZE_UNKNOWN) {
                    break;
                }
                if (id == MKV_ID_TIMECODESCALE) {
                    priv->timecode_scale = MkvReadUInt(priv, size);
                } else if (id == MKV_ID_DURATION) {
                    /* float, TimecodeScale units: truncated to whole
                     * units (ms usually), plenty for a time display */
                    priv->duration_tc = MkvReadFloatInt(priv, size);
                    priv->has_duration = 1;
                } else if (id == MKV_ID_TITLE) {
                    tlen = MkvReadText(priv, size, tbuf, sizeof(tbuf));
                    FFTagPut(&priv->tags, FFTAG_TITLE, tbuf, tlen,
                        FFTAG_ENC_UTF8, 0);
                } else {
                    MkvSeekTo(priv, priv->pos + size);
                }
            }
        }
        MkvSeekTo(priv, end);
    }
    if (priv->timecode_scale == 0) {
        priv->timecode_scale = 1000000UL;
    }
    if (priv->first_cluster != 0) {
        MkvFinishTags(priv);
    }
    FFPLogDebug(priv->host,
        "headers tracks=%lu cluster=%lu duration=%lutc cues=%lu",
        priv->track_count, priv->first_cluster, priv->duration_tc,
        priv->cues_pos);
    if (priv->track_count == 0 || priv->first_cluster == 0) {
        return -1;
    }
    return 0;
}

/* ---- blocks -------------------------------------------------------- */

static struct MkvTrack *
MkvFindTrack(struct MkvDemuxPriv *priv, ULONG number, ULONG *index)
{
    ULONG i;

    for (i = 0; i < priv->track_count; i++) {
        if (priv->tracks[i].number == number) {
            if (index != NULL) {
                *index = i;
            }
            return &priv->tracks[i];
        }
    }
    return NULL;
}

static int
MkvWanted(struct MkvDemuxPriv *priv, ULONG number)
{
    if (priv->track_filter == 2) {
        return number == priv->video_track;
    }
    if (priv->track_filter == 1) {
        return number == priv->audio_track;
    }
    return MkvFindTrack(priv, number, NULL) != NULL;
}

static int
MkvLaceReserve(struct MkvDemuxPriv *priv, ULONG len)
{
    UBYTE *nb;
    ULONG cap;

    if (len <= priv->lace_cap) {
        return 0;
    }
    cap = (priv->lace_cap != 0) ? priv->lace_cap : 16384UL;
    while (cap < len) {
        cap <<= 1;
    }
    nb = (UBYTE *)AllocMem(cap, MEMF_ANY);
    if (nb == NULL) {
        return -1;
    }
    if (priv->lace_buf != NULL) {
        FreeMem(priv->lace_buf, priv->lace_cap);
    }
    priv->lace_buf = nb;
    priv->lace_cap = cap;
    return 0;
}

/* Split the laced block in lace_buf[0..len); lacing 1=Xiph 2=fixed 3=EBML. */
static int
MkvSplitLaces(struct MkvDemuxPriv *priv, UBYTE lacing, ULONG len)
{
    UBYTE *d;
    ULONG n;
    ULONG pos;
    ULONG i;
    ULONG k;
    ULONG sum;
    ULONG v;
    ULONG vl;
    ULONG prev;
    UBYTE b;
    UBYTE mask;

    d = priv->lace_buf;
    if (len < 1) {
        return -1;
    }
    n = (ULONG)d[0] + 1;
    if (n > MKV_MAX_LACE) {
        return -1;
    }
    pos = 1;
    sum = 0;
    prev = 0;
    for (i = 0; i + 1 < n; i++) {
        if (lacing == 1) {
            v = 0;
            do {
                if (pos >= len) {
                    return -1;
                }
                b = d[pos++];
                v += (ULONG)b;
            } while (b == 0xFF);
        } else if (lacing == 3) {
            if (pos >= len) {
                return -1;
            }
            b = d[pos];
            mask = 0x80;
            vl = 1;
            while (vl <= 4 && (b & mask) == 0) {
                mask >>= 1;
                vl++;
            }
            if (vl > 4 || pos + vl > len) {
                return -1;
            }
            v = (ULONG)(b & (UBYTE)(mask - 1));
            for (k = 1; k < vl; k++) {
                v = (v << 8) | (ULONG)d[pos + k];
            }
            pos += vl;
            if (i > 0) {
                /* signed difference from the previous size */
                v = (ULONG)((LONG)prev + (LONG)v -
                    (LONG)((1UL << (7 * vl - 1)) - 1));
            }
            prev = v;
        } else {
            v = 0;                      /* fixed: computed below */
        }
        priv->lace_size[i] = v;
        sum += v;
    }
    if (pos > len) {
        return -1;
    }
    if (lacing == 2) {
        if ((len - pos) % n != 0) {
            return -1;
        }
        for (i = 0; i < n; i++) {
            priv->lace_size[i] = (len - pos) / n;
        }
    } else {
        if (sum > len - pos) {
            return -1;
        }
        priv->lace_size[n - 1] = len - pos - sum;
    }
    for (i = 0; i < n; i++) {
        priv->lace_off[i] = pos;
        pos += priv->lace_size[i];
    }
    priv->lace_count = n;
    priv->lace_next = 0;
    return 0;
}

/* Packet fields from the track, plus the timestamp. */
static void
MkvStamp(struct FFInstance *inst, struct MkvDemuxPriv *priv,
    struct FFBuffer *buf, ULONG tracknum, LONG tc, ULONG lace, UBYTE key)
{
    struct MkvTrack *tr;
    struct FFTime t;
    ULONG idx;

    idx = 0;
    tr = MkvFindTrack(priv, tracknum, &idx);
    buf->fb_Type = FFBT_PACKET;
    buf->fb_Flags = key ? FFBF_KEYFRAME : 0;
    buf->fb_Stream = (UWORD)idx;
    FFTIME_SET_ZERO(&buf->fb_Duration);
    /* tc * TimecodeScale ns, plus lace * DefaultDuration ns */
    if (tc < 0) {
        tc = 0;
    }
    FFTIME_SET_USEC(&t, (ULONG)tc);
    if (inst->fi_Host != NULL && inst->fi_Host->fh_MulDivTime != NULL) {
        inst->fi_Host->fh_MulDivTime(&buf->fb_Timestamp, &t,
            priv->timecode_scale, 1000UL);
        if (lace > 0 && tr != NULL && tr->def_duration != 0) {
            FFTIME_SET_USEC(&t, lace);
            inst->fi_Host->fh_MulDivTime(&t, &t, tr->def_duration, 1000UL);
            FFTIME_ADD(&buf->fb_Timestamp, &buf->fb_Timestamp, &t);
        }
    } else {
        FFTIME_SET_NONE(&buf->fb_Timestamp);
    }
    if (tr == NULL) {
        return;
    }
    buf->fb_CodecSetup.cs_CodecFourCC = tr->fourcc;
    buf->fb_CodecSetup.cs_CodecTag = tr->fourcc;
    buf->fb_CodecSetup.cs_BlockAlign = 0;
    buf->fb_CodecSetup.cs_Flags = 0;
    buf->fb_CodecSetup.cs_ExtraData = tr->priv_data;
    buf->fb_CodecSetup.cs_ExtraDataLen = tr->priv_len;
    if (tr->type == MKV_TRACK_VIDEO) {
        FFFillBytes(&buf->fb_Video, sizeof(struct FFVideoFormat), 0);
        buf->fb_Video.vf_Width = tr->width;
        buf->fb_Video.vf_Height = tr->height;
        buf->fb_Video.vf_PixelFormat = FFVF_NONE;
        if (tr->def_duration >= 1000UL) {
            /* period in microseconds: rate = 1e6 / period */
            buf->fb_Video.vf_FrameRateNum = 1000000UL;
            buf->fb_Video.vf_FrameRateDen = tr->def_duration / 1000UL;
        }
    } else {
        FFFillBytes(&buf->fb_Audio, sizeof(struct FFAudioFormat), 0);
        buf->fb_Audio.af_SampleRate = (tr->rate != 0) ? tr->rate : 48000UL;
        buf->fb_Audio.af_Channels = (UWORD)((tr->channels != 0) ?
            tr->channels : 2);
        buf->fb_Audio.af_Bits = (UWORD)((tr->bits != 0) ? tr->bits : 16);
        /* compressed audio: the codec is chosen by cs_CodecFourCC */
        buf->fb_Audio.af_Format = (UWORD)((tr->fourcc == MKV_FOURCC_TWOS) ?
            FFAF_S16BE : 0);
    }
}

/*
 * Subtitle cue length: a Block's BlockGroup usually carries a
 * BlockDuration right after the Block (mkvmerge order: Block,
 * [ReferenceBlock], BlockDuration). The flat walk would skip it, so
 * peek; else fall back to the track's DefaultDuration.
 */
static void
MkvSubDuration(struct FFInstance *inst, struct MkvDemuxPriv *priv,
    struct MkvTrack *tr, struct FFBuffer *buf, UBYTE ingroup)
{
    struct FFTime t;
    ULONG save;
    ULONG id;
    ULONG size;
    ULONG dur;
    ULONG n;

    dur = 0;
    if (ingroup) {
        for (n = 0; n < 3; n++) {
            save = priv->pos;
            if (MkvReadId(priv, &id) != 0 || MkvReadSize(priv, &size) != 0 ||
                size == MKV_SIZE_UNKNOWN || size > 8) {
                MkvSeekTo(priv, save);
                break;
            }
            if (id == MKV_ID_BLOCKDURATION) {
                dur = MkvReadUInt(priv, size);
                break;
            }
            if (id != MKV_ID_REFBLOCK) {
                MkvSeekTo(priv, save);
                break;
            }
            MkvSeekTo(priv, priv->pos + size);
        }
    }
    if (inst->fi_Host == NULL || inst->fi_Host->fh_MulDivTime == NULL) {
        return;
    }
    if (dur != 0) {
        /* TimecodeScale units -> usec */
        FFTIME_SET_USEC(&t, dur);
        inst->fi_Host->fh_MulDivTime(&buf->fb_Duration, &t,
            priv->timecode_scale, 1000UL);
    } else if (tr->def_duration != 0) {
        FFTIME_SET_USEC(&buf->fb_Duration, tr->def_duration / 1000UL);
    }
}

/* Next pending laced frame into buf. */
static LONG
MkvEmitLace(struct FFInstance *inst, struct MkvDemuxPriv *priv,
    struct FFBuffer *buf)
{
    ULONG i;
    ULONG sz;

    i = priv->lace_next++;
    sz = priv->lace_size[i];
    if (priv->lace_next >= priv->lace_count) {
        priv->lace_count = 0;
        priv->lace_next = 0;
    }
    if (buf->fb_Data == NULL || buf->fb_Size < sz) {
        buf->fb_Flags |= FFBF_ERROR;
        return -1;
    }
    CopyMem((APTR)(priv->lace_buf + priv->lace_off[i]), buf->fb_Data, sz);
    buf->fb_Size = sz;
    MkvStamp(inst, priv, buf, priv->lace_track, priv->lace_tc, i,
        (UBYTE)((i == 0) ? priv->lace_key : 0));
    return 0;
}

/* ---- plugin entry points ------------------------------------------- */

static LONG FF_PLUGIN_ENTRY
MkvProbe(struct FFHost *host, struct FFProbe *probe)
{
    const UBYTE *p;

    (void)host;
    if (probe == NULL || probe->fp_Header == NULL ||
        probe->fp_HeaderLen < 4) {
        return 0;
    }
    p = (const UBYTE *)probe->fp_Header;
    if (p[0] == 0x1A && p[1] == 0x45 && p[2] == 0xDF && p[3] == 0xA3) {
        probe->fp_Mime = (STRPTR)MKV_MIME;
        return MKV_PROBE_SCORE;
    }
    return 0;
}

static void
MkvUtilityClose(struct FFHost *host)
{
    if (MkvUtilityRefCount == 0 && UtilityBase != NULL) {
        host->fh_CloseLibrary((APTR)UtilityBase);
        UtilityBase = NULL;
    }
}

static struct FFInstance *FF_PLUGIN_ENTRY
MkvOpen(struct FFHost *host)
{
    struct FFInstance *in;
    struct MkvDemuxPriv *priv;

    if (host == NULL) {
        return NULL;
    }
    if (DOSBase == NULL) {
        DOSBase = (struct DosLibrary *)host->fh_DOSBase;
    }
    if (MkvUtilityRefCount == 0) {
        UtilityBase = (struct Library *)host->fh_OpenLibrary(
            (CONST_STRPTR)"utility.library", 37);
        if (UtilityBase == NULL) {
            return NULL;
        }
    }
    in = (struct FFInstance *)host->fh_Alloc(sizeof(struct FFInstance),
        MEMF_CLEAR | MEMF_ANY);
    priv = (struct MkvDemuxPriv *)host->fh_Alloc(
        sizeof(struct MkvDemuxPriv), MEMF_CLEAR | MEMF_ANY);
    if (priv != NULL) {
        priv->rbuf = (UBYTE *)AllocMem(MKV_RBUF_SIZE, MEMF_ANY);
    }
    if (in == NULL || priv == NULL || priv->rbuf == NULL) {
        if (priv != NULL) {
            host->fh_Free(priv, sizeof(struct MkvDemuxPriv));
        }
        if (in != NULL) {
            host->fh_Free(in, sizeof(struct FFInstance));
        }
        MkvUtilityClose(host);
        return NULL;
    }
    priv->host = host;
    in->fi_Plugin = &MkvDemuxPlugin;
    in->fi_Host = host;
    in->fi_Private = priv;
    MkvUtilityRefCount++;
    return in;
}

static void
MkvFreeTracks(struct MkvDemuxPriv *priv)
{
    ULONG i;

    for (i = 0; i < priv->track_count; i++) {
        if (priv->tracks[i].codec_id != NULL) {
            FreeMem(priv->tracks[i].codec_id,
                FFStrLen(priv->tracks[i].codec_id) + 1);
            priv->tracks[i].codec_id = NULL;
        }
        if (priv->tracks[i].priv_data != NULL) {
            FreeMem(priv->tracks[i].priv_data, priv->tracks[i].priv_len);
            priv->tracks[i].priv_data = NULL;
        }
    }
    priv->track_count = 0;
}

static LONG FF_PLUGIN_ENTRY
MkvConfigure(struct FFInstance *inst, struct TagItem *tags)
{
    struct MkvDemuxPriv *priv;
    STRPTR path;
    BPTR fh;
    ULONG *outfourcc;
    struct FFCodecSetup *outsetup;
    struct MkvTrack *sel;

    if (inst == NULL || inst->fi_Private == NULL) {
        return -1;
    }
    priv = (struct MkvDemuxPriv *)inst->fi_Private;
    path = (STRPTR)GetTagData(FFT_Path, 0UL, tags);
    priv->track_filter = GetTagData(FFT_TrackKind, 0UL, tags);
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
        priv->file = 0;
    }
    fh = Open(path, MODE_OLDFILE);
    if (fh == 0) {
        return -1;
    }
    priv->file = fh;
    priv->rbuf_len = 0;
    priv->rbuf_pos = 0;
    MkvFreeTracks(priv);
    MkvFreeCues(priv);
    if (MkvScanHeaders(priv) != 0) {
        return -1;
    }
    MkvSeekTo(priv, priv->first_cluster);
    priv->cluster_time = 0;
    priv->lace_count = 0;
    priv->configured = 1;
    priv->eof = 0;

    sel = NULL;
    if (priv->track_filter == 2) {
        sel = MkvFindTrack(priv, priv->video_track, NULL);
    } else if (priv->track_filter == 1) {
        sel = MkvFindTrack(priv, priv->audio_track, NULL);
    } else if (priv->track_count > 0) {
        sel = &priv->tracks[0];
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
            outsetup->cs_ExtraData = sel->priv_data;
            outsetup->cs_ExtraDataLen = sel->priv_len;
        }
    }
    return 0;
}

static LONG FF_PLUGIN_ENTRY
MkvPush(struct FFInstance *inst, struct FFBuffer *buf)
{
    (void)inst;
    (void)buf;
    return 0;
}

static LONG FF_PLUGIN_ENTRY
MkvPull(struct FFInstance *inst, struct FFBuffer *buf)
{
    struct MkvDemuxPriv *priv;
    struct MkvTrack *tr;
    ULONG id;
    ULONG size;
    ULONG dataend;
    ULONG tracknum;
    ULONG payload;
    UBYTE hdr[3];
    UBYTE lacing;
    UBYTE key;
    LONG tc;

    if (inst == NULL || inst->fi_Private == NULL || buf == NULL) {
        return -1;
    }
    priv = (struct MkvDemuxPriv *)inst->fi_Private;
    if (priv->lace_count != 0) {
        return MkvEmitLace(inst, priv, buf);
    }
    if (priv->configured == 0 || priv->eof != 0) {
        buf->fb_Size = 0;
        buf->fb_Flags = FFBF_EOF;
        return 0;
    }

    for (;;) {
        if (MkvReadId(priv, &id) != 0 || MkvReadSize(priv, &size) != 0) {
            break;
        }
        /* Containers are walked flat: step inside. */
        if (id == MKV_ID_CLUSTER || id == MKV_ID_BLOCKGROUP ||
            id == MKV_ID_SEGMENT) {
            continue;
        }
        if (size == MKV_SIZE_UNKNOWN) {
            break;
        }
        dataend = priv->pos + size;
        if (id == MKV_ID_TIMECODE) {
            priv->cluster_time = MkvReadUInt(priv, size);
            continue;
        }
        if (id != MKV_ID_SIMPLEBLOCK && id != MKV_ID_BLOCK) {
            MkvSeekTo(priv, dataend);
            continue;
        }
        /* Block: track number vint, int16 relative timecode, flags */
        if (MkvReadSize(priv, &tracknum) != 0 ||
            MkvRead(priv, hdr, 3) != 3 || priv->pos > dataend) {
            break;
        }
        if (!MkvWanted(priv, tracknum)) {
            MkvSeekTo(priv, dataend);
            continue;
        }
        tr = MkvFindTrack(priv, tracknum, NULL);
        tc = (LONG)priv->cluster_time +
            (LONG)(WORD)(((UWORD)hdr[0] << 8) | (UWORD)hdr[1]);
        lacing = (UBYTE)((hdr[2] >> 1) & 3);
        if (id == MKV_ID_SIMPLEBLOCK) {
            key = (UBYTE)((hdr[2] & 0x80) != 0);
        } else {
            /* Block in a BlockGroup: keyframe status unknown here */
            key = (UBYTE)(tr != NULL && tr->type == MKV_TRACK_AUDIO);
        }
        payload = dataend - priv->pos;
        if (lacing == 0) {
            if (buf->fb_Data == NULL || payload > buf->fb_Size) {
                if (FF_LOG_RATE_OK(++priv->big_blocks)) {
                    FFPLogWarn(priv->host,
                        "block size=%lu > buffer=%lu skipped n=%lu",
                        (ULONG)payload, (ULONG)buf->fb_Size, priv->big_blocks);
                }
                MkvSeekTo(priv, dataend);
                continue;
            }
            if (MkvRead(priv, (UBYTE *)buf->fb_Data, payload) != payload) {
                break;
            }
            buf->fb_Size = payload;
            MkvStamp(inst, priv, buf, tracknum, tc, 0, key);
            if (tr != NULL && tr->type == MKV_TRACK_SUBTITLE) {
                MkvSubDuration(inst, priv, tr, buf,
                    (UBYTE)(id == MKV_ID_BLOCK));
            }
            return 0;
        }
        if (MkvLaceReserve(priv, payload) != 0 ||
            MkvRead(priv, priv->lace_buf, payload) != payload ||
            MkvSplitLaces(priv, lacing, payload) != 0) {
            priv->lace_count = 0;
            MkvSeekTo(priv, dataend);
            continue;
        }
        priv->lace_track = tracknum;
        priv->lace_tc = tc;
        priv->lace_key = key;
        return MkvEmitLace(inst, priv, buf);
    }
    priv->eof = 1;
    buf->fb_Size = 0;
    buf->fb_Flags = FFBF_EOF;
    return 0;
}

static void FF_PLUGIN_ENTRY
MkvClose(struct FFInstance *inst)
{
    struct FFHost *host;
    struct MkvDemuxPriv *priv;

    if (inst == NULL) {
        return;
    }
    host = inst->fi_Host;
    priv = (struct MkvDemuxPriv *)inst->fi_Private;
    if (priv != NULL) {
        if (priv->file != 0) {
            Close(priv->file);
        }
        MkvFreeTracks(priv);
        MkvFreeCues(priv);
        if (priv->path != NULL) {
            FreeMem(priv->path, FFStrLen(priv->path) + 1);
        }
        if (priv->rbuf != NULL) {
            FreeMem(priv->rbuf, MKV_RBUF_SIZE);
        }
        if (priv->lace_buf != NULL) {
            FreeMem(priv->lace_buf, priv->lace_cap);
        }
        host->fh_Free(priv, sizeof(struct MkvDemuxPriv));
    }
    host->fh_Free(inst, sizeof(struct FFInstance));
    if (MkvUtilityRefCount > 0) {
        MkvUtilityRefCount--;
        MkvUtilityClose(host);
    }
}

/*
 * Stream enumeration (ABI v1). Stream index = position in the
 * TrackEntry list; fb_Stream on each packet uses the same index.
 */
static ULONG
MkvTrackKind(ULONG type)
{
    switch (type) {
    case MKV_TRACK_VIDEO:
        return FFTK_VIDEO;
    case MKV_TRACK_AUDIO:
        return FFTK_AUDIO;
    case 0x11UL:                    /* subtitle */
        return FFTK_SUBTITLE;
    default:
        return FFTK_DATA;
    }
}

static LONG FF_PLUGIN_ENTRY
MkvQueryFormat(struct FFInstance *inst, struct TagItem *tags)
{
    struct MkvDemuxPriv *priv;
    struct MkvTrack *st;
    struct TagItem *iter;
    struct TagItem *t;
    ULONG *p;

    if (inst == NULL || inst->fi_Private == NULL) {
        return -1;
    }
    priv = (struct MkvDemuxPriv *)inst->fi_Private;
    if (!priv->configured) {
        return -1;
    }
    if (tags == NULL) {
        return 0;
    }
    st = (priv->track_count > 0) ? &priv->tracks[0] : NULL;
    iter = tags;
    while ((t = NextTagItem(&iter)) != NULL) {
        if (t->ti_Tag == FFT_StreamIndex) {
            st = (t->ti_Data < priv->track_count) ?
                &priv->tracks[t->ti_Data] : NULL;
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
            *p = priv->track_count;
            break;
        case FFT_StreamKind:
            if (st != NULL) {
                *p = MkvTrackKind(st->type);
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

static void
MkvFreeCues(struct MkvDemuxPriv *priv)
{
    if (priv->cue_time != NULL) {
        FreeMem(priv->cue_time, MKV_MAX_CUES * sizeof(ULONG));
        priv->cue_time = NULL;
    }
    if (priv->cue_off != NULL) {
        FreeMem(priv->cue_off, MKV_MAX_CUES * sizeof(ULONG));
        priv->cue_off = NULL;
    }
    priv->cue_count = 0;
    priv->cues_loaded = 0;
}

/*
 * Load the Cues for the seek track (video, else the first track) into
 * cue_time / cue_off. Lazy: only on the first non-zero seek, since the
 * Cues are usually at the far end of the file. Past MKV_MAX_CUES the
 * table is halved and only every stride-th later cue kept, so long
 * files keep evenly spread (coarser) entry points.
 */
static void
MkvLoadCues(struct MkvDemuxPriv *priv)
{
    ULONG id;
    ULONG size;
    ULONG end;
    ULONG pend;
    ULONG tend;
    ULONG want;
    ULONG ctime;
    ULONG ctrack;
    ULONG cpos;
    ULONG found;
    ULONG stride;
    ULONG seen;
    ULONG i;
    UBYTE havepos;

    priv->cues_loaded = 1;
    if (priv->cues_pos == 0) {
        return;
    }
    priv->cue_time = (ULONG *)AllocMem(MKV_MAX_CUES * sizeof(ULONG),
        MEMF_ANY);
    priv->cue_off = (ULONG *)AllocMem(MKV_MAX_CUES * sizeof(ULONG),
        MEMF_ANY);
    if (priv->cue_time == NULL || priv->cue_off == NULL) {
        MkvFreeCues(priv);
        priv->cues_loaded = 1;
        return;
    }
    want = priv->video_track;
    if (want == 0 && priv->track_count > 0) {
        want = priv->tracks[0].number;
    }
    MkvSeekTo(priv, priv->cues_pos);
    if (MkvReadId(priv, &id) != 0 || id != MKV_ID_CUES ||
        MkvReadSize(priv, &size) != 0 || size == MKV_SIZE_UNKNOWN) {
        FFPLogDebug(priv->host, "no cues at=%lu id=%lx", priv->cues_pos,
            (ULONG)id);
        return;
    }
    end = priv->pos + size;
    stride = 1;
    seen = 0;
    while (priv->pos < end) {
        if (MkvReadId(priv, &id) != 0 || MkvReadSize(priv, &size) != 0 ||
            size == MKV_SIZE_UNKNOWN) {
            break;
        }
        if (id != MKV_ID_CUEPOINT) {
            MkvSeekTo(priv, priv->pos + size);
            continue;
        }
        pend = priv->pos + size;
        ctime = 0;
        found = 0;
        cpos = 0;
        while (priv->pos < pend) {
            if (MkvReadId(priv, &id) != 0 || MkvReadSize(priv, &size) != 0 ||
                size == MKV_SIZE_UNKNOWN) {
                break;
            }
            if (id == MKV_ID_CUETIME) {
                ctime = MkvReadUInt(priv, size);
            } else if (id == MKV_ID_CUETRACKPOS && !found) {
                tend = priv->pos + size;
                ctrack = 0;
                havepos = 0;
                while (priv->pos < tend) {
                    if (MkvReadId(priv, &id) != 0 ||
                        MkvReadSize(priv, &size) != 0 ||
                        size == MKV_SIZE_UNKNOWN) {
                        break;
                    }
                    if (id == MKV_ID_CUETRACK) {
                        ctrack = MkvReadUInt(priv, size);
                    } else if (id == MKV_ID_CUECLUSTERPOS && size <= 4) {
                        cpos = MkvReadUInt(priv, size);
                        havepos = 1;
                    } else {
                        MkvSeekTo(priv, priv->pos + size);
                    }
                }
                MkvSeekTo(priv, tend);
                if (havepos && ctrack == want) {
                    found = 1;
                }
            } else {
                MkvSeekTo(priv, priv->pos + size);
            }
        }
        MkvSeekTo(priv, pend);
        if (!found) {
            continue;
        }
        if ((seen++ % stride) != 0) {
            continue;
        }
        if (priv->cue_count >= MKV_MAX_CUES) {
            for (i = 0; i < MKV_MAX_CUES / 2; i++) {
                priv->cue_time[i] = priv->cue_time[i * 2];
                priv->cue_off[i] = priv->cue_off[i * 2];
            }
            priv->cue_count = MKV_MAX_CUES / 2;
            stride <<= 1;
            seen = 1;
        }
        priv->cue_time[priv->cue_count] = ctime;
        priv->cue_off[priv->cue_count] = priv->seg_start + cpos;
        priv->cue_count++;
    }
    FFPLogDebug(priv->host, "cues points=%lu track=%lu", priv->cue_count,
        (ULONG)want);
}

/*
 * No Cues: walk Cluster headers from the first one, reading each
 * Cluster's leading Timecode, and keep the last one at or before the
 * target. Needs known Cluster sizes to hop; returns 0 and the offset
 * in *out, -1 if an unknown-size Cluster stops the walk before the
 * target is passed.
 */
static LONG
MkvScanClusters(struct MkvDemuxPriv *priv, ULONG target, ULONG *out)
{
    ULONG id;
    ULONG size;
    ULONG start;
    ULONG cend;
    ULONG cid;
    ULONG csize;
    ULONG tc;
    int k;

    *out = priv->first_cluster;
    MkvSeekTo(priv, priv->first_cluster);
    for (;;) {
        start = priv->pos;
        if (MkvReadId(priv, &id) != 0 || MkvReadSize(priv, &size) != 0) {
            return 0;                   /* end of file: last one wins */
        }
        if (id != MKV_ID_CLUSTER) {
            if (size == MKV_SIZE_UNKNOWN) {
                return 0;
            }
            MkvSeekTo(priv, priv->pos + size);  /* Cues, Tags, ... */
            continue;
        }
        cend = priv->pos + size;
        tc = 0xFFFFFFFFUL;
        /* Timecode is meant to come first; allow a few strays (CRC) */
        for (k = 0; k < 4; k++) {
            if (MkvReadId(priv, &cid) != 0 ||
                MkvReadSize(priv, &csize) != 0 ||
                csize == MKV_SIZE_UNKNOWN) {
                break;
            }
            if (cid == MKV_ID_TIMECODE) {
                tc = MkvReadUInt(priv, csize);
                break;
            }
            MkvSeekTo(priv, priv->pos + csize);
        }
        if (tc != 0xFFFFFFFFUL && tc > target) {
            return 0;
        }
        *out = start;
        if (size == MKV_SIZE_UNKNOWN) {
            return -1;
        }
        MkvSeekTo(priv, cend);
    }
}

/*
 * Land on the Cluster holding the last cue (keyframe) at or before the
 * target; Pull re-reads that Cluster's Timecode. Packets ahead of the
 * target in that Cluster are left for the engine's late-frame drop.
 * Target 0 is the rewind path used on replay.
 */
static LONG FF_PLUGIN_ENTRY
MkvSeek(struct FFInstance *inst, const struct FFTime *time, ULONG flags)
{
    struct MkvDemuxPriv *priv;
    struct FFTime t;
    ULONG target;
    ULONG off;
    ULONG lo;
    ULONG hi;
    ULONG mid;

    (void)flags;
    if (inst == NULL || inst->fi_Private == NULL || time == NULL) {
        return -1;
    }
    priv = (struct MkvDemuxPriv *)inst->fi_Private;
    if (priv->file == 0 || priv->configured == 0) {
        return -1;
    }
    off = priv->first_cluster;
    if (!FFTIME_IS_NONE(time) && !FFTIME_IS_NEG(time) &&
        !FFTIME_IS_ZERO(time)) {
        if (inst->fi_Host == NULL || inst->fi_Host->fh_MulDivTime == NULL) {
            return -1;
        }
        /* usec -> TimecodeScale units (ns per unit) */
        inst->fi_Host->fh_MulDivTime(&t, time, 1000UL, priv->timecode_scale);
        target = FFTIME_USEC_SAT(&t);
        if (!priv->cues_loaded) {
            MkvLoadCues(priv);
        }
        if (priv->cue_count > 0) {
            /* last cue with time <= target (cues are in time order) */
            lo = 0;
            hi = priv->cue_count;
            while (lo < hi) {
                mid = (lo + hi) >> 1;
                if (priv->cue_time[mid] <= target) {
                    lo = mid + 1;
                } else {
                    hi = mid;
                }
            }
            if (lo > 0) {
                off = priv->cue_off[lo - 1];
            }
        } else if (MkvScanClusters(priv, target, &off) != 0) {
            return -1;
        }
    }
    FFPLogDebug(priv->host, "seek offset=%lu cues=%lu", (ULONG)off,
        priv->cue_count);
    MkvSeekTo(priv, off);
    priv->cluster_time = 0;
    priv->lace_count = 0;
    priv->lace_next = 0;
    priv->eof = 0;
    return 0;
}

static LONG FF_PLUGIN_ENTRY
MkvQueryDuration(struct FFInstance *inst, struct FFTime *duration)
{
    struct MkvDemuxPriv *priv;
    struct FFTime t;

    if (inst == NULL || inst->fi_Private == NULL || duration == NULL ||
        inst->fi_Host == NULL || inst->fi_Host->fh_MulDivTime == NULL) {
        return -1;
    }
    priv = (struct MkvDemuxPriv *)inst->fi_Private;
    if (!priv->configured || !priv->has_duration || priv->duration_tc == 0) {
        return -1;
    }
    /* units * TimecodeScale ns / 1000 = usec */
    FFTIME_SET_USEC(&t, priv->duration_tc);
    inst->fi_Host->fh_MulDivTime(duration, &t, priv->timecode_scale, 1000UL);
    return 0;
}
