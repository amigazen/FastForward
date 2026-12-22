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
 * ff_internal.h - FastForward engine internal definitions
 *
 * Library-private. Plugins must not include this header; their public
 * surface is libraries/ffplugin.h plus host services.
 */

#ifndef FASTFORWARD_FF_INTERNAL_H
#define FASTFORWARD_FF_INTERNAL_H

#include <exec/types.h>
#include <exec/libraries.h>
#include <exec/lists.h>
#include <exec/ports.h>
#include <exec/semaphores.h>

#include <dos/dos.h>           /* BPTR (FFPluginEntry, FastForwardBase) */

#define __USE_NEW_TIMEVAL__
#include <devices/timer.h>

#include <utility/tagitem.h>

#define FF_USE_UTILITY
#include <fastforward/ff_string.h>

#include <libraries/ffplugin.h>
#include <libraries/fastforward.h>

/*
 * Forward declarations for the chunky-to-planar helper. The full
 * definitions live in <fastforward/ff_c2p.h>; we only need the names
 * here so internal helper signatures can take them.
 */
struct FFC2PContext;
struct FFC2PRequest;

#define FF_MAX_PLUGINS     128
#define FF_DEFAULT_RING    (64UL * 1024UL)
#define FF_SNIFF_SIZE      512

/*
 * Plugin discovery (no compile-time path).
 *
 * FFLoaderResolveDir() picks a directory at init time using, in order:
 *   1. ENV: variable    FastForward/Plugins
 *   2. logical assign   FastForward:
 *      (Plugins live in FastForward:Plugins/)
 *   3. fallback         LIBS:FastForward/Plugins
 *
 * Apps can still pass a custom directory to LoadFFPlugins() to override
 * the default at runtime, the same way datatypes.library accepts an
 * application-supplied search path. The default is cached on
 * fb_PluginDir during InitLib so plugin authors and packagers can swap
 * it out by editing the assign or the ENV variable without recompiling
 * either the library or any application.
 */
#define FF_PLUGIN_ENV      "FastForward/Plugins"
#define FF_PLUGIN_ASSIGN   "FastForward:Plugins"
#define FF_PLUGIN_FALLBACK "LIBS:FastForward/Plugins"
#define FF_PLUGIN_DIR_MAX  256

#define FF_MAX_TRACKS      16
#define FF_EVENT_QUEUE_MAX 64
#define FF_MAX_METADATA    32

/* ------------------------------------------------------------------ */
/* Metadata entry (per movie)                                          */
/* ------------------------------------------------------------------ */
struct FFMetaEntry {
    struct Node  me_Node;
    ULONG        me_Key;
    ULONG        me_Type;       /* FFMV_STRING or FFMV_LONG */
    STRPTR       me_String;
    ULONG        me_Long;
};

/* ------------------------------------------------------------------ */
/* Plugin registry                                                      */
/* ------------------------------------------------------------------ */
struct FFPluginEntry {
    struct Node          pe_Node;
    struct FFPlugin     *pe_Plugin;
    struct FFPluginHead *pe_Head;
    BPTR                 pe_SegList;
};

/* ------------------------------------------------------------------ */
/* Pad                                                                   */
/* ------------------------------------------------------------------ */
struct FFPad {
    struct Node           fp_Node;
    struct FFElement     *fp_Element;
    UBYTE                 fp_Direction;     /* FFPD_SRC or FFPD_SINK */
    UBYTE                 fp_Linked;
    UBYTE                 fp_Reserved[2];
    struct FFPad         *fp_Peer;
    ULONG                 fp_Caps;
    struct FFAudioFormat  fp_Audio;
    struct FFVideoFormat  fp_Video;
    STRPTR                fp_Name;
};

/* ------------------------------------------------------------------ */
/* Element                                                               */
/* ------------------------------------------------------------------ */
#define FF_MAX_PADS  4

struct FFElement {
    struct Node          fe_Node;
    struct FFGraph      *fe_Graph;
    struct FFPlugin     *fe_Plugin;
    struct FFInstance   *fe_Instance;
    STRPTR               fe_Name;
    struct FFPad         fe_Pads[FF_MAX_PADS];
    UBYTE                fe_PadCount;
    UBYTE                fe_Reserved[3];
    APTR                 fe_UserData;
    struct FFCallbacks  *fe_Callbacks;
    UBYTE                fe_Active;
    UBYTE                fe_Pad[3];
    /* BeOS-Media-Kit-style per-element execution */
    UBYTE                fe_RunMode;     /* FFER_* */
    BYTE                 fe_TaskPri;
    UWORD                fe_PadStack;
    ULONG                fe_StackSize;
    UBYTE                fe_SyncToConductor;
    UBYTE                fe_TaskRunning;
    UBYTE                fe_TaskQuit;     /* request flag, set by FFGraphStop */
    UBYTE                fe_TaskPad;
    struct Task         *fe_Task;         /* dedicated Task / Process */
    struct MsgPort      *fe_InPort;       /* upstream PutMsg() target */
    struct MsgPort      *fe_FreePort;     /* return path for our output */
    APTR                 fe_Player;       /* realtime.library Player or NULL */
    BYTE                 fe_AlarmSig;     /* signal bit allocated by task     */
    BYTE                 fe_QuitSig;      /* signal bit set by FFGraphStop    */
    UBYTE                fe_TaskPad2[2];
    APTR                 fe_BufferPool;   /* (struct FFBufferPool *) for output link */
    /*
     * "Stats for nerds" counters. Bumped by the engine's dispatch helpers
     * (see ff_pipeline.c / ff_task.c) on every successful p_Push / p_Pull
     * boundary crossing. Plugins must NEVER touch these fields - they are
     * engine-private and exposed read-only to apps via FFE_BuffersIn /
     * FFE_BuffersOut / FFE_BytesIn / FFE_BytesOut on GetFFElementAttrsA().
     *
     * Wraparound is acceptable: at ~5 MB/sec a ULONG bytes counter holds
     * roughly 14 minutes before rolling over, which is long enough for an
     * inspector window to show meaningful progress without us needing 64-bit
     * arithmetic on the m68k.
     */
    ULONG                fe_BuffersIn;
    ULONG                fe_BuffersOut;
    ULONG                fe_BytesIn;
    ULONG                fe_BytesOut;
    /*
     * Timestamp of the last buffer that crossed this element (clock
     * units, FF_TIMESCALE_USEC). Updated by the engine on every stats
     * bump so FFMT_AVDrift can compare audio vs video presentation.
     */
    struct FFTime        fe_LastTimestamp;
};

