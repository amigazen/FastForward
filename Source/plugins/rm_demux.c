/*
 * SPDX-License-Identifier: BSD-2-Clause
 * SPDX-FileCopyrightText: Copyright 2026 amigazen project
 *
 * rm_demux.c - RealAudio / RealMedia audio demuxer
 *
 * Based on the container-reading logic from the RAPlay player (RAPlay.c).
 * This demuxer intentionally mirrors RAPlay's useful coverage rather than a
 * full RealMedia implementation: RealAudio 14_4, RealAudio 28_8 and dnet
 * (byte-swapped AC-3) audio streams. RealVideo, cook, sipr and newer codecs
 * are left to future libavcodec-backed work.
 */

#include <exec/types.h>
#include <exec/memory.h>
#include <proto/exec.h>
#include <proto/dos.h>
#include <proto/utility.h>

#include <libraries/ffplugin.h>
#include <libraries/fastforward.h>
#include <fastforward/ff_string.h>
#include "ff_tags.h"

/*
 * Plugins are DATA=FARONLY LoadSeg modules with no C startup, so the
 * dos.library base the Open()/Read()/Close() stubs need is not set up
 * automatically. Borrow the library's own DOSBase via fh_DOSBase before
 * any dos.library call (see PLUGIN_GUIDE.md and the other demuxers).
 */
struct DosLibrary *DOSBase = NULL;

/*
 * proto/utility.h pragmas (GetTagData, etc.) resolve against _UtilityBase,
 * which the C startup would normally provide. LoadSeg plugins have none, so
 * rm.demux lazy-opens utility.library on its first instance and refcounts it
 * across instances (see PLUGIN_GUIDE.md §2.3 and mkv_demux.c).
 */
struct Library *UtilityBase = NULL;
static UWORD RmUtilityRefCount = 0;

#define FF_MIME_REALAUDIO "audio/x-pn-realaudio"
#define FF_MIME_REALMEDIA "application/vnd.rn-realmedia"

#define RM_FOURCC_RA144 0x31345F34UL  /* '14_4' */
#define RM_FOURCC_RA288 0x32385F38UL  /* '28_8' */
#define RM_FOURCC_AC3   0x61632D33UL  /* 'ac-3' */

#define RM_CHUNK_RMF  0x2E524D46UL    /* '.RMF' */
#define RM_CHUNK_PROP 0x50524F50UL    /* 'PROP' */
#define RM_CHUNK_MDPR 0x4D445052UL    /* 'MDPR' */
#define RM_CHUNK_CONT 0x434F4E54UL    /* 'CONT' */
#define RM_CHUNK_DATA 0x44415441UL    /* 'DATA' */
#define RM_CHUNK_INDX 0x494E4458UL    /* 'INDX' */

struct RmDemuxPriv {
    struct FFAudioFormat rd_Audio;
    UBYTE               *rd_Raw;
    ULONG                rd_RawSize;
    ULONG                rd_RawUsed;
    ULONG                rd_RawRead;
    UBYTE               *rd_Packets;
    ULONG                rd_PacketsSize;
    ULONG                rd_PacketsUsed;
    ULONG                rd_PacketsRead;
    ULONG                rd_CodecFourCC;
    ULONG                rd_BlockSize;
    ULONG                rd_ChunkSize;
    ULONG                rd_PacketsLeft;
    UWORD                rd_StreamId;
    UBYTE                rd_IsRM;
    UBYTE                rd_HeaderDone;
    UBYTE                rd_ParseError;
    UBYTE                rd_Pad;
    /* Seek / duration (RealMedia only; filled by the Configure scan). */
    STRPTR               rd_Path;        /* for reading INDX at seek */
    ULONG                rd_PathSize;
    ULONG                rd_DurationMs;  /* PROP duration, 0 unknown */
    ULONG                rd_IndexOffset; /* PROP index_offset        */
    ULONG                rd_DataOffset;  /* file offset of DATA      */
    ULONG                rd_TotalPackets;
    ULONG                rd_SeekPos;     /* byte pos for the source  */
    struct FFTags        rd_Tags;        /* CONT metadata            */
};

static CONST_STRPTR RmDemuxTypes[] = {
    FF_MIME_REALAUDIO,
    FF_MIME_REALMEDIA,
    NULL
};

const UBYTE version[] = "$VER: rm.demux 0.1 (FastForward)";

static LONG FF_PLUGIN_ENTRY RmDemuxProbe(struct FFHost *host,
    struct FFProbe *probe);
