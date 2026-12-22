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
 * fastforward.h - FastForward multimedia engine public API
 *
 * Inspired by QuickTime (Movie/Track), ffmpeg (AVFormat/AVCodec/AVStream),
 * GStreamer (Element/Pad/Bin), and DirectShow (Filter Graph). Adapted
 * to Amiga conventions: tag lists, OpenLibrary refcounting, exec signal
 * masks for waiting, BPTR-based file handles, and realtime.library
 * synchronisation for sequencer/NLE workloads.
 *
 * Two layers:
 *   - High-level Movie API. Open a path, get tracks, set sinks, play.
 *     Designed so a player app fits in ~30 lines of C.
 *   - Low-level Graph API. Create Elements, get their Pads, link them,
 *     drive the graph by hand. Sufficient for non-linear editors,
 *     transcoders, music sequencers and live mixers.
 *
 * Both layers share the same plugin registry, clock, host services
 * and event system.
 */

#ifndef LIBRARIES_FASTFORWARD_H
#define LIBRARIES_FASTFORWARD_H

#ifndef EXEC_TYPES_H
#include <exec/types.h>
#endif

#ifndef EXEC_NODES_H
#include <exec/nodes.h>
#endif

#ifndef UTILITY_TAGITEM_H
#include <utility/tagitem.h>
#endif

#ifndef LIBRARIES_FFPLUGIN_H
#include <libraries/ffplugin.h>
#endif

#define FASTFORWARDNAME  "fastforward.library"

#define FF_API_VERSION   1

/*
 * Time: every time value in this API is a struct FFTime (signed 64-bit
 * microseconds, see <libraries/ffplugin.h>). Tags documented as
 * "(struct FFTime *)" take a pointer: for Set / Open it points at the
 * value, for Get it points at the caller's FFTime to fill. Use
 * MulDivFFTime() to convert to / from samples, frames, msec etc.
 */

/*
 * Error codes (GetFFLastError). Negative values follow Amiga conventions.
 */
#define FFERR_NONE           0
#define FFERR_NOMEM         -1
#define FFERR_NODEV         -2
#define FFERR_FORMAT        -3
#define FFERR_CODEC         -4
#define FFERR_STREAM        -5
#define FFERR_SYNC          -6
#define FFERR_BUFFER        -7
#define FFERR_NOTOPEN       -8
#define FFERR_NOWINDOW      -9
#define FFERR_HARDWARE      -10
#define FFERR_DECODE        -11
#define FFERR_NETWORK       -12
#define FFERR_TIMEOUT       -13
#define FFERR_NOTSEEKABLE   -14
#define FFERR_CANCELLED     -15
#define FFERR_NOTFOUND      -16
#define FFERR_NOTSUPPORTED  -17

/* Probe recognition modes (FFPG_Recognition) */
#define FFREC_LIGHT   0   /* header sniff only; fast */
#define FFREC_HEAVY   1   /* open demuxer briefly for duration/tracks */

/* Source kinds (FFSO_Kind) */
#define FFSK_FILE      1
#define FFSK_URL       2
#define FFSK_MEMORY    3
#define FFSK_CALLBACK  4

/* Metadata value types (FFMETA_Type tag payload) */
#define FFMV_STRING    1
#define FFMV_LONG      2
#define FFMV_BINARY    3

/*
 * Movie state (GetFFMovieState)
 */
#define FFMS_STOPPED   0
#define FFMS_OPENED    1
#define FFMS_PREROLL   2
#define FFMS_PLAYING   3
#define FFMS_PAUSED    4
#define FFMS_FINISHED  5
#define FFMS_ERROR     6

/*
 * Track kinds (GetFFTrackAttrsA FFTA_Kind)
 */
#define FFTK_AUDIO     1
#define FFTK_VIDEO     2
#define FFTK_DATA      3
#define FFTK_MIDI      4
#define FFTK_SUBTITLE  5

/*
 * Clock kinds (FFCT_Kind)
 */
#define FFCK_TIMER       1   /* timer.device EUNIT_MICROHZ            */
#define FFCK_REALTIME    2   /* realtime.library Conductor            */
#define FFCK_AUDIO       3   /* slave to AHI / audio sink              */
#define FFCK_EXTERNAL    4   /* app drives SetFFClockTime manually    */

/*
 * SeekFFMovie flags. The positioning flags are the plugin FFSEEK_* values
 * (passed through to the demuxer unchanged); FFCF_FLUSH is engine-only.
 */
#define FFCF_KEYFRAME    FFSEEK_KEYFRAME
#define FFCF_BACKWARD    FFSEEK_BACKWARD
#define FFCF_ACCURATE    FFSEEK_ACCURATE
#define FFCF_FLUSH       0x0100UL

/*
 * Log levels for SetFFLogLevel()
 */
#define FFLOG_NONE   0
#define FFLOG_ERROR  1
#define FFLOG_WARN   2
#define FFLOG_INFO   3
#define FFLOG_DEBUG  4
#define FFLOG_TRACE  5   /* per-buffer / step-by-step detail (v1.1+) */

/*
 * Diagnostics (see Docs/LOGGING.md). SetFFLogLevel() sets the calling
 * task's threshold and makes the engine, its Processes and the plugins
 * of movies opened afterwards log to the caller's Output(). Every line
 * has one format:
 *
 *   [   12.345] D movie  pipeline: seek to=258130ms rc=0
 *
 * seconds since logging was first enabled, level letter (E W I D T),
 * the logging task (main = the application's own task), component.
 * Applications and classes add their own lines with LogFF()/VLogFF(),
 * which apply the same threshold and format; they are dropped on a
 * task that is not a Process (input.device).
 *
 * The engine's log semaphore is public under this name (FindSemaphore).
 * Code that still writes to the same handle itself must hold it around
 * each FPrintf()+Flush(), or its lines and the engine's interleave and
 * can corrupt the handle's buffer. LogFF() takes it for you. It exists
 * while fastforward.library is open.
 */
#define FF_LOG_SEMAPHORE "FastForward.log"

/* ------------------------------------------------------------------ */
/* Tag base for all FastForward APIs                                    */
/* ------------------------------------------------------------------ */
#define FF_TAGBASE       (TAG_USER + 0xFF0000)