/* Iterator helper */
#define FF_ELEMENT_FROM_NODE(n) ((struct FFElement *)(n))

/* ------------------------------------------------------------------ */
/* Pipeline / Graph                                                      */
/* ------------------------------------------------------------------ */
struct FFPipelineNode {
    struct FFInstance  *pn_Instance;
    struct FFPlugin    *pn_Plugin;
    struct FFElement   *pn_Element;
};

/*
 * Packet queue from the router (movie Process: source -> demux -> route
 * by fb_Stream) to the video chain Process. Bounded by slots and bytes;
 * entries are engine-owned copies of the demuxer's packets.
 */
#define FF_VQ_SLOTS      64
#define FF_VQ_MAX_BYTES  (2UL * 1024UL * 1024UL)

struct FFPacketQueue {
    struct SignalSemaphore pq_Lock;
    struct FFBuffer      *pq_Slot[FF_VQ_SLOTS];
    UWORD                 pq_Head;
    UWORD                 pq_Count;
    ULONG                 pq_Bytes;
    volatile UBYTE        pq_Eof;      /* router: no more packets        */
    volatile UBYTE        pq_Closed;   /* video chain gone: drop packets */
    UBYTE                 pq_Pad[2];
};

/* PCM frames per visualiser snapshot */
#define FF_VIS_FRAMES 256

/*
 * Subtitles (ff_subtitle.c). Text cues from the first displayable
 * subtitle stream land in a small ring (newest overwrites oldest: the
 * demuxer only runs a few seconds ahead of the clock); a sidecar .srt
 * is loaded whole into a sorted array. Times are milliseconds, text is
 * ISO-8859-1 with '\n' line breaks, tags already stripped.
 */
#define FF_SUB_RING     32
#define FF_SUB_TEXT     160
#define FF_SUB_DEFAULT_MS 4000UL   /* cue without a duration */

struct FFSubSlot {
    ULONG ss_Start;
    ULONG ss_End;
    UBYTE ss_Text[FF_SUB_TEXT];
};

struct FFSubCue {
    ULONG  sc_Start;
    ULONG  sc_End;
    UBYTE *sc_Text;                /* into p_SrtPool */
};

struct FFPipeline {
    struct FFPipelineNode pn_Source;
    struct FFPipelineNode pn_Demux;
    struct FFPipelineNode pn_Codec;
    struct FFPipelineNode pn_Sink;
    /*
     * Optional video branch. Phase 2: ONE demuxer (pn_Demux, all streams)
     * feeds both chains; the router in FFRunAudioChain sends packets of
     * p_VideoStream to p_VQueue, drained by FFRunVideoChain on a sibling
     * Process. pn_VideoDemux is no longer opened (kept NULL so existing
     * "video demux, else demux" lookups fall back to pn_Demux).
     */
    struct FFPipelineNode pn_VideoDemux;
    struct FFPipelineNode pn_VideoCodec;
    struct FFPipelineNode pn_VideoSink;
    STRPTR                p_Path;
    ULONG                 p_RingSize;
    ULONG                 p_AHIUnit;
    ULONG                 p_Volume;
    volatile ULONG        p_Stop;
    ULONG                 p_LogLevel;
    APTR                  p_Window;
    APTR                  p_RastPort;
    APTR                  p_BitMap;
    LONG                  p_DestX;
    LONG                  p_DestY;
    ULONG                 p_DestWidth;
    ULONG                 p_DestHeight;
    ULONG                 p_DestFlags;
    struct FFGraph       *p_Graph;
    LONG                  p_AudioStream;   /* routed stream, -1 = none */
    LONG                  p_VideoStream;   /* routed stream, -1 = none */
    volatile UBYTE        p_Discont;       /* rewound: reset codecs     */
    volatile UBYTE        p_AudioOff;      /* track disabled: silence   */
    volatile UBYTE        p_VideoOff;      /* track disabled: no decode */
    volatile UBYTE        p_VisStop;       /* ask the visual Process to end */
    struct FFPacketQueue  p_VQueue;
    /*
     * Optional audio visualiser (FFK_VISUAL), audio-only files. The
     * audio chain copies the tail of each played PCM buffer into
     * p_VisPcm under p_VisLock; the visual Process polls p_VisSeq.
     */
    struct FFPipelineNode pn_Visual;
    STRPTR                p_VisualName;    /* copy of FFMT_Visual, or NULL */
    ULONG                 p_VisualHeight;
    /*
     * Cover art for the visual (FFMT_Picture), from the audio demuxer's
     * FFMETA_Picture at build time; fp_Data NULL = none. The bytes
     * belong to pn_Demux, which is closed after pn_Visual.
     */
    struct FFPicture      p_Picture;
    struct SignalSemaphore p_VisLock;
    /*
     * Render target (FFMT_Window / RastPort / BitMap) of a running
     * movie. The video chain holds p_TargetLock around each video sink
     * Push and the visual Process around each visual Push; a target
     * change (SetFFMovieAttrsA, host task) Configures the sink and the
     * visual under it, so a detach that returns leaves nothing drawing
     * into the old window. p_Detached (FFPD_* bits) suppresses drawing:
     * frames are still decoded and paced, then dropped.
     */
    struct SignalSemaphore p_TargetLock;
    volatile UBYTE        p_Detached;
    UBYTE                 p_DetachPad[3];
    volatile ULONG        p_VisSeq;
    ULONG                 p_VisFrames;     /* frames in p_VisPcm */
    ULONG                 p_VisRate;
    UWORD                 p_VisChannels;   /* 1 or 2 */
    UWORD                 p_VisPad;
    WORD                  p_VisPcm[FF_VIS_FRAMES * 2];
    /*
     * Subtitles: the router hands packets of p_SubStream to
     * FFSubtitlePush (audio chain Process); the application reads the
     * current cue through FFMT_SubtitleText. Both sides take p_SubLock.
     */
    LONG                  p_SubStream;     /* routed text stream, -1 = none */
    ULONG                 p_SubFourCC;     /* FFSUB_* */
    struct SignalSemaphore p_SubLock;
    ULONG                 p_SubNext;       /* next ring slot to fill */
    struct FFSubSlot      p_SubRing[FF_SUB_RING];
    struct FFSubCue      *p_SrtCues;       /* sidecar .srt, or NULL */
    ULONG                 p_SrtCount;
    ULONG                 p_SrtCuesSize;   /* bytes, for FreeMem */
    UBYTE                *p_SrtPool;
    ULONG                 p_SrtPoolSize;
};

