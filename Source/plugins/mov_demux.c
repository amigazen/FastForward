/*
 * mov_demux.c - QuickTime / MP4 container demuxer (MVP)
 *
 * Parses moov sample tables and emits one FFBT_PACKET per sample on Pull.
 * Configure opens the file and builds an interleaved index; Push is a no-op
 * because samples are read directly from disk on Pull (the file.source still
 * runs in the linear pipeline but its output is ignored by this demux).
 */

#include <exec/types.h>
#include <exec/memory.h>
#include <dos/dos.h>
#include <dos/dosextens.h>
#include <proto/exec.h>
#include <proto/utility.h>
#include <proto/dos.h>

#include <libraries/ffplugin.h>
#include <libraries/fastforward.h>
#include <fastforward/ff_string.h>
#define FF_LOG_COMPONENT "mov.demux"
#include <fastforward/ff_log.h>
#include "ff_tags.h"

struct DosLibrary *DOSBase = NULL;


/*
 * SCOPTIONS for the plugins folder enables UTILLIB, which makes SAS/C
 * lower every 32-bit multiply and divide (sample offset / chunk math,
 * stts duration accumulation, frame-rate computation, ...) to inline
 * pragma calls into utility.library. Those pragma stubs read a global
 * named UtilityBase, so we have to declare one here and keep it live
 * for the duration of any demux instance. utility.library is in V37
 * ROM, comfortably below the engine minimum, so a failure to open it
 * is fatal for the demuxer. Mirrors the lazy-open / refcount pattern
 * used by audio.sink, volume.filter and mpegaudio.demux.
 */
struct Library *UtilityBase = NULL;
static UWORD MovDemuxUtilityRefCount = 0;

#define MOV_MAX_TRACKS    4
#define MOV_MAX_STSC     256
#define MOV_MAX_STCO     8192
#define MOV_MAX_STTS     256
#define MOV_MAX_STSZ     65536
#define MOV_MAX_SAMPLES  65536
/* Uncompressed audio is indexed per chunk, split at this many bytes. */
#define MOV_PCM_PACKET_MAX 4096UL   /* x4 after U8-mono -> S16 stereo */

struct MovStscEntry {
    ULONG chunk;
    ULONG samples;
    ULONG id;
};

struct MovSttsEntry {
    ULONG count;
    ULONG delta;
};

struct MovSampleRec {
    ULONG offset;
    ULONG size;
    ULONG ticks;        /* presentation time in the track's timescale */
    UBYTE track;
    UBYTE is_video;
    UBYTE key;          /* sync sample (stss), or every sample without one */
    UBYTE pad;
};

struct MovTrack {
    ULONG handler;
    ULONG fourcc;
    ULONG timescale;
    ULONG sample_count;
    struct FFAudioFormat audio;
    struct FFVideoFormat video;
    struct FFCodecSetup  setup;
    struct MovStscEntry stsc[MOV_MAX_STSC];
    ULONG stsc_count;
    ULONG stco[MOV_MAX_STCO];
    ULONG stco_count;
    ULONG stsz[MOV_MAX_STSZ];
    ULONG stsz_count;
    ULONG stsz_constant;
    struct MovSttsEntry stts[MOV_MAX_STTS];
    ULONG stts_count;
    /*
     * stss (sync sample table) points into the moov buffer, which is
     * alive only while MDParseMoov runs: MDBuildTrackSamples reads it
     * and clears it. No stss atom means every sample is a sync sample.
     */
    const UBYTE *stss;
    ULONG stss_count;
    /*
     * ctts (composition offsets: PTS = DTS + offset) likewise points
     * into the moov buffer. H.264 / MPEG-4 streams with B-frames have
     * one; samples are stamped with their presentation time.
     */
    const UBYTE *ctts;
    ULONG ctts_count;
    UBYTE is_video;
    UBYTE has_stss;
    UWORD lang;         /* mdhd packed ISO 639-2/T code, 0 if none */
};

struct MovDemuxPriv {
    struct FFHost *host;    /* the instance's host (logging) */
    STRPTR path;
    BPTR file;
    struct MovTrack tracks[MOV_MAX_TRACKS];
    ULONG track_count;
    struct MovSampleRec *index;
    ULONG index_count;
    ULONG index_pos;
    /*
     * The index holds each track's records contiguously, in that
     * track's own order: [trk_start, trk_end). Pull() merges them on
     * the fly by file offset through one cursor per track, so a single
     * demuxer serving every stream emits samples in interleaved order.
     */
    ULONG trk_start[MOV_MAX_TRACKS];
    ULONG trk_end[MOV_MAX_TRACKS];
    ULONG trk_pos[MOV_MAX_TRACKS];
    ULONG track_filter;
    UBYTE configured;
    UBYTE pad[3];
    struct FFTags tags;     /* FFMETA_* container metadata (moov/udta) */
    struct FFTagPic pic;    /* ilst 'covr' cover art (FFMETA_Picture) */
};

static CONST_STRPTR MovTypes[] = {
    FF_MIME_MOV,
    NULL
};

const UBYTE version[] = "$VER: mov.demux 0.1 (FastForward)";

static ULONG MDReadBE32(const UBYTE *p);
static ULONG MDReadBE16(const UBYTE *p);
static LONG MDMatch4(const UBYTE *p, const char *t);
static LONG MDReadFile(struct MovDemuxPriv *priv, ULONG pos,
    APTR buf, ULONG len);
static LONG MDParseMoov(struct MovDemuxPriv *priv, const UBYTE *moov,
    ULONG moovlen);
static LONG MDBuildTrackSamples(struct MovDemuxPriv *priv, ULONG tidx);
static LONG MDBuildIndex(struct MovDemuxPriv *priv);

static LONG FF_PLUGIN_ENTRY MovProbe(struct FFHost *host,
    struct FFProbe *probe);
static struct FFInstance *FF_PLUGIN_ENTRY MovOpen(struct FFHost *host);
static LONG FF_PLUGIN_ENTRY MovConfigure(struct FFInstance *inst,
    struct TagItem *tags);
static LONG FF_PLUGIN_ENTRY MovPush(struct FFInstance *inst,
    struct FFBuffer *buf);
static LONG FF_PLUGIN_ENTRY MovPull(struct FFInstance *inst,
    struct FFBuffer *buf);
static void FF_PLUGIN_ENTRY MovClose(struct FFInstance *inst);
static LONG FF_PLUGIN_ENTRY MovQueryDuration(struct FFInstance *inst,
    struct FFTime *duration);
static LONG FF_PLUGIN_ENTRY MovSeek(struct FFInstance *inst,
    const struct FFTime *time, ULONG flags);
static LONG FF_PLUGIN_ENTRY MovQueryFormat(struct FFInstance *inst,
    struct TagItem *tags);

struct FFPlugin MovDemuxPlugin = {
    FF_PLUGIN_HEADER("org.amigazen.mov.demux", FFK_DEMUX,
                     FFC_AUDIO | FFC_VIDEO | FFC_REENTRANT | FFC_SEEK, 0, 1),
    "QuickTime MOV demuxer",
    MovTypes,
    MovProbe, MovOpen, MovConfigure,
    MovPush, MovPull, MovClose,
    NULL, MovSeek, MovQueryFormat, MovQueryDuration
};

static ULONG
MDReadBE32(const UBYTE *p)
{
    return ((ULONG)p[0] << 24) | ((ULONG)p[1] << 16) |
           ((ULONG)p[2] << 8) | (ULONG)p[3];
}

static ULONG
MDReadBE16(const UBYTE *p)
{
    return ((ULONG)p[0] << 8) | (ULONG)p[1];
}

static LONG
MDMatch4(const UBYTE *p, const char *t)
{
    if (p[0] == (UBYTE)t[0] && p[1] == (UBYTE)t[1] &&
        p[2] == (UBYTE)t[2] && p[3] == (UBYTE)t[3]) {
        return 1;
    }
    return 0;
}

/*
 * Media ticks -> FFTime via the host's 96-bit MulDiv. The previous
 * 32-bit version overflowed (ticks % timescale) * 1e6 for any timescale
 * above 4294 - i.e. every audio track whose timescale is its sample rate.
 */
static void
MDTicksToTime(struct FFHost *host, ULONG ticks, ULONG timescale,
    struct FFTime *out)
{
    struct FFTime t;

    if (timescale == 0 || host == NULL || host->fh_MulDivTime == NULL) {
        FFTIME_SET_NONE(out);
        return;
    }
    FFTIME_SET_USEC(&t, ticks);
    host->fh_MulDivTime(out, &t, FF_USEC_PER_SEC, timescale);
}

static LONG
MDReadFile(struct MovDemuxPriv *priv, ULONG pos, APTR buf, ULONG len)
{
    LONG n;
    if (priv == NULL || priv->file == 0 || buf == NULL) {
        return -1;
    }
    if (Seek(priv->file, (LONG)pos, OFFSET_BEGINNING) < 0) {
        return -1;
    }
    n = Read(priv->file, buf, (LONG)len);
    if (n < 0 || (ULONG)n != len) {
        return -1;
    }
    return 0;
}

/*
 * Bytes per PCM frame for uncompressed QuickTime audio, or 0 for video
 * and compressed audio (which keep one index entry per sample).
 */
static ULONG
MDPcmBytesPerFrame(const struct MovTrack *tr)
{
    ULONG bpf;

    if (tr->is_video) {
        return 0;
    }
    if (tr->fourcc != 0x72617720UL &&     /* 'raw ' */
        tr->fourcc != 0x74776F73UL &&     /* 'twos' */
        tr->fourcc != 0x736F7774UL &&     /* 'sowt' */
        tr->fourcc != 0x4E4F4E45UL &&     /* 'NONE' */
        tr->fourcc != 0x696E3234UL &&     /* 'in24' */
        tr->fourcc != 0x696E3332UL &&     /* 'in32' */
        tr->fourcc != 0x666C3332UL &&     /* 'fl32' */
        tr->fourcc != 0x666C3634UL &&     /* 'fl64' */
        tr->fourcc != 0x756C6177UL &&     /* 'ulaw' */
        tr->fourcc != 0x616C6177UL) {     /* 'alaw' */
        return 0;
    }
    bpf = (ULONG)tr->audio.af_Channels * (((ULONG)tr->audio.af_Bits + 7UL) / 8UL);
    if (bpf == 0) {
        bpf = 1;
    }
    /*
     * A non-1 constant stsz on an uncompressed track already gives the
     * frame size in bytes (newer writers); prefer it.
     */
    if (tr->stsz_constant > 1) {
        bpf = tr->stsz_constant;
    }
    return bpf;
}