/*
 * Tag range map. Every public tag family owns a disjoint range; the
 * ABI self-test (Source/test_prg/abi_selftest.c) fails the build on any
 * duplicate value. Never reuse a retired value.
 *
 *   0x0000-0x00FF  FFT_*    generic / plugin Configure + QueryFormat
 *   0x0100-0x01FF  FFMT_*   movie
 *   0x0200-0x02FF  FFTA_*   track
 *   0x0300-0x034F  FFE_*    element
 *   0x0350-0x037F  FFPA_*   pad
 *   0x0380-0x03FF  FFSO_*   source configuration
 *   0x0400-0x044F  FFPG_*   probe
 *   0x0450-0x047F  FFTH_*   thumbnail
 *   0x0480-0x04FF  FFCT_*   clock
 *   0x0500-0x05FF  FFMETA_* metadata
 *   0x0600-0x06FF  FFC2PT_* / FFQT_* / FFPRT_* / FFHAMT_* video helpers
 *   0x8000-0xFFFF  FF_PLUGIN_TAGBASE: plugin-private tags. Each plugin
 *                  takes a 0x100 block (see Docs/PLUGIN_GUIDE.md).
 */
#define FF_PLUGIN_TAGBASE (FF_TAGBASE + 0x8000)

/* Generic / pipeline tags (compatible with v0 surface) */
#define FFT_Path             (FF_TAGBASE + 0x01)  /* (STRPTR) file path */
#define FFT_Mime             (FF_TAGBASE + 0x02)  /* (STRPTR) MIME type */
#define FFT_TrackKind        (FF_TAGBASE + 0x03)  /* (ULONG) 0=all 1=audio 2=video */
#define FFT_PluginDir        (FF_TAGBASE + 0x11)  /* (STRPTR) plugins dir */
#define FFT_AHIUnit          (FF_TAGBASE + 0x04)  /* (ULONG) AHI unit */
#define FFT_Volume           (FF_TAGBASE + 0x05)  /* (ULONG) 0..0x10000 */
#define FFT_RingBufferSize   (FF_TAGBASE + 0x06)  /* (ULONG) bytes/edge */
#define FFT_FileHandle       (FF_TAGBASE + 0x07)  /* (BPTR) open file */
#define FFT_LogLevel         (FF_TAGBASE + 0x08)  /* (ULONG) FFLOG_*   */
#define FFT_TrackCodecFourCC (FF_TAGBASE + 0x09)  /* (ULONG *) out on demux Configure */
#define FFT_TrackCodecSetup  (FF_TAGBASE + 0x0C)  /* (struct FFCodecSetup *) out */
#define FFT_VideoSinkCaps    (FF_TAGBASE + 0x0D)  /* (ULONG *) out sink caps FFVCF_* */
#define FFT_VideoPreferredFormat (FF_TAGBASE + 0x0E) /* (ULONG *) out FFVF_* */
#define FFT_DecodeVideoCaps  (FF_TAGBASE + 0x0F)  /* (ULONG) in sink caps mask */
#define FFT_DecodePreferredFormat (FF_TAGBASE + 0x10) /* (ULONG) in preferred FFVF_* */
/*
 * Out-style plugin query tags. Passed as a tag list to a demuxer plugin's
 * p_QueryFormat() hook (struct FFPlugin in <libraries/ffplugin.h>); ti_Data
 * is a pointer to the receiving ULONG. Callers that don't need a value
 * simply omit the tag. Demuxers that don't yet support these tags should
 * still return 0 (success) and leave ti_Data slots untouched - the caller
 * is expected to pre-zero its receiving variable. Both video and image
 * demuxers honour FFT_Width / FFT_Height; container demuxers (mov, avi,
 * cdxl) return the pixel dimensions of the primary video track.
 */
#define FFT_Width            (FF_TAGBASE + 0x0A)  /* (ULONG *) out, pixels */
#define FFT_Height           (FF_TAGBASE + 0x0B)  /* (ULONG *) out, pixels */

/*
 * Stream enumeration (ABI v1). A demuxer exposes every elementary stream
 * it carries; each packet it pulls has fb_Stream = that stream's index.
 * Query through p_QueryFormat():
 *
 *   FFT_StreamCount  (ULONG *) out  number of streams (0..count-1)
 *   FFT_StreamIndex  (ULONG)   in   selects the stream that the per-stream
 *                                   tags FOLLOWING it in the same list
 *                                   describe (default 0)
 *   FFT_StreamKind   (ULONG *) out  FFTK_* of the selected stream
 *   FFT_StreamFourCC (ULONG *) out  codec FourCC of the selected stream
 *   FFT_StreamCodecSetup (struct FFCodecSetup *) out, copied
 *   FFT_StreamAudioFormat (struct FFAudioFormat *) out, copied
 *   FFT_StreamVideoFormat (struct FFVideoFormat *) out, copied
 *
 * A demuxer that answers none of these is treated by the engine as one
 * FFTK_AUDIO stream with index 0. An out-of-range FFT_StreamIndex leaves
 * the slots untouched.
 */
#define FFT_StreamCount       (FF_TAGBASE + 0x12)
#define FFT_StreamIndex       (FF_TAGBASE + 0x13)
#define FFT_StreamKind        (FF_TAGBASE + 0x14)
#define FFT_StreamFourCC      (FF_TAGBASE + 0x15)
#define FFT_StreamCodecSetup  (FF_TAGBASE + 0x16)
#define FFT_StreamAudioFormat (FF_TAGBASE + 0x17)
#define FFT_StreamVideoFormat (FF_TAGBASE + 0x18)

/*
 * Audio output negotiation. The engine asks the audio sink for its
 * limits in p_Configure (out tags, (ULONG *); the caller pre-zeroes,
 * and 0 means "no limit"), then passes them to the audio codec in its
 * p_Configure (in tags, ULONG; absent or 0 = no limit). A codec may use
 * them to decode more cheaply - e.g. halve the output rate, or skip
 * HE-AAC SBR - but must still output a format the sink accepts.
 */
#define FFT_AudioSinkMaxRate     (FF_TAGBASE + 0x19) /* (ULONG *) out, Hz */
#define FFT_AudioSinkMaxChannels (FF_TAGBASE + 0x1A) /* (ULONG *) out */
#define FFT_DecodeMaxRate        (FF_TAGBASE + 0x1B) /* (ULONG) in, Hz */
#define FFT_DecodeMaxChannels    (FF_TAGBASE + 0x1C) /* (ULONG) in */