#define FFPD_VIDEO    0x01    /* video sink has no target: drop frames */
#define FFPD_VISUAL   0x02    /* visual has no target: skip drawing    */

struct FFGraph {
    struct Node          fg_Node;
    struct FastForwardBase *fg_Base;
    struct List          fg_Elements;
    struct FFClock      *fg_Clock;
    struct FFElement    *fg_AudioSink;
    struct FFElement    *fg_VideoSink;
    struct FFElement    *fg_VideoCodecElem;
    struct FFPipeline   *fg_LinearPipe;   /* convenience for Movie */
    struct FFHost        fg_Host;         /* per-graph host for plugins */
    struct FFClient     *fg_Client;       /* creating application        */
    UBYTE                fg_State;
    UBYTE                fg_OwnsClock;
    UBYTE                fg_Reserved[2];
    APTR                 fg_Private;
};

/* ------------------------------------------------------------------ */
/* Movie / Track                                                         */
/* ------------------------------------------------------------------ */
struct FFTrack {
    struct Node           ft_Node;
    struct FFMovie       *ft_Movie;
    ULONG                 ft_Index;
    ULONG                 ft_Kind;
    STRPTR                ft_Description;
    struct FFAudioFormat  ft_Audio;
    struct FFVideoFormat  ft_Video;
    struct FFElement     *ft_Source;
    struct FFElement     *ft_Sink;
    UBYTE                 ft_Enabled;
    UBYTE                 ft_Mute;
    UBYTE                 ft_Reserved[2];
    ULONG                 ft_Volume;
    struct FFTime         ft_Duration;
};

struct FFMovie {
    struct Node          fm_Node;
    struct FastForwardBase *fm_Base;
    struct FFGraph      *fm_Graph;
    struct FFClock      *fm_Clock;
    struct List          fm_Tracks;
    ULONG                fm_TrackCount;
    STRPTR               fm_Path;
    STRPTR               fm_Mime;
    STRPTR               fm_Title;
    STRPTR               fm_URL;
    struct FFTime        fm_Duration;
    struct FFTime        fm_Position;
    struct FFTime        fm_StartTime;
    ULONG                fm_State;
    ULONG                fm_Flags;
    ULONG                fm_HasAudio;
    ULONG                fm_HasVideo;
    ULONG                fm_HasSubtitle;
    ULONG                fm_Seekable;
    ULONG                fm_Width;
    ULONG                fm_Height;
    ULONG                fm_SampleRate;
    UWORD                fm_Channels;
    UBYTE                fm_AutoPlay;
    UBYTE                fm_OwnsClock;
    volatile UBYTE       fm_UserStop;     /* Stop/Pause, not EOF   */
    UBYTE                fm_Pad[1];
    LONG                 fm_PlayRate;     /* signed Q16.16, 0x10000 == 1x */
    ULONG                fm_LoopMode;     /* FFLM_* */
    struct FFTime        fm_LoopStart;
    struct FFTime        fm_LoopEnd;
    /*
     * Open-time configuration carried straight from the FFMT_* tag list.
     * Captured here so the playback graph builder, the autodoc-style
     * SetFFMovieAttrs path, and any tooling inspecting the movie can
     * see what the caller asked for without re-walking the original
     * tag list (which the caller is free to free after OpenFFMovieA).
     */
    BPTR                 fm_FileHandle;   /* FFMT_FileHandle take-over */
    struct FFElement    *fm_AudioSink;    /* FFMT_AudioSink */
    struct FFElement    *fm_VideoSink;    /* FFMT_VideoSink */
    ULONG                fm_AHIUnit;      /* FFMT_AHIUnit */
    ULONG                fm_Volume;       /* FFMT_Volume, fixed-point Q16 */
    struct List          fm_Metadata;
    struct Process      *fm_PlayerProc;
    /* Player task signalling */
    struct Task         *fm_OwnerTask;
    ULONG                fm_SignalMask;
    BYTE                 fm_DoneSignal;
    BYTE                 fm_EventSignal;
    UBYTE                fm_Pad2[2];
    /* Event queue (single producer = playback task, single consumer = owner) */
    struct SignalSemaphore fm_EventLock;
    struct List           fm_EventQueue;
    ULONG                 fm_EventCount;
    APTR                  fm_LastPolled;  /* event node held until next poll */
    /*
     * Movie-wide "stats for nerds" totals. fm_StatsStartTime is captured
     * the first time the pipeline transitions to FFMS_PLAYING; fm_VideoFrames
     * and fm_DroppedFrames are incremented by the codec and sink boundary
     * in ff_pipeline.c. The attr getter divides these against the
     * (fm_Position - fm_StatsStartTime) elapsed window so we never need to
     * keep a separate timestamp ring buffer just to report average FPS /
     * bitrate. If the user seeks backwards we reset the window so the
     * displayed rate stays meaningful instead of being skewed by the jump.
     */
    struct FFTime         fm_StatsStartTime;   /* clock time at first PLAY / seek */
    ULONG                 fm_VideoFrames;      /* total decoded video frames */
    ULONG                 fm_DroppedFrames;    /* late frames the sink dropped */
    UBYTE                 fm_SubText[FF_SUB_TEXT]; /* FFMT_SubtitleText copy */
};

