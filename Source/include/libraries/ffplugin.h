/*
 * SPDX-License-Identifier: BSD-2-Clause
 * SPDX-FileCopyrightText: Copyright 2026 amigazen project
 *
 * Copyright (c) 2026, amigazen project
 * All rights reserved.
 *
 * Redistribution and use in source and binary forms, with or without
 * modification, are permitted provided that the following conditions
 * are met:
 *
 * 1. Redistributions of source code must retain the above copyright
 *    notice, this list of conditions and the following disclaimer.
 *
 * 2. Redistributions in binary form must reproduce the above copyright
 *    notice, this list of conditions and the following disclaimer in
 *    the documentation and/or other materials provided with the
 *    distribution.
 *
 * THIS SOFTWARE IS PROVIDED BY THE COPYRIGHT HOLDERS AND CONTRIBUTORS
 * "AS IS" AND ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT
 * LIMITED TO, THE IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS
 * FOR A PARTICULAR PURPOSE ARE DISCLAIMED. IN NO EVENT SHALL THE
 * COPYRIGHT HOLDER OR CONTRIBUTORS BE LIABLE FOR ANY DIRECT, INDIRECT,
 * INCIDENTAL, SPECIAL, EXEMPLARY, OR CONSEQUENTIAL DAMAGES (INCLUDING,
 * BUT NOT LIMITED TO, PROCUREMENT OF SUBSTITUTE GOODS OR SERVICES;
 * LOSS OF USE, DATA, OR PROFITS; OR BUSINESS INTERRUPTION) HOWEVER
 * CAUSED AND ON ANY THEORY OF LIABILITY, WHETHER IN CONTRACT, STRICT
 * LIABILITY, OR TORT (INCLUDING NEGLIGENCE OR OTHERWISE) ARISING IN
 * ANY WAY OUT OF THE USE OF THIS SOFTWARE, EVEN IF ADVISED OF THE
 * POSSIBILITY OF SUCH DAMAGE.
 */

/*
 * ffplugin.h - FastForward LoadSeg plugin ABI, version 1
 *
 * Each plugin file begins with FFPluginHead; one or more FFPlugin records
 * follow in the same segment (PluginDemo / XAD loader pattern).
 *
 * Extension rules (why every table carries a size or version):
 *   - FFPlugin   p_StructSize + p_Reserved[]; the engine never reads past
 *                p_StructSize, so new entry points use reserved slots and
 *                old plugins (zero-filled) keep loading.
 *   - FFHost     fh_Version + fh_Size; test FF_HOST_HAS(host, fh_X) before
 *                calling any member added after the plugin's FFHOST_VERSION.
 *   - FFBuffer   allocated only by the engine (fh_AllocBuffer*); plugins
 *                must never declare one on the stack or sizeof() it, so the
 *                engine may grow it.
 *   - FFInstance allocated by the plugin (sizeof is ABI); fi_Reserved[]
 *                is the growth room and must be zeroed.
 *
 * Calling convention: every function pointer here is FF_ABI (see
 * <fastforward/compiler.h>), and every implementation must be declared
 * FF_PLUGIN_ENTRY (an alias of FF_ABI) to match.
 *
 * Data model: LoadSeg plugins are built DATA=FARONLY (SAS/C) and
 * never __saveds their entry points - the caller is fastforward.library,
 * not the plugin's own C startup, so there is no plugin A4 to restore.
 *
 * Threading contract (see Docs/PLUGIN_GUIDE.md "Threading"):
 *   p_Probe                 any task, no instance, must be reentrant.
 *   p_Open .. p_Close       one instance is only ever entered by one task
 *                           at a time: the element's run-mode task
 *                           (FFER_INLINE: the task driving the graph).
 *   FFHost callbacks        callable from any task (not interrupts).
 */

#ifndef LIBRARIES_FFPLUGIN_H
#define LIBRARIES_FFPLUGIN_H

#ifndef EXEC_TYPES_H
#include <exec/types.h>
#endif

#ifndef EXEC_LISTS_H
#include <exec/lists.h>
#endif

#ifndef UTILITY_TAGITEM_H
#include <utility/tagitem.h>
#endif

#ifndef DOS_DOS_H
#include <dos/dos.h>           /* BPTR (used in FFPluginHead, etc.) */
#endif

#ifndef FASTFORWARD_COMPILER_H
#include <fastforward/compiler.h>
#endif

/*
 * Forward-declare the chunky-to-planar request struct so the FFHost
 * vtable can take a pointer to it without every plugin including
 * <fastforward/ff_c2p.h>.
 */
struct FFC2PRequest;

/* PluginHead security word: MOVEQ #-1,D0 / RTS */
#define FFPLUGINHEAD_SECURITY  0x70FF4E75UL
#define FFPLUGINHEAD_ID        0x46465049UL  /* 'FFPI' */
#define FFPLUGINHEAD_VERSION   1