static LONG
MDBuildTrackSamples(struct MovDemuxPriv *priv, ULONG tidx)
{
    struct MovTrack *tr;
    ULONG chunk_idx;
    ULONG stsc_idx;
    ULONG sample_in_chunk;
    ULONG samples_per_chunk;
    ULONG chunk_num;
    ULONG offset;
    ULONG si;
    ULONG tick;
    ULONG stts_idx;
    ULONG stts_left;
    ULONG stts_delta;
    ULONG sample_size;
    ULONG k;
    ULONG pcm_bpf;
    ULONG ss_idx;
    ULONG ct_idx;
    ULONG ct_left;
    LONG ct_off;
    LONG ct_base;
    LONG pts;
    UBYTE key;

    if (priv == NULL || tidx >= priv->track_count) {
        return -1;
    }
    tr = &priv->tracks[tidx];
    if (tr->stco_count == 0) {
        tr->stss = NULL;
        tr->stss_count = 0;
        tr->ctts = NULL;
        tr->ctts_count = 0;
        return 0;
    }
    pcm_bpf = MDPcmBytesPerFrame(tr);
    ss_idx = 0;
    ct_idx = 0;
    ct_left = 0;
    ct_off = 0;
    ct_base = 0;
    if (tr->ctts != NULL && tr->ctts_count > 0) {
        ct_left = MDReadBE32(tr->ctts);
        ct_off = (LONG)MDReadBE32(tr->ctts + 4);
        /* Shift so the first sample keeps PTS = DTS (stand-in for elst). */
        ct_base = ct_off;
    }

    stsc_idx = 0;
    samples_per_chunk = tr->stsc[0].samples;
    sample_in_chunk = 0;
    offset = tr->stco[0];
    si = 0;
    tick = 0;
    stts_idx = 0;
    stts_left = 0;
    stts_delta = 0;
    if (tr->stts_count > 0) {
        stts_left = tr->stts[0].count;
        stts_delta = tr->stts[0].delta;
    }

    for (chunk_idx = 0; chunk_idx < tr->stco_count; chunk_idx++) {
        chunk_num = chunk_idx + 1;
        while (stsc_idx + 1 < tr->stsc_count &&
            chunk_num >= tr->stsc[stsc_idx + 1].chunk) {
            stsc_idx++;
            samples_per_chunk = tr->stsc[stsc_idx].samples;
        }
        offset = tr->stco[chunk_idx];
        sample_in_chunk = 0;
        if (pcm_bpf != 0) {
            /*
             * Uncompressed audio: a QuickTime "sample" is one PCM frame
             * (1 byte for 8-bit mono). One index entry per sample gave
             * 1-byte packets that audio.sink discarded (silence) and
             * exhausted MOV_MAX_SAMPLES on long files. Emit the chunk as
             * packets of up to MOV_PCM_PACKET_MAX bytes instead.
             */
            while (sample_in_chunk < samples_per_chunk &&
                priv->index_count < MOV_MAX_SAMPLES) {
                k = samples_per_chunk - sample_in_chunk;
                if (k * pcm_bpf > MOV_PCM_PACKET_MAX) {
                    k = MOV_PCM_PACKET_MAX / pcm_bpf;
                }
                priv->index[priv->index_count].offset = offset;
                priv->index[priv->index_count].size = k * pcm_bpf;
                priv->index[priv->index_count].ticks = tick;
                priv->index[priv->index_count].track = (UBYTE)tidx;
                priv->index[priv->index_count].is_video = 0;
                priv->index[priv->index_count].key = 1;
                priv->index_count++;
                offset += k * pcm_bpf;
                si += k;
                sample_in_chunk += k;
                /* Advance time by k frames through the stts runs. */
                while (k > 0) {
                    if (stts_left == 0) {
                        if (stts_idx + 1 < tr->stts_count) {
                            stts_idx++;
                            stts_left = tr->stts[stts_idx].count;
                            stts_delta = tr->stts[stts_idx].delta;
                        } else {
                            tick += k * (stts_delta != 0 ? stts_delta : 1UL);
                            k = 0;
                            break;
                        }
                    }
                    if (stts_left >= k) {
                        tick += k * stts_delta;
                        stts_left -= k;
                        k = 0;
                    } else {
                        tick += stts_left * stts_delta;
                        k -= stts_left;
                        stts_left = 0;
                    }
                }
            }
            continue;
        }
        while (sample_in_chunk < samples_per_chunk) {
            if (si >= MOV_MAX_SAMPLES) {
                break;
            }
            if (tr->stsz_constant != 0) {
                sample_size = tr->stsz_constant;
            } else if (si < tr->stsz_count) {
                sample_size = tr->stsz[si];
            } else {
                sample_size = 0;
            }
            if (priv->index_count >= MOV_MAX_SAMPLES) {
                break;
            }
            priv->index[priv->index_count].offset = offset;
            priv->index[priv->index_count].size = sample_size;
            pts = (LONG)tick;
            if (tr->ctts != NULL) {
                while (ct_left == 0 && ct_idx + 1 < tr->ctts_count) {
                    ct_idx++;
                    ct_left = MDReadBE32(tr->ctts + ct_idx * 8UL);
                    ct_off = (LONG)MDReadBE32(tr->ctts + ct_idx * 8UL + 4);
                }
                pts += ct_off - ct_base;
                if (pts < 0) {
                    pts = 0;
                }
                if (ct_left > 0) {
                    ct_left--;
                }
            }
            priv->index[priv->index_count].ticks = (ULONG)pts;
            priv->index[priv->index_count].track = (UBYTE)tidx;
            priv->index[priv->index_count].is_video = tr->is_video;
            /* stss entries are 1-based sample numbers, ascending. */
            key = 1;
            if (tr->has_stss) {
                while (ss_idx < tr->stss_count &&
                    MDReadBE32(tr->stss + ss_idx * 4UL) < si + 1UL) {
                    ss_idx++;
                }
                key = (UBYTE)(ss_idx < tr->stss_count &&
                    MDReadBE32(tr->stss + ss_idx * 4UL) == si + 1UL);
            }
            priv->index[priv->index_count].key = key;
            priv->index_count++;

            offset += sample_size;
            si++;
            sample_in_chunk++;
            if (stts_left == 0 && stts_idx + 1 < tr->stts_count) {
                stts_idx++;
                stts_left = tr->stts[stts_idx].count;
                stts_delta = tr->stts[stts_idx].delta;
            }
            if (stts_left > 0) {
                tick += stts_delta;
                stts_left--;
            }
        }
    }
    tr->sample_count = si;
    /* The moov buffer the stss/ctts pointers refer to is freed after parse. */
    tr->stss = NULL;
    tr->stss_count = 0;
    tr->ctts = NULL;
    tr->ctts_count = 0;
    /*
     * Publish the per-track frame rate as a timescale/delta rational
     * so the video sink can size its presentation window: period_us =
     * 1e6 * Den / Num. The first stts entry's delta covers the common
     * constant-rate case; VFR clips just get the opening cadence, which
     * the per-frame timestamps above still pace correctly.
     */
    if (tr->is_video && tr->timescale > 0 && tr->stts_count > 0 &&
        tr->stts[0].delta > 0) {
        tr->video.vf_FrameRateNum = tr->timescale;
        tr->video.vf_FrameRateDen = tr->stts[0].delta;
    }
    return 0;
}

static LONG
MDBuildIndex(struct MovDemuxPriv *priv)
{
    ULONG t;
    if (priv == NULL) {
        return -1;
    }
    priv->index_count = 0;
    for (t = 0; t < priv->track_count; t++) {
        priv->trk_start[t] = priv->index_count;
        if (MDBuildTrackSamples(priv, t) < 0) {
            return -1;
        }
        priv->trk_end[t] = priv->index_count;
        priv->trk_pos[t] = priv->trk_start[t];
    }
    /*
     * Do not sort here: an insertion sort over all samples was O(n*n)
     * and could appear to lock the machine during Configure. Pull()
     * merges the per-track runs instead (see trk_pos).
     */
    return 0;
}

/*
 * MPEG-4 descriptor length: 1-4 bytes, 7 bits each, high bit = more.
 * Returns the number of bytes consumed, 0 if malformed.
 */
static ULONG
MDDescLen(const UBYTE *p, ULONG avail, ULONG *out)
{
    ULONG n;
    ULONG v;

    v = 0;
    for (n = 0; n < 4 && n < avail; n++) {
        v = (v << 7) | (ULONG)(p[n] & 0x7F);
        if ((p[n] & 0x80) == 0) {
            *out = v;
            return n + 1;
        }
    }
    return 0;
}

/*
 * Find an 'esds' atom inside a sample entry (directly, or nested in a
 * QuickTime 'wave' atom) and parse its descriptor chain:
 *   ES_Descriptor (0x03) -> DecoderConfig (0x04) -> DecSpecificInfo (0x05)
 * The DecSpecificInfo bytes (AAC AudioSpecificConfig, MPEG-4 video VOL
 * headers) become the track's cs_ExtraData. The DecoderConfig object
 * type remaps MP3 / MPEG-1/2 video carried as 'mp4a' / 'mp4v' to the
 * fourccs of their own decoders.
 */
static void
MDParseEsds(struct FFHost *host, struct MovTrack *tr, const UBYTE *entry, ULONG elen)
{
    const UBYTE *p;
    const UBYTE *end;
    ULONG i;
    ULONG asz;
    ULONG len;
    ULONG n;
    UBYTE flags;
    UBYTE oti;

    p = NULL;
    for (i = 8; i + 12 <= elen; i++) {
        if (entry[i] == 'e' && entry[i + 1] == 's' && entry[i + 2] == 'd' &&
            entry[i + 3] == 's' && i >= 4) {
            asz = MDReadBE32(entry + i - 4);
            if (asz >= 12 && i - 4 + asz <= elen) {
                p = entry + i + 8;              /* past type + ver/flags */
                end = entry + i - 4 + asz;
                break;
            }
        }
    }
    if (p == NULL) {
        return;
    }

    /* ES_Descriptor */
    if (p >= end || *p != 0x03) {
        return;
    }
    p++;
    n = MDDescLen(p, (ULONG)(end - p), &len);
    if (n == 0) {
        return;
    }
    p += n;
    if (p + 3 > end) {
        return;
    }
    flags = p[2];
    p += 3;                                     /* ES_ID + flags */
    if (flags & 0x80) {
        p += 2;                                 /* dependsOn_ES_ID */
    }
    if (flags & 0x40) {
        if (p >= end) {
            return;
        }
        p += 1 + (ULONG)p[0];                   /* URL */
    }
    if (flags & 0x20) {
        p += 2;                                 /* OCR_ES_ID */
    }

    /* DecoderConfigDescriptor */
    if (p >= end || *p != 0x04) {
        return;
    }
    p++;
    n = MDDescLen(p, (ULONG)(end - p), &len);
    if (n == 0) {
        return;
    }
    p += n;
    if (p + 13 > end) {
        return;
    }
    oti = p[0];
    p += 13;
    switch (oti) {
    case 0x69:                                  /* MPEG-2 audio (MP3) */
    case 0x6B:                                  /* MPEG-1 audio      */
        tr->fourcc = 0x6D706761UL;              /* 'mpga' */
        break;
    case 0x60: case 0x61: case 0x62: case 0x63:
    case 0x64: case 0x65:                       /* MPEG-2 video      */
    case 0x6A:                                  /* MPEG-1 video      */
        tr->fourcc = 0x6D706776UL;              /* 'mpgv' */
        break;
    default:
        break;
    }
    tr->setup.cs_CodecFourCC = tr->fourcc;
    tr->setup.cs_CodecTag = tr->fourcc;

    /* DecoderSpecificInfo */
    if (p >= end || *p != 0x05) {
        return;
    }
    p++;
    n = MDDescLen(p, (ULONG)(end - p), &len);
    if (n == 0) {
        return;
    }
    p += n;
    if (len == 0 || p + len > end) {
        return;
    }
    if (tr->setup.cs_ExtraData != NULL) {
        FreeMem(tr->setup.cs_ExtraData, tr->setup.cs_ExtraDataLen);
        tr->setup.cs_ExtraData = NULL;
        tr->setup.cs_ExtraDataLen = 0;
    }
    tr->setup.cs_ExtraData = AllocMem(len, MEMF_ANY);
    if (tr->setup.cs_ExtraData != NULL) {
        CopyMem((APTR)p, tr->setup.cs_ExtraData, len);
        tr->setup.cs_ExtraDataLen = len;
    }
    FFPLogDebug(host, "esds oti=%lx fourcc=%lx extra=%lu", (ULONG)oti,
        (ULONG)tr->fourcc, (ULONG)len);
}