/* ------------------------------------------------------------------ */
/* Clock                                                                 */
/* ------------------------------------------------------------------ */
struct FFClock {
    struct Node           fc_Node;
    struct FastForwardBase *fc_Base;
    /* fc_ExtSync */
    UBYTE                 fc_Kind;
    UBYTE                 fc_Running;
    UBYTE                 fc_ExtSync;     /* TRUE = our Player drives sync */
    UBYTE                 fc_Reserved2;
    STRPTR                fc_ConductorName;
    struct FFTime         fc_BasePos;     /* position when (re)started */
    /* timer.device backing */
    struct MsgPort       *fc_Port;
    struct TimeRequest   *fc_Req;
    struct SignalSemaphore fc_TimerLock;
    BYTE                  fc_DeviceOpen;
    BYTE                  fc_Pad;
    UWORD                 fc_Pad2;
    /* realtime.library backing */
    APTR                  fc_RtBase;
    APTR                  fc_Player;
    APTR                  fc_Conductor;
    ULONG                 fc_TickRate;
    ULONG                 fc_Tempo;
    APTR                  fc_Private;
};

/* ------------------------------------------------------------------ */
/* Library base                                                          */
/* ------------------------------------------------------------------ */
/* ------------------------------------------------------------------ */
/* Per-client state (ff_client.c)                                       */
/* ------------------------------------------------------------------ */
#define FF_ERROR_TEXT_MAX 512

struct FastForwardBase;

struct FFClient {
    struct MinNode      fc_Node;
    struct Task        *fc_Task;
    struct FFClient    *fc_Owner;      /* non-NULL: alias of a spawned task */
    ULONG               fc_OpenCount;
    ULONG               fc_LogLevel;   /* FFLOG_*                         */
    APTR                fc_LogOutput;  /* BPTR, borrowed from the client  */
    struct FFErrorInfo  fc_LastError;
    UWORD               fc_ErrorFlags; /* FFSF_* for fc_ErrorText          */
    UWORD               fc_Pad;
    TEXT                fc_ErrorText[FF_ERROR_TEXT_MAX];
};

void  FFClientOpen(struct FastForwardBase *base);
void  FFClientClose(struct FastForwardBase *base);
void  FFClientAddAlias(struct FastForwardBase *base, struct Task *child,
                       struct FFClient *owner);
void  FFClientRemoveAlias(struct FastForwardBase *base, struct Task *child);
struct FFClient *FFClientCurrent(struct FastForwardBase *base);
APTR  FFClientLogOutput(struct FastForwardBase *base);
ULONG FFClientLogLevel(struct FastForwardBase *base);

/*
 * Library-internal diagnostics (ff_log.c, see Docs/LOGGING.md). Every
 * line resolves the log target of the *calling* task's client, so traces
 * from one application's movie never land in another application's
 * shell, and is written whole under fb_LogLock:
 *
 *   FFLogDebug(base, "pipeline", "seek to=%ldms rc=%ld", ms, rc);
 *   FF_TRACE((base, "pipeline", "push size=%ld", size));
 *
 * comp is the short component name. Arguments follow RawDoFmt (%ld/%lu/
 * %lx for LONG/ULONG, %s), no trailing newline. FF_TRACE compiles away
 * with FF_LOG_NO_TRACE. FF_LOG_ON(base, level) is the cheap test that
 * guards costly argument preparation (one compare when logging is off).
 */
#define FF_LOG_LINE_MAX 320

void FFLogV(struct FastForwardBase *base, ULONG level, CONST_STRPTR comp,
            CONST_STRPTR fmt, APTR args);
void FFLogError(struct FastForwardBase *base, CONST_STRPTR comp,
                CONST_STRPTR fmt, ...);
void FFLogWarn(struct FastForwardBase *base, CONST_STRPTR comp,
               CONST_STRPTR fmt, ...);
void FFLogInfo(struct FastForwardBase *base, CONST_STRPTR comp,
               CONST_STRPTR fmt, ...);
void FFLogDebug(struct FastForwardBase *base, CONST_STRPTR comp,
                CONST_STRPTR fmt, ...);
void FFLogTrace(struct FastForwardBase *base, CONST_STRPTR comp,
                CONST_STRPTR fmt, ...);