/*
 * Seeking a push-fed demuxer (one that parses what the source pushes
 * rather than reading the file itself). Its p_Seek returns
 * FFSEEK_RC_SOURCE after resetting its parser; the engine then asks
 * p_QueryFormat for FFT_SeekBytePos, byte-seeks the source there and
 * feeds the demuxer from that point. See ffplugin.h p_Seek.
 */
#define FFT_SeekBytePos          (FF_TAGBASE + 0x1D) /* (ULONG *) out */
/*
 * To a video sink's or visual's Configure, with FFMT_Window, FFMT_RastPort
 * and FFMT_BitMap all NULL: the host window is going away. Free whatever
 * belongs to it (friend bitmaps, C2P contexts, a copied RastPort) and
 * return 0; the engine sends no frames until a later Configure brings a
 * new FFMT_Window / FFMT_RastPort / FFMT_BitMap (and FFMT_Dest*), on
 * which the plugin sets up for the new target as at first open.
 */
#define FFT_Detach               (FF_TAGBASE + 0x1E) /* (BOOL) in */

/* Movie tags (OpenFFMovieA / GetFFMovieAttrsA / SetFFMovieAttrsA) */
#define FFMT_Path            (FF_TAGBASE + 0x100) /* (STRPTR) */
#define FFMT_FileHandle      (FF_TAGBASE + 0x101) /* (BPTR) takeover */
#define FFMT_AutoPlay        (FF_TAGBASE + 0x102) /* (BOOL) */
#define FFMT_AudioSink       (FF_TAGBASE + 0x103) /* (struct FFElement *) */
#define FFMT_VideoSink       (FF_TAGBASE + 0x104) /* (struct FFElement *) */
#define FFMT_AHIUnit         (FF_TAGBASE + 0x105) /* (ULONG) */
#define FFMT_Volume          (FF_TAGBASE + 0x106) /* (ULONG) */
#define FFMT_StartTime       (FF_TAGBASE + 0x108) /* (struct FFTime *) */
#define FFMT_Duration        (FF_TAGBASE + 0x109) /* (struct FFTime *) ro */
#define FFMT_Clock           (FF_TAGBASE + 0x10A) /* (struct FFClock *) */
#define FFMT_State           (FF_TAGBASE + 0x10B) /* (ULONG) read-only */
#define FFMT_Position        (FF_TAGBASE + 0x10C) /* (struct FFTime *) ro */
#define FFMT_TrackCount      (FF_TAGBASE + 0x10D) /* (ULONG) read-only */
#define FFMT_Title           (FF_TAGBASE + 0x10E) /* (STRPTR) read-only */
#define FFMT_Mime            (FF_TAGBASE + 0x110) /* (STRPTR) */
#define FFMT_URL             (FF_TAGBASE + 0x111) /* (STRPTR) http/rtsp/hls */
#define FFMT_MemData         (FF_TAGBASE + 0x112) /* (APTR) in-memory buffer */
#define FFMT_MemSize         (FF_TAGBASE + 0x113) /* (ULONG) buffer bytes */
#define FFMT_IOCallbacks     (FF_TAGBASE + 0x114) /* (struct FFIOCallbacks *) */
#define FFMT_IOUserData      (FF_TAGBASE + 0x115) /* (APTR) callback context */
#define FFMT_Timeout         (FF_TAGBASE + 0x116) /* (ULONG) ms, network src */
#define FFMT_UserAgent       (FF_TAGBASE + 0x117) /* (STRPTR) */
#define FFMT_ProxyServer     (FF_TAGBASE + 0x118) /* (STRPTR) */
#define FFMT_ProxyPort       (FF_TAGBASE + 0x119) /* (ULONG) default 8080 */
#define FFMT_Seekable        (FF_TAGBASE + 0x11A) /* (BOOL) read-only */
#define FFMT_HasAudio        (FF_TAGBASE + 0x11B) /* (BOOL) read-only */
#define FFMT_HasVideo        (FF_TAGBASE + 0x11C) /* (BOOL) read-only */
#define FFMT_HasSubtitle     (FF_TAGBASE + 0x11D) /* (BOOL) read-only */
#define FFMT_Width           (FF_TAGBASE + 0x11E) /* (ULONG) read-only */
#define FFMT_Height          (FF_TAGBASE + 0x11F) /* (ULONG) read-only */
#define FFMT_SampleRate      (FF_TAGBASE + 0x120) /* (ULONG) read-only */
#define FFMT_Channels        (FF_TAGBASE + 0x121) /* (ULONG) read-only */
#define FFMT_AsyncOpen       (FF_TAGBASE + 0x122) /* (BOOL) non-blocking open */
#define FFMT_OpenSignal      (FF_TAGBASE + 0x123) /* (ULONG) sig bit on ready */
#define FFMT_CancelSignal    (FF_TAGBASE + 0x124) /* (ULONG) sig bit to abort */

/*
 * Render-target hints. Apps that want video drawn into one of their own
 * Intuition surfaces hand it over here; FastForward routes the right
 * pointer to whichever video sink ends up bound to the movie. The
 * helpers are advisory - if no video sink is plumbed for the stream,
 * any render-target tag is silently ignored.
 *
 *   FFMT_Window     (struct Window *)   Intuition window. Sink renders
 *                                       to its RastPort and re-uses
 *                                       its IDCMP for resize events.
 *   FFMT_Screen     (struct Screen *)   Intuition screen, no window.
 *                                       Useful for full-screen players.
 *   FFMT_RastPort   (struct RastPort *) explicit RastPort target.
 *   FFMT_BitMap     (struct BitMap *)   pre-allocated planar BitMap.
 *                                       Hand-rolled C2P sinks bind to
 *                                       this directly.
 *   FFMT_DestX/Y    (LONG)              destination top-left in the
 *                                       RastPort's coordinate space.
 *                                       Defaults to the window's inner
 *                                       top-left when FFMT_Window is set.
 *   FFMT_DestWidth/
 *   FFMT_DestHeight (ULONG)             maximum destination rectangle.
 *                                       Zero means use the frame size.
 *
 * SetFFMovieAttrsA() with FFMT_Window / FFMT_RastPort / FFMT_BitMap moves
 * a running movie to another target. All three NULL detaches: when the
 * call returns the video sink and the visualiser have released the old
 * window and will not draw again, so the window may be closed (iconify).
 * Playback goes on: video is still decoded and paced against the clock,
 * then dropped, so audio and video stay in sync. Passing a window again
 * (with FFMT_Dest*) reattaches; the sink rebuilds what it needs for the
 * new window and screen. Must be called from the task that opened the
 * movie, holding no layer or Intuition locks.
 */