/*
 * H.264 'avc1'/'avc3' sample entries carry an 'avcC' atom
 * (AVCDecoderConfigurationRecord: NAL length size, SPS and PPS). Its
 * body becomes the track's cs_ExtraData for h264video.codec.
 */
static void
MDParseAvcC(struct FFHost *host, struct MovTrack *tr, const UBYTE *entry, ULONG elen)
{
    ULONG i;
    ULONG asz;
    ULONG len;

    for (i = 12; i + 4 <= elen; i++) {
        if (entry[i] == 'a' && entry[i + 1] == 'v' && entry[i + 2] == 'c' &&
            entry[i + 3] == 'C') {
            asz = MDReadBE32(entry + i - 4);
            if (asz < 8 + 7 || i - 4 + asz > elen) {
                continue;
            }
            len = asz - 8;
            if (tr->setup.cs_ExtraData != NULL) {
                FreeMem(tr->setup.cs_ExtraData, tr->setup.cs_ExtraDataLen);
                tr->setup.cs_ExtraData = NULL;
                tr->setup.cs_ExtraDataLen = 0;
            }
            tr->setup.cs_ExtraData = AllocMem(len, MEMF_ANY);
            if (tr->setup.cs_ExtraData != NULL) {
                CopyMem((APTR)(entry + i + 4), tr->setup.cs_ExtraData, len);
                tr->setup.cs_ExtraDataLen = len;
            }
            FFPLogDebug(host, "avcC extra=%lu", (ULONG)len);
            return;
        }
    }
}

/*
 * Copy the body of the first child atom 'tag' of a sample entry into
 * the track's cs_ExtraData: the ALAC magic cookie ('alac' atom: version
 * + ALACSpecificConfig, possibly nested in a QuickTime 'wave' atom) and
 * the FLAC-in-MP4 'dfLa' atom (version + metadata blocks).
 */
static void
MDParseChildAtom(struct FFHost *host, struct MovTrack *tr, const UBYTE *entry, ULONG elen,
    ULONG tag)
{
    ULONG i;
    ULONG asz;
    ULONG len;

    for (i = 12; i + 4 <= elen; i++) {
        if (MDReadBE32(entry + i) != tag) {
            continue;
        }
        asz = MDReadBE32(entry + i - 4);
        if (asz < 8 + 4 || i - 4 + asz > elen) {
            continue;
        }
        len = asz - 8;
        if (tr->setup.cs_ExtraData != NULL) {
            FreeMem(tr->setup.cs_ExtraData, tr->setup.cs_ExtraDataLen);
            tr->setup.cs_ExtraData = NULL;
            tr->setup.cs_ExtraDataLen = 0;
        }
        tr->setup.cs_ExtraData = AllocMem(len, MEMF_ANY);
        if (tr->setup.cs_ExtraData != NULL) {
            CopyMem((APTR)(entry + i + 4), tr->setup.cs_ExtraData, len);
            tr->setup.cs_ExtraDataLen = len;
        }
        FFPLogDebug(host, "cookie %08lx extra=%lu", (ULONG)tag, (ULONG)len);
        return;
    }
}

static LONG
MDParseStbl(struct MovDemuxPriv *priv, struct MovTrack *tr,
    const UBYTE *data, ULONG len, ULONG base)
{
    ULONG pos;
    ULONG atomsize;
    ULONG atomtype;
    ULONG i;
    ULONG entry_count;

    pos = 0;
    while (pos + 8 <= len) {
        atomsize = MDReadBE32(data + pos);
        atomtype = MDReadBE32(data + pos + 4);
        if (atomsize < 8) {
            break;
        }
        /*
         * Guard against a corrupted atom size that would either run
         * past the end of the stbl body or overflow `pos + atomsize`.
         * Without this the walker can loop forever (the symptom seen
         * on interview.mov - app froze inside the second trak).
         */
        if (atomsize > len - pos) {
            break;
        }
        if (MDMatch4(data + pos + 4, "stsc")) {
            if (pos + 16 <= len) {
                entry_count = MDReadBE32(data + pos + 12);
                tr->stsc_count = 0;
                for (i = 0; i < entry_count && i < MOV_MAX_STSC; i++) {
                    if (pos + 16 + (i + 1) * 12 > len) {
                        break;
                    }
                    tr->stsc[i].chunk =
                        MDReadBE32(data + pos + 16 + i * 12);
                    tr->stsc[i].samples =
                        MDReadBE32(data + pos + 20 + i * 12);
                    tr->stsc[i].id =
                        MDReadBE32(data + pos + 24 + i * 12);
                    tr->stsc_count++;
                }
            }
        } else if (MDMatch4(data + pos + 4, "stco")) {
            if (pos + 16 <= len) {
                entry_count = MDReadBE32(data + pos + 12);
                tr->stco_count = 0;
                for (i = 0; i < entry_count && i < MOV_MAX_STCO; i++) {
                    if (pos + 16 + (i + 1) * 4 > len) {
                        break;
                    }
                    tr->stco[i] = MDReadBE32(data + pos + 16 + i * 4);
                    tr->stco_count++;
                }
            }
        } else if (MDMatch4(data + pos + 4, "co64")) {
            if (pos + 16 <= len) {
                entry_count = MDReadBE32(data + pos + 12);
                tr->stco_count = 0;
                for (i = 0; i < entry_count && i < MOV_MAX_STCO; i++) {
                    ULONG hi;
                    ULONG lo;
                    if (pos + 16 + (i + 1) * 8 > len) {
                        break;
                    }
                    hi = MDReadBE32(data + pos + 16 + i * 8);
                    lo = MDReadBE32(data + pos + 20 + i * 8);
                    tr->stco[i] = lo;
                    if (hi != 0) {
                        tr->stco[i] = lo;
                    }
                    tr->stco_count++;
                }
            }
        } else if (MDMatch4(data + pos + 4, "stsz")) {
            if (pos + 20 <= len) {
                tr->stsz_constant = MDReadBE32(data + pos + 12);
                entry_count = MDReadBE32(data + pos + 16);
                tr->stsz_count = 0;
                if (tr->stsz_constant == 0) {
                    for (i = 0; i < entry_count && i < MOV_MAX_STSZ; i++) {
                        if (pos + 20 + (i + 1) * 4 > len) {
                            break;
                        }
                        tr->stsz[i] = MDReadBE32(data + pos + 20 + i * 4);
                        tr->stsz_count++;
                    }
                }
            }
        } else if (MDMatch4(data + pos + 4, "stss")) {
            if (pos + 16 <= len) {
                entry_count = MDReadBE32(data + pos + 12);
                if (entry_count > (atomsize - 16) / 4) {
                    entry_count = (atomsize - 16) / 4;
                }
                tr->stss = data + pos + 16;
                tr->stss_count = entry_count;
                tr->has_stss = 1;
            }
        } else if (MDMatch4(data + pos + 4, "ctts")) {
            if (pos + 16 <= len && atomsize >= 16) {
                entry_count = MDReadBE32(data + pos + 12);
                if (entry_count > (atomsize - 16) / 8) {
                    entry_count = (atomsize - 16) / 8;
                }
                tr->ctts = data + pos + 16;
                tr->ctts_count = entry_count;
            }
        } else if (MDMatch4(data + pos + 4, "stts")) {
            if (pos + 16 <= len) {
                entry_count = MDReadBE32(data + pos + 12);
                tr->stts_count = 0;
                for (i = 0; i < entry_count && i < MOV_MAX_STTS; i++) {
                    if (pos + 16 + (i + 1) * 8 > len) {
                        break;
                    }
                    tr->stts[i].count =
                        MDReadBE32(data + pos + 16 + i * 8);
                    tr->stts[i].delta =
                        MDReadBE32(data + pos + 20 + i * 8);
                    tr->stts_count++;
                }
            }
        } else if (MDMatch4(data + pos + 4, "stsd")) {
            /*
             * stsd layout:
             *   [0..7]   atom header (size + 'stsd')
             *   [8..11]  version + flags
             *   [12..15] entry_count
             *   [16..]   first sample description entry
             *
             * Sample description entry layout (offsets relative to
             * the entry start, here pos + 16):
             *   [0..3]   size
             *   [4..7]   data_format (FourCC)
             *   [8..13]  reserved
             *   [14..15] data_reference_index
             *   [16..17] version
             *   [18..19] revision level
             *   [20..23] vendor
             *
             * Video-specific (QuickTime ImageDescription):
             *   [24..27] temporal_quality
             *   [28..31] spatial_quality
             *   [32..33] width                  <-- vf_Width
             *   [34..35] height                 <-- vf_Height
             *   [36..39] horizontal_resolution
             *   ...
             *
             * Audio-specific (QuickTime SoundDescription v0):
             *   [24..25] number_of_channels
             *   [26..27] sample_size
             *   [28..29] compression_id
             *   [30..31] packet_size
             *   [32..35] sample_rate (16.16 fixed point)
             *
             * Previously vf_Width / vf_Height were read from entry+24
             * / entry+26 which is the upper half of temporal_quality
             * (usually 0). Result: w=0, h=0, CvidPush bailed with -1
             * on the first packet. The audio offsets happened to be
             * correct by coincidence.
             */
            if (pos + 16 + 36 <= len) {
                tr->fourcc = MDReadBE32(data + pos + 16 + 4);
                tr->setup.cs_CodecFourCC = tr->fourcc;
                tr->setup.cs_CodecTag = tr->fourcc;
                {
                    ULONG esz;

                    esz = MDReadBE32(data + pos + 16);
                    if (esz > len - (pos + 16)) {
                        esz = len - (pos + 16);
                    }
                    MDParseEsds(priv->host, tr, data + pos + 16, esz);
                    if (tr->fourcc == 0x61766331UL ||   /* 'avc1' */
                        tr->fourcc == 0x61766333UL) {   /* 'avc3' */
                        MDParseAvcC(priv->host, tr, data + pos + 16, esz);
                    } else if (tr->fourcc == 0x616C6163UL) {   /* 'alac' */
                        MDParseChildAtom(priv->host, tr, data + pos + 16, esz,
                            0x616C6163UL);
                    } else if (tr->fourcc == 0x664C6143UL) {   /* 'fLaC' */
                        MDParseChildAtom(priv->host, tr, data + pos + 16, esz,
                            0x64664C61UL);                     /* 'dfLa' */
                    }
                }
                if (tr->is_video) {
                    tr->video.vf_Width =
                        MDReadBE16(data + pos + 16 + 32);
                    tr->video.vf_Height =
                        MDReadBE16(data + pos + 16 + 34);
                    tr->video.vf_PixelFormat = tr->fourcc;
                    /*
                     * Sample-entry depth (entry+82). qtrle.codec needs
                     * it to pick its 1/4/8/16/24/32-bit decoder; it is
                     * carried in cs_BlockAlign, unused for video.
                     */
                    if (pos + 16 + 84 <= len) {
                        tr->setup.cs_BlockAlign =
                            MDReadBE16(data + pos + 16 + 82);
                    }
                    FFPLogDebug(priv->host,
                        "stsd video fourcc=%lx w=%lu h=%lu", (ULONG)tr->fourcc,
                        (ULONG)tr->video.vf_Width, (ULONG)tr->video.vf_Height);
                    FF_PTRACE((priv->host, "stsd video depth=%lu fourcc=%lx",
                        (ULONG)tr->setup.cs_BlockAlign, (ULONG)tr->fourcc));
                } else {
                    tr->audio.af_Channels =
                        (UWORD)MDReadBE16(data + pos + 16 + 24);
                    tr->audio.af_Bits =
                        (UWORD)MDReadBE16(data + pos + 16 + 26);
                    /*
                     * sample_rate is 16.16 fixed point; the integer
                     * part lives in the high 16 bits, so reading the
                     * BE16 at entry+32 gives the correct Hz value
                     * for every sane sample rate (8 kHz - 48 kHz).
                     */
                    tr->audio.af_SampleRate =
                        MDReadBE16(data + pos + 16 + 32);
                    /*
                     * af_Format is a UWORD FFAF_* code, NOT a fourcc:
                     * storing the fourcc truncated it ('raw ' -> 0x7720)
                     * and pcm.codec matched nothing. The fourcc travels
                     * in setup.cs_CodecFourCC; here only map PCM.
                     */
                    switch (tr->fourcc) {
                    case 0x72617720UL:              /* 'raw ' */
                        tr->audio.af_Format = (tr->audio.af_Bits == 16) ?
                            FFAF_S16BE : FFAF_U8;
                        break;
                    case 0x74776F73UL:              /* 'twos' */
                    case 0x4E4F4E45UL:              /* 'NONE' */
                        tr->audio.af_Format = (tr->audio.af_Bits == 8) ?
                            FFAF_S8 : FFAF_S16BE;
                        break;
                    case 0x736F7774UL:              /* 'sowt' */
                        tr->audio.af_Format = (tr->audio.af_Bits == 8) ?
                            FFAF_S8 : FFAF_S16LE;
                        break;
                    /*
                     * Fixed-width PCM whose sample-entry size field is
                     * unreliable (v0 entries often say 16 for G.711):
                     * the fourcc defines the width. pcm.codec reads the
                     * layout from the fourcc; af_Format stays 0.
                     */
                    case 0x756C6177UL:              /* 'ulaw' */
                    case 0x616C6177UL:              /* 'alaw' */
                        tr->audio.af_Bits = 8;
                        tr->audio.af_Format = 0;
                        break;
                    case 0x696E3234UL:              /* 'in24' */
                        tr->audio.af_Bits = 24;
                        tr->audio.af_Format = 0;
                        break;
                    case 0x696E3332UL:              /* 'in32' */
                    case 0x666C3332UL:              /* 'fl32' */
                        tr->audio.af_Bits = 32;
                        tr->audio.af_Format = 0;
                        break;
                    case 0x666C3634UL:              /* 'fl64' */
                        tr->audio.af_Bits = 64;
                        tr->audio.af_Format = 0;
                        break;
                    default:
                        tr->audio.af_Format = 0; /* compressed: see setup */
                        break;
                    }
                    FFPLogDebug(priv->host,
                        "stsd audio fourcc=%lx ch=%lu bits=%lu",
                        (ULONG)tr->fourcc, (ULONG)tr->audio.af_Channels,
                        (ULONG)tr->audio.af_Bits);
                }
            }
        }
        pos += atomsize;
        if (pos > len) {
            break;
        }
    }
    (void)base;
    return 0;
}