static struct FFInstance *FF_PLUGIN_ENTRY RmDemuxOpen(struct FFHost *host);
static LONG FF_PLUGIN_ENTRY RmDemuxConfigure(struct FFInstance *inst,
    struct TagItem *tags);
static LONG FF_PLUGIN_ENTRY RmDemuxPush(struct FFInstance *inst,
    struct FFBuffer *buf);
static LONG FF_PLUGIN_ENTRY RmDemuxPull(struct FFInstance *inst,
    struct FFBuffer *buf);
static LONG FF_PLUGIN_ENTRY RmSeek(struct FFInstance *inst,
    const struct FFTime *time, ULONG flags);
static LONG FF_PLUGIN_ENTRY RmQueryFormat(struct FFInstance *inst,
    struct TagItem *tags);
static LONG FF_PLUGIN_ENTRY RmQueryDuration(struct FFInstance *inst,
    struct FFTime *out);
static void FF_PLUGIN_ENTRY RmDemuxClose(struct FFInstance *inst);

struct FFPlugin RmDemuxPlugin = {
    FF_PLUGIN_HEADER("org.amigazen.rm.demux", FFK_DEMUX,
                     FFC_AUDIO | FFC_REENTRANT | FFC_SEEK, 0, 1),
    "RealAudio / RealMedia audio demuxer",
    RmDemuxTypes,
    RmDemuxProbe, RmDemuxOpen, RmDemuxConfigure,
    RmDemuxPush, RmDemuxPull, RmDemuxClose,
    NULL, RmSeek, RmQueryFormat, RmQueryDuration
};

static UWORD
RmBE16(const UBYTE *p)
{
    return (UWORD)(((UWORD)p[0] << 8) | (UWORD)p[1]);
}

static ULONG
RmBE32(const UBYTE *p)
{
    return ((ULONG)p[0] << 24) | ((ULONG)p[1] << 16) |
           ((ULONG)p[2] << 8) | (ULONG)p[3];
}

static LONG
RmQueueAppend(struct FFHost *host, UBYTE **queue, ULONG *qsize,
    ULONG *qused, const UBYTE *data, ULONG len)
{
    ULONG newsize;
    UBYTE *nq;

    if (len == 0) {
        return 0;
    }
    if (*queue == NULL || *qused + len > *qsize) {
        newsize = *qsize;
        if (newsize == 0) {
            newsize = 16384UL;
        }
        while (*qused + len > newsize) {
            newsize <<= 1;
        }
        nq = (UBYTE *)host->fh_Alloc(newsize, MEMF_ANY);
        if (nq == NULL) {
            return -1;
        }
        if (*queue != NULL) {
            if (*qused != 0) {
                FFCopyBytes(*queue, nq, *qused);
            }
            host->fh_Free(*queue, *qsize);
        }
        *queue = nq;
        *qsize = newsize;
    }
    FFCopyBytes(data, *queue + *qused, len);
    *qused += len;
    return 0;
}

static void
RmQueueCompact(UBYTE *queue, ULONG *used, ULONG *readpos)
{
    ULONG remain;

    if (*readpos == 0) {
        return;
    }
    remain = *used - *readpos;
    if (remain != 0) {
        FFCopyBytes(queue + *readpos, queue, remain);
    }
    *used = remain;
    *readpos = 0;
}

static void
RmSetChunkSize(struct RmDemuxPriv *priv)
{
    if (priv->rd_CodecFourCC == RM_FOURCC_RA144 ||
        priv->rd_CodecFourCC == RM_FOURCC_RA288) {
        priv->rd_ChunkSize = priv->rd_BlockSize * 72UL;
    } else if (priv->rd_CodecFourCC == RM_FOURCC_AC3) {
        if (priv->rd_Audio.af_Channels == 1) {
            priv->rd_ChunkSize = priv->rd_BlockSize * 8UL;
        } else {
            priv->rd_ChunkSize = priv->rd_BlockSize * 4UL;
        }
    }
    if (priv->rd_ChunkSize == 0) {
        priv->rd_ChunkSize = priv->rd_BlockSize;
    }
}