/* Host side of fh_Log / fh_LogV: per-graph or engine-wide target. */
void FFLogHostV(struct FFHost *host, ULONG level, CONST_STRPTR comp,
                CONST_STRPTR fmt, APTR args);
/* Exact test for the calling task (client lookup); FF_LOG_ON is cheaper. */
BOOL FFLogEnabled(struct FastForwardBase *base, ULONG level);
/* SetFFLogLevel side: recompute fb_LogMax, start the clock. */
void FFLogLevelChanged(struct FastForwardBase *base);
void FFLogExpunge(struct FastForwardBase *base);

#define FF_LOG_ON(b, level) \
    ((b) != NULL && (b)->fb_LogMax >= (ULONG)(level) && \
     FFLogEnabled((b), (ULONG)(level)))

#ifdef FF_LOG_NO_TRACE
#define FF_TRACE(args) ((void)0)
#else
#define FF_TRACE(args) FFLogTrace args
#endif

struct FastForwardBase {
    struct Library      lib;
    struct List         fb_Plugins;       /* live FFPluginEntry list */
    struct List         fb_Heads;
    struct List         fb_Movies;
    struct List         fb_Graphs;
    struct List         fb_Clocks;
    ULONG               fb_PluginCount;
    /*
     * Per-application state (log threshold, log handle, last error)
     * lives in FFClient records, one per opener task plus aliases for
     * engine-spawned Processes. See ff_client.c. Nothing here is
     * application-specific.
     */
    struct MinList      fb_Clients;
    struct FFHost       fb_Host;
    struct SignalSemaphore fb_Lock;
    APTR                fb_TimerBase;     /* opt timer.device base */
    APTR                fb_RealtimeBase;  /* opt realtime.library  */
    ULONG               fb_RtUseCount;    /* refcount for fb_RealtimeBase */
    BPTR                fb_SegList;
    /*
     * Resolved plugin search path (allocated at InitLib via
     * FFLoaderResolveDir, freed at ExpungeLib). NULL means resolution
     * failed and FastForward will only see built-in plugins.
     */
    STRPTR              fb_PluginDir;
    ULONG               fb_PluginDirLen;
    /*
     * mediatypes.library is the canonical Amiga-side answer for
     * MIME / format identification (sibling design to datatypes.library:
     * a registry of media types, descriptor-style sniffers, and stable
     * numeric IDs returned via fp_MediaTypesId). FastForward opens it
     * lazily the first time a probe is performed; if it is not present
     * the engine falls back to the small built-in sniff in ff_sniff.c.
     *
     * The hardcoded FF_MIME_* strings in <libraries/ffplugin.h> and the
     * extension table in ff_sniff.c are the *fallback* path only - the
     * permanent home of media-type knowledge is mediatypes.library.
     * See FastForward/TODO.md "mediatypes.library integration".
     */
    APTR                fb_MediaTypesBase;
    ULONG               fb_MtUseCount;
    /*
     * Chunky-to-planar (C2P) helper state.
     *
     * The 2 KiB bitspread table (256 entries x 8 bytes each) is built
     * lazily the first time CreateFFC2PA / fh_C2PCreate is called. It
     * lives in Fast RAM and is shared across every FFC2PContext the
     * library hands out, so a sink that recreates contexts (window
     * resize, mode change) does not pay the build cost again. Held
     * until ExpungeLib.
     *
     * fb_C2PRefCount tracks how many live contexts reference the
     * table; the table is only freed at ExpungeLib (i.e. the table
     * outlives all contexts) but the refcount is useful for
     * diagnostics and lets a future shrink path tear it down once no
     * one needs it.
     */
    APTR                fb_C2PTable;      /* 256 * 8 = 2 KiB UBYTE */
    ULONG               fb_C2PRefCount;
    /*
     * fb_LogLock serialises every diagnostic write to any client's
     * log output.
     *
     * Background: SetFFLogLevel() captures the calling task's Output()
     * BPTR in its FFClient record (fc_LogOutput); each graph's FFHost
     * copy republishes the owning client's handle as fh_LogOutput
     * so plugins running in CreateNewProc()-spawned Processes (audio
     * task, video demux/codec/sink chain, etc.) can write debug
     * traces against the parent's stdio via FPrintf(). DOS file
     * handles are buffered: FPrintf() appends into the handle's
     * private buffer and Flush() drains it. Two Processes sharing
     * one handle therefore race on that buffer - lines from the
     * audio sink can land in the middle of a video-sink message,
     * counters get duplicated, and in the worst case the buffer
     * pointer state is corrupted enough to lose output entirely.
     *
     * fb_LogLock is a dedicated semaphore (separate from fb_Lock,
     * which guards plugin / movie / graph list metadata) that
     * library code and plugins must hold while emitting an
     * FPrintf()+Flush() pair (or a multi-line burst, via the
     * fh_LogLock/fh_LogUnlock host services). Initialised in
     * InitLib(); see fh_LogLock / fh_LogUnlock in <libraries/ffplugin.h>.
     */
    struct SignalSemaphore fb_LogLock;
    /*
     * Log state (ff_log.c). fb_LogMax is the highest threshold any
     * client has set with an output handle, so a disabled line costs one
     * compare; it is mirrored in fb_Host.fh_LogLevel for plugins.
     * fb_LogTimer is an opened timer.device request used only as the
     * TimerBase for ReadEClock (line timestamps relative to fb_LogEpoch*,
     * taken when logging was first enabled). fb_LogLine is the line
     * buffer, used only while fb_LogLock is held.
     */
    ULONG               fb_LogMax;
    APTR                fb_LogTimer;
    ULONG               fb_LogEpochHi;
    ULONG               fb_LogEpochLo;
    UBYTE               fb_LogLine[FF_LOG_LINE_MAX];
};