static LONG
MDParseTrak(struct MovDemuxPriv *priv, const UBYTE *data, ULONG len)
{
    struct MovTrack *tr;
    ULONG pos;
    ULONG atomsize;
    ULONG i;
    ULONG mp;
    ULONG mp_end;
    ULONG asz;
    ULONG sp;
    ULONG sp_end;
    ULONG ssz;

    if (priv == NULL || priv->track_count >= MOV_MAX_TRACKS) {
        return -1;
    }
    tr = &priv->tracks[priv->track_count];
    tr->timescale = 1000;
    tr->is_video = 0;
    /* A rejected trak leaves this slot to the next one: no stale stss. */
    tr->stss = NULL;
    tr->stss_count = 0;
    tr->has_stss = 0;
    tr->ctts = NULL;
    tr->ctts_count = 0;
    tr->lang = 0;
    pos = 0;
    while (pos + 8 <= len) {
        atomsize = MDReadBE32(data + pos);
        if (atomsize < 8) {
            FFPLogWarn(priv->host, "trak bad atomsize pos=%lu size=%lu",
                (ULONG)pos, (ULONG)atomsize);
            break;
        }
        /*
         * Bounds + overflow check. Previously a corrupted child atom
         * whose size approached 0xFFFFFFFF would wrap pos + atomsize
         * back into [0, len) and the walker spun forever. The exact
         * failure mode seen on interview.mov - the app hung inside
         * MDParseTrak of the second track.
         */
        if (atomsize > len - pos) {
            FFPLogWarn(priv->host, "trak truncated atom pos=%lu size=%lu",
                (ULONG)pos, (ULONG)atomsize);
            break;
        }
        if (MDMatch4(data + pos + 4, "mdia")) {
            mp = pos + 8;
            mp_end = pos + atomsize;
            if (mp_end > len) {
                mp_end = len;
            }
            while (mp + 8 <= mp_end) {
                asz = MDReadBE32(data + mp);
                if (asz < 8 || asz > mp_end - mp) {
                    FFPLogWarn(priv->host, "mdia bad child mp=%lu asz=%lu",
                        (ULONG)mp, (ULONG)asz);
                    break;
                }
                if (MDMatch4(data + mp + 4, "mdhd") && mp + 24 <= len) {
                    /*
                     * mdhd layout after the 8-byte atom header:
                     *   1 byte version + 3 bytes flags, then the
                     *   creation / modification times, then the
                     *   media timescale and duration. For version 0
                     *   the times are 32-bit so timescale sits at
                     *   mp+20; for version 1 they are 64-bit so it
                     *   moves to mp+28. The previous code read mp+12,
                     *   which is the creation_time (a huge Mac epoch
                     *   value). That bogus "timescale" collapsed every
                     *   frame's MDTicksToUsec() result to ~0 us, so the
                     *   whole track reported duration=1 and the video
                     *   sink dropped every frame past the first one as
                     *   "late" (now > timestamp + frame period).
                     */
                    UBYTE mdhd_ver;
                    ULONG ts_off;

                    mdhd_ver = data[mp + 8];
                    if (mdhd_ver == 1) {
                        ts_off = mp + 28;
                    } else {
                        ts_off = mp + 20;
                    }
                    if (ts_off + 4 <= len) {
                        tr->timescale = MDReadBE32(data + ts_off);
                    }
                    /* language follows the duration (8 / 4 bytes) */
                    ts_off += (mdhd_ver == 1) ? 12UL : 8UL;
                    if (ts_off + 2 <= mp + asz) {
                        tr->lang = (UWORD)MDReadBE16(data + ts_off);
                    }
                    if (tr->timescale == 0) {
                        tr->timescale = 1000;
                    }
                } else if (MDMatch4(data + mp + 4, "hdlr") &&
                    mp + 20 <= len) {
                    /*
                     * hdlr atom: after the 8-byte atom header come
                     * 1 byte version + 3 bytes flags + 4 bytes
                     * component_type (QT) / pre_defined (ISO BMFF),
                     * THEN the 4-byte handler_type ('soun', 'vide',
                     * 'hint'). Reading mp+12 captured the QT
                     * component_type / ISO pre_defined slot - which
                     * is zero in every modern .mov file. Skip past
                     * it to land on the actual track-kind FourCC.
                     */
                    /*
                     * Ignore data-reference handlers ('alis', 'url ',
                     * 'rsrc'): they describe where samples live, not
                     * what the track is.
                     */
                    if (MDReadBE32(data + mp + 16) != 0x616C6973UL &&
                        MDReadBE32(data + mp + 16) != 0x75726C20UL &&
                        MDReadBE32(data + mp + 16) != 0x72737263UL) {
                        tr->handler = MDReadBE32(data + mp + 16);
                    }
                    if (tr->handler == 0x736F756EUL) {
                        tr->is_video = 0;
                    } else if (tr->handler == 0x76696465UL) {
                        tr->is_video = 1;
                    }
                } else if (MDMatch4(data + mp + 4, "minf")) {
                    sp = mp + 8;
                    sp_end = mp + asz;
                    if (sp_end > len) {
                        sp_end = len;
                    }
                    while (sp + 8 <= sp_end) {
                        ssz = MDReadBE32(data + sp);
                        if (ssz < 8 || ssz > sp_end - sp) {
                            FFPLogWarn(priv->host,
                                "minf bad child sp=%lu ssz=%lu", (ULONG)sp,
                                (ULONG)ssz);
                            break;
                        }
                        if (MDMatch4(data + sp + 4, "stbl")) {
                            MDParseStbl(priv, tr, data + sp + 8,
                                ssz - 8, sp);
                        }
                        sp += ssz;
                    }
                }
                mp += asz;
            }
        }
        pos += atomsize;
    }
    FF_PTRACE((priv->host, "ParseTrak done is_video=%lu fourcc=%lx stco=%lu",
        (ULONG)tr->is_video, (ULONG)tr->fourcc, (ULONG)tr->stco_count));
    if (tr->stco_count > 0) {
        priv->track_count++;
    }
    (void)i;
    return 0;
}