#define FFMT_Window          (FF_TAGBASE + 0x125)
#define FFMT_Screen          (FF_TAGBASE + 0x126)
#define FFMT_RastPort        (FF_TAGBASE + 0x127)
#define FFMT_BitMap          (FF_TAGBASE + 0x128)
#define FFMT_DestX           (FF_TAGBASE + 0x129)
#define FFMT_DestY           (FF_TAGBASE + 0x12A)
#define FFMT_DestWidth       (FF_TAGBASE + 0x12B)
#define FFMT_DestHeight      (FF_TAGBASE + 0x12C)

/*
 * Tape-deck transport tags. FastForward is named for the metaphor:
 * a media stream is a tape, the application drives it with the same
 * controls a real-world deck has. The tags below are the fine-grained
 * surface; the convenience macros at the bottom of this header
 * (RewindFFMovie, FastForwardFFMovie, ReverseFFMovie, ...) compose
 * them into one-call equivalents of the deck buttons.
 *
 * FFMT_PlayRate is signed Q16.16 ticks per clock tick:
 *   0x00010000 ( 1.0)  normal forward playback
 *   0x00020000 ( 2.0)  fast-forward at 2x
 *   0x00040000 ( 4.0)  fast-forward at 4x
 *   0x00008000 ( 0.5)  slow motion
 *   0x00000000 ( 0.0)  paused at current position (same as PauseFFMovie)
 *  -0x00010000 (-1.0)  reverse at normal rate
 *  -0x00020000 (-2.0)  rewind at 2x
 *
 * Plugins may reject rates they cannot support; the engine falls
 * back to the nearest supported rate and posts FFEV_QOS so the app
 * can adjust UI affordances.
 */
#define FFMT_PlayRate        (FF_TAGBASE + 0x130) /* (LONG)  Q16.16 signed */
#define FFMT_LoopMode        (FF_TAGBASE + 0x131) /* (ULONG) FFLM_*        */
#define FFMT_LoopStart       (FF_TAGBASE + 0x132) /* (struct FFTime *)     */
#define FFMT_LoopEnd         (FF_TAGBASE + 0x133) /* (struct FFTime *)     */

/*
 * Inspector / "stats for nerds" - read-only at this layer. Each
 * FFMT_Pipeline* tag returns a struct FFElement * for the corresponding
 * slot of the linear movie pipeline (or NULL when that slot is unused, eg.
 * FFMT_PipelineVideoSink on an audio-only file). Apps cross-reference the
 * returned elements with GetFFElementAttrsA(FFE_Description / FFE_Kind /
 * FFE_Buffers* / FFE_Bytes*) to render per-element stats.
 *
 * FFMT_VideoFps is signed Q16.16 frames-per-second averaged over the time
 * since the first PLAY (or since the last seek - we reset the window on
 * seek so the displayed rate stays meaningful). FFMT_VideoBitrate and
 * FFMT_AudioBitrate are bits-per-second computed from the demux / codec
 * BytesOut counters against that same elapsed window; they fall back to
 * the metadata-declared bitrate (FFMETA_BitRate) when no decoded bytes
 * have flowed yet.
 */
#define FFMT_PipelineSource    (FF_TAGBASE + 0x140) /* (struct FFElement *) ro */
#define FFMT_PipelineDemux     (FF_TAGBASE + 0x141) /* (struct FFElement *) ro */
#define FFMT_PipelineCodec     (FF_TAGBASE + 0x142) /* (struct FFElement *) ro */
#define FFMT_PipelineAudioSink (FF_TAGBASE + 0x143) /* (struct FFElement *) ro */
#define FFMT_PipelineVideoSink (FF_TAGBASE + 0x144) /* (struct FFElement *) ro */
#define FFMT_VideoFps          (FF_TAGBASE + 0x145) /* (LONG)  Q16.16 fps   ro */
#define FFMT_VideoBitrate      (FF_TAGBASE + 0x146) /* (ULONG) bits/sec     ro */
#define FFMT_AudioBitrate      (FF_TAGBASE + 0x147) /* (ULONG) bits/sec     ro */
#define FFMT_VideoFrames       (FF_TAGBASE + 0x148) /* (ULONG) decoded      ro */
#define FFMT_DroppedFrames     (FF_TAGBASE + 0x149) /* (ULONG) late+dropped ro */
#define FFMT_AVDrift           (FF_TAGBASE + 0x14A) /* (LONG) audio-video us ro */
#define FFMT_ClockKind         (FF_TAGBASE + 0x14B) /* (ULONG) FFCK_* read-only */
/*
 * Visualiser for files without video: FFMT_Visual names an FFK_VISUAL
 * plugin (its p_Name or description; "" = the first one installed). It
 * draws into FFMT_Window at the top of the interior, FFMT_VisualHeight
 * pixels tall (default 64). Ignored when the movie has a video stream.
 */
#define FFMT_Visual            (FF_TAGBASE + 0x14C) /* (STRPTR) */
#define FFMT_VisualHeight      (FF_TAGBASE + 0x14D) /* (ULONG) pixels */
/*
 * Current subtitle cue at the clock position: ISO-8859-1 text, lines
 * separated by '\n', formatting tags removed; NULL when no cue is
 * showing. The string belongs to the movie and stays valid until the
 * next GetFFMovieAttrs on it. Sources: a sidecar .srt with the media
 * file's base name (preferred), else the first text subtitle stream
 * (Matroska S_TEXT/UTF8, S_TEXT/ASS/SSA; MP4 tx3g). FFMT_HasSubtitle
 * is TRUE when either is present.
 */
#define FFMT_SubtitleText      (FF_TAGBASE + 0x14E) /* (STRPTR) read-only */
/*
 * Embedded cover art (see FFMETA_Picture). To a visual's Configure: a
 * (struct FFPicture *) owned by the movie's demuxer. It stays valid
 * until the movie is closed, so a visual may keep the pointer and
 * decode the image later on its own Process, but must not free it.
 * NULL or absent = the file has no cover art.
 */
#define FFMT_Picture           (FF_TAGBASE + 0x14F) /* (struct FFPicture *) */

#define FFLM_OFF       0   /* play once, stop at end (default)             */
#define FFLM_LOOP      1   /* return to start at end                       */
#define FFLM_PINGPONG  2   /* alternate forward / reverse at boundaries    */
#define FFLM_REGION    3   /* loop between FFMT_LoopStart and FFMT_LoopEnd */