/* ff_lib.c
 *
 * Public LVO entry points are declared in <proto/fastforward.h>; the
 * library base is implicit (passed in A6 by the LVO trap), so no
 * accessor function is needed inside the engine. Internal modules
 * already receive struct FastForwardBase * directly from the wrappers
 * in ff_lib.c.
 */

/* ff_registry.c */
void FFRegistryInit(struct FastForwardBase *base);
void FFRegistryFree(struct FastForwardBase *base);
LONG FFRegistryLoadDir(struct FastForwardBase *base, CONST_STRPTR dir);
void FFRegistryUnloadExternal(struct FastForwardBase *base);
struct FFPlugin *FFRegistryFindDemux(struct FastForwardBase *base,
    struct FFProbe *probe);
struct FFPlugin *FFRegistryFindSource(struct FastForwardBase *base,
    struct FFProbe *probe);
struct FFPlugin *FFRegistryFindCodecByFourCC(struct FastForwardBase *base,
    ULONG fourcc);
struct FFPlugin *FFRegistryFindByKind(struct FastForwardBase *base, UWORD kind);
struct FFPlugin *FFRegistryFindSink(struct FastForwardBase *base, ULONG caps);
struct FFPlugin *FFRegistryFindByMime(struct FastForwardBase *base,
                                      UWORD kind, CONST_STRPTR mime);
struct FFPlugin *FFRegistryFindByPluginName(struct FastForwardBase *base, CONST_STRPTR pname);
struct FFPlugin *FFRegistryFindByName(struct FastForwardBase *base,
                                      CONST_STRPTR name);
struct FFPlugin *FFRegistryFirstPlugin(struct FastForwardBase *base);
struct FFPlugin *FFRegistryFindVisual(struct FastForwardBase *base,
                                      CONST_STRPTR name);

/* ff_loader.c */
LONG FFLoaderInitPlugins(CONST_STRPTR dir, struct FFPlugin *list,
                         struct FFPluginHead *head);
LONG FFLoaderResolveDir(struct FastForwardBase *base);
VOID FFLoaderFreeDir(struct FastForwardBase *base);

/* ff_host.c */
void FFHostInitGraph(struct FastForwardBase *base, struct FFHost *dst,
                     struct FFGraph *graph);
void FFHostInit(struct FastForwardBase *base);

/* ------------------------------------------------------------------ */
/* Buffer envelope and pool                                             */
/*                                                                      */
/* When an element runs as its own Task (FFER_TASK / FFER_PROCESS),    */
/* its output pad acquires a buffer pool: a fixed ring of N buffers    */
/* each wrapped in an envelope whose first member is struct Message,   */
/* so Exec PutMsg / GetMsg / ReplyMsg can move references between       */
/* tasks without copying the underlying fb_Data block.                  */
/*                                                                      */
/* Free path:    producer GetMsg(fp_FreePort) -> envelope               */
/*               fills FFBuffer, PutMsg(downstream_in_port)             */
/*               consumer GetMsg(my_in_port) -> envelope                */
/*               processes, ReplyMsg() back to fp_FreePort              */
/* Fan-out:      consumer increments fb_RefCount; ReplyMsg only fires  */
/*               when refcount drops to zero (FFBufferRelease).         */
/* ------------------------------------------------------------------ */
struct FFBufferEnvelope {
    struct Message      fbe_Msg;        /* MUST be first - PutMsg head */
    struct MsgPort     *fbe_FreePort;   /* recycle target              */
    APTR                fbe_Pool;       /* back-pointer to FFBufferPool */
    ULONG               fbe_Capacity;   /* allocated bytes in fb_Data  */
    UBYTE               fbe_MemClass;   /* FFBM_* used at alloc time   */
    UBYTE               fbe_PadByte[3];
    struct FFBuffer     fbe_Buffer;     /* the buffer plugins see      */
};

struct FFBufferPool {
    struct FastForwardBase *fbp_Base;
    struct MsgPort         *fbp_FreePort;   /* recycle / dispose target */
    ULONG                   fbp_Depth;      /* envelope count           */
    ULONG                   fbp_Capacity;   /* bytes per envelope       */
    UBYTE                   fbp_MemClass;
    UBYTE                   fbp_OwnFreePort;
    UBYTE                   fbp_Pad[2];
    struct FFBufferEnvelope **fbp_Envelopes; /* array of fbp_Depth      */
};

/* ff_buffer.c */
struct FFBuffer *FFBufferAlloc(struct FFHost *host, ULONG size);
struct FFBuffer *FFBufferAllocClass(struct FFHost *host, ULONG size,
                                    UBYTE memclass);
void FFBufferFree(struct FFHost *host, struct FFBuffer *buf);
void FFBufferRetain(struct FFBuffer *buf);
void FFBufferRelease(struct FFHost *host, struct FFBuffer *buf);

/* ff_c2p.c
 *
 * Chunky-to-planar engine. The bitspread-table inner loop is described
 * in detail at the top of the .c file. All three entry points tolerate
 * NULL inputs so callers can plumb them straight into a host vtable
 * without an extra wrapper.
 */
struct FFC2PContext *FFC2PCreate(struct FastForwardBase *base,
                                 struct TagItem *tags);
LONG FFC2PRender(struct FFC2PContext *ctx, struct FFC2PRequest *req);
VOID FFC2PDispose(struct FastForwardBase *base, struct FFC2PContext *ctx);
VOID FFC2PFreeSharedTable(struct FastForwardBase *base);