/* ---- container metadata (moov/udta) -------------------------------- */

#define MD_A9(a, b, c) \
    ((0xA9UL << 24) | ((ULONG)(a) << 16) | ((ULONG)(b) << 8) | (ULONG)(c))

/* FFTAG_xxx key for a udta / ilst atom type, -1 if not mapped. */
static int
MDMetaKey(ULONG type)
{
    if (type == MD_A9('n', 'a', 'm')) {
        return FFTAG_TITLE;
    }
    if (type == MD_A9('A', 'R', 'T') || type == MD_A9('a', 'u', 't') ||
        type == MD_A9('p', 'r', 'f') || type == 0x61415254UL) { /* aART */
        return FFTAG_ARTIST;
    }
    if (type == MD_A9('a', 'l', 'b')) {
        return FFTAG_ALBUM;
    }
    if (type == MD_A9('d', 'a', 'y')) {
        return FFTAG_DATE;
    }
    if (type == MD_A9('g', 'e', 'n') || type == 0x676E7265UL) { /* gnre */
        return FFTAG_GENRE;
    }
    if (type == MD_A9('c', 'm', 't') || type == MD_A9('d', 'e', 's') ||
        type == MD_A9('i', 'n', 'f') || type == 0x64657363UL) { /* desc */
        return FFTAG_COMMENT;
    }
    if (type == MD_A9('c', 'p', 'y') || type == 0x63707274UL) { /* cprt */
        return FFTAG_COPYRIGHT;
    }
    return -1;
}

/* Store a decoded text value; genres go through the ID3 genre rules. */
static void
MDMetaPut(struct MovDemuxPriv *priv, int key, const UBYTE *s, ULONG len,
    int enc)
{
    UBYTE tmp[FFTAG_LEN];
    ULONG n;

    if (key == FFTAG_GENRE) {
        n = FFTagDecode(tmp, s, len, enc);
        FFTagPutGenre(&priv->tags, tmp, n, 0);
        return;
    }
    FFTagPut(&priv->tags, key, s, len, enc, 0);
}

/*
 * ilst 'covr' item: one 'data' atom per picture, type 13 = JPEG,
 * 14 = PNG, 27 = BMP (the image's magic decides the MIME type). The
 * first one is the cover; its bytes are copied out because the moov
 * buffer is freed after parsing.
 */
static void
MDParseCover(struct MovDemuxPriv *priv, const UBYTE *d, ULONG len)
{
    ULONG pos;
    ULONG asz;
    ULONG n;
    UBYTE *buf;

    pos = 0;
    while (pos + 16 <= len && priv->pic.tp_Buf == NULL) {
        asz = MDReadBE32(d + pos);
        if (asz < 8 || asz > len - pos) {
            return;
        }
        n = asz - 16;
        if (MDMatch4(d + pos + 4, "data") && asz > 16 &&
            n <= FFTAG_PIC_MAX) {
            buf = (UBYTE *)priv->host->fh_Alloc(n, MEMF_ANY);
            if (buf != NULL) {
                CopyMem((APTR)(d + pos + 16), (APTR)buf, n);
                if (FFTagPicSet(priv->host, &priv->pic, buf, n, 0, n,
                        NULL, 0, FFPIC_FRONT_COVER)) {
                    FFPLogDebug(priv->host, "cover art: %s %lu bytes"
                        " type %lu", (ULONG)(priv->pic.tp_Pic.fp_Mime !=
                            NULL ? priv->pic.tp_Pic.fp_Mime : (STRPTR)"?"),
                        n, (ULONG)FFPIC_FRONT_COVER);
                }
            }
        }
        pos += asz;
    }
}

/*
 * iTunes / mdta item body: the first 'data' atom holds the value. Its
 * type word is 1 (UTF-8) or 2 (UTF-16BE) for text, 21 / 22 for a
 * big-endian integer (a QuickTime year); 'gnre' holds a 16-bit ID3
 * genre index + 1 with type 0 (implicit).
 */
static void
MDParseDataAtom(struct MovDemuxPriv *priv, ULONG type, int key,
    const UBYTE *d, ULONG len)
{
    ULONG pos;
    ULONG asz;
    ULONG dtype;
    ULONG g;
    ULONG i;
    UBYTE num[12];

    if (type == 0x636F7672UL) {                         /* covr */
        MDParseCover(priv, d, len);
        return;
    }
    if (key < 0) {
        return;
    }
    pos = 0;
    while (pos + 16 <= len) {
        asz = MDReadBE32(d + pos);
        if (asz < 8 || asz > len - pos) {
            return;
        }
        if (MDMatch4(d + pos + 4, "data") && asz >= 16) {
            dtype = MDReadBE32(d + pos + 8) & 0x00FFFFFFUL;
            if (type == 0x676E7265UL) {                 /* gnre */
                if (asz >= 18) {
                    g = MDReadBE16(d + pos + 16);
                    if (g >= 1 && g <= 80) {
                        FFTagPutStr(&priv->tags, FFTAG_GENRE,
                            FFTagGenres[g - 1], 0);
                    }
                }
            } else if (dtype == 1) {
                MDMetaPut(priv, key, d + pos + 16, asz - 16, FFTAG_ENC_UTF8);
            } else if (dtype == 2) {
                MDMetaPut(priv, key, d + pos + 16, asz - 16,
                    FFTAG_ENC_UTF16BE);
            } else if ((dtype == 21 || dtype == 22) && key == FFTAG_DATE &&
                       asz > 16 && asz <= 20) {
                g = 0;
                for (i = 16; i < asz; i++) {
                    g = (g << 8) | (ULONG)d[pos + i];
                }
                i = sizeof(num) - 1;
                num[i] = 0;
                do {
                    num[--i] = (UBYTE)('0' + g % 10);
                    g /= 10;
                } while (g != 0 && i > 0);
                FFTagPut(&priv->tags, key, num + i, sizeof(num) - 1 - i,
                    FFTAG_ENC_LATIN1, 0);
            }
            return;
        }
        pos += asz;
    }
}

#define MD_MAX_KEYS 32

/* FFTAG_xxx key for a "com.apple.quicktime.xxx" mdta key name. */
static int
MDMdtaKey(const UBYTE *n, ULONG len)
{
    static const char pfx[] = "com.apple.quicktime.";
    ULONG i;

    if (len <= sizeof(pfx) - 1) {
        return -1;
    }
    for (i = 0; i < sizeof(pfx) - 1; i++) {
        if (n[i] != (UBYTE)pfx[i]) {
            return -1;
        }
    }
    n += i;
    len -= i;
    if (FFTagKeyIs(n, len, "TITLE") || FFTagKeyIs(n, len, "DISPLAYNAME")) {
        return FFTAG_TITLE;
    }
    if (FFTagKeyIs(n, len, "ARTIST") || FFTagKeyIs(n, len, "AUTHOR") ||
        FFTagKeyIs(n, len, "PERFORMER")) {
        return FFTAG_ARTIST;
    }
    if (FFTagKeyIs(n, len, "ALBUM")) {
        return FFTAG_ALBUM;
    }
    if (FFTagKeyIs(n, len, "YEAR") || FFTagKeyIs(n, len, "CREATIONDATE")) {
        return FFTAG_DATE;
    }
    if (FFTagKeyIs(n, len, "GENRE")) {
        return FFTAG_GENRE;
    }
    if (FFTagKeyIs(n, len, "COMMENT") || FFTagKeyIs(n, len, "DESCRIPTION") ||
        FFTagKeyIs(n, len, "INFORMATION")) {
        return FFTAG_COMMENT;
    }
    if (FFTagKeyIs(n, len, "COPYRIGHT")) {
        return FFTAG_COPYRIGHT;
    }
    return -1;
}

/*
 * 'meta': an ISO full box (version/flags, then hdlr, ilst) in MP4;
 * QuickTime writes it without the version/flags word. A QuickTime
 * 'mdta' meta has a 'keys' atom first, and its ilst items are typed
 * by 1-based key index instead of a fourcc.
 */
static void
MDParseMeta(struct MovDemuxPriv *priv, const UBYTE *d, ULONG len)
{
    ULONG pos;
    ULONG asz;
    ULONG ip;
    ULONG isz;
    ULONG iend;
    ULONG nkeys;
    ULONG ksz;
    ULONG itype;
    UBYTE keymap[MD_MAX_KEYS];
    int key;

    nkeys = 0;
    pos = (len >= 8 && MDMatch4(d + 4, "hdlr")) ? 0UL : 4UL;
    while (pos + 8 <= len) {
        asz = MDReadBE32(d + pos);
        if (asz < 8 || asz > len - pos) {
            break;
        }
        if (MDMatch4(d + pos + 4, "keys") && asz >= 16) {
            /* version/flags, entry count, then (size, 'mdta', name) */
            ip = pos + 16;
            iend = pos + asz;
            nkeys = 0;
            while (ip + 8 <= iend && nkeys < MD_MAX_KEYS) {
                ksz = MDReadBE32(d + ip);
                if (ksz < 8 || ksz > iend - ip) {
                    break;
                }
                key = MDMatch4(d + ip + 4, "mdta") ?
                    MDMdtaKey(d + ip + 8, ksz - 8) : -1;
                keymap[nkeys++] = (UBYTE)((key < 0) ? 0xFF : key);
                ip += ksz;
            }
        } else if (MDMatch4(d + pos + 4, "ilst")) {
            ip = pos + 8;
            iend = pos + asz;
            while (ip + 8 <= iend) {
                isz = MDReadBE32(d + ip);
                if (isz < 8 || isz > iend - ip) {
                    break;
                }
                itype = MDReadBE32(d + ip + 4);
                if (nkeys > 0) {
                    key = (itype >= 1 && itype <= nkeys &&
                           keymap[itype - 1] != 0xFF) ?
                        (int)keymap[itype - 1] : -1;
                } else {
                    key = MDMetaKey(itype);
                }
                MDParseDataAtom(priv, itype, key, d + ip + 8, isz - 8);
                ip += isz;
            }
        }
        pos += asz;
    }
}

/*
 * moov/udta children: 'meta' (iTunes list), QuickTime (c)xxx text
 * atoms (16-bit size + 16-bit language + text, first entry used) and
 * the ISO 'cprt' full box (language + NUL-terminated UTF-8 or UTF-16
 * with BOM).
 */