#define FFPLUGIN_VERSION       1   /* FFPlugin layout this header describes */
#define FFENGINE_VERSION       1   /* engine ABI level this header targets  */
#define FFHOST_VERSION         2   /* FFHost layout this header describes   */

/* Every plugin entry point implementation carries this. */
#define FF_PLUGIN_ENTRY        FF_ABI

/* ------------------------------------------------------------------ */
/* Time                                                                 */
/*                                                                      */
/* All media time crossing the ABI is a signed 64-bit count of          */
/* microseconds, carried as a hi/lo pair because SAS/C has no 64-bit    */
/* integer type. ~292,000 years of range; no 71-minute wrap.            */
/*                                                                      */
/* The macros evaluate their arguments more than once: pass plain       */
/* pointers, never expressions with side effects. For rate conversion   */
/* (samples <-> usec, 90 kHz <-> usec, ...) use MulDivFFTime() (apps)   */
/* or host->fh_MulDivTime (plugins), which do a 96-bit intermediate.    */
/* ------------------------------------------------------------------ */
struct FFTime {
    LONG  ft_Hi;
    ULONG ft_Lo;
};

/* "No timestamp" sentinel: most negative value. */
#define FFTIME_NONE_HI   ((LONG)0x80000000L)

#define FFTIME_SET_NONE(t)    ((t)->ft_Hi = FFTIME_NONE_HI, (t)->ft_Lo = 0UL)
#define FFTIME_IS_NONE(t)     ((t)->ft_Hi == FFTIME_NONE_HI && (t)->ft_Lo == 0UL)
#define FFTIME_SET_ZERO(t)    ((t)->ft_Hi = 0L, (t)->ft_Lo = 0UL)
#define FFTIME_IS_ZERO(t)     ((t)->ft_Hi == 0L && (t)->ft_Lo == 0UL)
#define FFTIME_IS_NEG(t)      ((t)->ft_Hi < 0L)
/* Set from an unsigned 32-bit microsecond count. */
#define FFTIME_SET_USEC(t, u) ((t)->ft_Hi = 0L, (t)->ft_Lo = (ULONG)(u))
/* Non-negative and below 2^32 usec: safe to read ft_Lo as a ULONG. */
#define FFTIME_FITS_ULONG(t)  ((t)->ft_Hi == 0L)
/* Saturating read as ULONG microseconds (0 if negative). */
#define FFTIME_USEC_SAT(t) \
    (((t)->ft_Hi < 0L) ? 0UL : (((t)->ft_Hi > 0L) ? 0xFFFFFFFFUL : (t)->ft_Lo))
#define FFTIME_COPY(d, s)     ((d)->ft_Hi = (s)->ft_Hi, (d)->ft_Lo = (s)->ft_Lo)
/* -1, 0, 1 */
#define FFTIME_CMP(a, b) \
    (((a)->ft_Hi != (b)->ft_Hi) ? (((a)->ft_Hi < (b)->ft_Hi) ? -1 : 1) : \
     (((a)->ft_Lo != (b)->ft_Lo) ? (((a)->ft_Lo < (b)->ft_Lo) ? -1 : 1) : 0))
/* t += u (u unsigned 32-bit usec) */
#define FFTIME_ADD_USEC(t, u) \
    do { ULONG ffo_ = (t)->ft_Lo; (t)->ft_Lo += (ULONG)(u); \
         if ((t)->ft_Lo < ffo_) (t)->ft_Hi++; } while (0)
/* t -= u (u unsigned 32-bit usec) */
#define FFTIME_SUB_USEC(t, u) \
    do { ULONG ffo_ = (t)->ft_Lo; (t)->ft_Lo -= (ULONG)(u); \
         if ((t)->ft_Lo > ffo_) (t)->ft_Hi--; } while (0)
/* d = a + b   (d may alias a or b) */
#define FFTIME_ADD(d, a, b) \
    do { ULONG ffl_ = (a)->ft_Lo + (b)->ft_Lo; \
         LONG  ffh_ = (a)->ft_Hi + (b)->ft_Hi + ((ffl_ < (a)->ft_Lo) ? 1 : 0); \
         (d)->ft_Lo = ffl_; (d)->ft_Hi = ffh_; } while (0)
/* d = a - b   (d may alias a or b) */
#define FFTIME_SUB(d, a, b) \
    do { ULONG ffl_ = (a)->ft_Lo - (b)->ft_Lo; \
         LONG  ffh_ = (a)->ft_Hi - (b)->ft_Hi - (((a)->ft_Lo < (b)->ft_Lo) ? 1 : 0); \
         (d)->ft_Lo = ffl_; (d)->ft_Hi = ffh_; } while (0)

/*
 * p_Seek flags. A seek target is a media time unless FFSEEK_BYTE is set,
 * in which case the FFTime carries a byte position (ft_Hi:ft_Lo) instead.
 * Sources only implement byte seeks and are always called with
 * FFSEEK_BYTE; demuxers are called with a time.
 */