/* ff_pool.c */
struct FFBufferPool *FFBufferPoolCreate(struct FastForwardBase *base,
    ULONG depth, ULONG capacity, UBYTE memclass, struct MsgPort *freeport);
VOID FFBufferPoolDestroy(struct FastForwardBase *base,
    struct FFBufferPool *pool);
struct FFBuffer *FFBufferPoolAcquire(struct FFBufferPool *pool, ULONG sigmask,
    ULONG *signals);
VOID FFBufferPoolRecycle(struct FastForwardBase *base, struct FFBuffer *buf);
ULONG FFBufferPoolFreeSig(struct FFBufferPool *pool);

/* ff_task.c */
LONG FFElementStartTask(struct FastForwardBase *base,
    struct FFElement *element);
VOID FFElementStopTask(struct FastForwardBase *base,
    struct FFElement *element);
LONG FFElementCreatePlayer(struct FastForwardBase *base,
    struct FFElement *element);
VOID FFElementDeletePlayer(struct FastForwardBase *base,
    struct FFElement *element);

/* ff_sniff.c */
LONG FFSniffFile(CONST_STRPTR path, struct FFProbe *probe);
LONG FFSniffBuffer(APTR data, ULONG len, struct FFProbe *probe);
LONG FFSniffURL(CONST_STRPTR url, struct FFProbe *probe);
ULONG FFPathIsHttpUrl(CONST_STRPTR path);
LONG FFSniffPath(CONST_STRPTR path, struct FFProbe *probe);

/* ff_probe.c */
struct FFMediaInfo *FFProbeMedia(struct FastForwardBase *base,
    struct TagItem *tags);
VOID FFMediaInfoFree(struct FFMediaInfo *info);
LONG FFMediaInfoGetAttrs(struct FFMediaInfo *info, struct TagItem *tags);

/* ff_thumbnail.c */
struct FFFrameResult *FFDecodeThumbnail(struct FastForwardBase *base,
    struct TagItem *tags);
VOID FFFrameResultFree(struct FFFrameResult *frame);

/* ff_error.c */
VOID FFSetLastError(struct FastForwardBase *base, LONG code,
    CONST_STRPTR component, CONST_STRPTR function, CONST_STRPTR message);
LONG FFGetLastErrorInfo(struct FastForwardBase *base, struct FFErrorInfo *info);

/* ff_metadata.c */
VOID FFMetaInitList(struct List *list);
VOID FFMetaFreeList(struct List *list);
LONG FFMetaSetString(struct List *list, ULONG key, CONST_STRPTR value);
LONG FFMetaSetLong(struct List *list, ULONG key, ULONG value);
STRPTR FFMetaGetString(struct List *list, ULONG key);
ULONG FFMetaGetLong(struct List *list, ULONG key, ULONG defval);
LONG FFMetaFillFromProbe(struct List *list, struct FFMediaInfo *info);

/* ff_pipeline.c */
struct FFPipeline *FFPipelineCreate(struct FastForwardBase *base,
                                    struct TagItem *tags);
void FFPipelineDestroy(struct FastForwardBase *base, struct FFPipeline *pipe);
LONG FFPipelineBuildFromFile(struct FastForwardBase *base,
                             struct FFPipeline *pipe, CONST_STRPTR path);
LONG FFPipelineBuildFromMemory(struct FastForwardBase *base,
    struct FFPipeline *pipe, APTR data, ULONG size, struct FFProbe *probe);
LONG FFPipelineRun(struct FastForwardBase *base, struct FFPipeline *pipe);
void FFPipelineStop(struct FastForwardBase *base, struct FFPipeline *pipe);

/* ff_subtitle.c */
void FFSubtitleInit(struct FFPipeline *pipe);
void FFSubtitleFree(struct FFPipeline *pipe);
BOOL FFSubtitleWanted(ULONG fourcc);
LONG FFSubtitleLoadSidecar(struct FastForwardBase *base,
    struct FFPipeline *pipe, CONST_STRPTR path);
void FFSubtitlePush(struct FFPipeline *pipe, struct FFBuffer *buf);
void FFSubtitleReset(struct FFPipeline *pipe);
BOOL FFSubtitleAvailable(struct FFPipeline *pipe);
ULONG FFSubtitleLookup(struct FFPipeline *pipe, ULONG ms, UBYTE *dst,
    ULONG cap);

/* ff_graph.c */
struct FFGraph *FFGraphCreate(struct FastForwardBase *base,
                              struct TagItem *tags);
void FFGraphDestroy(struct FastForwardBase *base, struct FFGraph *graph);
struct FFElement *FFGraphAddElement(struct FastForwardBase *base,
                                    struct FFGraph *graph,
                                    struct TagItem *tags);
void FFGraphRemoveElement(struct FastForwardBase *base,
                          struct FFElement *element);
struct FFPad *FFElementGetPad(struct FFElement *element, CONST_STRPTR name);
LONG FFPadLink(struct FastForwardBase *base, struct FFPad *src,
               struct FFPad *dst);
LONG FFPadUnlink(struct FastForwardBase *base, struct FFPad *pad);
LONG FFGraphRun(struct FastForwardBase *base, struct FFGraph *graph);
void FFGraphStop(struct FastForwardBase *base, struct FFGraph *graph);
LONG FFGraphConfigureElement(struct FastForwardBase *base,
                             struct FFElement *element,
                             struct TagItem *tags);
LONG FFElementGetAttrs(struct FastForwardBase *base,
    struct FFElement *element, struct TagItem *tags);
LONG FFPadGetAttrs(struct FastForwardBase *base, struct FFPad *pad,
    struct TagItem *tags);
struct FFGraph *FFGraphBuildFromFile(struct FastForwardBase *base,
                                     CONST_STRPTR path,
                                     struct TagItem *tags);