/* Speed presets for the tape-deck macros (signed Q16.16). */
#define FF_RATE_STOP        0x00000000L
#define FF_RATE_PLAY        0x00010000L
#define FF_RATE_PAUSE       0x00000000L
#define FF_RATE_FF_2X       0x00020000L
#define FF_RATE_FF_4X       0x00040000L
#define FF_RATE_FF_8X       0x00080000L
#define FF_RATE_SLOW_HALF   0x00008000L
#define FF_RATE_REVERSE     -0x00010000L
#define FF_RATE_REWIND_2X   -0x00020000L
#define FF_RATE_REWIND_4X   -0x00040000L
#define FF_RATE_REWIND_8X   -0x00080000L

/* Track tags (GetFFTrackAttrsA / SetFFTrackAttrsA) */
#define FFTA_Index           (FF_TAGBASE + 0x200) /* (ULONG) */
#define FFTA_Kind            (FF_TAGBASE + 0x201) /* (ULONG) FFTK_*  */
#define FFTA_Description     (FF_TAGBASE + 0x202) /* (STRPTR) */
#define FFTA_Enabled         (FF_TAGBASE + 0x203) /* (BOOL) */
#define FFTA_Volume          (FF_TAGBASE + 0x204) /* (ULONG) */
#define FFTA_Mute            (FF_TAGBASE + 0x205) /* (BOOL) */
#define FFTA_AudioFormat     (FF_TAGBASE + 0x206) /* (struct FFAudioFormat *) */
#define FFTA_VideoFormat     (FF_TAGBASE + 0x207) /* (struct FFVideoFormat *) */
#define FFTA_Sink            (FF_TAGBASE + 0x208) /* (struct FFElement *) */
#define FFTA_Source          (FF_TAGBASE + 0x209) /* (struct FFElement *) */
#define FFTA_Duration        (FF_TAGBASE + 0x20A) /* (struct FFTime *) ro */
#define FFTA_Language        (FF_TAGBASE + 0x20B) /* (STRPTR) ISO 639 */
#define FFTA_CodecName       (FF_TAGBASE + 0x20C) /* (STRPTR) read-only */
#define FFTA_BitRate         (FF_TAGBASE + 0x20D) /* (ULONG) bits/sec */
#define FFTA_Default         (FF_TAGBASE + 0x20E) /* (BOOL) default track */
#define FFTA_Seekable        (FF_TAGBASE + 0x20F) /* (BOOL) read-only */

/* Element tags (NewFFElementA / SetFFElementAttrsA / GetFFElementAttrsA) */
#define FFE_Name             (FF_TAGBASE + 0x300) /* (STRPTR) plugin desc match */
#define FFE_PluginName       (FF_TAGBASE + 0x301) /* (STRPTR) FFPlugin.p_Name */
#define FFE_Kind             (FF_TAGBASE + 0x302) /* (ULONG) FFK_* */
#define FFE_Plugin           (FF_TAGBASE + 0x303) /* (struct FFPlugin *) */
#define FFE_Mime             (FF_TAGBASE + 0x304) /* (STRPTR) */
#define FFE_Callbacks        (FF_TAGBASE + 0x305) /* (struct FFCallbacks *) */
#define FFE_UserData         (FF_TAGBASE + 0x306) /* (APTR) */
#define FFE_NoAutoConfigure  (FF_TAGBASE + 0x307) /* (BOOL) */
#define FFE_PadCount         (FF_TAGBASE + 0x308) /* (ULONG) read-only */
#define FFE_Active           (FF_TAGBASE + 0x309) /* (BOOL) read-only */
#define FFE_Caps             (FF_TAGBASE + 0x30A) /* (ULONG) read-only FFC_* */

/*
 * Inspector / "stats for nerds" - read-only. FFE_Description is the
 * human-readable plugin description (struct FFPlugin.p_Description, eg.
 * "audio.device Paula audio sink"); FFE_PluginVersion packs the plugin's
 * advertised version / revision as (version << 16) | revision. The four
 * Buffers / Bytes counters are bumped by the engine at every p_Push and
 * p_Pull boundary crossing - apps read them periodically (eg. on
 * IDCMP_INTUITICKS) to render bitrate / FPS / queue-pressure displays.
 * Counters may wrap at ULONG_MAX; apps that care should diff against a
 * previous snapshot rather than treating them as monotonic forever.
 */
#define FFE_Description      (FF_TAGBASE + 0x320) /* (STRPTR) p_Description ro */
#define FFE_PluginVersion    (FF_TAGBASE + 0x321) /* (ULONG)  ver<<16|rev   ro */
#define FFE_BuffersIn        (FF_TAGBASE + 0x322) /* (ULONG)                ro */
#define FFE_BuffersOut       (FF_TAGBASE + 0x323) /* (ULONG)                ro */
#define FFE_BytesIn          (FF_TAGBASE + 0x324) /* (ULONG)                ro */
#define FFE_BytesOut         (FF_TAGBASE + 0x325) /* (ULONG)                ro */

/*
 * BeOS-Media-Kit-style per-element execution. Default is FFER_INLINE so
 * existing single-thread graphs keep working unchanged. Set FFE_RunMode
 * to FFER_TASK or FFER_PROCESS to give the element its own Exec Task /
 * DOS Process; pads then communicate via Exec Messages on a per-link
 * pool. Set FFE_SyncToConductor on a producer element to attach a
 * realtime.library Player to the graph's master Conductor; the
 * producer task wakes on PLAYER_AlarmSigBit at frame boundaries.
 */
#define FFE_RunMode          (FF_TAGBASE + 0x310) /* (ULONG) FFER_*    */
#define FFE_TaskPriority     (FF_TAGBASE + 0x311) /* (BYTE) -128..+127 */
#define FFE_StackSize        (FF_TAGBASE + 0x312) /* (ULONG) bytes     */
#define FFE_SyncToConductor  (FF_TAGBASE + 0x313) /* (BOOL)            */
#define FFE_PoolDepth        (FF_TAGBASE + 0x314) /* (ULONG) buffers/link */

#define FFER_INLINE   0   /* run on the calling task (default)         */
#define FFER_TASK     1   /* dedicated Exec Task                       */
#define FFER_PROCESS  2   /* dedicated DOS Process (sources / sinks)   */