static void
MDParseUdta(struct MovDemuxPriv *priv, const UBYTE *d, ULONG len)
{
    ULONG pos;
    ULONG asz;
    ULONG type;
    ULONG tl;
    ULONG lang;
    const UBYTE *b;
    ULONG bl;
    int key;

    pos = 0;
    while (pos + 8 <= len) {
        asz = MDReadBE32(d + pos);
        if (asz < 8 || asz > len - pos) {
            break;
        }
        type = MDReadBE32(d + pos + 4);
        b = d + pos + 8;
        bl = asz - 8;
        if (type == 0x6D657461UL) {                     /* meta */
            MDParseMeta(priv, b, bl);
        } else if (type == 0x63707274UL) {              /* cprt */
            if (bl > 6) {
                if (bl >= 8 && b[6] == 0xFE && b[7] == 0xFF) {
                    MDMetaPut(priv, FFTAG_COPYRIGHT, b + 6, bl - 6,
                        FFTAG_ENC_UTF16);
                } else {
                    MDMetaPut(priv, FFTAG_COPYRIGHT, b + 6, bl - 6,
                        FFTAG_ENC_UTF8);
                }
            }
        } else if ((type >> 24) == 0xA9UL) {
            key = MDMetaKey(type);
            if (key >= 0 && bl >= 8 && MDMatch4(b + 4, "data")) {
                /* iTunes-style item outside an ilst */
                MDParseDataAtom(priv, type, key, b, bl);
            } else if (key >= 0 && bl > 4) {
                tl = MDReadBE16(b);
                lang = MDReadBE16(b + 2);
                if (tl > bl - 4) {
                    tl = bl - 4;
                }
                /* Mac language codes (< 0x400) mean Mac Roman text */
                MDMetaPut(priv, key, b + 4, tl,
                    (lang < 0x400UL) ? FFTAG_ENC_AUTO : FFTAG_ENC_UTF8);
            }
        }
        pos += asz;
    }
}

/* Language fallback: the audio (else first) track's mdhd language. */
static void
MDMetaLanguage(struct MovDemuxPriv *priv)
{
    ULONG i;
    UWORD l;
    UBYTE s[4];

    if (priv->tags.tg_Str[FFTAG_LANGUAGE][0] != 0) {
        return;
    }
    l = 0;
    for (i = 0; i < priv->track_count; i++) {
        if (priv->tracks[i].handler == 0x736F756EUL &&
            priv->tracks[i].lang >= 0x400) {
            l = priv->tracks[i].lang;
            break;
        }
    }
    for (i = 0; l == 0 && i < priv->track_count; i++) {
        if (priv->tracks[i].lang >= 0x400) {
            l = priv->tracks[i].lang;
        }
    }
    if (l == 0 || l == 0x7FFF) {
        return;
    }
    s[0] = (UBYTE)(((l >> 10) & 0x1F) + 0x60);
    s[1] = (UBYTE)(((l >> 5) & 0x1F) + 0x60);
    s[2] = (UBYTE)((l & 0x1F) + 0x60);
    s[3] = 0;
    if (s[0] == 'u' && s[1] == 'n' && s[2] == 'd') {
        return;
    }
    FFTagPut(&priv->tags, FFTAG_LANGUAGE, s, 3, FFTAG_ENC_LATIN1, 0);
}

static LONG
MDParseMoov(struct MovDemuxPriv *priv, const UBYTE *moov, ULONG moovlen)
{
    ULONG pos;
    ULONG atomsize;
    ULONG atomtype;

    if (priv == NULL || moov == NULL) {
        return -1;
    }
    priv->track_count = 0;
    FFFillBytes(&priv->tags, sizeof(struct FFTags), 0);
    FFTagPicFree(priv->host, &priv->pic);
    /*
     * moov is the BODY of the moov atom (caller stripped the 8-byte
     * atom header before reading). Start at pos=0 - the previous
     * pos=8 skipped 8 bytes into mvhd, picked up its version/flags
     * as the next "atomsize" (always 0), and broke out of the walk
     * without ever visiting any trak. Net effect was track_count=0
     * even though the file had real audio + video tracks.
     */
    pos = 0;
    while (pos + 8 <= moovlen) {
        atomsize = MDReadBE32(moov + pos);
        atomtype = MDReadBE32(moov + pos + 4);
        FF_PTRACE((priv->host, "moov-child pos=%lu type=%lx size=%lu",
            (ULONG)pos, (ULONG)atomtype, (ULONG)atomsize));
        if (atomsize < 8) {
            break;
        }
        /*
         * Bounds + arithmetic-overflow check on moov children, in
         * the same vein as the trak / mdia / minf walkers.
         */
        if (atomsize > moovlen - pos) {
            FFPLogWarn(priv->host, "moov-child truncated pos=%lu size=%lu",
                (ULONG)pos, (ULONG)atomsize);
            break;
        }
        if (MDMatch4(moov + pos + 4, "trak")) {
            MDParseTrak(priv, moov + pos + 8, atomsize - 8);
        } else if (MDMatch4(moov + pos + 4, "udta")) {
            MDParseUdta(priv, moov + pos + 8, atomsize - 8);
        } else if (MDMatch4(moov + pos + 4, "meta")) {
            MDParseMeta(priv, moov + pos + 8, atomsize - 8);
        }
        pos += atomsize;
    }
    MDMetaLanguage(priv);
    return MDBuildIndex(priv);
}

static LONG FF_PLUGIN_ENTRY
MovProbe(struct FFHost *host, struct FFProbe *probe)
{
    ULONG id;

    (void)host;
    if (probe == NULL || probe->fp_Header == NULL ||
        probe->fp_HeaderLen < 8) {
        return 0;
    }

    /*
     * QuickTime/MP4 files begin with one of three top-level atoms:
     * 'ftyp' (modern), 'moov' (movie-at-start), or 'mdat' (the
     * fragmented "wide" wrapper case). The 4-byte size field varies
     * but the atom-type fourcc is always at offset 4.
     */
    id = MDReadBE32((const UBYTE *)probe->fp_Header + 4);
    if (id != 0x66747970UL && id != 0x6D6F6F76UL &&
        id != 0x6D646174UL) {
        return 0;
    }

    /*
     * Plugin owns its MIME label: callers (FFProbe API,
     * pipeline MOV special-cases, future media browsers) read
     * fp_Mime to learn what was matched, the same way the
     * datatypes.library leaves dtn_Name set on a successful
     * ObtainDataType() return.
     */
    probe->fp_Mime = (STRPTR)FF_MIME_MOV;
    return 100;
}

static struct FFInstance *FF_PLUGIN_ENTRY
MovOpen(struct FFHost *host)
{
    struct FFInstance *in;
    struct MovDemuxPriv *priv;

    if (host == NULL) {
        return NULL;
    }
    if (DOSBase == NULL) {
        DOSBase = (struct DosLibrary *)host->fh_DOSBase;
    }

    /*
     * Lazy-open utility.library on the first instance. The UTILLIB
     * pragma stubs read UtilityBase synchronously, so it must be
     * live before any code path in this plugin runs (the first
     * UMult32/UDivMod32 is hit during MovConfigure when we walk
     * sample tables). Reusing fh_OpenLibrary keeps the reference
     * attributable to fastforward.library's own library context.
     */
    if (MovDemuxUtilityRefCount == 0) {
        UtilityBase = (struct Library *)host->fh_OpenLibrary(
            (CONST_STRPTR)"utility.library", 37);
        if (UtilityBase == NULL) {
            return NULL;
        }
    }

    priv = (struct MovDemuxPriv *)AllocMem(sizeof(struct MovDemuxPriv),
        MEMF_CLEAR | MEMF_ANY);
    if (priv == NULL) {
        if (MovDemuxUtilityRefCount == 0 && UtilityBase != NULL) {
            host->fh_CloseLibrary((APTR)UtilityBase);
            UtilityBase = NULL;
        }
        return NULL;
    }
    priv->index = (struct MovSampleRec *)AllocMem(
        sizeof(struct MovSampleRec) * MOV_MAX_SAMPLES,
        MEMF_CLEAR | MEMF_ANY);
    if (priv->index == NULL) {
        FreeMem(priv, sizeof(struct MovDemuxPriv));
        if (MovDemuxUtilityRefCount == 0 && UtilityBase != NULL) {
            host->fh_CloseLibrary((APTR)UtilityBase);
            UtilityBase = NULL;
        }
        return NULL;
    }
    in = (struct FFInstance *)AllocMem(sizeof(struct FFInstance),
        MEMF_CLEAR | MEMF_ANY);
    if (in == NULL) {
        FreeMem(priv->index,
            sizeof(struct MovSampleRec) * MOV_MAX_SAMPLES);
        FreeMem(priv, sizeof(struct MovDemuxPriv));
        if (MovDemuxUtilityRefCount == 0 && UtilityBase != NULL) {
            host->fh_CloseLibrary((APTR)UtilityBase);
            UtilityBase = NULL;
        }
        return NULL;
    }
    priv->host = host;
    in->fi_Host = host;
    in->fi_Private = priv;
    in->fi_Plugin = &MovDemuxPlugin;
    MovDemuxUtilityRefCount++;
    return in;
}