static LONG
RmParseCodecData(struct RmDemuxPriv *priv, const UBYTE *buf, ULONG len)
{
    ULONG i;

    if (len < 6 || buf[0] != '.' || buf[1] != 'r' ||
        buf[2] != 'a' || buf[3] != 0xFD) {
        return -1;
    }

    if (buf[5] == 4) {
        if (len < 64) {
            return -1;
        }
        i = (ULONG)buf[56] + 58UL;
        if (i + 4 > len) {
            return -1;
        }
        if (buf[i] == '2' && buf[i + 1] == '8' &&
            buf[i + 2] == '_' && buf[i + 3] == '8') {
            priv->rd_CodecFourCC = RM_FOURCC_RA288;
        } else if (buf[i] == 'd' && buf[i + 1] == 'n' &&
            buf[i + 2] == 'e' && buf[i + 3] == 't') {
            priv->rd_CodecFourCC = RM_FOURCC_AC3;
        } else {
            return -1;
        }
        priv->rd_Audio.af_SampleRate = RmBE16(buf + 48);
        priv->rd_Audio.af_Channels = RmBE16(buf + 54);
        priv->rd_BlockSize = RmBE32(buf + 24);
    } else if (buf[5] == 3) {
        if (len < 14) {
            return -1;
        }
        priv->rd_CodecFourCC = RM_FOURCC_RA144;
        priv->rd_Audio.af_SampleRate = 8000;
        priv->rd_Audio.af_Channels = RmBE16(buf + 8);
        priv->rd_BlockSize = RmBE32(buf + 10);
    } else {
        return -1;
    }

    if (priv->rd_Audio.af_Channels == 0) {
        priv->rd_Audio.af_Channels = 1;
    }
    priv->rd_Audio.af_Format = FFAF_S16BE;
    priv->rd_Audio.af_Bits = 16;
    priv->rd_Audio.af_Pad = 0;
    RmSetChunkSize(priv);
    return (priv->rd_BlockSize != 0) ? 0 : -1;
}

static LONG
RmParseDirectRa(struct RmDemuxPriv *priv)
{
    const UBYTE *buf;
    ULONG size;
    ULONG headerLen;

    buf = priv->rd_Raw;
    if (priv->rd_RawUsed < 8) {
        return 0;
    }
    if (buf[0] != '.' || buf[1] != 'r' || buf[2] != 'a' || buf[3] != 0xFD) {
        return -1;
    }

    if (buf[5] == 4) {
        if (priv->rd_RawUsed < 22) {
            return 0;
        }
        size = RmBE32(buf + 18);
        if (size < 6) {
            return -1;
        }
        headerLen = 22UL + size - 6UL;
        if (priv->rd_RawUsed < headerLen) {
            return 0;
        }
        if (RmParseCodecData(priv, buf, headerLen) != 0) {
            return -1;
        }
        priv->rd_RawRead = headerLen;
        priv->rd_HeaderDone = 1;
        priv->rd_IsRM = 0;
        return 1;
    }

    if (buf[5] == 3) {
        if (priv->rd_RawUsed < 14) {
            return 0;
        }
        if (RmParseCodecData(priv, buf, priv->rd_RawUsed) != 0) {
            return -1;
        }
        headerLen = 8UL + (ULONG)buf[7];
        if (priv->rd_RawUsed < headerLen) {
            return 0;
        }
        priv->rd_RawRead = headerLen;
        priv->rd_HeaderDone = 1;
        priv->rd_IsRM = 0;
        return 1;
    }

    return -1;
}

/*
 * CONT body (after the 10-byte chunk header): title, author, copyright,
 * comment, each a BE16 length + Latin-1 bytes.
 */
static void
RmParseCont(struct RmDemuxPriv *priv, const UBYTE *p, ULONG len)
{
    static const int keys[4] = {
        FFTAG_TITLE, FFTAG_ARTIST, FFTAG_COPYRIGHT, FFTAG_COMMENT
    };
    ULONG pos;
    ULONG sl;
    int i;

    pos = 0;
    for (i = 0; i < 4 && pos + 2 <= len; i++) {
        sl = ((ULONG)p[pos] << 8) | p[pos + 1];
        pos += 2;
        if (sl > len - pos) {
            break;
        }
        FFTagPut(&priv->rd_Tags, keys[i], p + pos, sl, FFTAG_ENC_AUTO, 0);
        pos += sl;
    }
}