#define FFSEEK_KEYFRAME  0x0001UL  /* land on the keyframe at/before target */
#define FFSEEK_BACKWARD  0x0002UL  /* prefer the earlier candidate          */
#define FFSEEK_ACCURATE  0x0004UL  /* decode up to the exact target         */
#define FFSEEK_BYTE      0x0008UL  /* target is a byte offset, not a time   */

/*
 * Demuxer p_Seek contract (time targets):
 *   - Called only while the movie is paused (no Push/Pull in flight).
 *   - Reposition so the next Pull returns packets of every stream from
 *     the keyframe at or before the target (the video stream's
 *     keyframe; audio from about the same time). Timestamps stay
 *     absolute media time.
 *   - Return 0 when done, -1 if this target cannot be reached (the
 *     engine leaves the movie where it was).
 *   - A push-fed demuxer resets its parser and returns
 *     FFSEEK_RC_SOURCE; the engine reads FFT_SeekBytePos through
 *     p_QueryFormat and byte-seeks the source there.
 * p_QueryDuration returns 0 and the total media time when known.
 */
#define FFSEEK_RC_SOURCE 1L

/* Time units for MulDivFFTime / fh_MulDivTime */
#define FF_USEC_PER_SEC   1000000UL
#define FF_USEC_PER_MSEC  1000UL

/* Plugin kind (p_Kind) */
#define FFK_SOURCE   1
#define FFK_DEMUX    2
#define FFK_CODEC    3
#define FFK_FILTER   4
#define FFK_SINK     5
#define FFK_MUX      6
#define FFK_CLOCK    7
/*
 * Audio visualiser. Configure gets FFMT_Window / FFMT_RastPort and
 * FFMT_VisualHeight (pixels), plus FFMT_Picture on every Configure when
 * the file has embedded cover art. Push gets about 25 snapshots a
 * second of the PCM being played (S16 native, interleaved, fb_Audio
 * describes it) on the engine's visual Process, and draws them. Never
 * blocks audio.
 */
#define FFK_VISUAL   8

/* Capability flags (p_Caps) */
#define FFC_AUDIO       0x00000001UL
#define FFC_VIDEO       0x00000002UL
#define FFC_REENTRANT   0x00000004UL
#define FFC_ENCODER     0x00000008UL
#define FFC_SEEK        0x00000010UL  /* supports random-access seek */
#define FFC_CLOCK_SLAVE 0x00000020UL  /* plugin can drive clock */
#define FFC_DATA        0x00000040UL  /* generic data (subtitles, MIDI) */
#define FFC_LIVE        0x00000080UL  /* live/non-seekable stream */
#define FFC_IMAGE       0x00000100UL  /* still or animated image */
#define FFC_SUBTITLE    0x00000200UL  /* timed text overlay */
#define FFC_DRAIN       0x00000400UL  /* codec holds data: push EOF to drain */

/* Buffer flags (FFBuffer.fb_Flags) */
#define FFBF_EOF        0x00000001UL
#define FFBF_ERROR      0x00000002UL
#define FFBF_KEYFRAME   0x00000004UL
#define FFBF_OWNED      0x00000008UL
#define FFBF_DISCONT    0x00000010UL  /* timeline discontinuity (seek) */
#define FFBF_HEADER     0x00000020UL  /* codec header, not playable data */
#define FFBF_RENDER_OPTIONAL 0x00000040UL /*
                                           * Decoder produced a frame but
                                           * the sink may skip blitting it
                                           * (late frame drop) without
                                           * breaking inter-frame codecs.
                                           */
#define FFBF_MORE       0x00000080UL  /*
                                       * Codec Pull: more output is ready;
                                       * Pull again before the next Push
                                       * (one packet held several frames).
                                       */
#define FFBF_HURRY      0x00000100UL  /*
                                       * Codec Push: playback is behind
                                       * the clock. A codec may skip
                                       * decoding frames nothing else
                                       * references (MPEG B-pictures).
                                       * It must still advance its own
                                       * timestamps past what it skips.
                                       * Codecs that cannot skip ignore it.
                                       */

/*
 * Buffer memory class (FFBuffer.fb_MemClass).
 *
 * Amiga unified memory means *most* buffers travel in Fast RAM where the
 * 68k is fastest; only the final sink stage typically needs Chip RAM, so
 * Paula / blitter / copper can DMA directly. This is a per-buffer hint;
 * FFBufferAllocClass() honours it. Defaults to FFBM_FAST when zero.
 */
#define FFBM_FAST       0   /* prefer MEMF_FAST | MEMF_PUBLIC          */
#define FFBM_CHIP       1   /* MEMF_CHIP | MEMF_PUBLIC                 */
#define FFBM_LOCAL      2   /* MEMF_LOCAL (24-bit, then Chip if 1MB)   */
#define FFBM_ANY        3   /* MEMF_ANY - engine picks                 */
#define FFBM_VRAM       4   /*
                             * RTG framebuffer-local memory hint:
                             * Picasso96 / CyberGraphX video card
                             * VRAM. Decoders that allocate their
                             * output buffer with this class can be
                             * blit-copied (or in the future,
                             * decoded directly) onto the screen
                             * without crossing the Zorro bus a
                             * second time.
                             *
                             * Today the engine has no RTG-aware
                             * allocator wired into FFBufferAllocClass
                             * so this falls back to FFBM_FAST. Once
                             * a real video sink lands the host
                             * vtable will gain a card-aware path
                             * (Picasso96 p96AllocBitMap or CGX
                             * AllocCardMem) and FFBM_VRAM starts
                             * doing what its name says. Reserving
                             * the constant now keeps the plugin ABI
                             * stable across that transition.
                             */