static LONG FF_PLUGIN_ENTRY
MovConfigure(struct FFInstance *inst, struct TagItem *tags)
{
    struct MovDemuxPriv *priv;
    STRPTR path;
    BPTR fh;
    ULONG pos;
    ULONG filesize;
    ULONG atomsize;
    ULONG atomtype;
    UBYTE hdr[8];
    UBYTE *moovbuf;
    ULONG moovlen;
    LONG n;
    struct FileInfoBlock *fib;
    LONG seekrc;
    ULONG ti;
    struct MovTrack *tr;
    ULONG *outfourcc;
    struct FFCodecSetup *outsetup;

    if (inst == NULL || inst->fi_Private == NULL) {
        return -1;
    }
    priv = (struct MovDemuxPriv *)inst->fi_Private;
    path = (STRPTR)GetTagData(FFT_Path, 0UL, tags);
    priv->track_filter = GetTagData(FFT_TrackKind, 0UL, tags);
    if (path == NULL) {
        FFPLogError(inst->fi_Host, "Configure no path");
        return -1;
    }
    FFPLogDebug(inst->fi_Host, "Configure path='%s'", (ULONG)path);
    if (priv->path != NULL) {
        FreeMem(priv->path, FFStrLen(priv->path) + 1);
    }
    priv->path = (STRPTR)AllocMem(FFStrLen(path) + 1, MEMF_ANY);
    if (priv->path == NULL) {
        FFPLogError(inst->fi_Host, "Configure path alloc fail");
        return -1;
    }
    FFStrCopy(priv->path, path);
    if (priv->file != 0) {
        Close(priv->file);
        priv->file = 0;
    }
    fh = Open(path, MODE_OLDFILE);
    if (fh == 0) {
        FFPLogError(inst->fi_Host, "Configure Open failed ioerr=%ld",
            (ULONG)(IoErr()));
        return -1;
    }
    priv->file = fh;
    FF_PTRACE((inst->fi_Host, "Configure Open ok fh=%lx", (ULONG)fh));

    /*
     * Determine the file size with ExamineFH the same way file.source
     * does. The previous Seek(fh,0,OFFSET_END) approach was wrong:
     * AmigaDOS Seek() returns the PREVIOUS position, not the new one,
     * so right after Open() filesize came back as 0 and the atom
     * walker never executed, MovConfigure returned -1, configured
     * stayed 0 and every MovPull bailed out with -1 (the 163-deep
     * "demux pull err iter=0" loop seen in the trace).
     */
    filesize = 0;
    fib = (struct FileInfoBlock *)AllocDosObject(DOS_FIB, NULL);
    if (fib != NULL) {
        if (ExamineFH(fh, fib)) {
            filesize = (ULONG)fib->fib_Size;
        }
        FreeDosObject(DOS_FIB, fib);
    }
    if (filesize == 0) {
        /*
         * Fallback for filesystems that mis-report through ExamineFH:
         * Seek end then beginning. The SECOND Seek call returns the
         * previous position which is the end-of-file == size.
         */
        Seek(fh, 0, OFFSET_END);
        seekrc = Seek(fh, 0, OFFSET_BEGINNING);
        if (seekrc >= 0) {
            filesize = (ULONG)seekrc;
        }
    } else {
        Seek(fh, 0, OFFSET_BEGINNING);
    }
    FF_PTRACE((inst->fi_Host, "Configure filesize=%lu", (ULONG)filesize));
    if (filesize < 16) {
        FFPLogError(inst->fi_Host, "Configure filesize too small");
        return -1;
    }

    moovbuf = NULL;
    moovlen = 0;
    pos = 0;
    while (pos + 8 <= filesize) {
        if (MDReadFile(priv, pos, hdr, 8) < 0) {
            FFPLogError(inst->fi_Host, "Configure hdr read fail pos=%lu",
                (ULONG)pos);
            break;
        }
        atomsize = MDReadBE32(hdr);
        atomtype = MDReadBE32(hdr + 4);
        FF_PTRACE((inst->fi_Host, "atom pos=%lu type=%lx size=%lu", (ULONG)pos,
            (ULONG)atomtype, (ULONG)atomsize));
        if (atomsize == 1) {
            /*
             * 64-bit extended size: bail out. We deliberately do not
             * try to read a >4 GB atom on AmigaDOS; QuickTime players
             * predating MP4 don't use this form.
             */
            FFPLogError(inst->fi_Host, "Configure 64-bit atom unsupported");
            break;
        }
        if (atomsize < 8) {
            FFPLogError(inst->fi_Host, "Configure bad atomsize=%lu",
                (ULONG)atomsize);
            break;
        }
        if (MDMatch4(hdr + 4, "wide")) {
            pos += 8;
            continue;
        }
        if (MDMatch4(hdr + 4, "moov")) {
            moovlen = atomsize - 8;
            FF_PTRACE((inst->fi_Host, "Configure moov found len=%lu",
                (ULONG)moovlen));
            moovbuf = (UBYTE *)AllocMem(moovlen, MEMF_ANY);
            if (moovbuf != NULL) {
                if (Seek(fh, (LONG)(pos + 8), OFFSET_BEGINNING) < 0) {
                    FFPLogError(inst->fi_Host, "Configure moov seek fail");
                    FreeMem(moovbuf, moovlen);
                    moovbuf = NULL;
                } else {
                    n = Read(fh, moovbuf, (LONG)moovlen);
                    FFPLogError(inst->fi_Host,
                        "Configure moov read n=%ld want=%lu", (ULONG)n,
                        (ULONG)moovlen);
                    if (n < 0 || (ULONG)n != moovlen) {
                        FreeMem(moovbuf, moovlen);
                        moovbuf = NULL;
                    }
                }
            } else {
                FFPLogError(inst->fi_Host, "Configure moov alloc fail");
            }
            break;
        }
        pos += atomsize;
    }
    if (moovbuf == NULL) {
        FFPLogError(inst->fi_Host, "Configure no moov");
        return -1;
    }
    if (MDParseMoov(priv, moovbuf, moovlen) < 0) {
        FFPLogError(inst->fi_Host, "Configure parse-moov failed");
        FreeMem(moovbuf, moovlen);
        return -1;
    }
    FreeMem(moovbuf, moovlen);
    priv->index_pos = 0;
    for (ti = 0; ti < priv->track_count; ti++) {
        priv->trk_pos[ti] = priv->trk_start[ti];
    }
    priv->configured = 1;
    FFPLogDebug(inst->fi_Host, "Configure parsed tracks=%lu samples=%lu",
        (ULONG)priv->track_count, (ULONG)priv->index_count);

    for (ti = 0; ti < priv->track_count; ti++) {
        tr = &priv->tracks[ti];
        FFPLogDebug(inst->fi_Host, "track t=%lu is_video=%lu fourcc=%lx",
            (ULONG)ti, (ULONG)tr->is_video, (ULONG)tr->fourcc);
    }

    outfourcc = (ULONG *)GetTagData(FFT_TrackCodecFourCC, 0UL, tags);
    outsetup = (struct FFCodecSetup *)GetTagData(FFT_TrackCodecSetup,
        0UL, tags);
    if (outfourcc != NULL) {
        *outfourcc = 0;
    }
    if (outsetup != NULL) {
        outsetup->cs_CodecFourCC = 0;
        outsetup->cs_CodecTag = 0;
        outsetup->cs_BlockAlign = 0;
        outsetup->cs_ExtraData = NULL;
        outsetup->cs_ExtraDataLen = 0;
        outsetup->cs_Flags = 0;
    }
    if (outfourcc != NULL || outsetup != NULL) {
        for (ti = 0; ti < priv->track_count; ti++) {
            tr = &priv->tracks[ti];
            if (priv->track_filter == 1 && tr->is_video) {
                continue;
            }
            if (priv->track_filter == 2 && !tr->is_video) {
                continue;
            }
            if (outfourcc != NULL) {
                *outfourcc = tr->fourcc;
            }
            if (outsetup != NULL) {
                CopyMem((APTR)&tr->setup, (APTR)outsetup,
                    sizeof(struct FFCodecSetup));
            }
            break;
        }
    }
    if (outfourcc != NULL) {
        FFPLogDebug(inst->fi_Host, "Configure outfourcc=%lx filter=%lu",
            (ULONG)(*outfourcc), (ULONG)priv->track_filter);
    }

    return 0;
}

static LONG FF_PLUGIN_ENTRY
MovPush(struct FFInstance *inst, struct FFBuffer *buf)
{
    (void)inst;
    (void)buf;
    return 0;
}

static LONG FF_PLUGIN_ENTRY
MovPull(struct FFInstance *inst, struct FFBuffer *buf)
{
    struct MovDemuxPriv *priv;
    struct MovSampleRec *rec;
    struct MovTrack *tr;
    ULONG filter;
    ULONG i;
    static ULONG MovPullCalls = 0;
    static ULONG MovPullSkippedBig = 0;

    if (inst == NULL || inst->fi_Private == NULL || buf == NULL) {
        return -1;
    }
    priv = (struct MovDemuxPriv *)inst->fi_Private;
    if (!priv->configured) {
        return -1;
    }
    filter = priv->track_filter;
    for (;;) {
        ULONG best;
        ULONG bestOff;

        /*
         * Next record: the lowest file offset among the tracks' cursors
         * (file order is the container's own interleave, and keeps the
         * reads sequential). Tracks the filter excludes are skipped.
         */
        best = MOV_MAX_TRACKS;
        bestOff = 0xFFFFFFFFUL;
        for (i = 0; i < priv->track_count; i++) {
            if (priv->trk_pos[i] >= priv->trk_end[i]) {
                continue;
            }
            if (filter == 1 && priv->tracks[i].is_video) {
                continue;
            }
            if (filter == 2 && !priv->tracks[i].is_video) {
                continue;
            }
            if (best == MOV_MAX_TRACKS ||
                priv->index[priv->trk_pos[i]].offset < bestOff) {
                best = i;
                bestOff = priv->index[priv->trk_pos[i]].offset;
            }
        }
        if (best == MOV_MAX_TRACKS) {
            break;
        }
        rec = &priv->index[priv->trk_pos[best]];
        priv->trk_pos[best]++;
        priv->index_pos++;
        tr = &priv->tracks[rec->track];
        if (filter == 1 && rec->is_video) {
            continue;
        }
        if (filter == 2 && !rec->is_video) {
            continue;
        }
        if (rec->size == 0 || rec->size > buf->fb_Size) {
            if (rec->size > buf->fb_Size) {
                MovPullSkippedBig++;
                if (MovPullSkippedBig <= 4) {
                    FFPLogWarn(inst->fi_Host,
                        "Pull skip big size=%lu buf=%lu filter=%lu",
                        (ULONG)rec->size, (ULONG)buf->fb_Size, (ULONG)filter);
                }
            }
            continue;
        }
        if (MDReadFile(priv, rec->offset, buf->fb_Data, rec->size) < 0) {
            FFPLogError(inst->fi_Host, "Pull read fail off=%lu size=%lu",
                (ULONG)rec->offset, (ULONG)rec->size);
            return -1;
        }
        buf->fb_Size = rec->size;
        buf->fb_Stream = (UWORD)rec->track;
        MDTicksToTime(inst->fi_Host, rec->ticks,
            priv->tracks[rec->track].timescale, &buf->fb_Timestamp);
        buf->fb_Flags = rec->key ? FFBF_KEYFRAME : 0;
        /*
         * Timed text needs a cue length: the next sample of the same
         * track (records are per-track contiguous) starts where this
         * one ends; tx3g writes empty samples for the gaps. The last
         * sample has none (the engine uses a default).
         */
        FFTIME_SET_ZERO(&buf->fb_Duration);
        if (tr->fourcc == FFSUB_TX3G &&
            priv->trk_pos[best] < priv->trk_end[best] &&
            priv->index[priv->trk_pos[best]].ticks > rec->ticks) {
            MDTicksToTime(inst->fi_Host,
                priv->index[priv->trk_pos[best]].ticks - rec->ticks,
                tr->timescale, &buf->fb_Duration);
        }
        /*
         * Use CopyMem rather than C structure assignment. SAS/C will
         * lower `buf->fb_Video = tr->video` to a call to its private
         * __CXAMEMCPY helper which lives in sc.lib, and LoadSeg
         * plugins do not link the C runtime (slink line is SC SD ND
         * with no LIB). CopyMem is in Exec, always available, and
         * does the byte-exact copy we want here.
         */
        CopyMem((APTR)&tr->setup, (APTR)&buf->fb_CodecSetup,
            sizeof(struct FFCodecSetup));
        if (rec->is_video) {
            buf->fb_Type = FFBT_PACKET;
            CopyMem((APTR)&tr->video, (APTR)&buf->fb_Video,
                sizeof(struct FFVideoFormat));
        } else {
            buf->fb_Type = FFBT_PACKET;
            CopyMem((APTR)&tr->audio, (APTR)&buf->fb_Audio,
                sizeof(struct FFAudioFormat));
        }
        MovPullCalls++;
        if (MovPullCalls <= 3 ||
            (MovPullCalls & 0x3FF) == 0) {
            FF_PTRACE((inst->fi_Host, "Pull ok n=%lu size=%lu ticks=%lu",
                (ULONG)MovPullCalls, (ULONG)rec->size, (ULONG)rec->ticks));
        }
        return 0;
    }
    FFPLogDebug(inst->fi_Host, "Pull EOF filter=%lu total=%lu", (ULONG)filter,
        (ULONG)MovPullCalls);
    buf->fb_Flags = FFBF_EOF;
    buf->fb_Size = 0;
    (void)i;
    return 0;
}