/* Pad tags (GetFFPadAttrsA) */
#define FFPA_Name            (FF_TAGBASE + 0x350) /* (STRPTR) read-only */
#define FFPA_Direction       (FF_TAGBASE + 0x351) /* (ULONG) FFPD_* read-only */
#define FFPA_Linked          (FF_TAGBASE + 0x352) /* (BOOL) read-only */
#define FFPA_Peer            (FF_TAGBASE + 0x353) /* (struct FFPad *) read-only */
#define FFPA_Caps            (FF_TAGBASE + 0x354) /* (ULONG) read-only */
#define FFPA_AudioFormat     (FF_TAGBASE + 0x355) /* (struct FFAudioFormat *) */
#define FFPA_VideoFormat     (FF_TAGBASE + 0x356) /* (struct FFVideoFormat *) */
#define FFPA_Index           (FF_TAGBASE + 0x357) /* (ULONG) read-only */

/* Source element configuration (Configure on FFK_SOURCE plugins) */
#define FFSO_Kind            (FF_TAGBASE + 0x380) /* (ULONG) FFSK_* */
#define FFSO_URL             (FF_TAGBASE + 0x381) /* (STRPTR) */
#define FFSO_MemData         (FF_TAGBASE + 0x382) /* (APTR) */
#define FFSO_MemSize         (FF_TAGBASE + 0x383) /* (ULONG) */
#define FFSO_IOCallbacks     (FF_TAGBASE + 0x384) /* (struct FFIOCallbacks *) */
#define FFSO_IOUserData      (FF_TAGBASE + 0x385) /* (APTR) */
#define FFSO_Timeout         (FF_TAGBASE + 0x386) /* (ULONG) ms */
#define FFSO_UserAgent       (FF_TAGBASE + 0x387) /* (STRPTR) */
#define FFSO_ProxyServer     (FF_TAGBASE + 0x388) /* (STRPTR) */
#define FFSO_ProxyPort       (FF_TAGBASE + 0x389) /* (ULONG) */

/* Probe tags (ProbeFFMediaA / GetFFMediaInfoAttrsA) */
#define FFPG_Path            (FF_TAGBASE + 0x400) /* (STRPTR) */
#define FFPG_FileHandle      (FF_TAGBASE + 0x401) /* (BPTR) */
#define FFPG_URL             (FF_TAGBASE + 0x402) /* (STRPTR) */
#define FFPG_MemData         (FF_TAGBASE + 0x403) /* (APTR) */
#define FFPG_MemSize         (FF_TAGBASE + 0x404) /* (ULONG) */
#define FFPG_Recognition     (FF_TAGBASE + 0x405) /* (ULONG) FFREC_* */
#define FFPG_MediaTypes      (FF_TAGBASE + 0x406) /* (ULONG) FFTK_* mask */
#define FFPG_Mime            (FF_TAGBASE + 0x407) /* (STRPTR) read-only */
#define FFPG_Score           (FF_TAGBASE + 0x408) /* (ULONG) read-only 0..100 */
#define FFPG_Duration        (FF_TAGBASE + 0x409) /* (struct FFTime *) ro */
#define FFPG_TrackCount      (FF_TAGBASE + 0x40A) /* (ULONG) read-only */
#define FFPG_HasAudio        (FF_TAGBASE + 0x40B) /* (BOOL) read-only */
#define FFPG_HasVideo        (FF_TAGBASE + 0x40C) /* (BOOL) read-only */
#define FFPG_HasSubtitle     (FF_TAGBASE + 0x40D) /* (BOOL) read-only */
#define FFPG_Seekable        (FF_TAGBASE + 0x40E) /* (BOOL) read-only */
#define FFPG_Width           (FF_TAGBASE + 0x40F) /* (ULONG) read-only */
#define FFPG_Height          (FF_TAGBASE + 0x410) /* (ULONG) read-only */
#define FFPG_SampleRate      (FF_TAGBASE + 0x411) /* (ULONG) read-only */
#define FFPG_Channels        (FF_TAGBASE + 0x412) /* (ULONG) read-only */
#define FFPG_Title           (FF_TAGBASE + 0x413) /* (STRPTR) read-only */
#define FFPG_DemuxerName     (FF_TAGBASE + 0x414) /* (STRPTR) read-only */

/* Thumbnail / preview tags (DecodeFFThumbnailA) */
#define FFTH_Path            (FF_TAGBASE + 0x450) /* (STRPTR) */
#define FFTH_FileHandle      (FF_TAGBASE + 0x451) /* (BPTR) */
#define FFTH_MemData         (FF_TAGBASE + 0x452) /* (APTR) */
#define FFTH_MemSize         (FF_TAGBASE + 0x453) /* (ULONG) */
#define FFTH_Time            (FF_TAGBASE + 0x454) /* (struct FFTime *) */
#define FFTH_Width           (FF_TAGBASE + 0x455) /* (ULONG) max width, 0=all */
#define FFTH_Height          (FF_TAGBASE + 0x456) /* (ULONG) max height */
#define FFTH_PixelFormat     (FF_TAGBASE + 0x457) /* (ULONG) FFVF_* desired */

/* Metadata tag keys (GetFFMovieAttrsA / FFEV_TAGS payloads) */
#define FFMETA_Title         (FF_TAGBASE + 0x500)
#define FFMETA_Artist        (FF_TAGBASE + 0x501)
#define FFMETA_Album         (FF_TAGBASE + 0x502)
#define FFMETA_Genre         (FF_TAGBASE + 0x503)
#define FFMETA_Comment       (FF_TAGBASE + 0x504)
#define FFMETA_Copyright     (FF_TAGBASE + 0x505)
#define FFMETA_Date          (FF_TAGBASE + 0x506)
#define FFMETA_Language      (FF_TAGBASE + 0x507)
#define FFMETA_CodecName     (FF_TAGBASE + 0x508)
#define FFMETA_BitRate       (FF_TAGBASE + 0x509)
#define FFMETA_Mime          (FF_TAGBASE + 0x50A)
#define FFMETA_Type          (FF_TAGBASE + 0x50B) /* (ULONG) FFMV_STRING etc. */
#define FFMETA_Key           (FF_TAGBASE + 0x50C) /* (ULONG) key being queried */
#define FFMETA_String        (FF_TAGBASE + 0x50D) /* (STRPTR) output */
#define FFMETA_Long          (FF_TAGBASE + 0x50E) /* (ULONG) output */
/*
 * Cover art. To a demuxer's p_QueryFormat: ti_Data is a
 * (struct FFPicture *) to fill in. Return 0 and fill it when the file
 * has an embedded picture (ID3v2 APIC/PIC, MP4 covr, FLAC PICTURE,
 * Vorbis/Opus METADATA_BLOCK_PICTURE), else leave it zeroed. The bytes
 * belong to the demuxer instance and stay valid until it is closed.
 * When there are several, the front cover (type 3) is preferred.
 */