static LONG
RmParseRMHeader(struct RmDemuxPriv *priv)
{
    const UBYTE *buf;
    ULONG rmfSize;
    ULONG headers;
    ULONG pos;
    ULONG n;
    ULONG id;
    ULONG chunkSize;
    ULONG codecOff;
    ULONG nameLen;
    ULONG mimeLen;

    buf = priv->rd_Raw;
    if (priv->rd_RawUsed < 18) {
        return 0;
    }
    if (RmBE32(buf) != RM_CHUNK_RMF) {
        return -1;
    }
    rmfSize = RmBE32(buf + 4);
    if (rmfSize < 18 || priv->rd_RawUsed < rmfSize) {
        return 0;
    }
    if (buf[8] != 0 || buf[9] != 0) {
        return -1;
    }

    headers = RmBE32(buf + 14);
    pos = rmfSize;
    for (n = 0; n < headers; n++) {
        if (priv->rd_RawUsed < pos + 10UL) {
            return 0;
        }
        id = RmBE32(buf + pos);
        chunkSize = RmBE32(buf + pos + 4);
        if (chunkSize < 10 || priv->rd_RawUsed < pos + chunkSize) {
            return 0;
        }

        if (id == RM_CHUNK_PROP && chunkSize >= 50) {
            /* duration (ms) and index_offset for seek / duration */
            priv->rd_DurationMs = RmBE32(buf + pos + 30);
            priv->rd_IndexOffset = RmBE32(buf + pos + 38);
        } else if (id == RM_CHUNK_CONT) {
            RmParseCont(priv, buf + pos + 10, chunkSize - 10);
        } else if (id == RM_CHUNK_MDPR && priv->rd_CodecFourCC == 0) {
            if (chunkSize > 44) {
                priv->rd_StreamId = RmBE16(buf + pos + 10);
                nameLen = buf[pos + 40] + 1UL;
                if (pos + 40UL + nameLen < pos + chunkSize) {
                    mimeLen = buf[pos + 40UL + nameLen] + 1UL;
                    codecOff = pos + 40UL + nameLen + mimeLen + 4UL;
                    if (codecOff < pos + chunkSize) {
                        if (RmParseCodecData(priv, buf + codecOff,
                                pos + chunkSize - codecOff) != 0) {
                            return -1;
                        }
                    }
                }
            }
        } else if (id == RM_CHUNK_DATA) {
            if (chunkSize < 18 || priv->rd_CodecFourCC == 0) {
                return -1;
            }
            priv->rd_PacketsLeft = RmBE32(buf + pos + 10);
            priv->rd_TotalPackets = priv->rd_PacketsLeft;
            priv->rd_DataOffset = pos;   /* buf starts at file byte 0 */
            priv->rd_RawRead = pos + 18UL;
            priv->rd_HeaderDone = 1;
            priv->rd_IsRM = 1;
            return 1;
        }
        pos += chunkSize;
    }
    return -1;
}

static LONG
RmParseHeader(struct RmDemuxPriv *priv)
{
    if (priv->rd_RawUsed < 4) {
        return 0;
    }
    if (RmBE32(priv->rd_Raw) == RM_CHUNK_RMF) {
        return RmParseRMHeader(priv);
    }
    return RmParseDirectRa(priv);
}

static LONG
RmAppendPayload(struct FFHost *host, struct RmDemuxPriv *priv,
    const UBYTE *data, ULONG len)
{
    UBYTE *tmp;
    ULONG i;
    LONG rc;

    if (len == 0) {
        return 0;
    }
    if (priv->rd_CodecFourCC != RM_FOURCC_AC3) {
        return RmQueueAppend(host, &priv->rd_Packets, &priv->rd_PacketsSize,
            &priv->rd_PacketsUsed, data, len);
    }

    tmp = (UBYTE *)host->fh_Alloc(len, MEMF_ANY);
    if (tmp == NULL) {
        return -1;
    }
    for (i = 0; i + 1 < len; i += 2) {
        tmp[i] = data[i + 1];
        tmp[i + 1] = data[i];
    }
    if (i < len) {
        tmp[i] = data[i];
    }
    rc = RmQueueAppend(host, &priv->rd_Packets, &priv->rd_PacketsSize,
        &priv->rd_PacketsUsed, tmp, len);
    host->fh_Free(tmp, len);
    return rc;
}

static LONG
RmFeedDirect(struct FFHost *host, struct RmDemuxPriv *priv)
{
    ULONG avail;

    avail = priv->rd_RawUsed - priv->rd_RawRead;
    if (avail == 0) {
        return 0;
    }
    if (RmAppendPayload(host, priv, priv->rd_Raw + priv->rd_RawRead,
            avail) != 0) {
        return -1;
    }
    priv->rd_RawRead = priv->rd_RawUsed;
    RmQueueCompact(priv->rd_Raw, &priv->rd_RawUsed, &priv->rd_RawRead);
    return 0;
}