/* Buffer media type (FFBuffer.fb_Type) */
#define FFBT_UNKNOWN   0
#define FFBT_PACKET    1   /* opaque container packet */
#define FFBT_PCM       2   /* decoded PCM audio */
#define FFBT_VIDEO     3   /* decoded video frame */
#define FFBT_DATA      4   /* generic data */
#define FFBT_EVENT     5   /* control event, no payload */
#define FFBT_SUBTITLE  6   /* timed text cue (see FFSubtitleFormat) */
#define FFBT_IMAGE     7   /* still or animated frame (see FFImageFormat) */
#define FFBT_TEXT      8   /* plain untimed text chunk */

/* PCM sample formats (FFAudioFormat.af_Format) */
#define FFAF_U8        1
#define FFAF_S16BE     2
#define FFAF_S16LE     3
#define FFAF_S8        4
#define FFAF_FLOAT     5

/* Pixel formats (FFVideoFormat.vf_PixelFormat) */
#define FFVF_NONE      0
#define FFVF_RGB24     1
#define FFVF_ARGB32    2
#define FFVF_RGB565    3
#define FFVF_YUV420P   4
#define FFVF_YUV422    5
#define FFVF_CHUNKY8   6   /* indexed via supplied palette */
#define FFVF_PLANAR    7   /* native bitplanes for AGA */
#define FFVF_HAM6      8   /* HAM6 chunky (future ham.sink path) */
#define FFVF_HAM8      9   /* HAM8 chunky (future ham.sink path) */

/*
 * Video sink / codec capability masks used during format negotiation
 * (FFT_VideoSinkCaps, FFT_DecodeVideoCaps). These describe what a
 * plugin can consume or produce, not the pixel layout of a buffer.
 */
#define FFVCF_RGB24    0x00000001UL
#define FFVCF_YUV420P  0x00000002UL
#define FFVCF_CHUNKY8  0x00000004UL
#define FFVCF_PLANAR   0x00000008UL
#define FFVCF_HAM6     0x00000010UL
#define FFVCF_HAM8     0x00000020UL

/*
 * Media-type identification (p_HandledTypes, FFProbe.fp_Mime).
 *
 * The plugin ABI identifies media by *string*, permanently: MIME types
 * for sources/demuxers/sinks and four-character codec tags for codecs.
 * When mediatypes.library is installed the engine maps these strings to
 * mediatypes ids internally (FFProbe.fp_MediaTypesId is informational);
 * plugins never see or store a run-time allocated id, so a plugin built
 * today keeps matching whatever registry is installed tomorrow.
 *
 * The constants below are conveniences, not a closed list.
 */
#define FF_MIME_WAV    "audio/wav"
#define FF_MIME_AIFF   "audio/aiff"
#define FF_MIME_8SVX   "audio/8svx"
#define FF_MIME_16SV   "audio/16sv"
#define FF_MIME_MP3    "audio/mpeg"
#define FF_MIME_AC3    "audio/ac3"
#define FF_MIME_AAC    "audio/aac"
#define FF_MIME_OGG    "application/ogg"
#define FF_MIME_MPEGPS "video/mpeg-ps"
#define FF_MIME_AVI    "video/avi"
#define FF_MIME_MOV    "video/quicktime"
#define FF_MIME_CDXL   "video/x-cdxl"
#define FF_MIME_PNG    "image/png"
#define FF_MIME_GIF    "image/gif"
#define FF_MIME_JPEG   "image/jpeg"
#define FF_MIME_ILBM   "image/ilbm"
#define FF_MIME_SRT    "text/srt"
#define FF_MIME_SSA    "text/ssa"

/*
 * Canonical four-character codec tags (p_HandledTypes for FFK_CODEC).
 * Demuxers return these via FFT_TrackCodecFourCC in Configure():
 *
 *   'mpga' / 'mp1 ' / 'mp2 ' / 'mp3 '  MPEG audio (mpegaudio.codec)
 *   'mpgv' / 'mpg1' / 'mpg2' / 'MPEG'  MPEG video (mpegvideo.codec)
 *   'vorb'                             Ogg Vorbis (vorbis.codec)
 *   'opus'                             Opus (opus.codec)
 *   'flac' / 'fLaC'                    FLAC (flac.codec)
 *   'alac'                             Apple Lossless (alac.codec)
 *   'ac-3' / 'a52 '                    AC-3 (a52.codec, GPL aux)
 *   'aac ' / 'mp4a'                    AAC (aac.codec, GPL aux)
 *   'twos' / 'sowt' / 'raw' / 'CDX8'   PCM (pcm.codec)
 *   'CVID' / 'MSVC' / 'SVQ1' / 'CDXL'  legacy video codecs
 */