#define FFMETA_Picture       (FF_TAGBASE + 0x50F) /* (struct FFPicture *) out */

/* Picture types (fp_Type): the ID3v2 APIC / FLAC numbering */
#define FFPIC_OTHER        0
#define FFPIC_FRONT_COVER  3

struct FFPicture {
    APTR    fp_Data;      /* encoded image bytes (JPEG, PNG, ...) */
    ULONG   fp_Size;      /* bytes at fp_Data */
    STRPTR  fp_Mime;      /* "image/jpeg", "image/png" or NULL if unknown */
    ULONG   fp_Type;      /* FFPIC_* */
    ULONG   fp_Reserved[2];
};

/* Clock tags */
#define FFCT_Kind            (FF_TAGBASE + 0x480) /* (ULONG) FFCK_* */
#define FFCT_Conductor       (FF_TAGBASE + 0x482) /* (APTR) realtime.library */
#define FFCT_TickRate        (FF_TAGBASE + 0x483) /* (ULONG) ticks/sec */
#define FFCT_Tempo           (FF_TAGBASE + 0x484) /* (ULONG) BPM*1000   */
/*
 * External sync support. The realtime.library Conductor that backs
 * FFCK_REALTIME accepts one external sync source via PLAYER_ExtSync;
 * that source then constrains conductor time with ExternalSync(). On
 * Amiga the canonical use cases are:
 *
 *   - SMPTE timecode reader on a hardware genlock card (NLE deck control)
 *   - MIDI clock from CAMD or external sequencer (music sequencer)
 *   - Sample clock from AHI when playing audio is the timing master
 *   - LTC / wordclock from an audio interface expansion card
 *   - NTP / network sync for cross-machine playback
 *
 * Set FFCT_ExternalSync = TRUE when creating the clock to make the
 * library's own Player the external sync source (it then drives the
 * Conductor from the audio sample count, useful when audio leads
 * timing). To accept sync from a third-party Player, leave the
 * Conductor name in FFCT_ConductorName so the external module can
 * FindConductor() it - that module creates its own Player with
 * PLAYER_ExtSync = TRUE on the same Conductor.
 *
 * GetFFClockAttrs(... FFCT_PlayerHandle ...) returns the underlying
 * struct Player * so apps can call ExternalSync() directly when they
 * are themselves the timing master.
 */
#define FFCT_ExternalSync    (FF_TAGBASE + 0x485) /* (BOOL)            */
#define FFCT_ConductorName   (FF_TAGBASE + 0x486) /* (STRPTR) named bus */
#define FFCT_PlayerHandle    (FF_TAGBASE + 0x487) /* (APTR) read-only  */

/* ------------------------------------------------------------------ */
/* Forward declarations of opaque public handles                        */
/* ------------------------------------------------------------------ */
struct FFMovie;
struct FFTrack;
struct FFGraph;
struct FFElement;
struct FFPad;
struct FFClock;
struct FFMediaInfo;
struct FFFrameResult;
struct FFErrorInfo;

/* ------------------------------------------------------------------ */
/* Counted byte / string buffers                                        */
/*                                                                      */
/* FastForward never trusts NUL-termination on data coming out of a    */
/* media file. Every string returned from the library, and every       */
/* "blob" handed to or from a plugin, carries an explicit length so    */
/* a malformed container cannot overrun a fixed C buffer.              */
/*                                                                      */
/* Two flavours:                                                        */
/*   struct FFData    - raw counted byte buffer (no encoding)          */
/*   struct FFString  - counted text with an encoding tag              */
/*                                                                      */
/* Both can be borrowed (zero-copy view into someone else's memory) or */
/* owned (allocated via AllocMem / DisposeFFString). The Borrow vs.    */
/* Own distinction is encoded in fd_Flags / fs_Flags so DisposeFF*     */
/* can be called uniformly without the caller having to remember.      */
/* ------------------------------------------------------------------ */

/* fs_Encoding values */
#define FFSE_UNKNOWN   0    /* opaque bytes, no defined encoding         */
#define FFSE_LATIN1    1    /* AmigaOS native: ISO-8859-1                */
#define FFSE_UTF8      2    /* multi-byte UTF-8                          */
#define FFSE_LOCAL     3    /* current locale.library codeset            */
#define FFSE_ASCII     4    /* 7-bit ASCII guaranteed                    */
#define FFSE_BINARY    5    /* not text at all - use FFData instead      */

/* fs_Flags / fd_Flags */
#define FFSF_OWNED          (1L << 0)  /* Dispose must free fs_Data     */
#define FFSF_NUL_TERMINATED (1L << 1)  /* fs_Data[fs_Length] == 0       */
#define FFSF_READONLY       (1L << 2)  /* do not write into fs_Data     */
#define FFSF_TRUNCATED      (1L << 3)  /* source exceeded fs_Capacity   */

struct FFData {
    APTR    fd_Data;      /* may be NULL when fd_Length == 0           */
    ULONG   fd_Length;    /* used bytes                                */
    ULONG   fd_Capacity;  /* total bytes allocated (0 if borrowed)     */
    ULONG   fd_Flags;     /* FFSF_*                                    */
};

struct FFString {
    STRPTR  fs_Data;      /* may be NULL when fs_Length == 0           */
    ULONG   fs_Length;    /* used bytes, not counting any trailing NUL */
    ULONG   fs_Capacity;  /* total bytes allocated (0 if borrowed)     */
    UWORD   fs_Encoding;  /* FFSE_*                                    */
    UWORD   fs_Flags;     /* FFSF_*                                    */
};