static LONG
RmFeedPackets(struct FFHost *host, struct RmDemuxPriv *priv)
{
    const UBYTE *hdr;
    ULONG len;
    ULONG id;
    ULONG payloadLen;

    while (priv->rd_PacketsLeft != 0 &&
        priv->rd_RawUsed - priv->rd_RawRead >= 12UL) {
        hdr = priv->rd_Raw + priv->rd_RawRead;
        if (hdr[0] != 0 || hdr[1] != 0) {
            return -1;
        }
        len = RmBE16(hdr + 2);
        id = RmBE16(hdr + 4);
        if (len < 12) {
            return -1;
        }
        if (priv->rd_RawUsed - priv->rd_RawRead < len) {
            return 0;
        }
        payloadLen = len - 12UL;
        if (id == priv->rd_StreamId) {
            if (RmAppendPayload(host, priv, hdr + 12, payloadLen) != 0) {
                return -1;
            }
        }
        priv->rd_RawRead += len;
        priv->rd_PacketsLeft--;
    }
    if (priv->rd_RawRead > (priv->rd_RawSize >> 1)) {
        RmQueueCompact(priv->rd_Raw, &priv->rd_RawUsed, &priv->rd_RawRead);
    }
    return 0;
}

static LONG FF_PLUGIN_ENTRY
RmDemuxProbe(struct FFHost *host, struct FFProbe *probe)
{
    const UBYTE *p;

    (void)host;
    if (probe == NULL || probe->fp_Header == NULL || probe->fp_HeaderLen < 4) {
        return 0;
    }
    p = (const UBYTE *)probe->fp_Header;
    if (RmBE32(p) == RM_CHUNK_RMF) {
        probe->fp_Mime = (STRPTR)FF_MIME_REALMEDIA;
        return 90;
    }
    if (p[0] == '.' && p[1] == 'r' && p[2] == 'a' && p[3] == 0xFD) {
        probe->fp_Mime = (STRPTR)FF_MIME_REALAUDIO;
        return 90;
    }
    return 0;
}

static struct FFInstance *FF_PLUGIN_ENTRY
RmDemuxOpen(struct FFHost *host)
{
    struct FFInstance *in;
    struct RmDemuxPriv *priv;

    if (host == NULL) {
        return NULL;
    }
    if (DOSBase == NULL) {
        DOSBase = (struct DosLibrary *)host->fh_DOSBase;
    }
    if (RmUtilityRefCount == 0) {
        UtilityBase = (struct Library *)host->fh_OpenLibrary(
            (CONST_STRPTR)"utility.library", 37);
        if (UtilityBase == NULL) {
            return NULL;
        }
    }
    in = (struct FFInstance *)host->fh_Alloc(sizeof(struct FFInstance),
        MEMF_CLEAR | MEMF_ANY);
    if (in == NULL) {
        if (RmUtilityRefCount == 0 && UtilityBase != NULL) {
            host->fh_CloseLibrary((APTR)UtilityBase);
            UtilityBase = NULL;
        }
        return NULL;
    }
    priv = (struct RmDemuxPriv *)host->fh_Alloc(sizeof(struct RmDemuxPriv),
        MEMF_CLEAR | MEMF_ANY);
    if (priv == NULL) {
        host->fh_Free(in, sizeof(struct FFInstance));
        if (RmUtilityRefCount == 0 && UtilityBase != NULL) {
            host->fh_CloseLibrary((APTR)UtilityBase);
            UtilityBase = NULL;
        }
        return NULL;
    }
    in->fi_Plugin = &RmDemuxPlugin;
    in->fi_Host = host;
    in->fi_Private = priv;
    RmUtilityRefCount++;
    return in;
}