#define FF_MIME_TS      "video/mp2t"
#define FF_MIME_MKV     "video/x-matroska"
#define FF_MIME_WEBM    "video/webm"
#define FF_MIME_FLAC    "audio/flac"
#define FF_MIME_VORBIS  "audio/vorbis"
#define FF_MIME_OPUS    "audio/opus"
#define FF_MIME_THEORA  "video/theora"
#define FF_MIME_ALAC    "audio/alac"

/* Pad direction */
#define FFPD_SRC       1   /* output (data flows out) */
#define FFPD_SINK      2   /* input  (data flows in)  */

/* Standard pad names */
#define FFPAD_SRC      "src"
#define FFPAD_SINK     "sink"
#define FFPAD_AUDIO    "audio"
#define FFPAD_VIDEO    "video"
#define FFPAD_SUBTITLE "subtitle"
#define FFPAD_DATA     "data"

/* Event kinds carried via fb_Type == FFBT_EVENT */
#define FFEV_FORMAT    1   /* format change negotiation */
#define FFEV_SEEK      2   /* downstream seek request */
#define FFEV_FLUSH     3   /* discard pending data */
#define FFEV_EOS       4   /* end of stream */
#define FFEV_TAGS      5   /* metadata tag list available */
#define FFEV_QOS       6   /* quality-of-service feedback */
#define FFEV_PROGRESS  7   /* buffering / transcode progress */
#define FFEV_NETWORK   8   /* network state change */
#define FFEV_ERROR     9   /* structured error posted to movie */

struct FFHost;
struct FFInstance;
struct FFBuffer;
struct FFProbe;
struct FFPlugin;
struct FFPluginHead;
struct FFPad;
struct FFClock;
struct FFEvent;
struct FFData;        /* counted bytes - see <libraries/fastforward.h> */
struct FFString;      /* counted text  - see <libraries/fastforward.h> */

struct FFPluginHead {
    ULONG               ph_Security;
    ULONG               ph_ID;
    BPTR                ph_SegList;
    struct FFPluginHead *ph_Next;
    UWORD               ph_Version;      /* FFPLUGINHEAD_VERSION */
    UWORD               ph_Reserved;
    STRPTR              ph_VersString;
    struct FFPlugin    *ph_FirstPlugin;
};

/*
 * One plugin record. Declare it with FF_PLUGIN_HEADER() for the leading
 * fields so new header fields never require editing every plugin:
 *
 *   struct FFPlugin MyPlugin = {
 *       FF_PLUGIN_HEADER("org.example.wav.demux", FFK_DEMUX,
 *                        FFC_AUDIO | FFC_REENTRANT, 1, 0),
 *       "WAV demuxer", MyTypes,
 *       MyProbe, MyOpen, MyConfigure, NULL, MyPull, MyClose,
 *       NULL, MySeek, MyQueryFormat, MyQueryDuration
 *   };
 *
 * Trailing members (p_Reserved) are zero-filled by C.
 *
 * p_Name is the identity and upgrade key: a reverse-DNS string unique to
 * this plugin. A later-loaded plugin with the same p_Name and a higher
 * p_PluginVersion.p_PluginRevision replaces the earlier one.
 */
struct FFPlugin {
    struct FFPlugin *p_Next;
    UWORD            p_StructSize;     /* sizeof(struct FFPlugin)          */
    UWORD            p_Version;        /* FFPLUGIN_VERSION at compile time */
    UWORD            p_EngineVersion;  /* min FFENGINE_VERSION required    */
    UWORD            p_PluginVersion;
    UWORD            p_PluginRevision;
    UWORD            p_Kind;           /* FFK_*                            */
    ULONG            p_Caps;           /* FFC_*                            */
    CONST_STRPTR     p_Name;           /* reverse-DNS identity, required   */
    CONST_STRPTR     p_Description;
    CONST_STRPTR    *p_HandledTypes;   /* MIME / FourCC strings, NULL term */
    LONG              (FF_ABI *p_Probe)(struct FFHost *host, struct FFProbe *probe);
    struct FFInstance *(FF_ABI *p_Open)(struct FFHost *host);
    LONG              (FF_ABI *p_Configure)(struct FFInstance *inst, struct TagItem *tags);
    LONG              (FF_ABI *p_Push)(struct FFInstance *inst, struct FFBuffer *buf);
    LONG              (FF_ABI *p_Pull)(struct FFInstance *inst, struct FFBuffer *buf);
    void              (FF_ABI *p_Close)(struct FFInstance *inst);
    LONG              (FF_ABI *p_Event)(struct FFInstance *inst, struct FFEvent *event);
    LONG              (FF_ABI *p_Seek)(struct FFInstance *inst,
                                       const struct FFTime *time, ULONG flags);
    LONG              (FF_ABI *p_QueryFormat)(struct FFInstance *inst, struct TagItem *tags);
    LONG              (FF_ABI *p_QueryDuration)(struct FFInstance *inst,
                                                struct FFTime *duration);
    APTR             p_Reserved[4];    /* zero; future entry points        */
};