static void FF_PLUGIN_ENTRY
MovClose(struct FFInstance *inst)
{
    struct MovDemuxPriv *priv;
    struct FFHost *host;

    if (inst == NULL) {
        return;
    }
    host = inst->fi_Host;
    priv = (struct MovDemuxPriv *)inst->fi_Private;
    if (priv != NULL) {
        if (priv->file != 0) {
            Close(priv->file);
        }
        if (priv->path != NULL) {
            FreeMem(priv->path, FFStrLen(priv->path) + 1);
        }
        if (priv->index != NULL) {
            FreeMem(priv->index,
                sizeof(struct MovSampleRec) * MOV_MAX_SAMPLES);
        }
        {
            ULONG t;

            for (t = 0; t < MOV_MAX_TRACKS; t++) {
                if (priv->tracks[t].setup.cs_ExtraData != NULL) {
                    FreeMem(priv->tracks[t].setup.cs_ExtraData,
                        priv->tracks[t].setup.cs_ExtraDataLen);
                }
            }
        }
        FFTagPicFree(host, &priv->pic);
        FreeMem(priv, sizeof(struct MovDemuxPriv));
    }
    FreeMem(inst, sizeof(struct FFInstance));

    /*
     * Pair the lazy-open in MovOpen. Last surviving instance releases
     * utility.library so plugin unload does not leak a library
     * reference. UtilityBase is set to NULL afterwards so any later
     * inline-math call fails loudly rather than chasing a stale
     * pointer.
     */
    if (host != NULL && MovDemuxUtilityRefCount > 0) {
        MovDemuxUtilityRefCount--;
        if (MovDemuxUtilityRefCount == 0 && UtilityBase != NULL) {
            host->fh_CloseLibrary((APTR)UtilityBase);
            UtilityBase = NULL;
        }
    }
}

static LONG FF_PLUGIN_ENTRY
MovQueryDuration(struct FFInstance *inst, struct FFTime *duration)
{
    struct MovDemuxPriv *priv;
    struct FFTime t;
    ULONG k;

    if (inst == NULL || duration == NULL) {
        return -1;
    }
    priv = (struct MovDemuxPriv *)inst->fi_Private;
    if (priv == NULL || !priv->configured) {
        return -1;
    }
    /* Latest sample start across all tracks, each in its own timescale. */
    FFTIME_SET_ZERO(duration);
    for (k = 0; k < priv->index_count; k++) {
        MDTicksToTime(inst->fi_Host, priv->index[k].ticks,
            priv->tracks[priv->index[k].track].timescale, &t);
        if (!FFTIME_IS_NONE(&t) && FFTIME_CMP(&t, duration) > 0) {
            FFTIME_COPY(duration, &t);
        }
    }
    return 0;
}

/*
 * Surface the first video track's pixel dimensions on demand. Parsing
 * stsd already filled tr->video.vf_Width / vf_Height (see MDParseStbl);
 * we walk the track table looking for the first FFTK_VIDEO track and
 * copy those values out through the FFT_Width / FFT_Height tag slots.
 * Returning the *first* video track matches what the player pipeline
 * actually renders - track 0 in a typical QuickTime file - and avoids
 * the cost of exposing every track when callers only need one frame
 * to size the host window around.
 */
/* FFTK_* from the hdlr component subtype ('soun', 'vide', 'text', ...). */
static ULONG
MDTrackKind(const struct MovTrack *tr)
{
    if (tr->is_video) {
        return FFTK_VIDEO;
    }
    switch (tr->handler) {
    case 0x736F756EUL:              /* 'soun' */
    case 0UL:                       /* no hdlr seen: legacy = audio */
        return FFTK_AUDIO;
    case 0x74657874UL:              /* 'text' */
    case 0x7362746CUL:              /* 'sbtl' */
    case 0x73756274UL:              /* 'subt' */
        return FFTK_SUBTITLE;
    default:
        return FFTK_DATA;           /* 'tmcd', 'hint', ... */
    }
}

static LONG FF_PLUGIN_ENTRY
MovQueryFormat(struct FFInstance *inst, struct TagItem *tags)
{
    struct MovDemuxPriv *priv;
    struct MovTrack *vt;
    struct MovTrack *st;
    struct TagItem *iter;
    struct TagItem *t;
    ULONG *p;
    ULONG i;

    if (inst == NULL || inst->fi_Private == NULL) {
        return -1;
    }
    priv = (struct MovDemuxPriv *)inst->fi_Private;
    if (!priv->configured) {
        return -1;
    }
    if (tags == NULL) {
        return 0;
    }

    vt = NULL;
    for (i = 0; i < priv->track_count; i++) {
        if (priv->tracks[i].is_video) {
            vt = &priv->tracks[i];
            break;
        }
    }
    st = (priv->track_count > 0) ? &priv->tracks[0] : NULL;

    iter = tags;
    while ((t = NextTagItem(&iter)) != NULL) {
        if (t->ti_Tag == FFT_StreamIndex) {
            st = (t->ti_Data < priv->track_count) ?
                &priv->tracks[t->ti_Data] : NULL;
            continue;
        }
        if (FFTagQuery(&priv->tags, t) || FFTagPicQuery(&priv->pic, t)) {
            continue;
        }
        p = (ULONG *)t->ti_Data;
        if (p == NULL) {
            continue;
        }
        switch (t->ti_Tag) {
        case FFT_Width:
            if (vt != NULL) {
                *p = (ULONG)vt->video.vf_Width;
            }
            break;
        case FFT_Height:
            if (vt != NULL) {
                *p = (ULONG)vt->video.vf_Height;
            }
            break;
        case FFT_StreamCount:
            *p = priv->track_count;
            break;
        case FFT_StreamKind:
            if (st != NULL) {
                *p = MDTrackKind(st);
            }
            break;
        case FFT_StreamFourCC:
            if (st != NULL) {
                *p = st->fourcc;
            }
            break;
        case FFT_StreamCodecSetup:
            if (st != NULL) {
                CopyMem((APTR)&st->setup, (APTR)p,
                    sizeof(struct FFCodecSetup));
            }
            break;
        case FFT_StreamAudioFormat:
            if (st != NULL && !st->is_video) {
                CopyMem((APTR)&st->audio, (APTR)p,
                    sizeof(struct FFAudioFormat));
            }
            break;
        case FFT_StreamVideoFormat:
            if (st != NULL && st->is_video) {
                CopyMem((APTR)&st->video, (APTR)p,
                    sizeof(struct FFVideoFormat));
            }
            break;
        default:
            break;
        }
    }
    return 0;
}

/*
 * Seek to the video sync sample at or before the target. Each track
 * owns a contiguous index range walked by its own cursor, so seeking
 * is just repositioning the cursors: the video track goes to the last
 * key record (stss) whose presentation time is <= target - scanned in
 * decode order and keeping the latest match, since ctts can reorder
 * non-key PTS - and every other track goes to its last sample at or
 * before that keyframe's time. With no video track the target itself
 * is the anchor. Time 0 (or a target before the first keyframe) is a
 * plain rewind.
 */
static LONG FF_PLUGIN_ENTRY
MovSeek(struct FFInstance *inst, const struct FFTime *time, ULONG flags)
{
    struct MovDemuxPriv *priv;
    struct MovSampleRec *rec;
    struct FFTime anchor;
    struct FFTime t;
    ULONG i;
    ULONG k;
    LONG vtrack;
    LONG found;

    (void)flags;
    if (inst == NULL || inst->fi_Private == NULL || time == NULL) {
        return -1;
    }
    priv = (struct MovDemuxPriv *)inst->fi_Private;
    priv->index_pos = 0;
    for (i = 0; i < priv->track_count; i++) {
        priv->trk_pos[i] = priv->trk_start[i];
    }
    if (FFTIME_IS_NONE(time) || FFTIME_IS_NEG(time) ||
        FFTIME_IS_ZERO(time) || priv->index == NULL) {
        return 0;
    }

    vtrack = -1;
    for (i = 0; i < priv->track_count; i++) {
        if (priv->tracks[i].is_video && priv->trk_end[i] > priv->trk_start[i]) {
            vtrack = (LONG)i;
            break;
        }
    }
    FFTIME_COPY(&anchor, time);
    if (vtrack >= 0) {
        found = -1;
        for (k = priv->trk_start[vtrack]; k < priv->trk_end[vtrack]; k++) {
            rec = &priv->index[k];
            if (!rec->key) {
                continue;
            }
            MDTicksToTime(inst->fi_Host, rec->ticks,
                priv->tracks[vtrack].timescale, &t);
            if (FFTIME_IS_NONE(&t) || FFTIME_CMP(&t, time) > 0) {
                continue;
            }
            found = (LONG)k;
            FFTIME_COPY(&anchor, &t);
        }
        if (found < 0) {
            return 0;               /* before the first keyframe: rewind */
        }
        priv->trk_pos[vtrack] = (ULONG)found;
    }

    for (i = 0; i < priv->track_count; i++) {
        if ((LONG)i == vtrack) {
            continue;
        }
        for (k = priv->trk_start[i]; k < priv->trk_end[i]; k++) {
            MDTicksToTime(inst->fi_Host, priv->index[k].ticks,
                priv->tracks[i].timescale, &t);
            if (FFTIME_IS_NONE(&t) || FFTIME_CMP(&t, &anchor) > 0) {
                break;
            }
            priv->trk_pos[i] = k;
        }
    }
    FFPLogDebug(inst->fi_Host, "Seek anchor=%lu us vpos=%ld",
        (ULONG)(FFTIME_USEC_SAT(&anchor)),
        (LONG)(vtrack >= 0 ? priv->trk_pos[vtrack] : 0));
    return 0;
}