static LONG FF_PLUGIN_ENTRY
RmDemuxConfigure(struct FFInstance *inst, struct TagItem *tags)
{
    struct RmDemuxPriv *priv;
    struct FFHost *host;
    ULONG *outfourcc;
    struct FFCodecSetup *outsetup;
    STRPTR path;
    BPTR fh;
    UBYTE *scan;
    LONG got;
    UBYTE *oldRaw;
    ULONG oldRawSize;
    ULONG oldRawUsed;
    ULONG oldRawRead;
    UBYTE oldHeaderDone;
    UBYTE oldIsRM;
    UBYTE oldParseError;

    if (inst == NULL || inst->fi_Private == NULL) {
        return -1;
    }
    priv = (struct RmDemuxPriv *)inst->fi_Private;
    host = inst->fi_Host;

    /*
     * The graph builder asks for the codec fourcc before any source bytes
     * are pushed. For path-backed playback, briefly read the front of the
     * file and run the same header parser against that temporary buffer so
     * FFRegistryFindCodecByFourCC can pick ra144.codec / ra288.codec /
     * a52.codec during pipeline construction.
     */
    if (priv->rd_CodecFourCC == 0 && tags != NULL) {
        path = (STRPTR)GetTagData(FFT_Path, 0UL, tags);
        if (path != NULL && priv->rd_Path == NULL) {
            /* kept so RmSeek can read the INDX chunk */
            priv->rd_PathSize = FFStrLen(path) + 1UL;
            priv->rd_Path = (STRPTR)host->fh_Alloc(priv->rd_PathSize,
                MEMF_ANY);
            if (priv->rd_Path != NULL) {
                FFStrCopy(priv->rd_Path, path);
            }
        }
        if (path != NULL) {
            fh = Open(path, MODE_OLDFILE);
            if (fh != 0) {
                scan = (UBYTE *)host->fh_Alloc(65536UL, MEMF_ANY);
                if (scan != NULL) {
                    got = Read(fh, scan, 65536UL);
                    if (got > 0) {
                        oldRaw = priv->rd_Raw;
                        oldRawSize = priv->rd_RawSize;
                        oldRawUsed = priv->rd_RawUsed;
                        oldRawRead = priv->rd_RawRead;
                        oldHeaderDone = priv->rd_HeaderDone;
                        oldIsRM = priv->rd_IsRM;
                        oldParseError = priv->rd_ParseError;

                        priv->rd_Raw = scan;
                        priv->rd_RawSize = 65536UL;
                        priv->rd_RawUsed = (ULONG)got;
                        priv->rd_RawRead = 0;
                        priv->rd_HeaderDone = 0;
                        priv->rd_IsRM = 0;
                        priv->rd_ParseError = 0;
                        (void)RmParseHeader(priv);

                        priv->rd_Raw = oldRaw;
                        priv->rd_RawSize = oldRawSize;
                        priv->rd_RawUsed = oldRawUsed;
                        priv->rd_RawRead = oldRawRead;
                        priv->rd_HeaderDone = oldHeaderDone;
                        priv->rd_IsRM = oldIsRM;
                        priv->rd_ParseError = oldParseError;
                    }
                    host->fh_Free(scan, 65536UL);
                }
                Close(fh);
            }
        }
    }

    outfourcc = (ULONG *)GetTagData(FFT_TrackCodecFourCC, 0UL, tags);
    if (outfourcc != NULL) {
        *outfourcc = priv->rd_CodecFourCC;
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
        outsetup->cs_CodecFourCC = priv->rd_CodecFourCC;
        outsetup->cs_CodecTag = priv->rd_CodecFourCC;
    }
    return 0;
}

static LONG FF_PLUGIN_ENTRY
RmDemuxPush(struct FFInstance *inst, struct FFBuffer *buf)
{
    struct RmDemuxPriv *priv;
    struct FFHost *host;
    LONG rc;

    if (inst == NULL || inst->fi_Private == NULL || buf == NULL) {
        return -1;
    }
    priv = (struct RmDemuxPriv *)inst->fi_Private;
    host = inst->fi_Host;
    if (priv->rd_ParseError != 0) {
        return -1;
    }
    if (buf->fb_Data != NULL && buf->fb_Size != 0) {
        if (RmQueueAppend(host, &priv->rd_Raw, &priv->rd_RawSize,
                &priv->rd_RawUsed, (const UBYTE *)buf->fb_Data,
                buf->fb_Size) != 0) {
            return -1;
        }
    }
    if (priv->rd_HeaderDone == 0) {
        rc = RmParseHeader(priv);
        if (rc < 0) {
            priv->rd_ParseError = 1;
            return -1;
        }
        if (rc == 0) {
            return 0;
        }
    }
    if (priv->rd_IsRM != 0) {
        return RmFeedPackets(host, priv);
    }
    return RmFeedDirect(host, priv);
}