#define FF_PLUGIN_HEADER(name, kind, caps, version, revision) \
    NULL, (UWORD)sizeof(struct FFPlugin), FFPLUGIN_VERSION, FFENGINE_VERSION, \
    (version), (revision), (kind), (caps), (name)

struct FFProbe {
    STRPTR  fp_Path;
    APTR    fp_Header;
    ULONG   fp_HeaderLen;
    ULONG   fp_Score;
    STRPTR  fp_Mime;
    ULONG   fp_MediaTypesId;   /* informational; engine-side mapping only */
};

struct FFAudioFormat {
    ULONG af_SampleRate;
    UWORD af_Channels;
    UWORD af_Format;
    UWORD af_Bits;
    UWORD af_BlockAlign;       /* compressed/container block size, or 0 */
    UWORD af_Pad;              /* format-specific spare field */
};

/*
 * Codec setup/private data carried from demuxers to codecs:
 *
 *   cs_CodecFourCC   canonical codec selector used by the registry
 *   cs_CodecTag      original container-native codec id, if different
 *   cs_BlockAlign    compressed block size for block codecs
 *   cs_ExtraData     codec setup bytes owned by the demuxer/buffer
 *   cs_ExtraDataLen  byte count for cs_ExtraData
 *   cs_Flags         reserved for codec-specific setup flags
 *
 * Demuxers return this per stream through FFT_TrackCodecSetup in
 * p_QueryFormat and mirror it into FFBuffer.fb_CodecSetup on compressed
 * packets. Codecs must copy any extradata they need beyond the current
 * Push call.
 */
struct FFCodecSetup {
    ULONG cs_CodecFourCC;
    ULONG cs_CodecTag;
    ULONG cs_BlockAlign;
    APTR  cs_ExtraData;
    ULONG cs_ExtraDataLen;
    ULONG cs_Flags;
};

struct FFVideoFormat {
    ULONG vf_Width;
    ULONG vf_Height;
    ULONG vf_PixelFormat;
    ULONG vf_FrameRateNum;
    ULONG vf_FrameRateDen;
    ULONG vf_AspectNum;
    ULONG vf_AspectDen;
    ULONG vf_Stride;           /* bytes per scanline */
};

/*
 * Decoded-frame palette carried beside FFVF_CHUNKY8 video buffers.
 * vp_Data points at vp_EntryCount RGB888 triplets. Valid only for the
 * current Push/Pull unless the producer copied it into buffer storage.
 */
struct FFVideoPalette {
    APTR  vp_Data;
    ULONG vp_EntryCount;
    ULONG vp_Flags;
};

/* Subtitle cue when fb_Type == FFBT_SUBTITLE. Text is UTF-8 or locale. */
struct FFSubtitleFormat {
    struct FFTime sf_Start;    /* presentation time */
    struct FFTime sf_Duration; /* cue duration      */
    ULONG sf_Flags;            /* 0 = normal, 1 = forced */
    ULONG sf_TextOffset;       /* byte offset into fb_Data for text */
    ULONG sf_TextLen;          /* text byte count */
};

/*
 * Text subtitle stream fourccs (FFT_StreamFourCC of an FFTK_SUBTITLE
 * stream). Packets carry one cue; fb_Timestamp is its start and
 * fb_Duration its length (zero when the container does not say).
 */
#define FFSUB_SRT   0x73727420UL  /* 'srt ' UTF-8 text, SRT-style tags */
#define FFSUB_ASS   0x61737320UL  /* 'ass ' Matroska ASS/SSA event line */
#define FFSUB_TX3G  0x74783367UL  /* 'tx3g' 3GPP timed text (MP4/MOV)  */

/* Still / animated image metadata when fb_Type == FFBT_IMAGE. */
struct FFImageFormat {
    ULONG if_Width;
    ULONG if_Height;
    ULONG if_PixelFormat;
    ULONG if_Stride;
    ULONG if_FrameCount;       /* 1 = still, >1 = animation */
    ULONG if_LoopCount;        /* 0 = infinite loop */
    ULONG if_FrameDelay;       /* inter-frame delay, usec */
    ULONG if_HasAlpha;
    ULONG if_Progressive;      /* progressive / interlaced decode */
};

/*
 * fe_Tags lifetime: the engine clones the poster's tag list. An event
 * returned by PollFFMovieEvent() stays valid until the next
 * PollFFMovieEvent() on the same movie (or CloseFFMovie()); copy what
 * you need before polling again. Posters may free their own tag list
 * as soon as fh_PostEvent() returns.
 */
struct FFEvent {
    struct Node      fe_Node;
    ULONG            fe_Kind;          /* FFEV_*                  */
    struct FFTime    fe_Time;          /* media time              */
    struct TagItem  *fe_Tags;          /* event-specific data     */
};