/* ------------------------------------------------------------------ */
/* Application-supplied byte stream (browser, RTSP shim, etc.)       */
/*                                                                      */
/* io_StructSize = sizeof(struct FFIOCallbacks). Offsets are signed    */
/* 32-bit: streams larger than 2 GiB are not addressable. Called on the */
/* source element's task (see FFE_RunMode), never from an interrupt.   */
/* ------------------------------------------------------------------ */
typedef LONG (FF_ABI *FFIOReadFunc)(APTR userdata, APTR buffer, ULONG size);
typedef LONG (FF_ABI *FFIOSeekFunc)(APTR userdata, LONG offset, LONG whence);
typedef LONG (FF_ABI *FFIOSizeFunc)(APTR userdata);
typedef VOID (FF_ABI *FFIOCloseFunc)(APTR userdata);

struct FFIOCallbacks {
    ULONG         io_StructSize;
    FFIOReadFunc  io_Read;
    FFIOSeekFunc  io_Seek;      /* optional; NULL => not seekable */
    FFIOSizeFunc  io_Size;      /* optional; ULONG cast from return */
    FFIOCloseFunc io_Close;     /* optional */
};

/* ------------------------------------------------------------------ */
/* Probe result returned by ProbeFFMediaA()                            */
/* ------------------------------------------------------------------ */
struct FFMediaInfo {
    ULONG   mi_StructSize;     /* sizeof(struct FFMediaInfo) of the library */
    STRPTR  mi_Mime;
    STRPTR  mi_Title;
    STRPTR  mi_DemuxerName;
    STRPTR  mi_Path;
    struct FFTime mi_Duration; /* FFTIME_NONE if unknown */
    ULONG   mi_TrackCount;
    ULONG   mi_Score;
    ULONG   mi_HasAudio;
    ULONG   mi_HasVideo;
    ULONG   mi_HasSubtitle;
    ULONG   mi_Seekable;
    ULONG   mi_Width;
    ULONG   mi_Height;
    ULONG   mi_SampleRate;
    UWORD   mi_Channels;
    UWORD   mi_Pad;
};

/* ------------------------------------------------------------------ */
/* Single decoded frame from DecodeFFThumbnailA()                      */
/* ------------------------------------------------------------------ */
struct FFFrameResult {
    ULONG                fr_StructSize;  /* sizeof of the library's struct */
    APTR                 fr_Data;
    ULONG                fr_Size;
    ULONG                fr_Width;
    ULONG                fr_Height;
    ULONG                fr_PixelFormat;
    ULONG                fr_Stride;
    struct FFTime        fr_Timestamp;
    struct FFAudioFormat fr_Audio;
    struct FFVideoFormat fr_Video;
    UBYTE                fr_IsAudio;
    UBYTE                fr_IsVideo;
    UBYTE                fr_Pad[2];
};

/* ------------------------------------------------------------------ */
/* Structured error detail (GetFFLastError)                            */
/*                                                                      */
/* Errors are recorded per client task (engine-spawned Processes count  */
/* as the task that opened the movie), so concurrent applications never */
/* see each other's failures. Set ei_StructSize = sizeof(struct         */
/* FFErrorInfo) before calling; the library fills at most that many     */
/* bytes. ei_Message is a read-only view of the library's copy, valid   */
/* until the next FastForward call made by the same task;               */
/* FFSF_TRUNCATED in fs_Flags means the original was longer.            */
/* ------------------------------------------------------------------ */
struct FFErrorInfo {
    ULONG           ei_StructSize;
    LONG            ei_Code;
    ULONG           ei_Subsystem;
    ULONG           ei_Operation;
    CONST_STRPTR    ei_Component;
    CONST_STRPTR    ei_Function;
    struct FFString ei_Message;
};

/* ------------------------------------------------------------------ */
/* Application callbacks for app-supplied sinks                        */
/*                                                                      */
/* cb_StructSize = sizeof(struct FFCallbacks); members past that size   */
/* are treated as NULL. Threading: callbacks run on the callback-sink   */
/* element's task - the application's own task only when the element is */
/* FFER_INLINE and the app drives the graph itself; for movies and      */
/* FFER_TASK / FFER_PROCESS elements they run on an engine Process, so  */
/* they must not touch Intuition objects owned by the app task without  */
/* their own locking. Timestamps are only valid during the call.        */
/* ------------------------------------------------------------------ */
struct FFCallbacks {
    ULONG cb_StructSize;
    LONG (FF_ABI *cb_OnFormat)(APTR userdata, struct FFAudioFormat *af,
                               struct FFVideoFormat *vf);
    LONG (FF_ABI *cb_OnAudio)(APTR userdata, APTR data, ULONG size,
                              struct FFAudioFormat *af,
                              const struct FFTime *timestamp);
    LONG (FF_ABI *cb_OnVideo)(APTR userdata, APTR data, ULONG size,
                              struct FFVideoFormat *vf,
                              const struct FFTime *timestamp);
    LONG (FF_ABI *cb_OnSubtitle)(APTR userdata, APTR data, ULONG size,
                                 const struct FFTime *start,
                                 const struct FFTime *duration);
    LONG (FF_ABI *cb_OnEvent)(APTR userdata, struct FFEvent *event);
    APTR cb_UserData;
};

/* TRUE when an app-supplied FFCallbacks is large enough to hold member m. */
#define FF_CALLBACKS_HAS(cb, m) \
    ((cb) != NULL && (cb)->cb_StructSize >= \
     (ULONG)&(((struct FFCallbacks *)0)->m) + sizeof((cb)->m))

/* ------------------------------------------------------------------ */
/* OpenLibrary helpers                                                   */
/* ------------------------------------------------------------------ */
#define FF_OpenLibrary(v)  ((struct Library *)OpenLibrary(FASTFORWARDNAME, (ULONG)(v)))
#define FF_CloseLibrary(l) CloseLibrary((struct Library *)(l))

/* ------------------------------------------------------------------ */
/*                                                                      */
/* Function prototypes are declared in <clib/fastforward_protos.h>.    */
/* The matching SAS/C #pragma libcall lines live in                    */
/* <pragmas/fastforward_pragmas.h>. <proto/fastforward.h> pulls in     */
/* both, so applications normally only #include <proto/fastforward.h>. */
/*                                                                      */
/* This split mirrors the NDK convention used by every shipped Amiga   */
/* library (cf. <proto/exec.h>, <proto/datatypes.h>): the libraries/   */
/* header is for types / tags / structs only, never for the LVO trap   */
/* prototypes. That keeps the engine's own implementation files able   */
/* to include <libraries/fastforward.h> for the public type surface    */
/* without colliding with the private register-based entry-point       */
/* declarations in StartUp.c.                                           */
/* ------------------------------------------------------------------ */

#endif /* LIBRARIES_FASTFORWARD_H */