static LONG FF_PLUGIN_ENTRY
RmDemuxPull(struct FFInstance *inst, struct FFBuffer *buf)
{
    struct RmDemuxPriv *priv;
    ULONG avail;
    ULONG n;

    if (inst == NULL || inst->fi_Private == NULL || buf == NULL) {
        return -1;
    }
    priv = (struct RmDemuxPriv *)inst->fi_Private;
    if (priv->rd_HeaderDone == 0 || priv->rd_ChunkSize == 0) {
        buf->fb_Size = 0;
        return 0;
    }

    avail = priv->rd_PacketsUsed - priv->rd_PacketsRead;
    if (avail < priv->rd_ChunkSize) {
        buf->fb_Size = 0;
        return 0;
    }
    n = priv->rd_ChunkSize;
    if (buf->fb_Data == NULL || buf->fb_Size < n) {
        buf->fb_Flags |= FFBF_ERROR;
        buf->fb_Size = 0;
        return -1;
    }

    FFCopyBytes(priv->rd_Packets + priv->rd_PacketsRead, buf->fb_Data, n);
    priv->rd_PacketsRead += n;
    buf->fb_Size = n;
    buf->fb_Type = FFBT_PACKET;
    buf->fb_Flags = 0;
    CopyMem((APTR)&priv->rd_Audio, (APTR)&buf->fb_Audio,
        sizeof(struct FFAudioFormat));
    buf->fb_CodecSetup.cs_CodecFourCC = 0;
    buf->fb_CodecSetup.cs_CodecTag = 0;
    buf->fb_CodecSetup.cs_BlockAlign = 0;
    buf->fb_CodecSetup.cs_ExtraData = NULL;
    buf->fb_CodecSetup.cs_ExtraDataLen = 0;
    buf->fb_CodecSetup.cs_Flags = 0;
    buf->fb_CodecSetup.cs_CodecFourCC = priv->rd_CodecFourCC;
    buf->fb_CodecSetup.cs_CodecTag = priv->rd_CodecFourCC;
    if (priv->rd_PacketsRead > (priv->rd_PacketsSize >> 1)) {
        RmQueueCompact(priv->rd_Packets, &priv->rd_PacketsUsed,
            &priv->rd_PacketsRead);
    }
    return 0;
}

static void FF_PLUGIN_ENTRY
RmDemuxClose(struct FFInstance *inst)
{
    struct FFHost *host;
    struct RmDemuxPriv *priv;

    if (inst == NULL) {
        return;
    }
    host = inst->fi_Host;
    priv = (struct RmDemuxPriv *)inst->fi_Private;
    if (priv != NULL) {
        if (priv->rd_Raw != NULL) {
            host->fh_Free(priv->rd_Raw, priv->rd_RawSize);
        }
        if (priv->rd_Packets != NULL) {
            host->fh_Free(priv->rd_Packets, priv->rd_PacketsSize);
        }
        if (priv->rd_Path != NULL) {
            host->fh_Free(priv->rd_Path, priv->rd_PathSize);
        }
        host->fh_Free(priv, sizeof(struct RmDemuxPriv));
    }
    host->fh_Free(inst, sizeof(struct FFInstance));
    if (RmUtilityRefCount > 0) {
        RmUtilityRefCount--;
        if (RmUtilityRefCount == 0 && UtilityBase != NULL) {
            host->fh_CloseLibrary((APTR)UtilityBase);
            UtilityBase = NULL;
        }
    }
    (void)RM_CHUNK_PROP;
    (void)RM_CHUNK_CONT;
}

static LONG FF_PLUGIN_ENTRY
RmQueryDuration(struct FFInstance *inst, struct FFTime *out)
{
    struct RmDemuxPriv *priv;
    struct FFTime t;

    if (inst == NULL || inst->fi_Private == NULL || out == NULL) {
        return -1;
    }
    priv = (struct RmDemuxPriv *)inst->fi_Private;
    if (priv->rd_DurationMs == 0) {
        return -1;   /* bare .ra files carry no duration */
    }
    FFTIME_SET_USEC(&t, priv->rd_DurationMs);
    inst->fi_Host->fh_MulDivTime(out, &t, FF_USEC_PER_MSEC, 1UL);
    return 0;
}

static LONG FF_PLUGIN_ENTRY
RmQueryFormat(struct FFInstance *inst, struct TagItem *tags)
{
    struct RmDemuxPriv *priv;
    struct TagItem *t;
    ULONG *pos;

    if (inst == NULL || inst->fi_Private == NULL || tags == NULL) {
        return -1;
    }
    priv = (struct RmDemuxPriv *)inst->fi_Private;
    pos = (ULONG *)GetTagData(FFT_SeekBytePos, 0UL, tags);
    if (pos != NULL) {
        *pos = priv->rd_SeekPos;
    }
    for (t = tags; t->ti_Tag != TAG_DONE; t++) {
        FFTagQuery(&priv->rd_Tags, t);
    }
    return 0;
}

/*
 * Walk the INDX chunk chain for our stream and return the last entry
 * at or before tms (entry: version 2, timestamp ms 4, file offset 4,
 * packet number 4). Returns 0 and fills *off / *pkt, else -1.
 */
#define RM_INDX_BATCH 64UL