struct FFGraph *FFGraphBuildFromMemory(struct FastForwardBase *base,
    APTR data, ULONG size, struct TagItem *tags);
struct FFElement *FFGraphNewCallbackSink(struct FastForwardBase *base,
                                         struct FFGraph *graph,
                                         struct FFCallbacks *cb,
                                         struct TagItem *tags);

/* ff_movie.c */
struct FFMovie *FFMovieOpen(struct FastForwardBase *base,
                            struct TagItem *tags);
void FFMovieClose(struct FastForwardBase *base, struct FFMovie *movie);
LONG FFMoviePlay(struct FastForwardBase *base, struct FFMovie *movie);
LONG FFMoviePause(struct FastForwardBase *base, struct FFMovie *movie);
LONG FFMovieStop(struct FastForwardBase *base, struct FFMovie *movie);
LONG FFMovieSeek(struct FastForwardBase *base, struct FFMovie *movie,
                 const struct FFTime *time, ULONG flags);
VOID FFMovieGetPosition(struct FastForwardBase *base, struct FFMovie *movie,
                        struct FFTime *out);
VOID FFMovieGetDuration(struct FastForwardBase *base, struct FFMovie *movie,
                        struct FFTime *out);
ULONG FFMovieGetState(struct FastForwardBase *base, struct FFMovie *movie);
ULONG FFMovieGetSignalMask(struct FastForwardBase *base,
                           struct FFMovie *movie);
LONG FFMoviePollEvent(struct FastForwardBase *base, struct FFMovie *movie,
                      struct FFEvent *out);
LONG FFMovieGetAttrs(struct FastForwardBase *base, struct FFMovie *movie,
                     struct TagItem *tags);
LONG FFMovieSetAttrs(struct FastForwardBase *base, struct FFMovie *movie,
                     struct TagItem *tags);
ULONG FFMovieGetTrackCount(struct FastForwardBase *base,
                           struct FFMovie *movie);
struct FFTrack *FFMovieGetTrack(struct FastForwardBase *base,
                                struct FFMovie *movie, ULONG index);
LONG FFTrackGetAttrs(struct FastForwardBase *base, struct FFTrack *track,
                     struct TagItem *tags);
LONG FFTrackSetAttrs(struct FastForwardBase *base, struct FFTrack *track,
                     struct TagItem *tags);
LONG FFMovieCancel(struct FastForwardBase *base, struct FFMovie *movie);

/* ff_clock.c */
struct FFClock *FFClockCreate(struct FastForwardBase *base,
                              struct TagItem *tags);
void FFClockDestroy(struct FastForwardBase *base, struct FFClock *clock);
VOID FFClockGetTime(struct FastForwardBase *base, struct FFClock *clock,
                    struct FFTime *out);
LONG FFClockSetTime(struct FastForwardBase *base, struct FFClock *clock,
                    const struct FFTime *time);
LONG FFClockStart(struct FastForwardBase *base, struct FFClock *clock);
LONG FFClockStop(struct FastForwardBase *base, struct FFClock *clock);
ULONG FFClockWait(struct FastForwardBase *base, struct FFClock *clock,
                  const struct FFTime *time, ULONG sigmask);

/* ff_time.c: dst = src * num / den, 96-bit intermediate, saturating. */
void FFTimeMulDiv(struct FFTime *dst, const struct FFTime *src,
                  ULONG num, ULONG den);

/* ff_event.c */
LONG FFEventInit(struct FFMovie *movie);
void FFEventCleanup(struct FFMovie *movie);
LONG FFEventPost(struct FFMovie *movie, ULONG kind, const struct FFTime *time,
                 struct TagItem *tags);
LONG FFEventPoll(struct FFMovie *movie, struct FFEvent *out);
void FFEventClear(struct FFMovie *movie);

/* ff_callback_sink.c */
extern struct FFPlugin FFCallbackSinkPlugin;

/* ------------------------------------------------------------------ */
/* Auto-init data initialisation table.                                 */
/*                                                                      */
/* InitStruct() walks this when Exec creates a fresh FastForwardBase   */
/* from the ROMTag/InitTab triplet, patching the matching offsets into */
/* the freshly-allocated library base before InitLib() runs. Defined   */
/* in LibInit.c (so version-string churn does not rebuild StartUp.c)   */
/* and referenced from StartUp.c's InitTab; declared here so both      */
/* translation units agree on the layout.                               */
/* ------------------------------------------------------------------ */
struct MyDataInit {
    UWORD ln_Type_Init;
    UWORD ln_Type_Offset;
    UWORD ln_Type_Content;
    UBYTE ln_Name_Init;
    UBYTE ln_Name_Offset;
    ULONG ln_Name_Content;
    UWORD lib_Flags_Init;
    UWORD lib_Flags_Offset;
    UWORD lib_Flags_Content;
    UWORD lib_Version_Init;
    UWORD lib_Version_Offset;
    UWORD lib_Version_Content;
    UWORD lib_Revision_Init;
    UWORD lib_Revision_Offset;
    UWORD lib_Revision_Content;
    UBYTE lib_IdString_Init;
    UBYTE lib_IdString_Offset;
    ULONG lib_IdString_Content;
    ULONG ENDMARK;
};

/* ------------------------------------------------------------------ */
/* InitTable shape consumed by Exec for auto-init libraries.           */
/* ------------------------------------------------------------------ */
struct InitTable {
    ULONG  LibBaseSize;
    APTR  *FunctionTable;
    APTR   DataTable;
    APTR   InitLibTable;
};

#endif /* FASTFORWARD_FF_INTERNAL_H */