/*
 * FFBuffer carries a compressed packet, decoded samples/frames, or a
 * control event. Engine-allocated only (see extension rules above).
 *
 * Ownership is reference counting, nothing else: the engine hands a
 * buffer out with fb_RefCount = 1; a consumer that keeps it beyond the
 * current Push/Pull calls fh_RetainBuffer and later fh_ReleaseBuffer.
 *
 * fb_Stream identifies which elementary stream of the producing demuxer
 * a packet belongs to (0-based, see FFT_StreamCount). Single-stream
 * producers leave it 0. The engine routes packets by fb_Stream.
 *
 * The fb_Audio / fb_Video / fb_Palette / fb_CodecSetup / fb_Subtitle /
 * fb_Image members mirror the *stream* format for convenience. The
 * authoritative format is the one negotiated at Configure/QueryFormat
 * time and re-announced by FFEV_FORMAT; a producer that changes format
 * mid-stream must post FFEV_FORMAT before the first changed buffer.
 *
 * fb_Capacity and fb_Envelope are engine-private: never write them.
 */
struct FFBuffer {
    ULONG                fb_Flags;         /* FFBF_*                   */
    ULONG                fb_Type;          /* FFBT_*                   */
    APTR                 fb_Data;
    ULONG                fb_Size;          /* valid bytes in fb_Data   */
    ULONG                fb_Offset;
    ULONG                fb_Capacity;      /* engine-private           */
    struct FFTime        fb_Timestamp;     /* FFTIME_NONE if unknown   */
    struct FFTime        fb_Duration;      /* zero if unknown          */
    UWORD                fb_Stream;        /* producer stream index    */
    UBYTE                fb_MemClass;      /* FFBM_*                   */
    UBYTE                fb_Pad;
    UWORD                fb_RefCount;
    UWORD                fb_Pad2;
    APTR                 fb_Event;         /* (struct FFEvent *) when EVENT */
    APTR                 fb_Envelope;      /* engine-private           */
    struct FFAudioFormat fb_Audio;
    struct FFVideoFormat fb_Video;
    struct FFVideoPalette fb_Palette;
    struct FFCodecSetup  fb_CodecSetup;
    struct FFSubtitleFormat fb_Subtitle;
    struct FFImageFormat fb_Image;
};

/* Per-plugin instance: allocated by the plugin in p_Open (sizeof is ABI). */
struct FFInstance {
    struct FFPlugin *fi_Plugin;
    struct FFHost   *fi_Host;             /* per-graph host (see FFHost) */
    APTR             fi_Private;
    ULONG            fi_PortIndex;        /* engine-private              */
    struct FFClock  *fi_Clock;            /* graph clock; may be NULL    */
    APTR             fi_Element;          /* engine-side FFElement       */
    APTR             fi_Reserved[4];      /* zero                        */
};

#define FF_HOST_OFFSETOF(m)  ((ULONG)&(((struct FFHost *)0)->m))
/* TRUE when the running engine's FFHost provides member m. */
#define FF_HOST_HAS(host, m) \
    ((host) != NULL && \
     (ULONG)(host)->fh_Size >= FF_HOST_OFFSETOF(m) + sizeof((host)->m))

/*
 * Host services. Each graph gets its own FFHost copy (passed to p_Open
 * and stored in fi_Host): fh_Context identifies that graph to the
 * engine, and fh_LogOutput / fh_LogLevel are that graph's log target, so
 * two applications sharing fastforward.library never see each other's
 * diagnostics or statistics. p_Probe receives the engine-wide host
 * (fh_Context == NULL), whose log calls go to the calling task's
 * application. A host pointer is only valid for the call (p_Probe) or
 * the instance (p_Open .. p_Close) it was given for: never keep one in
 * a static, the per-graph host is freed with its graph.
 *
 * Append-only after v1: new members go at the end and FFHOST_VERSION
 * is bumped; plugins guard late members with FF_HOST_HAS().
 */
struct FFHost {
    UWORD   fh_Version;      /* FFHOST_VERSION of the running engine     */
    UWORD   fh_Size;         /* sizeof(struct FFHost) of the engine      */
    APTR    fh_Engine;       /* engine-private                           */
    APTR    fh_Context;      /* engine-private: owning graph or NULL     */
    void   *fh_SysBase;
    void   *fh_DOSBase;
    APTR    fh_LogOutput;    /* engine-private log BPTR: use fh_LogV     */
    ULONG   fh_LogLevel;     /* FFLOG_* threshold; engine-wide host: the
                                highest any application has set          */

    /* memory */
    APTR    (FF_ABI *fh_Alloc)(ULONG size, ULONG flags);
    void    (FF_ABI *fh_Free)(APTR ptr, ULONG size);