static LONG
RmFindIndex(struct FFHost *host, struct RmDemuxPriv *priv, ULONG tms,
    ULONG *off, ULONG *pkt)
{
    BPTR fh;
    UBYTE hdr[20];
    UBYTE *ent;
    ULONG next;
    ULONG count;
    ULONG n;
    ULONG i;
    ULONG want;
    LONG got;
    LONG found;
    UWORD guard;

    found = -1;
    fh = Open(priv->rd_Path, MODE_OLDFILE);
    if (fh == 0) {
        return -1;
    }
    ent = (UBYTE *)host->fh_Alloc(RM_INDX_BATCH * 14UL, MEMF_ANY);
    next = priv->rd_IndexOffset;
    for (guard = 0; ent != NULL && next != 0 && guard < 64; guard++) {
        Seek(fh, (LONG)next, OFFSET_BEGINNING);
        if (Read(fh, hdr, 20) != 20 || RmBE32(hdr) != RM_CHUNK_INDX) {
            break;
        }
        count = RmBE32(hdr + 10);
        next = RmBE32(hdr + 16);
        if (RmBE16(hdr + 14) != priv->rd_StreamId) {
            continue;
        }
        for (n = 0; n < count; n += want) {
            want = count - n;
            if (want > RM_INDX_BATCH) {
                want = RM_INDX_BATCH;
            }
            got = Read(fh, ent, (LONG)(want * 14UL));
            if (got != (LONG)(want * 14UL)) {
                n = count;
                break;
            }
            for (i = 0; i < want; i++) {
                if (RmBE32(ent + i * 14UL + 2) > tms) {
                    n = count;
                    break;
                }
                *off = RmBE32(ent + i * 14UL + 6);
                *pkt = RmBE32(ent + i * 14UL + 10);
                found = 0;
            }
        }
        break;   /* our stream's index done */
    }
    if (ent != NULL) {
        host->fh_Free(ent, RM_INDX_BATCH * 14UL);
    }
    Close(fh);
    return found;
}

/*
 * Push-fed: reset the parser and return FFSEEK_RC_SOURCE so the engine
 * byte-seeks file.source to rd_SeekPos. Target 0 restarts at byte 0
 * and re-parses the header. Other targets need a RealMedia INDX chunk
 * (written by every RealProducer): we land on the indexed packet at or
 * before the target with the header kept, so Push resumes straight in
 * the packet stream. Bare .ra files and RM without INDX: rewind only.
 */
static LONG FF_PLUGIN_ENTRY
RmSeek(struct FFInstance *inst, const struct FFTime *time, ULONG flags)
{
    struct RmDemuxPriv *priv;
    struct FFTime t;
    ULONG tms;
    ULONG off;
    ULONG pkt;

    (void)flags;
    if (inst == NULL || inst->fi_Private == NULL || time == NULL) {
        return -1;
    }
    priv = (struct RmDemuxPriv *)inst->fi_Private;
    if (FFTIME_IS_ZERO(time) || FFTIME_IS_NEG(time)) {
        priv->rd_RawUsed = 0;
        priv->rd_RawRead = 0;
        priv->rd_PacketsUsed = 0;
        priv->rd_PacketsRead = 0;
        priv->rd_PacketsLeft = 0;
        priv->rd_HeaderDone = 0;
        priv->rd_ParseError = 0;
        priv->rd_SeekPos = 0;
        return FFSEEK_RC_SOURCE;
    }
    if (priv->rd_Path == NULL || priv->rd_IndexOffset == 0 ||
        priv->rd_DataOffset == 0 || priv->rd_ChunkSize == 0) {
        return -1;
    }
    inst->fi_Host->fh_MulDivTime(&t, time, 1UL, FF_USEC_PER_MSEC);
    tms = FFTIME_USEC_SAT(&t);
    off = priv->rd_DataOffset + 18UL;   /* before the first entry */
    pkt = 0;
    (void)RmFindIndex(inst->fi_Host, priv, tms, &off, &pkt);
    if (off < priv->rd_DataOffset + 18UL) {
        return -1;
    }
    priv->rd_RawUsed = 0;
    priv->rd_RawRead = 0;
    priv->rd_PacketsUsed = 0;
    priv->rd_PacketsRead = 0;
    priv->rd_PacketsLeft = (priv->rd_TotalPackets > pkt) ?
        priv->rd_TotalPackets - pkt : 0UL;
    priv->rd_HeaderDone = 1;
    priv->rd_IsRM = 1;
    priv->rd_ParseError = 0;
    priv->rd_SeekPos = off;
    return FFSEEK_RC_SOURCE;
}