    /*
     * diagnostics: RawDoFmt-style format + argument array, one line per
     * call, no trailing newline. New plugins use fh_LogV (FFHOST_VERSION
     * 2) through <fastforward/ff_log.h>, which adds the component name.
     */
    void    (FF_ABI *fh_Log)(struct FFHost *host, ULONG level,
                             CONST_STRPTR fmt, APTR args);
    void    (FF_ABI *fh_LogLock)(struct FFHost *host);
    void    (FF_ABI *fh_LogUnlock)(struct FFHost *host);

    /* libraries */
    APTR    (FF_ABI *fh_OpenLibrary)(CONST_STRPTR name, ULONG version);
    void    (FF_ABI *fh_CloseLibrary)(APTR lib);

    /* time */
    void    (FF_ABI *fh_GetTime)(struct FFClock *clock, struct FFTime *out);
    LONG    (FF_ABI *fh_SetClockTime)(struct FFHost *host, struct FFClock *clock,
                                      const struct FFTime *time);
    void    (FF_ABI *fh_MulDivTime)(struct FFTime *dst, const struct FFTime *src,
                                    ULONG num, ULONG den);

    /* events and statistics (scoped to fh_Context) */
    LONG    (FF_ABI *fh_PostEvent)(struct FFHost *host, APTR element,
                                   struct FFEvent *event);
    void    (FF_ABI *fh_BumpDropped)(struct FFHost *host, ULONG count);
    void    (FF_ABI *fh_NotifyVideoPresented)(struct FFHost *host, APTR element,
                                              const struct FFTime *timestamp);

    /* buffers */
    APTR    (FF_ABI *fh_AllocBuffer)(struct FFHost *host, ULONG size, ULONG flags);
    APTR    (FF_ABI *fh_AllocBufferClass)(struct FFHost *host, ULONG size,
                                          UBYTE memclass);
    void    (FF_ABI *fh_FreeBuffer)(struct FFHost *host, APTR buffer);
    void    (FF_ABI *fh_RetainBuffer)(struct FFBuffer *buf);
    void    (FF_ABI *fh_ReleaseBuffer)(struct FFHost *host, struct FFBuffer *buf);

    /* chunky-to-planar (see <fastforward/ff_c2p.h>) */
    APTR    (FF_ABI *fh_C2PCreate)(struct FFHost *host, struct TagItem *tags);
    LONG    (FF_ABI *fh_C2PRender)(struct FFHost *host, APTR ctx,
                                   struct FFC2PRequest *req);
    void    (FF_ABI *fh_C2PDispose)(struct FFHost *host, APTR ctx);

    /* colour conversion (see <fastforward/ff_video_convert.h>, ff_ham_enc.h) */
    APTR    (FF_ABI *fh_QuantCreate)(struct FFHost *host, struct TagItem *tags);
    void    (FF_ABI *fh_QuantDispose)(struct FFHost *host, APTR ctx);
    void    (FF_ABI *fh_QuantRgb)(struct FFHost *host, APTR ctx,
                                  UBYTE r, UBYTE g, UBYTE b, UBYTE *out_pen);
    void    (FF_ABI *fh_QuantFrame)(struct FFHost *host, APTR ctx,
                                    const UBYTE *rgb24, UWORD w, UWORD h,
                                    UBYTE *chunky_out);
    APTR    (FF_ABI *fh_PalRemapCreate)(struct FFHost *host, struct TagItem *tags);
    void    (FF_ABI *fh_PalRemapDispose)(struct FFHost *host, APTR ctx);
    LONG    (FF_ABI *fh_PalRemapBuild)(struct FFHost *host, APTR ctx,
                                       const UBYTE *rgb888, ULONG count,
                                       APTR colormap);
    void    (FF_ABI *fh_PalRemapFrame)(struct FFHost *host, APTR ctx,
                                       const UBYTE *chunky_in, ULONG pixels,
                                       UBYTE *chunky_out);
    APTR    (FF_ABI *fh_HamEncCreate)(struct FFHost *host, struct TagItem *tags);
    void    (FF_ABI *fh_HamEncDispose)(struct FFHost *host, APTR ctx);
    LONG    (FF_ABI *fh_HamEncodeRgb24)(struct FFHost *host, APTR ctx,
                                        const UBYTE *rgb24, UWORD w, UWORD h,
                                        const UBYTE *palette_rgb, ULONG pal_count,
                                        UBYTE depth, UBYTE *ham_out);

    /*
     * FFHOST_VERSION 2. One diagnostic line: "[time] L task component:
     * message". level FFLOG_*; component a short name ("audio.sink");
     * fmt/args as RawDoFmt (args points at an array of LONGs), no
     * trailing newline. Cheap to call: returns at once when level is
     * above fh_LogLevel. Callable from any Process, with the per-graph
     * host from p_Open or the engine-wide host given to p_Probe. Guard
     * with FF_HOST_HAS(host, fh_LogV); <fastforward/ff_log.h> does.
     */
    void    (FF_ABI *fh_LogV)(struct FFHost *host, ULONG level,
                              CONST_STRPTR component, CONST_STRPTR fmt,
                              APTR args);
};

#endif /* LIBRARIES_FFPLUGIN_H */
