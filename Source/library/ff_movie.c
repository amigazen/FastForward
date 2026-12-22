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
 * ff_movie.c - QuickTime/AVFormatContext-style high-level Movie API.
 *
 * A Movie is "open this URL/path/handle, give me a list of Tracks, let
 * me set up sinks and play it on its own task." The default behaviour:
 *
 *   1. Sniff the file via ff_sniff.c for a MIME / MediaTypes id.
 *   2. Build a linear graph file -> demux -> codec -> sink for each
 *      stream the demux exposes. (MVP: one audio track, AHI sink.)
 *   3. Allocate FFTrack records for the application to introspect.
 *   4. Optionally start a player Process via dos.library so the app
 *      task can wait on GetFFMovieSignalMask() and stay responsive.
 *
 * The Movie owns its FFGraph and FFClock unless the caller passes
 * pre-existing handles via FFMT_Clock / FFMT_AudioSink / FFMT_VideoSink.
 */

#include <exec/types.h>
#include <exec/memory.h>
#include <exec/lists.h>
#include <exec/tasks.h>
#include <exec/ports.h>
#include <dos/dos.h>
#include <dos/dostags.h>
#include <proto/exec.h>
#include <proto/dos.h>
#include <proto/utility.h>
#include <proto/alib.h>     /* NewList */

#include <libraries/fastforward.h>
#include <fastforward/ff_internal.h>
#include <fastforward/compiler.h>

extern struct ExecBase    *SysBase;
extern struct DosLibrary  *DOSBase;
extern struct Library     *UtilityBase;

#define FFDESTF_X      0x0001UL
#define FFDESTF_Y      0x0002UL
#define FFDESTF_WIDTH  0x0004UL
#define FFDESTF_HEIGHT 0x0008UL

static void __SAVE_DS__ FFMovieEntry(void);
static void FFMovieTeardownGraph(struct FastForwardBase *base,
    struct FFMovie *movie);
static struct FFTrack *FFMovieAddTrack(struct FFMovie *movie, ULONG kind,
    CONST_STRPTR description);
static void FFMovieJoinPlayer(struct FFMovie *movie);
static void FFMovieRewindDemuxes(struct FastForwardBase *base,
    struct FFMovie *movie);
static void FFMovieApplyTarget(struct FastForwardBase *base,
    struct FFPipeline *pipe);

struct FFMoviePlayContext {
    struct FFMovie *mc_Movie;
    struct FastForwardBase *mc_Base;
    struct Task    *mc_OwnerTask;
    struct Process *mc_PlayerProc;
    BYTE            mc_DoneSignal;
};

static LONG
FFMovieApplyProbe(struct FFMovie *movie, struct FFMediaInfo *info)
{
    if (movie == NULL || info == NULL) {
        return -1;
    }

    FFTIME_COPY(&movie->fm_Duration, &info->mi_Duration);
    movie->fm_HasAudio = (UBYTE)info->mi_HasAudio;
    movie->fm_HasVideo = (UBYTE)info->mi_HasVideo;
    movie->fm_HasSubtitle = (UBYTE)info->mi_HasSubtitle;
    movie->fm_Seekable = (UBYTE)info->mi_Seekable;
    movie->fm_Width = info->mi_Width;
    movie->fm_Height = info->mi_Height;
    movie->fm_SampleRate = info->mi_SampleRate;
    movie->fm_Channels = info->mi_Channels;

    if (info->mi_Mime != NULL) {
        if (movie->fm_Mime != NULL) {
            FreeMem(movie->fm_Mime, FFStrLen(movie->fm_Mime) + 1);
        }
        movie->fm_Mime = (STRPTR)AllocMem(FFStrLen(info->mi_Mime) + 1,
            MEMF_ANY);
        if (movie->fm_Mime != NULL) {
            FFStrCopy(movie->fm_Mime, info->mi_Mime);
        }
    }

    if (info->mi_Title != NULL) {
        if (movie->fm_Title != NULL) {
            FreeMem(movie->fm_Title, FFStrLen(movie->fm_Title) + 1);
        }
        movie->fm_Title = (STRPTR)AllocMem(FFStrLen(info->mi_Title) + 1,
            MEMF_ANY);
        if (movie->fm_Title != NULL) {
            FFStrCopy(movie->fm_Title, info->mi_Title);
        }
    }

    FFMetaFillFromProbe(&movie->fm_Metadata, info);
    return 0;
}

struct FFMovie *
FFMovieOpen(struct FastForwardBase *base, struct TagItem *tags)
{
    struct FFMovie *movie;
    CONST_STRPTR path;
    CONST_STRPTR url;
    APTR memdata;
    ULONG memsize;
    BPTR fh;
    UBYTE autoplay;
    struct FFElement *audiosink;
    struct FFElement *videosink;
    ULONG ahiunit;
    ULONG volume;
    ULONG loopmode;
    struct FFClock *clock;
    struct FFGraph *graph;
    struct TagItem build_tags[14];
    struct TagItem open_probe[6];
    UBYTE i;
    struct FFTrack *track;
    ULONG plen;
    struct FFMediaInfo *probe;
    struct FFErrorInfo prev_err;

    if (base == NULL || tags == NULL) {
        return NULL;
    }

    /*
     * Pull configuration with utility.library so we don't roll our own
     * tag walker. GetTagData supplies defaults for unset items; pointer
     * tags (Path, FileHandle, AudioSink, VideoSink, Clock) come back as
     * ULONG and we cast them.
     */
    path = (CONST_STRPTR)GetTagData(FFMT_Path, 0UL, tags);
    url = (CONST_STRPTR)GetTagData(FFMT_URL, 0UL, tags);
    memdata = (APTR)GetTagData(FFMT_MemData, 0UL, tags);
    memsize = GetTagData(FFMT_MemSize, 0UL, tags);
    fh = (BPTR)GetTagData(FFMT_FileHandle, 0UL, tags);
    autoplay = (UBYTE)GetTagData(FFMT_AutoPlay, 0UL, tags);
    audiosink = (struct FFElement *)GetTagData(FFMT_AudioSink, 0UL, tags);
    videosink = (struct FFElement *)GetTagData(FFMT_VideoSink, 0UL, tags);
    ahiunit = GetTagData(FFMT_AHIUnit, 0UL, tags);
    volume = GetTagData(FFMT_Volume, 0x10000UL, tags);
    loopmode = GetTagData(FFMT_LoopMode, FFLM_OFF, tags);
    clock = (struct FFClock *)GetTagData(FFMT_Clock, 0UL, tags);

    if (path == NULL && url == NULL &&
        (memdata == NULL || memsize == 0)) {
        FFSetLastError(base, FFERR_NOTOPEN, "ff_movie", "FFMovieOpen",
            "no path, url or memory buffer");
        return NULL;
    }

    if (path == NULL && url != NULL) {
        path = url;
    }

    movie = (struct FFMovie *)AllocMem(sizeof(struct FFMovie),
        MEMF_CLEAR | MEMF_ANY);
    if (movie == NULL) {
        return NULL;
    }

    movie->fm_Base = base;
    movie->fm_State = FFMS_OPENED;
    movie->fm_AutoPlay = autoplay;
    movie->fm_PlayRate = FF_RATE_PLAY;
    movie->fm_LoopMode = loopmode;
    FFTIME_SET_NONE(&movie->fm_Duration);
    /*
     * Persist the open-time configuration on the movie. fh, videosink
     * and audiosink were previously cast away as (void) - keep them
     * here instead so the playback graph builder and any later
     * SetFFMovieAttrsA / GetFFMovieAttrsA call can see what the caller
     * asked for.
     */
    movie->fm_FileHandle = fh;
    movie->fm_AudioSink = audiosink;
    movie->fm_VideoSink = videosink;
    movie->fm_AHIUnit = ahiunit;
    movie->fm_Volume = volume;
    NewList(&movie->fm_Tracks);
    FFMetaInitList(&movie->fm_Metadata);
    FFEventInit(movie);
    movie->fm_OwnerTask = FindTask(NULL);
    movie->fm_DoneSignal = (BYTE)AllocSignal(-1);
    movie->fm_EventSignal = (BYTE)AllocSignal(-1);
    if (movie->fm_DoneSignal < 0 || movie->fm_EventSignal < 0) {
        if (movie->fm_DoneSignal >= 0) {
            FreeSignal((LONG)movie->fm_DoneSignal);
        }
        if (movie->fm_EventSignal >= 0) {
            FreeSignal((LONG)movie->fm_EventSignal);
        }
        FreeMem(movie, sizeof(struct FFMovie));
        return NULL;
    }
    movie->fm_SignalMask =
        (1L << (ULONG)movie->fm_DoneSignal) |
        (1L << (ULONG)movie->fm_EventSignal);

    if (path != NULL) {
        plen = FFStrLen(path);
        movie->fm_Path = (STRPTR)AllocMem(plen + 1, MEMF_ANY);
        if (movie->fm_Path != NULL) {
            FFStrCopy(movie->fm_Path, path);
        }
    }
    if (url != NULL) {
        plen = FFStrLen(url);
        movie->fm_URL = (STRPTR)AllocMem(plen + 1, MEMF_ANY);
        if (movie->fm_URL != NULL) {
            FFStrCopy(movie->fm_URL, url);
        }
    }

    i = 0;
    if (movie->fm_Path != NULL) {
        open_probe[i].ti_Tag = FFPG_Path;
        open_probe[i].ti_Data = (ULONG)movie->fm_Path;
        i++;
    } else if (memdata != NULL) {
        open_probe[i].ti_Tag = FFPG_MemData;
        open_probe[i].ti_Data = (ULONG)memdata;
        i++;
        open_probe[i].ti_Tag = FFPG_MemSize;
        open_probe[i].ti_Data = memsize;
        i++;
    }
    open_probe[i].ti_Tag = FFPG_Recognition;
    open_probe[i].ti_Data = FFREC_LIGHT;
    i++;
    open_probe[i].ti_Tag = TAG_DONE;
    open_probe[i].ti_Data = 0;

    {
        /*
         * Apply probe results to the movie and capture a stable copy
         * of the recognised MIME *before* we free the FFMediaInfo.
         * The original code freed `probe` here and then dereferenced
         * probe->mi_Mime a few lines later when choosing a clock
         * kind - a use-after-free that was silent on MOV files
         * (mi_Mime happened to still read as the FF_MIME_MOV bytes
         * before the allocator reclaimed the block) but would hang
         * or crash for any other format whose mi_Mime string lived
         * shorter or longer in the heap. movie->fm_Mime is the
         * surviving copy stamped by FFMovieApplyProbe, so use that.
         */
        struct TagItem ctags[2];
        ULONG clock_kind;

        /*
         * Movies are timeline objects, not MOV-only special cases.
         * Ask for a realtime.library-backed clock whenever the caller
         * has not supplied an explicit FFMT_Clock so audio can publish
         * progress through a Conductor and video can pace / drop
         * against that same timeline. FFClockCreate(FFCK_REALTIME)
         * already degrades to the timer backend when realtime.library
         * or its Player cannot be opened, so this keeps old systems
         * working while making CDXL / AVI / future containers eligible
         * for external synchronisation.
         */
        probe = FFProbeMedia(base, open_probe);
        if (probe != NULL) {
            FFMovieApplyProbe(movie, probe);
            FFMediaInfoFree(probe);
            probe = NULL;
        }

        if (clock == NULL) {
            clock_kind = FFCK_REALTIME;
            ctags[0].ti_Tag = FFCT_Kind;
            ctags[0].ti_Data = clock_kind;
            ctags[1].ti_Tag = TAG_DONE;
            ctags[1].ti_Data = 0;
            clock = FFClockCreate(base, ctags);
            movie->fm_OwnsClock = 1;
        }
    }
    movie->fm_Clock = clock;

    /* Build the file -> sink graph. Pass per-Movie configuration tags. */
    i = 0;
    build_tags[i].ti_Tag = FFT_AHIUnit;
    build_tags[i].ti_Data = ahiunit;
    i++;
    build_tags[i].ti_Tag = FFT_Volume;
    build_tags[i].ti_Data = volume;
    i++;
    build_tags[i].ti_Tag = FFMT_Clock;
    build_tags[i].ti_Data = (ULONG)clock;
    i++;
    build_tags[i].ti_Tag = FFMT_Window;
    build_tags[i].ti_Data = GetTagData(FFMT_Window, 0UL, tags);
    i++;
    build_tags[i].ti_Tag = FFMT_RastPort;
    build_tags[i].ti_Data = GetTagData(FFMT_RastPort, 0UL, tags);
    i++;
    build_tags[i].ti_Tag = FFMT_BitMap;
    build_tags[i].ti_Data = GetTagData(FFMT_BitMap, 0UL, tags);
    i++;
    if (FindTagItem(FFMT_DestX, tags) != NULL) {
        build_tags[i].ti_Tag = FFMT_DestX;
        build_tags[i++].ti_Data = GetTagData(FFMT_DestX, 0UL, tags);
    }
    if (FindTagItem(FFMT_DestY, tags) != NULL) {
        build_tags[i].ti_Tag = FFMT_DestY;
        build_tags[i++].ti_Data = GetTagData(FFMT_DestY, 0UL, tags);
    }
    if (FindTagItem(FFMT_DestWidth, tags) != NULL) {
        build_tags[i].ti_Tag = FFMT_DestWidth;
        build_tags[i++].ti_Data = GetTagData(FFMT_DestWidth, 0UL, tags);
    }
    if (FindTagItem(FFMT_DestHeight, tags) != NULL) {
        build_tags[i].ti_Tag = FFMT_DestHeight;
        build_tags[i++].ti_Data = GetTagData(FFMT_DestHeight, 0UL, tags);
    }
    if (FindTagItem(FFMT_Visual, tags) != NULL) {
        build_tags[i].ti_Tag = FFMT_Visual;
        build_tags[i++].ti_Data = GetTagData(FFMT_Visual, 0UL, tags);
        build_tags[i].ti_Tag = FFMT_VisualHeight;
        build_tags[i++].ti_Data = GetTagData(FFMT_VisualHeight, 64UL, tags);
    }
    build_tags[i].ti_Tag = TAG_DONE;
    build_tags[i].ti_Data = 0;

    graph = NULL;
    if (memdata != NULL && memsize > 0) {
        graph = FFGraphBuildFromMemory(base, memdata, memsize, build_tags);
    } else if (movie->fm_Path != NULL) {
        graph = FFGraphBuildFromFile(base, movie->fm_Path, build_tags);
    }
    if (graph == NULL) {
        if (movie->fm_OwnsClock && movie->fm_Clock != NULL) {
            FFClockDestroy(base, movie->fm_Clock);
        }
        FFMetaFreeList(&movie->fm_Metadata);
        if (movie->fm_Path != NULL) {
            FreeMem(movie->fm_Path, FFStrLen(movie->fm_Path) + 1);
        }
        if (movie->fm_URL != NULL) {
            FreeMem(movie->fm_URL, FFStrLen(movie->fm_URL) + 1);
        }
        if (movie->fm_Mime != NULL) {
            FreeMem(movie->fm_Mime, FFStrLen(movie->fm_Mime) + 1);
        }
        if (movie->fm_Title != NULL) {
            FreeMem(movie->fm_Title, FFStrLen(movie->fm_Title) + 1);
        }
        FreeSignal((LONG)movie->fm_DoneSignal);
        FreeSignal((LONG)movie->fm_EventSignal);
        FFEventCleanup(movie);
        FreeMem(movie, sizeof(struct FFMovie));
        /*
         * Don't clobber the inner error. The graph builder
         * (FFGraphBuildFromFile -> FFPipelineBuildFromFile) sets a
         * specific FFERR_* with a useful message ("Open() failed",
         * "no demux claimed file", etc.); a generic "graph build
         * failed" here would just hide it. Only set a fallback if
         * nothing was recorded.
         */
        prev_err.ei_StructSize = sizeof(prev_err);
        prev_err.ei_Code = 0;
        FFGetLastErrorInfo(base, &prev_err);
        if (prev_err.ei_Code == FFERR_NONE) {
            FFSetLastError(base, FFERR_FORMAT, "ff_movie",
                "FFMovieOpen", "graph build failed");
        }
        return NULL;
    }
    movie->fm_Graph = graph;

    if (graph->fg_VideoSink != NULL) {
        movie->fm_HasVideo = 1;
    }
    if (graph->fg_LinearPipe != NULL &&
        graph->fg_LinearPipe->pn_Demux.pn_Instance != NULL) {
        movie->fm_HasAudio = 1;
    }

    /*
     * Pull a real duration from the freshly opened demuxer when the
     * light probe path left fm_Duration at zero (FFREC_LIGHT doesn't
     * call p_QueryDuration to keep the sniff cheap). Without this
     * the tape-deck control built a slider with a zero-length range
     * and the user observed the scrub thumb sitting at 0 with no
     * trough to drag along. We try the linear demux first (carries
     * the audio track for CDXL / MOV); a video-only container with
     * pn_VideoDemux but no pn_Demux falls back to the video demuxer.
     * The instance is configured at this point - FFPipelineBuildFromFile
     * has already called p_Configure - so the query is well-defined.
     */
    if ((FFTIME_IS_NONE(&movie->fm_Duration) ||
         FFTIME_IS_ZERO(&movie->fm_Duration)) &&
        graph->fg_LinearPipe != NULL) {
        struct FFTime dur;
        struct FFPipelineNode *dn;

        FFTIME_SET_NONE(&dur);
        dn = NULL;
        if (graph->fg_LinearPipe->pn_Demux.pn_Plugin != NULL &&
            graph->fg_LinearPipe->pn_Demux.pn_Plugin->p_QueryDuration != NULL &&
            graph->fg_LinearPipe->pn_Demux.pn_Instance != NULL) {
            dn = &graph->fg_LinearPipe->pn_Demux;
        } else if (graph->fg_LinearPipe->pn_VideoDemux.pn_Plugin != NULL &&
            graph->fg_LinearPipe->pn_VideoDemux.pn_Plugin->p_QueryDuration != NULL &&
            graph->fg_LinearPipe->pn_VideoDemux.pn_Instance != NULL) {
            dn = &graph->fg_LinearPipe->pn_VideoDemux;
        }
        if (dn != NULL &&
            dn->pn_Plugin->p_QueryDuration(dn->pn_Instance, &dur) == 0) {
            FFTIME_COPY(&movie->fm_Duration, &dur);
        }
    }

    /*
     * Pull pixel dimensions from the freshly opened video demuxer when
     * the light probe path left fm_Width / fm_Height at zero. The probe
     * sniff doesn't know dimensions (FFProbeFillFromMime only sets the
     * has-video flag), so GetFFMovieAttrsA(FFMT_Width/Height) would
     * return 0 and clients sizing UI around the frame - notably the
     * play harness, which grows the Intuition window to accommodate
     * both the video and the bottom-anchored tape-deck gadget - would
     * silently skip the resize. p_QueryFormat is a v1+ optional hook so
     * we test it and fall back gracefully when the demuxer hasn't
     * implemented it yet (legacy plugins still report only via the
     * per-frame fb_Video metadata once playback starts).
     *
     * Preference order matches the duration query: linear demux first
     * (carries video for MOV / AVI / single-stream containers), then
     * the dedicated pn_VideoDemux instance that ff_pipeline builds for
     * CDXL where audio and video share the file but get separate
     * demuxer instances.
     */
    if ((movie->fm_Width == 0 || movie->fm_Height == 0) &&
        graph->fg_LinearPipe != NULL && movie->fm_HasVideo) {
        ULONG vw;
        ULONG vh;
        struct TagItem qtags[3];
        struct FFPipelineNode *qn;

        vw = 0;
        vh = 0;
        qn = NULL;
        if (graph->fg_LinearPipe->pn_VideoDemux.pn_Plugin != NULL &&
            graph->fg_LinearPipe->pn_VideoDemux.pn_Plugin->p_QueryFormat != NULL &&
            graph->fg_LinearPipe->pn_VideoDemux.pn_Instance != NULL) {
            qn = &graph->fg_LinearPipe->pn_VideoDemux;
        } else if (graph->fg_LinearPipe->pn_Demux.pn_Plugin != NULL &&
            graph->fg_LinearPipe->pn_Demux.pn_Plugin->p_QueryFormat != NULL &&
            graph->fg_LinearPipe->pn_Demux.pn_Instance != NULL) {
            qn = &graph->fg_LinearPipe->pn_Demux;
        }
        if (qn != NULL) {
            qtags[0].ti_Tag = FFT_Width;
            qtags[0].ti_Data = (ULONG)&vw;
            qtags[1].ti_Tag = FFT_Height;
            qtags[1].ti_Data = (ULONG)&vh;
            qtags[2].ti_Tag = TAG_DONE;
            qtags[2].ti_Data = 0;
            if (qn->pn_Plugin->p_QueryFormat(qn->pn_Instance, qtags) == 0) {
                if (vw != 0) {
                    movie->fm_Width = vw;
                }
                if (vh != 0) {
                    movie->fm_Height = vh;
                }
            }
        }
    }

    /*
     * Override sinks if the caller supplied custom ones. We unlink the
     * current sink's pad and link the codec output to the supplied sink
     * instead. Old sink stays in the graph but is dormant.
     */
    if (audiosink != NULL && graph->fg_LinearPipe != NULL) {
        struct FFElement *codec;
        struct FFElement *oldsink;
        codec = graph->fg_LinearPipe->pn_Codec.pn_Element;
        oldsink = graph->fg_LinearPipe->pn_Sink.pn_Element;
        if (codec != NULL && oldsink != NULL) {
            FFPadUnlink(base, &codec->fe_Pads[1]);
            FFPadLink(base, &codec->fe_Pads[1],
                FFElementGetPad(audiosink, FFPAD_SINK));
            graph->fg_LinearPipe->pn_Sink.pn_Element = audiosink;
            graph->fg_LinearPipe->pn_Sink.pn_Plugin = audiosink->fe_Plugin;
            graph->fg_LinearPipe->pn_Sink.pn_Instance = audiosink->fe_Instance;
            graph->fg_AudioSink = audiosink;
        }
    }

    /*
     * Container metadata (title, artist, ...): demuxers answer FFMETA_*
     * keys through p_QueryFormat as (STRPTR *) outs. Copied into the
     * movie's list, overriding what the probe guessed.
     */
    if (graph->fg_LinearPipe != NULL &&
        graph->fg_LinearPipe->pn_Demux.pn_Plugin != NULL &&
        graph->fg_LinearPipe->pn_Demux.pn_Plugin->p_QueryFormat != NULL) {
        static const ULONG metaKeys[] = {
            FFMETA_Title, FFMETA_Artist, FFMETA_Album, FFMETA_Genre,
            FFMETA_Comment, FFMETA_Copyright, FFMETA_Date, FFMETA_Language
        };
        struct TagItem mq[2];
        STRPTR ms;
        ULONG mk;

        for (mk = 0; mk < sizeof(metaKeys) / sizeof(metaKeys[0]); mk++) {
            ms = NULL;
            mq[0].ti_Tag = metaKeys[mk];
            mq[0].ti_Data = (ULONG)&ms;
            mq[1].ti_Tag = TAG_DONE;
            mq[1].ti_Data = 0;
            if (graph->fg_LinearPipe->pn_Demux.pn_Plugin->p_QueryFormat(
                    graph->fg_LinearPipe->pn_Demux.pn_Instance, mq) == 0 &&
                ms != NULL && ms[0] != '\0') {
                FFMetaSetString(&movie->fm_Metadata, metaKeys[mk], ms);
            }
        }
    }

    /*
     * Track view: one audio track when an audio stream is routed (a
     * video-only file keeps p_AudioStream at -1), one video track when
     * the graph has a video branch.
     */
    if (graph->fg_LinearPipe == NULL ||
        graph->fg_LinearPipe->p_AudioStream >= 0) {
        track = FFMovieAddTrack(movie, FFTK_AUDIO, "Audio");
        if (track != NULL && graph->fg_LinearPipe != NULL) {
            track->ft_Source = graph->fg_LinearPipe->pn_Source.pn_Element;
            track->ft_Sink = graph->fg_AudioSink;
            track->ft_Enabled = 1;
            track->ft_Volume = volume;
        }
    } else {
        movie->fm_HasAudio = 0;
    }
    /*
     * HasSubtitle means "there is text to show": a sidecar .srt or a
     * text stream the router collects. A probe-only subtitle stream
     * (bitmap PGS / VobSub) is not displayable, so it does not count.
     */
    if (graph->fg_LinearPipe != NULL) {
        movie->fm_HasSubtitle =
            FFSubtitleAvailable(graph->fg_LinearPipe) ? 1UL : 0UL;
    }
    if (graph->fg_VideoSink != NULL) {
        track = FFMovieAddTrack(movie, FFTK_VIDEO, "Video");
        if (track != NULL && graph->fg_LinearPipe != NULL) {
            track->ft_Source = graph->fg_LinearPipe->pn_Source.pn_Element;
            track->ft_Sink = graph->fg_VideoSink;
            track->ft_Enabled = 1;
        }
    }

    AddTail(&base->fb_Movies, &movie->fm_Node);

    /*
     * Final sanity trace right before we spawn the player Process.
     * Combined with the matching prints in FFPipelineBuildFromFile,
     * FFGraphBuildFromFile and FFRunAudioChain this lets us bracket
     * exactly which window any pn_Instance corruption falls into.
     */
    if (graph != NULL && graph->fg_LinearPipe != NULL) {
        FF_TRACE((base, "movie", "pre-play src=%lx demux=%lx codec=%lx"
            " sink=%lx",
            (ULONG)graph->fg_LinearPipe->pn_Source.pn_Instance,
            (ULONG)graph->fg_LinearPipe->pn_Demux.pn_Instance,
            (ULONG)graph->fg_LinearPipe->pn_Codec.pn_Instance,
            (ULONG)graph->fg_LinearPipe->pn_Sink.pn_Instance));
    }
    FFLogDebug(base, "movie", "opened movie=%lx autoplay=%ld",
        (ULONG)movie, (LONG)autoplay);

    if (autoplay) {
        FFMoviePlay(base, movie);
    }

    return movie;
}

static struct FFTrack *
FFMovieAddTrack(struct FFMovie *movie, ULONG kind, CONST_STRPTR description)
{
    struct FFTrack *t;
    ULONG dlen;

    if (movie == NULL) {
        return NULL;
    }

    t = (struct FFTrack *)AllocMem(sizeof(struct FFTrack),
        MEMF_CLEAR | MEMF_ANY);
    if (t == NULL) {
        return NULL;
    }

    t->ft_Movie = movie;
    t->ft_Kind = kind;
    t->ft_Index = movie->fm_TrackCount;
    if (description != NULL) {
        dlen = FFStrLen(description);
        t->ft_Description = (STRPTR)AllocMem(dlen + 1, MEMF_ANY);
        if (t->ft_Description != NULL) {
            FFStrCopy(t->ft_Description, description);
        }
    }

    AddTail(&movie->fm_Tracks, &t->ft_Node);
    movie->fm_TrackCount++;

    return t;
}

static void
FFMovieFreeTracks(struct FFMovie *movie)
{
    struct Node *n;
    struct FFTrack *track;

    while ((n = RemHead(&movie->fm_Tracks)) != NULL) {
        track = (struct FFTrack *)n;
        if (track->ft_Description != NULL) {
            FreeMem(track->ft_Description,
                FFStrLen(track->ft_Description) + 1);
        }
        FreeMem(track, sizeof(struct FFTrack));
    }
    movie->fm_TrackCount = 0;
}

static void
FFMovieTeardownGraph(struct FastForwardBase *base, struct FFMovie *movie)
{
    if (movie->fm_Graph != NULL) {
        if (movie->fm_Graph->fg_LinearPipe != NULL) {
            FFPipelineDestroy(base, movie->fm_Graph->fg_LinearPipe);
            movie->fm_Graph->fg_LinearPipe = NULL;
        }
        FFGraphDestroy(base, movie->fm_Graph);
        movie->fm_Graph = NULL;
    }
}

void
FFMovieClose(struct FastForwardBase *base, struct FFMovie *movie)
{
    if (base == NULL || movie == NULL) {
        return;
    }

    FFMovieStop(base, movie);
    /*
     * FFMovieStop early-returns when fm_State is already STOPPED or
     * FINISHED, in which case the player Process is responsible for
     * NULL-ing fm_PlayerProc itself. There is still a small window
     * between FFMovieEntry setting fm_State = FFMS_FINISHED and
     * setting fm_PlayerProc = NULL where the Process exists but the
     * state already says "stopped"; joining unconditionally here
     * closes that race so FFPipelineDestroy below never tears down
     * audio.sink while the player is still inside an AHI CMD_WRITE.
     */
    FFMovieJoinPlayer(movie);

    FFMovieTeardownGraph(base, movie);

    if (movie->fm_OwnsClock && movie->fm_Clock != NULL) {
        FFClockDestroy(base, movie->fm_Clock);
        movie->fm_Clock = NULL;
    }

    FFMovieFreeTracks(movie);
    FFEventCleanup(movie);

    if (movie->fm_DoneSignal >= 0) {
        FreeSignal((LONG)movie->fm_DoneSignal);
    }
    if (movie->fm_EventSignal >= 0) {
        FreeSignal((LONG)movie->fm_EventSignal);
    }

    if (movie->fm_Path != NULL) {
        FreeMem(movie->fm_Path, FFStrLen(movie->fm_Path) + 1);
    }
    if (movie->fm_Title != NULL) {
        FreeMem(movie->fm_Title, FFStrLen(movie->fm_Title) + 1);
    }
    if (movie->fm_Mime != NULL) {
        FreeMem(movie->fm_Mime, FFStrLen(movie->fm_Mime) + 1);
    }
    if (movie->fm_URL != NULL) {
        FreeMem(movie->fm_URL, FFStrLen(movie->fm_URL) + 1);
    }

    FFMetaFreeList(&movie->fm_Metadata);

    Remove(&movie->fm_Node);
    FreeMem(movie, sizeof(struct FFMovie));
}

/*
 * Player Process entry. Read the play context from this process's
 * tc_UserData, run the graph synchronously, then signal the owner.
 *
 * We use CreateNewProc because BPTR processes integrate cleanly with
 * dos.library and let plugins call DOS routines from the player task.
 *
 * __SAVE_DS__ is mandatory: CreateNewProc starts the new Process with
 * an undefined A4, so the moment we touch any small-data symbol in
 * this library (a static, a string literal, the engine's globals) we
 * would dereference garbage. The compiler-emitted prologue restores
 * A4 from the baked-in small-data base before any code in the body
 * runs, which is the same trick the library's LVO trampolines use.
 */
static void __SAVE_DS__
FFMovieEntry(void)
{
    struct Process *me;
    struct FFMoviePlayContext *ctx;
    struct FastForwardBase *base;

    me = (struct Process *)FindTask(NULL);
    ctx = (struct FFMoviePlayContext *)me->pr_Task.tc_UserData;
    if (ctx == NULL) {
        return;
    }

    /*
     * This Process is registered as an alias of the owning client, so
     * FFLog* lines from here reach the application's shell (every line
     * is written and flushed whole, so a later crash loses nothing).
     */
    base = ctx->mc_Base;
    FF_TRACE((base, "movie", "player entered task=%lx movie=%lx graph=%lx"
        " clock=%lx", (ULONG)me, (ULONG)ctx->mc_Movie,
        (ULONG)(ctx->mc_Movie != NULL ? ctx->mc_Movie->fm_Graph : NULL),
        (ULONG)(ctx->mc_Movie != NULL ? ctx->mc_Movie->fm_Clock : NULL)));

    if (ctx->mc_Movie != NULL && ctx->mc_Movie->fm_Graph != NULL) {
        ctx->mc_Movie->fm_State = FFMS_PLAYING;
        /*
         * Capture the clock position at which playback actually started
         * so the inspector's FPS / bitrate maths have a meaningful
         * elapsed-time denominator. Done here (not in FFMoviePlay)
         * because FFMoviePlay only signals the player Process to wake
         * up; the real start-of-flow is right before FFGraphRun().
         */
        FFClockGetTime(ctx->mc_Base, ctx->mc_Movie->fm_Clock,
            &ctx->mc_Movie->fm_StatsStartTime);
        ctx->mc_Movie->fm_VideoFrames   = 0;
        ctx->mc_Movie->fm_DroppedFrames = 0;
        if (ctx->mc_Base != NULL && ctx->mc_Movie->fm_Clock != NULL) {
            FFClockStart(ctx->mc_Base, ctx->mc_Movie->fm_Clock);
        }
        FF_TRACE((base, "movie", "player clock started, running graph=%lx",
            (ULONG)ctx->mc_Movie->fm_Graph));
        FFGraphRun(ctx->mc_Base, ctx->mc_Movie->fm_Graph);
        /*
         * A user Stop / Pause also ends FFGraphRun: those callers set
         * the final state themselves after joining, and must not see
         * FINISHED or an EOS event for what was not end of stream.
         */
        if (ctx->mc_Movie->fm_UserStop == 0) {
            ctx->mc_Movie->fm_State = FFMS_FINISHED;
        }
        /*
         * Freeze the master clock at the EOS instant. FFClockGetTime
         * returns fc_BasePos + (now - fc_Private) while running; once
         * playback has stopped, allowing the timer base to keep ticking
         * makes the inspector Position field count forward past the
         * movie's total duration even though no audio / video is
         * advancing - the exact "kept on counting even when the video
         * entered the finished state" symptom captured in output.txt.
         * FFClockStop snapshots the current value into fc_BasePos and
         * clears fc_Running, so subsequent FFClockGetTime calls return
         * that same value instead of free-running off the real-time
         * timer. A subsequent FFMoviePlay (replay from FINISHED) will
         * FFClockSetTime(0) + FFClockStart via FFMovieRewindDemuxes /
         * FFMovieEntry and rearm the clock cleanly.
         */
        if (ctx->mc_Movie->fm_Clock != NULL) {
            FFClockStop(ctx->mc_Base, ctx->mc_Movie->fm_Clock);
        }
        if (ctx->mc_Movie->fm_UserStop == 0) {
            struct FFTime eos;
            FFClockGetTime(ctx->mc_Base, ctx->mc_Movie->fm_Clock, &eos);
            FFEventPost(ctx->mc_Movie, FFEV_EOS, &eos, NULL);
        }
        FFLogDebug(base, "movie", "player run ended eos=%ld",
            (LONG)(ctx->mc_Movie->fm_UserStop == 0));
    } else {
        FFLogError(base, "movie", "player has no graph movie=%lx",
            (ULONG)ctx->mc_Movie);
    }

    /*
     * Clear fm_PlayerProc BEFORE signalling the owner. FFMovieStop /
     * FFMoviePause / FFMovieClose spin-wait on fm_PlayerProc becoming
     * NULL as their join-the-player handshake (the previous build
     * returned without joining and let FFPipelineDestroy race the
     * still-running audio chain, which is exactly what locked the
     * shell up after the user hit Stop on a CDXL file - the log
     * showed audio.sink:Close arriving while the player Process was
     * mid-CMD_WRITE on AHI). Setting this NULL inside the player
     * Process is safe because aligned 32-bit stores are atomic on
     * 68000 and the owner only reads, never writes, the slot.
     */
    /* Last line from this Process: the alias goes next. */
    FF_TRACE((base, "movie", "player exiting"));
    FFClientRemoveAlias(base, FindTask(NULL));
    /*
     * Forbid() and never Permit(): once fm_PlayerProc is NULL or the
     * done signal is sent, the owner may close the movie, close the
     * library and let it expunge (freeing the base and this code).
     * Staying in Forbid until the Process is removed means the owner
     * cannot run again until this Process has left library code;
     * Exec drops the Forbid when the task is removed.
     */
    Forbid();
    if (ctx->mc_Movie != NULL) {
        ctx->mc_Movie->fm_PlayerProc = NULL;
    }
    if (ctx->mc_OwnerTask != NULL && ctx->mc_DoneSignal >= 0) {
        Signal(ctx->mc_OwnerTask, (1L << (ULONG)ctx->mc_DoneSignal));
    }

    FreeMem(ctx, sizeof(struct FFMoviePlayContext));
}

/*
 * Spin-wait for fm_PlayerProc to be cleared by FFMovieEntry. Used by
 * FFMovieStop / FFMoviePause / FFMovieClose to make sure the playback
 * Process has fully exited its work loop (and is therefore no longer
 * holding references into the graph's audio sink, AHI buffers, or
 * the cdxl demuxer) BEFORE the caller tears anything down. Without
 * this, the previous build let FFPipelineDestroy run while the
 * player Process was still mid-CMD_WRITE on audio.device and the
 * resulting use-after-free deadlocked the shell - exactly the
 * symptom reported when the user hit Stop on a CDXL file.
 *
 * Delay(1) is one VBlank (~20 ms PAL / 16 ms NTSC), small enough to
 * make a Stop click feel instant and large enough to share CPU with
 * the player draining its last AHI CMD_WRITE. A hard ceiling at
 * ~10 s prevents a runaway Process from hanging the host forever -
 * if we trip it something has gone wrong upstream and the
 * caller is better off skipping the join than hanging.
 */
static void
FFMovieJoinPlayer(struct FFMovie *movie)
{
    ULONG ticks;

    if (movie == NULL) {
        return;
    }
    ticks = 0;
    while (movie->fm_PlayerProc != NULL && ticks < 500UL) {
        Delay(1);
        ticks++;
    }
    if (movie->fm_PlayerProc != NULL) {
        /*
         * Last-resort: assume the Process is wedged and forget it.
         * Leaking a few hundred bytes is preferable to hanging the
         * host shell. This branch only fires on a genuine engine bug.
         */
        FFLogWarn(movie->fm_Base, "movie", "join player timed out"
            " movie=%lx proc=%lx ticks=%lu",
            (ULONG)movie, (ULONG)movie->fm_PlayerProc, ticks);
        movie->fm_PlayerProc = NULL;
    }
}

/*
 * Rewind the linear (audio) and parallel (video) demuxers to time 0
 * via their FFC_SEEK hook. Called from FFMoviePlay when the movie
 * restarts from FFMS_STOPPED / FFMS_FINISHED so the file's first
 * frame is what the user actually sees on replay. Without this, the
 * cdxl.demux's internal frame_pos stayed at frame_count after the
 * natural EOF and every replay attempt produced an instant
 * "vchain demux EOF iter=0" while the audio chain happily replayed
 * (audio.sink doesn't track demux position because it sits behind
 * the codec, so the user heard sound but saw nothing - the very
 * symptom in the original report).
 *
 * Audio path: when the demux exposes p_Seek we call it; otherwise
 * we still set the clock back to 0 so the audio sink's
 * elapsed-time stamp doesn't carry forward across replays. Video
 * path: same deal on pn_VideoDemux. Demuxers without a p_Seek hook
 * silently fall through and stay where they were (a future demux
 * is expected to add seek before claiming FFC_SEEK in p_Caps).
 */
static void
FFMovieRewindDemuxes(struct FastForwardBase *base, struct FFMovie *movie)
{
    struct FFPipeline *pipe;
    struct FFTime zero;

    if (base == NULL || movie == NULL || movie->fm_Graph == NULL) {
        return;
    }
    pipe = movie->fm_Graph->fg_LinearPipe;
    if (pipe == NULL) {
        return;
    }

    FFTIME_SET_ZERO(&zero);
    /*
     * Rewind the source too: push-fed demuxers (mpegaudio, mpeg) only
     * see what the source delivers, so without this a replay starts at
     * the source's EOF and ends immediately.
     */
    if (pipe->pn_Source.pn_Plugin != NULL &&
        pipe->pn_Source.pn_Plugin->p_Seek != NULL &&
        pipe->pn_Source.pn_Instance != NULL) {
        pipe->pn_Source.pn_Plugin->p_Seek(
            pipe->pn_Source.pn_Instance, &zero, FFSEEK_BYTE);
    }
    if (pipe->pn_Demux.pn_Plugin != NULL &&
        pipe->pn_Demux.pn_Plugin->p_Seek != NULL &&
        pipe->pn_Demux.pn_Instance != NULL) {
        pipe->pn_Demux.pn_Plugin->p_Seek(
            pipe->pn_Demux.pn_Instance, &zero, 0UL);
    }
    if (pipe->pn_VideoDemux.pn_Plugin != NULL &&
        pipe->pn_VideoDemux.pn_Plugin->p_Seek != NULL &&
        pipe->pn_VideoDemux.pn_Instance != NULL) {
        pipe->pn_VideoDemux.pn_Plugin->p_Seek(
            pipe->pn_VideoDemux.pn_Instance, &zero, 0UL);
    }

    /* Codecs still hold state from the old position (EOF, queues). */
    pipe->p_Discont = 1;
    FFSubtitleReset(pipe);

    if (movie->fm_Clock != NULL) {
        FFClockSetTime(base, movie->fm_Clock, &zero);
    }
    FFTIME_SET_ZERO(&movie->fm_Position);
    FFTIME_SET_ZERO(&movie->fm_StatsStartTime);
    movie->fm_VideoFrames    = 0;
    movie->fm_DroppedFrames  = 0;
}

LONG
FFMoviePlay(struct FastForwardBase *base, struct FFMovie *movie)
{
    struct FFMoviePlayContext *ctx;
    struct Process *p;
    struct TagItem ptags[6];
    BPTR parentOutput;

    if (base == NULL || movie == NULL) {
        return -1;
    }
    /*
     * One player Process per movie. PREROLL counts as running (the
     * Process exists but has not reported PLAYING yet): a Play request
     * arriving then, e.g. Play's tape deck sending GADGETUP right after
     * FFMovieSeek restarted the player, used to start a second Process
     * on the same graph. Both decoded into the same sink (the audio
     * played twice over, louder) and one was later abandoned by a
     * timed-out join and crashed on close.
     */
    if (movie->fm_State == FFMS_PLAYING ||
        movie->fm_State == FFMS_PREROLL ||
        movie->fm_PlayerProc != NULL) {
        return 0;
    }

    /*
     * If the previous run was torn down by user action (STOPPED) or
     * reached its own EOF (FINISHED), rewind every demuxer in the
     * graph and reset the clock so playback begins fresh. PAUSED is
     * deliberately left alone - the MVP pause-resume contract says
     * "resume from current position", and the demuxer's frame_pos
     * carries that position for free across the Stop/Run cycle.
     * OPENED falls through too: the demuxer is already at frame 0
     * from CdxlScanFile / mov.demux's stbl walk, so calling Seek
     * would just be wasted I/O.
     */
    if (movie->fm_State == FFMS_STOPPED ||
        movie->fm_State == FFMS_FINISHED) {
        FFMovieRewindDemuxes(base, movie);
    }

    ctx = (struct FFMoviePlayContext *)AllocMem(
        sizeof(struct FFMoviePlayContext), MEMF_CLEAR | MEMF_ANY);
    if (ctx == NULL) {
        return -1;
    }

    movie->fm_UserStop = 0;
    /* Arm the run before the player Process exists (see FFPipelineRun). */
    if (movie->fm_Graph != NULL && movie->fm_Graph->fg_LinearPipe != NULL) {
        movie->fm_Graph->fg_LinearPipe->p_Stop = 0;
    }
    ctx->mc_Movie = movie;
    ctx->mc_Base = base;
    ctx->mc_OwnerTask = movie->fm_OwnerTask;
    ctx->mc_DoneSignal = movie->fm_DoneSignal;

    /*
     * Inherit the caller's stdout as the player Process's Output().
     * (Diagnostics no longer depend on it - they go through ff_log.c to
     * the client's captured handle - but code run in the Process may
     * still use Output().) NP_CloseOutput must be
     * FALSE because Output() is owned by the parent task; closing it
     * here would yank the shell stdout out from under the caller when
     * the player Process exits.
     */
    parentOutput = Output();

    ptags[0].ti_Tag = NP_Entry;
    ptags[0].ti_Data = (ULONG)FFMovieEntry;
    ptags[1].ti_Tag = NP_Name;
    ptags[1].ti_Data = (ULONG)"FastForward Movie";
    ptags[2].ti_Tag = NP_StackSize;
    ptags[2].ti_Data = 16384UL;
    ptags[3].ti_Tag = NP_Output;
    ptags[3].ti_Data = (ULONG)parentOutput;
    ptags[4].ti_Tag = NP_CloseOutput;
    ptags[4].ti_Data = (ULONG)FALSE;
    ptags[5].ti_Tag = TAG_DONE;
    ptags[5].ti_Data = 0;

    /*
     * NP_ExitData is only forwarded to NP_ExitCode; it is not an entry
     * argument. dos.library has no NP_UserData tag, so mirror the
     * element-task bootstrap: hold scheduling with Forbid(), create the
     * Process, then store our context in tc_UserData before the child
     * can run. FFMovieEntry recovers it via FindTask(NULL).
     */
    Forbid();
    p = CreateNewProc(ptags);
    if (p != NULL) {
        p->pr_Task.tc_UserData = (APTR)ctx;
        /* Player Process logs / errors belong to the opening client. */
        FFClientAddAlias(base, &p->pr_Task, FFClientCurrent(base));
    }
    Permit();

    if (p != NULL) {
        FFLogDebug(base, "movie", "play movie=%lx proc=%lx",
            (ULONG)movie, (ULONG)p);
    } else {
        FFLogError(base, "movie", "play movie=%lx: CreateNewProc failed",
            (ULONG)movie);
    }

    if (p == NULL) {
        FreeMem(ctx, sizeof(struct FFMoviePlayContext));
        return -1;
    }

    ctx->mc_PlayerProc = p;
    movie->fm_PlayerProc = p;
    movie->fm_State = FFMS_PREROLL;
    return 0;
}

LONG
FFMoviePause(struct FastForwardBase *base, struct FFMovie *movie)
{
    if (base == NULL || movie == NULL) {
        return -1;
    }
    /*
     * Accept Pause on PREROLL too: the player Process may still be
     * spinning up its graph when the user clicks Pause and the
     * previous "only act on PLAYING" guard silently dropped those
     * requests, leaving fm_PlayerProc dangling and the next
     * FFMoviePlay racing two concurrent player Processes.
     */
    if (movie->fm_State != FFMS_PLAYING &&
        movie->fm_State != FFMS_PREROLL) {
        return 0;
    }
    /* MVP: stop the runner; resume = restart from current position */
    movie->fm_UserStop = 1;
    if (movie->fm_Graph != NULL) {
        FFGraphStop(base, movie->fm_Graph);
    }
    /*
     * Stop the clock AFTER the graph so the video chain's
     * FFClockWait can see the rising p_Stop edge and abandon its
     * deadline mid-sleep rather than waiting for the (now frozen)
     * clock to tick forward. Same ordering matters in FFMovieStop
     * below.
     */
    if (movie->fm_Clock != NULL) {
        FFClockStop(base, movie->fm_Clock);
    }
    /*
     * Synchronously wait for the player Process to drain. Without
     * this the caller could turn around and call FFMoviePlay again
     * before the previous Process exits AHI's CMD_WRITE WaitIO -
     * which produced the "choppy audio + replay locks up" symptom
     * because two Processes ended up driving the same audio.device
     * unit and AHI's IORequest pool.
     */
    FFMovieJoinPlayer(movie);
    movie->fm_State = FFMS_PAUSED;
    return 0;
}

LONG
FFMovieStop(struct FastForwardBase *base, struct FFMovie *movie)
{
    if (base == NULL || movie == NULL) {
        return -1;
    }
    if (movie->fm_State == FFMS_STOPPED ||
        movie->fm_State == FFMS_FINISHED) {
        return 0;
    }
    movie->fm_UserStop = 1;
    if (movie->fm_Graph != NULL) {
        FFGraphStop(base, movie->fm_Graph);
    }
    if (movie->fm_Clock != NULL) {
        FFClockStop(base, movie->fm_Clock);
    }
    /*
     * Block until the playback Process has fully exited its work
     * loop. The previous build set fm_PlayerProc = NULL eagerly
     * here, then returned - leaving the still-running Process to
     * race FFMovieClose -> FFPipelineDestroy on AHI shutdown, which
     * locked the shell up after the very first Stop click. See
     * FFMovieJoinPlayer above for the rationale.
     */
    FFMovieJoinPlayer(movie);
    movie->fm_State = FFMS_STOPPED;
    return 0;
}

LONG
FFMovieCancel(struct FastForwardBase *base, struct FFMovie *movie)
{
    if (base == NULL || movie == NULL) {
        return -1;
    }

    FFMovieStop(base, movie);

    if (movie->fm_PlayerProc != NULL) {
        Signal((struct Task *)movie->fm_PlayerProc, SIGBREAKF_CTRL_C);
        movie->fm_PlayerProc = NULL;
    }

    FFEventPost(movie, FFEV_ERROR, NULL, NULL);
    FFSetLastError(base, FFERR_CANCELLED, "ff_movie", "FFMovieCancel", NULL);
    movie->fm_State = FFMS_STOPPED;
    return 0;
}

LONG
FFMovieSeek(struct FastForwardBase *base, struct FFMovie *movie,
    const struct FFTime *time, ULONG flags)
{
    LONG rc;
    UBYTE wasRunning;
    struct FFPipeline *pipe;
    struct FFTime target;
    struct FFTime bytePos;
    struct TagItem qtags[2];
    ULONG pos;

    if (base == NULL || movie == NULL || time == NULL) {
        return -1;
    }
    pipe = NULL;
    if (movie->fm_Graph != NULL) {
        pipe = movie->fm_Graph->fg_LinearPipe;
    }
    if (pipe == NULL || pipe->pn_Demux.pn_Plugin == NULL ||
        pipe->pn_Demux.pn_Instance == NULL ||
        pipe->pn_Demux.pn_Plugin->p_Seek == NULL) {
        return -1;
    }
    FFTIME_COPY(&target, time);
    if (FFTIME_IS_NONE(&target) || target.ft_Hi < 0) {
        FFTIME_SET_ZERO(&target);
    }

    /*
     * Seek with the player stopped: the demuxer, codecs and queues are
     * only touched by the player Process, so park it first (Pause joins
     * it) and restart it afterwards. Paused / opened movies stay put.
     */
    wasRunning = (UBYTE)(movie->fm_State == FFMS_PLAYING ||
        movie->fm_State == FFMS_PREROLL);
    if (wasRunning) {
        FFMoviePause(base, movie);
    }

    rc = pipe->pn_Demux.pn_Plugin->p_Seek(pipe->pn_Demux.pn_Instance,
        &target, (flags & ~(FFCF_FLUSH | FFSEEK_BYTE)) | FFSEEK_KEYFRAME);
    if (rc == FFSEEK_RC_SOURCE) {
        /* Push-fed demuxer: move the source to where it asks. */
        pos = 0;
        qtags[0].ti_Tag = FFT_SeekBytePos;
        qtags[0].ti_Data = (ULONG)&pos;
        qtags[1].ti_Tag = TAG_DONE;
        qtags[1].ti_Data = 0;
        if (pipe->pn_Demux.pn_Plugin->p_QueryFormat == NULL ||
            pipe->pn_Demux.pn_Plugin->p_QueryFormat(
                pipe->pn_Demux.pn_Instance, qtags) < 0 ||
            pipe->pn_Source.pn_Plugin == NULL ||
            pipe->pn_Source.pn_Plugin->p_Seek == NULL) {
            rc = -1;
        } else {
            bytePos.ft_Hi = 0;
            bytePos.ft_Lo = pos;
            rc = pipe->pn_Source.pn_Plugin->p_Seek(
                pipe->pn_Source.pn_Instance, &bytePos, FFSEEK_BYTE);
        }
    }
    FFLogDebug(base, "movie", "seek to=%lums rc=%ld running=%lu",
        FFTIME_USEC_SAT(&target) / 1000UL, rc, (ULONG)wasRunning);

    if (rc >= 0) {
        /* Codecs and the video queue drop their state on restart. */
        pipe->p_Discont = 1;
        /* Player is parked: stream cues re-arrive from the new spot. */
        FFSubtitleReset(pipe);
        if (movie->fm_Clock != NULL) {
            FFClockSetTime(base, movie->fm_Clock, &target);
        }
        FFTIME_COPY(&movie->fm_Position, &target);
        FFTIME_COPY(&movie->fm_StatsStartTime, &target);
        movie->fm_VideoFrames    = 0;
        movie->fm_DroppedFrames  = 0;
        /*
         * A stopped / finished movie would rewind to 0 on the next
         * Play; mark it paused so Play resumes from the new position.
         */
        if (movie->fm_State == FFMS_STOPPED ||
            movie->fm_State == FFMS_FINISHED) {
            movie->fm_State = FFMS_PAUSED;
        }
    }
    if (wasRunning) {
        FFMoviePlay(base, movie);
    }
    return (rc >= 0) ? 0 : -1;
}

VOID
FFMovieGetPosition(struct FastForwardBase *base, struct FFMovie *movie,
    struct FFTime *out)
{
    if (out == NULL) {
        return;
    }
    if (base == NULL || movie == NULL || movie->fm_Clock == NULL) {
        FFTIME_SET_ZERO(out);
        return;
    }
    FFClockGetTime(base, movie->fm_Clock, out);
}

VOID
FFMovieGetDuration(struct FastForwardBase *base, struct FFMovie *movie,
    struct FFTime *out)
{
    (void)base;

    if (out == NULL) {
        return;
    }
    if (movie == NULL) {
        FFTIME_SET_NONE(out);
        return;
    }
    FFTIME_COPY(out, &movie->fm_Duration);
}

/*
 * Milliseconds of playback since the statistics window opened (first
 * PLAY or last seek), read from the live clock. Saturates at ~49 days.
 */
static ULONG
FFMovieStatsElapsedMs(struct FastForwardBase *base, struct FFMovie *movie)
{
    struct FFTime now;
    struct FFTime d;

    FFMovieGetPosition(base, movie, &now);
    if (FFTIME_IS_NONE(&movie->fm_StatsStartTime) ||
        FFTIME_CMP(&now, &movie->fm_StatsStartTime) <= 0) {
        return 0;
    }
    FFTIME_SUB(&d, &now, &movie->fm_StatsStartTime);
    FFTimeMulDiv(&d, &d, 1UL, FF_USEC_PER_MSEC);
    return FFTIME_USEC_SAT(&d);
}

/* count * scale / ms, saturating, for rates over the stats window. */
static ULONG
FFMovieRate(ULONG count, ULONG scale, ULONG ms)
{
    struct FFTime t;

    if (ms == 0 || count == 0) {
        return 0;
    }
    FFTIME_SET_USEC(&t, count);
    FFTimeMulDiv(&t, &t, scale, ms);
    return FFTIME_USEC_SAT(&t);
}

ULONG
FFMovieGetState(struct FastForwardBase *base, struct FFMovie *movie)
{
    (void)base;

    if (movie == NULL) {
        return FFMS_ERROR;
    }
    return movie->fm_State;
}

ULONG
FFMovieGetSignalMask(struct FastForwardBase *base, struct FFMovie *movie)
{
    (void)base;

    if (movie == NULL) {
        return 0;
    }
    return movie->fm_SignalMask;
}

LONG
FFMoviePollEvent(struct FastForwardBase *base, struct FFMovie *movie,
    struct FFEvent *out)
{
    (void)base;
    return FFEventPoll(movie, out);
}

LONG
FFMovieGetAttrs(struct FastForwardBase *base, struct FFMovie *movie,
    struct TagItem *tags)
{
    struct TagItem *iter;
    struct TagItem *t;
    ULONG *p;

    if (base == NULL || movie == NULL || tags == NULL) {
        return -1;
    }

    iter = tags;
    while ((t = NextTagItem(&iter)) != NULL) {
        p = (ULONG *)t->ti_Data;
        if (p == NULL) {
            continue;
        }
        switch (t->ti_Tag) {
        case FFMT_State:
            *p = movie->fm_State;
            break;
        case FFMT_Position:
            FFMovieGetPosition(base, movie, (struct FFTime *)p);
            break;
        case FFMT_Duration:
            FFTIME_COPY((struct FFTime *)p, &movie->fm_Duration);
            break;
        case FFMT_TrackCount:
            *p = movie->fm_TrackCount;
            break;
        case FFMT_Title:
            *p = (ULONG)movie->fm_Title;
            break;
        case FFMT_Mime:
            *p = (ULONG)movie->fm_Mime;
            break;
        case FFMT_Path:
            *p = (ULONG)movie->fm_Path;
            break;
        case FFMT_Clock:
            *p = (ULONG)movie->fm_Clock;
            break;
        case FFMT_URL:
            *p = (ULONG)movie->fm_URL;
            break;
        case FFMT_Seekable:
            *p = movie->fm_Seekable;
            break;
        case FFMT_HasAudio:
            *p = movie->fm_HasAudio;
            break;
        case FFMT_HasVideo:
            *p = movie->fm_HasVideo;
            break;
        case FFMT_HasSubtitle:
            *p = movie->fm_HasSubtitle;
            break;
        case FFMT_SubtitleText:
            *p = 0;
            if (movie->fm_Graph != NULL &&
                movie->fm_Graph->fg_LinearPipe != NULL) {
                struct FFTime now;

                FFMovieGetPosition(base, movie, &now);
                if (FFSubtitleLookup(movie->fm_Graph->fg_LinearPipe,
                        FFTIME_USEC_SAT(&now) / 1000UL,
                        movie->fm_SubText, FF_SUB_TEXT) != 0) {
                    *p = (ULONG)movie->fm_SubText;
                }
            }
            break;
        case FFMT_Width:
            *p = movie->fm_Width;
            break;
        case FFMT_Height:
            *p = movie->fm_Height;
            break;
        case FFMT_SampleRate:
            *p = movie->fm_SampleRate;
            break;
        case FFMT_Channels:
            *p = movie->fm_Channels;
            break;
        case FFMT_PlayRate:
            *(LONG *)t->ti_Data = movie->fm_PlayRate;
            break;
        case FFMT_LoopMode:
            *p = movie->fm_LoopMode;
            break;
        case FFMT_LoopStart:
            FFTIME_COPY((struct FFTime *)p, &movie->fm_LoopStart);
            break;
        case FFMT_LoopEnd:
            FFTIME_COPY((struct FFTime *)p, &movie->fm_LoopEnd);
            break;
        case FFMETA_String: {
            ULONG key;
            STRPTR s;
            key = GetTagData(FFMETA_Key, FFMETA_Title, tags);
            s = FFMetaGetString(&movie->fm_Metadata, key);
            *(STRPTR *)t->ti_Data = s;
            break;
        }
        case FFMETA_Long: {
            ULONG key;
            key = GetTagData(FFMETA_Key, FFMETA_BitRate, tags);
            *p = FFMetaGetLong(&movie->fm_Metadata, key, 0);
            break;
        }
        /*
         * Inspector / "stats for nerds" read-only attrs. The pipeline
         * slots are resolved via fm_Graph->fg_LinearPipe so they Just
         * Work for graphs built by the legacy FFRunAudioChain path AND
         * for graphs built via NewFFElementA in the future; whichever
         * path wired up the linear pipe wins. Slots not yet populated
         * (eg. video sink on an audio-only file) report NULL.
         *
         * The video FPS / bitrate derive from the codec / sink BytesOut
         * counters divided by the elapsed clock since the first PLAY -
         * see FFMovieGetStatsWindow() below. We deliberately avoid a
         * background "stats task" - the work happens on demand inside
         * the GetAttr call so the engine stays asleep when no inspector
         * window is open.
         */
        case FFMT_PipelineSource:
            *p = (ULONG)(movie->fm_Graph != NULL &&
                         movie->fm_Graph->fg_LinearPipe != NULL ?
                         movie->fm_Graph->fg_LinearPipe->pn_Source.pn_Element :
                         NULL);
            break;
        case FFMT_PipelineDemux:
            *p = (ULONG)(movie->fm_Graph != NULL &&
                         movie->fm_Graph->fg_LinearPipe != NULL ?
                         movie->fm_Graph->fg_LinearPipe->pn_Demux.pn_Element :
                         NULL);
            break;
        case FFMT_PipelineCodec:
            *p = (ULONG)(movie->fm_Graph != NULL &&
                         movie->fm_Graph->fg_LinearPipe != NULL ?
                         movie->fm_Graph->fg_LinearPipe->pn_Codec.pn_Element :
                         NULL);
            break;
        case FFMT_PipelineAudioSink:
            /*
             * Today the linear pipeline carries audio; once a video sink
             * branch exists we will resolve it via fm_Graph->fg_VideoSink
             * directly. Movies always expose fm_AudioSink so prefer that.
             */
            *p = (ULONG)movie->fm_AudioSink;
            if (*p == 0 && movie->fm_Graph != NULL &&
                movie->fm_Graph->fg_LinearPipe != NULL) {
                *p = (ULONG)movie->fm_Graph->fg_LinearPipe->pn_Sink.pn_Element;
            }
            break;
        case FFMT_PipelineVideoSink:
            *p = (ULONG)movie->fm_VideoSink;
            if (*p == 0 && movie->fm_Graph != NULL) {
                *p = (ULONG)movie->fm_Graph->fg_VideoSink;
            }
            break;
        case FFMT_VideoFps: {
            /*
             * Average FPS since the first PLAY (or last seek), returned
             * as signed Q16.16. Elapsed time comes from the live clock;
             * the 96-bit MulDiv keeps full precision with no overflow.
             */
            /* frames * 1000 ms * 65536 / elapsed ms -> Q16.16 fps */
            *(LONG *)t->ti_Data = (LONG)FFMovieRate(movie->fm_VideoFrames,
                1000UL * 65536UL, FFMovieStatsElapsedMs(base, movie));
            break;
        }
        case FFMT_VideoBitrate: {
            /*
             * Live video bitrate: codec BytesOut * 8 / elapsed-seconds.
             * Falls back to the demux BytesOut, then to the container's
             * declared FFMETA_BitRate, so the inspector still shows
             * something sensible before the codec has produced output.
             */
            ULONG bytes;
            ULONG bps;
            struct FFElement *e;
            bytes = 0;
            e = (movie->fm_Graph != NULL &&
                 movie->fm_Graph->fg_LinearPipe != NULL) ?
                movie->fm_Graph->fg_LinearPipe->pn_Codec.pn_Element : NULL;
            if (e != NULL) {
                bytes = e->fe_BytesOut;
            }
            /* bytes * 8 bits * 1000 ms / elapsed ms */
            bps = FFMovieRate(bytes, 8000UL, FFMovieStatsElapsedMs(base, movie));
            if (bps == 0) {
                /* No live data yet - fall back to declared bitrate. */
                bps = (ULONG)FFMetaGetLong(&movie->fm_Metadata,
                    FFMETA_BitRate, 0);
            }
            *p = bps;
            break;
        }
        case FFMT_AudioBitrate: {
            /*
             * Live audio bitrate, derived from the audio sink's BytesIn
             * (which is what actually flowed into the soundcard). Same
             * fallback chain as video bitrate; on Paula 8-bit audio this
             * typically reports ~352kbps for a 22050Hz stereo file.
             */
            ULONG bytes;
            ULONG bps;
            struct FFElement *sink;
            sink = movie->fm_AudioSink;
            if (sink == NULL && movie->fm_Graph != NULL &&
                movie->fm_Graph->fg_LinearPipe != NULL) {
                sink = movie->fm_Graph->fg_LinearPipe->pn_Sink.pn_Element;
            }
            bytes = (sink != NULL) ? sink->fe_BytesIn : 0;
            /* bytes * 8 bits * 1000 ms / elapsed ms */
            bps = FFMovieRate(bytes, 8000UL, FFMovieStatsElapsedMs(base, movie));
            if (bps == 0) {
                bps = (ULONG)FFMetaGetLong(&movie->fm_Metadata,
                    FFMETA_BitRate, 0);
            }
            *p = bps;
            break;
        }
        case FFMT_VideoFrames:
            *p = movie->fm_VideoFrames;
            break;
        case FFMT_DroppedFrames:
            *p = movie->fm_DroppedFrames;
            break;
        case FFMT_ClockKind:
            if (movie->fm_Clock != NULL) {
                *p = movie->fm_Clock->fc_Kind;
            } else {
                *p = 0;
            }
            break;
        case FFMT_AVDrift: {
            LONG drift;
            struct FFTime audio_t;
            struct FFTime video_t;
            struct FFTime d;
            struct FFElement *vsink;

            FFTIME_SET_ZERO(&audio_t);
            FFTIME_SET_ZERO(&video_t);
            if (movie->fm_Clock != NULL) {
                FFClockGetTime(base, movie->fm_Clock, &audio_t);
            }
            vsink = NULL;
            if (movie->fm_Graph != NULL) {
                vsink = movie->fm_Graph->fg_VideoSink;
            }
            if (vsink != NULL && !FFTIME_IS_NONE(&vsink->fe_LastTimestamp)) {
                FFTIME_COPY(&video_t, &vsink->fe_LastTimestamp);
            }
            /* Signed microseconds, clamped to +/- ~35 minutes. */
            FFTIME_SUB(&d, &audio_t, &video_t);
            if (d.ft_Hi > 0 || (d.ft_Hi == 0 && d.ft_Lo > 0x7FFFFFFFUL)) {
                drift = 0x7FFFFFFFL;
            } else if (d.ft_Hi < -1 ||
                       (d.ft_Hi == -1 && d.ft_Lo < 0x80000000UL)) {
                drift = -0x7FFFFFFFL;
            } else {
                drift = (LONG)d.ft_Lo;
            }
            *(LONG *)t->ti_Data = drift;
            break;
        }
        default:
            break;
        }
    }
    return 0;
}

LONG
FFMovieSetAttrs(struct FastForwardBase *base, struct FFMovie *movie,
    struct TagItem *tags)
{
    struct TagItem *iter;
    struct TagItem *t;
    struct Node *n;
    struct FFPipeline *pipe;
    ULONG retarget;
    ULONG newTarget;

    if (base == NULL || movie == NULL || tags == NULL) {
        return -1;
    }

    pipe = NULL;
    retarget = 0;
    newTarget = 0;
    if (movie->fm_Graph != NULL) {
        pipe = movie->fm_Graph->fg_LinearPipe;
    }

    iter = tags;
    while ((t = NextTagItem(&iter)) != NULL) {
        switch (t->ti_Tag) {
        case FFMT_Volume:
            for (n = movie->fm_Tracks.lh_Head;
                n != NULL && n->ln_Succ != NULL; n = n->ln_Succ) {
                ((struct FFTrack *)n)->ft_Volume = t->ti_Data;
            }
            movie->fm_Volume = t->ti_Data;
            /*
             * Live volume / mute: the sink only read FFT_Volume at
             * Configure, so changes during playback were lost. Re-send
             * it; sinks store a ULONG and use it on the next buffer.
             */
            if (pipe != NULL) {
                struct TagItem vt[2];

                pipe->p_Volume = t->ti_Data;
                if (pipe->pn_Sink.pn_Instance != NULL &&
                    pipe->pn_Sink.pn_Plugin != NULL &&
                    pipe->pn_Sink.pn_Plugin->p_Configure != NULL) {
                    vt[0].ti_Tag = FFT_Volume;
                    vt[0].ti_Data = t->ti_Data;
                    vt[1].ti_Tag = TAG_DONE;
                    vt[1].ti_Data = 0;
                    pipe->pn_Sink.pn_Plugin->p_Configure(
                        pipe->pn_Sink.pn_Instance, vt);
                }
            }
            break;
        case FFMT_PlayRate:
            /*
             * The tape-deck rate. Plugins that honour FFMT_PlayRate
             * read it back via SetFFElementAttrsA / their Configure
             * hook; ones that ignore it stay at 1x and the engine
             * posts FFEV_QOS so the application can adjust UI.
             *
             * 0 means "stop the transport"; map it to a real Pause
             * so the FFClock and producer tasks settle correctly
             * instead of spinning at zero rate.
             */
            movie->fm_PlayRate = (LONG)t->ti_Data;
            if (movie->fm_PlayRate == 0) {
                FFMoviePause(base, movie);
            } else if (movie->fm_State == FFMS_PAUSED &&
                       movie->fm_PlayRate != 0) {
                FFMoviePlay(base, movie);
            }
            break;
        case FFMT_LoopMode:
            movie->fm_LoopMode = t->ti_Data;
            break;
        case FFMT_LoopStart:
            if (t->ti_Data != 0) {
                FFTIME_COPY(&movie->fm_LoopStart,
                    (const struct FFTime *)t->ti_Data);
            }
            break;
        case FFMT_LoopEnd:
            if (t->ti_Data != 0) {
                FFTIME_COPY(&movie->fm_LoopEnd,
                    (const struct FFTime *)t->ti_Data);
            }
            break;
        case FFMT_Window:
            if (pipe != NULL) {
                pipe->p_Window = (APTR)t->ti_Data;
                newTarget = 1;
            }
            break;
        case FFMT_RastPort:
            if (pipe != NULL) {
                pipe->p_RastPort = (APTR)t->ti_Data;
                newTarget = 1;
            }
            break;
        case FFMT_BitMap:
            if (pipe != NULL) {
                pipe->p_BitMap = (APTR)t->ti_Data;
                newTarget = 1;
            }
            break;
        case FFMT_DestX:
            if (pipe != NULL) {
                pipe->p_DestX = (LONG)t->ti_Data;
                pipe->p_DestFlags |= FFDESTF_X;
                retarget = 1;
            }
            break;
        case FFMT_DestY:
            if (pipe != NULL) {
                pipe->p_DestY = (LONG)t->ti_Data;
                pipe->p_DestFlags |= FFDESTF_Y;
                retarget = 1;
            }
            break;
        case FFMT_DestWidth:
            if (pipe != NULL) {
                pipe->p_DestWidth = t->ti_Data;
                pipe->p_DestFlags |= FFDESTF_WIDTH;
                retarget = 1;
            }
            break;
        case FFMT_DestHeight:
            if (pipe != NULL) {
                pipe->p_DestHeight = t->ti_Data;
                pipe->p_DestFlags |= FFDESTF_HEIGHT;
                retarget = 1;
            }
            break;
        default:
            break;
        }
    }
    if (newTarget) {
        /* Detach / reattach; carries the Dest* box too. */
        FFMovieApplyTarget(base, pipe);
        return 0;
    }
    if (retarget && pipe != NULL) {
        FFLogDebug(base, "movie", "retarget dest=%ld,%ld %lux%lu vsink=%lx",
            (ULONG)pipe->p_DestX, (ULONG)pipe->p_DestY,
            pipe->p_DestWidth, pipe->p_DestHeight,
            (ULONG)pipe->pn_VideoSink.pn_Instance);
    }
    if (retarget && pipe != NULL &&
        pipe->pn_VideoSink.pn_Plugin != NULL &&
        pipe->pn_VideoSink.pn_Plugin->p_Configure != NULL &&
        pipe->pn_VideoSink.pn_Instance != NULL) {
        struct TagItem ctags[5];

        /*
         * Send only FFMT_Dest* for ordinary viewport moves/resizes.
         * planar.sink treats this as a cheap coordinate update and does
         * not rebuild its C2P/off-screen resources.
         */
        ctags[0].ti_Tag = FFMT_DestX;
        ctags[0].ti_Data = (ULONG)pipe->p_DestX;
        ctags[1].ti_Tag = FFMT_DestY;
        ctags[1].ti_Data = (ULONG)pipe->p_DestY;
        ctags[2].ti_Tag = FFMT_DestWidth;
        ctags[2].ti_Data = pipe->p_DestWidth;
        ctags[3].ti_Tag = FFMT_DestHeight;
        ctags[3].ti_Data = pipe->p_DestHeight;
        ctags[4].ti_Tag = TAG_DONE;
        ctags[4].ti_Data = 0;
        pipe->pn_VideoSink.pn_Plugin->p_Configure(
            pipe->pn_VideoSink.pn_Instance, ctags);
    }
    if (retarget && pipe != NULL &&
        pipe->pn_Visual.pn_Plugin != NULL &&
        pipe->pn_Visual.pn_Plugin->p_Configure != NULL &&
        pipe->pn_Visual.pn_Instance != NULL) {
        struct TagItem vtags[6];
        ULONG vn;

        /*
         * Box only: the visual re-lays itself out in its own Process.
         * The cover art goes with every Configure (see FFMT_Picture).
         */
        vtags[0].ti_Tag = FFMT_DestX;
        vtags[0].ti_Data = (ULONG)pipe->p_DestX;
        vtags[1].ti_Tag = FFMT_DestY;
        vtags[1].ti_Data = (ULONG)pipe->p_DestY;
        vtags[2].ti_Tag = FFMT_DestWidth;
        vtags[2].ti_Data = pipe->p_DestWidth;
        vtags[3].ti_Tag = FFMT_DestHeight;
        vtags[3].ti_Data = pipe->p_DestHeight;
        vn = 4;
        if (pipe->p_Picture.fp_Data != NULL) {
            vtags[vn].ti_Tag = FFMT_Picture;
            vtags[vn++].ti_Data = (ULONG)&pipe->p_Picture;
        }
        vtags[vn].ti_Tag = TAG_DONE;
        vtags[vn].ti_Data = 0;
        pipe->pn_Visual.pn_Plugin->p_Configure(
            pipe->pn_Visual.pn_Instance, vtags);
    }
    return 0;
}

/*
 * Move a running movie's video sink and visual to pipe->p_Window /
 * p_RastPort / p_BitMap, or detach them when all three are NULL (see
 * FFMT_Window in <libraries/fastforward.h>). Host task only.
 *
 * Both are Configured under p_TargetLock, which the video chain and
 * the visual Process hold around every Push, so when this returns
 * nothing is drawing into the old target and nothing will. While
 * detached (or when a plugin will not take the new target) the
 * FFPD_* bits make the chains drop frames instead of drawing them.
 * The caller must hold no layer or Intuition lock: a Push in progress
 * may be waiting for the window's layer.
 */
static void
FFMovieApplyTarget(struct FastForwardBase *base, struct FFPipeline *pipe)
{
    struct TagItem t[11];
    ULONG n;
    UBYTE detach;
    UBYTE off;
    LONG vrc;
    LONG src;

    if (pipe == NULL) {
        return;
    }
    detach = (UBYTE)(pipe->p_Window == NULL && pipe->p_RastPort == NULL &&
        pipe->p_BitMap == NULL);
    n = 0;
    t[n].ti_Tag = FFMT_Window;
    t[n++].ti_Data = (ULONG)pipe->p_Window;
    t[n].ti_Tag = FFMT_RastPort;
    t[n++].ti_Data = (ULONG)pipe->p_RastPort;
    t[n].ti_Tag = FFMT_BitMap;
    t[n++].ti_Data = (ULONG)pipe->p_BitMap;
    if (detach) {
        t[n].ti_Tag = FFT_Detach;
        t[n++].ti_Data = TRUE;
    } else {
        t[n].ti_Tag = FFMT_VisualHeight;
        t[n++].ti_Data = pipe->p_VisualHeight;
        if ((pipe->p_DestFlags & FFDESTF_X) != 0) {
            t[n].ti_Tag = FFMT_DestX;
            t[n++].ti_Data = (ULONG)pipe->p_DestX;
        }
        if ((pipe->p_DestFlags & FFDESTF_Y) != 0) {
            t[n].ti_Tag = FFMT_DestY;
            t[n++].ti_Data = (ULONG)pipe->p_DestY;
        }
        if ((pipe->p_DestFlags & FFDESTF_WIDTH) != 0) {
            t[n].ti_Tag = FFMT_DestWidth;
            t[n++].ti_Data = pipe->p_DestWidth;
        }
        if ((pipe->p_DestFlags & FFDESTF_HEIGHT) != 0) {
            t[n].ti_Tag = FFMT_DestHeight;
            t[n++].ti_Data = pipe->p_DestHeight;
        }
    }
    /* The visual always gets the cover art back (FFMT_Picture). */
    if (pipe->p_Picture.fp_Data != NULL) {
        t[n].ti_Tag = FFMT_Picture;
        t[n++].ti_Data = (ULONG)&pipe->p_Picture;
    }
    t[n].ti_Tag = TAG_DONE;
    t[n].ti_Data = 0;

    vrc = 0;
    src = 0;
    ObtainSemaphore(&pipe->p_TargetLock);
    /* Nothing draws while the plugins change targets. */
    off = (UBYTE)(FFPD_VIDEO | FFPD_VISUAL);
    pipe->p_Detached = off;
    if (pipe->pn_VideoSink.pn_Instance != NULL &&
        pipe->pn_VideoSink.pn_Plugin != NULL &&
        pipe->pn_VideoSink.pn_Plugin->p_Configure != NULL) {
        vrc = pipe->pn_VideoSink.pn_Plugin->p_Configure(
            pipe->pn_VideoSink.pn_Instance, t);
        if (!detach && vrc == 0) {
            off &= (UBYTE)~FFPD_VIDEO;
        }
    }
    if (pipe->pn_Visual.pn_Instance != NULL &&
        pipe->pn_Visual.pn_Plugin != NULL &&
        pipe->pn_Visual.pn_Plugin->p_Configure != NULL) {
        src = pipe->pn_Visual.pn_Plugin->p_Configure(
            pipe->pn_Visual.pn_Instance, t);
        if (!detach && src >= 0) {
            off &= (UBYTE)~FFPD_VISUAL;
        }
    }
    pipe->p_Detached = off;
    ReleaseSemaphore(&pipe->p_TargetLock);

    FFLogDebug(base, "movie", "%s win=%lx rp=%lx vsink=%lx rc=%ld"
        " visual=%lx rc=%ld off=%lx",
        (ULONG)(detach ? "detach" : "attach"),
        (ULONG)pipe->p_Window, (ULONG)pipe->p_RastPort,
        (ULONG)pipe->pn_VideoSink.pn_Instance, vrc,
        (ULONG)pipe->pn_Visual.pn_Instance, src, (ULONG)off);
}

ULONG
FFMovieGetTrackCount(struct FastForwardBase *base, struct FFMovie *movie)
{
    (void)base;
    if (movie == NULL) {
        return 0;
    }
    return movie->fm_TrackCount;
}

struct FFTrack *
FFMovieGetTrack(struct FastForwardBase *base, struct FFMovie *movie,
    ULONG index)
{
    struct Node *n;

    (void)base;

    if (movie == NULL) {
        return NULL;
    }

    n = movie->fm_Tracks.lh_Head;
    while (n->ln_Succ != NULL) {
        if (((struct FFTrack *)n)->ft_Index == index) {
            return (struct FFTrack *)n;
        }
        n = n->ln_Succ;
    }
    return NULL;
}

LONG
FFTrackGetAttrs(struct FastForwardBase *base, struct FFTrack *track,
    struct TagItem *tags)
{
    struct TagItem *iter;
    struct TagItem *t;
    ULONG *p;

    (void)base;

    if (track == NULL || tags == NULL) {
        return -1;
    }

    iter = tags;
    while ((t = NextTagItem(&iter)) != NULL) {
        p = (ULONG *)t->ti_Data;
        if (p == NULL) {
            continue;
        }
        switch (t->ti_Tag) {
        case FFTA_Index:
            *p = track->ft_Index;
            break;
        case FFTA_Kind:
            *p = track->ft_Kind;
            break;
        case FFTA_Description:
            *p = (ULONG)track->ft_Description;
            break;
        case FFTA_Enabled:
            *p = track->ft_Enabled;
            break;
        case FFTA_Volume:
            *p = track->ft_Volume;
            break;
        case FFTA_Mute:
            *p = track->ft_Mute;
            break;
        case FFTA_AudioFormat:
            *p = (ULONG)&track->ft_Audio;
            break;
        case FFTA_VideoFormat:
            *p = (ULONG)&track->ft_Video;
            break;
        case FFTA_Sink:
            *p = (ULONG)track->ft_Sink;
            break;
        case FFTA_Source:
            *p = (ULONG)track->ft_Source;
            break;
        case FFTA_Duration:
            FFTIME_COPY((struct FFTime *)p, &track->ft_Duration);
            break;
        default:
            break;
        }
    }
    return 0;
}

/*
 * Push a track's enabled state to the running pipeline. Audio off plays
 * silence (the audio sink is the master clock); video off skips decode.
 */
static void
FFTrackApplyEnabled(struct FFTrack *track)
{
    struct FFPipeline *pipe;

    if (track->ft_Movie == NULL || track->ft_Movie->fm_Graph == NULL) {
        return;
    }
    pipe = track->ft_Movie->fm_Graph->fg_LinearPipe;
    if (pipe == NULL) {
        return;
    }
    if (track->ft_Kind == FFTK_AUDIO) {
        pipe->p_AudioOff = (UBYTE)(track->ft_Enabled == 0);
    } else if (track->ft_Kind == FFTK_VIDEO) {
        pipe->p_VideoOff = (UBYTE)(track->ft_Enabled == 0);
    }
}

LONG
FFTrackSetAttrs(struct FastForwardBase *base, struct FFTrack *track,
    struct TagItem *tags)
{
    struct TagItem *iter;
    struct TagItem *t;

    (void)base;

    if (track == NULL || tags == NULL) {
        return -1;
    }

    iter = tags;
    while ((t = NextTagItem(&iter)) != NULL) {
        switch (t->ti_Tag) {
        case FFTA_Enabled:
            track->ft_Enabled = (UBYTE)(t->ti_Data != 0);
            FFTrackApplyEnabled(track);
            break;
        case FFTA_Mute:
            track->ft_Mute = (UBYTE)t->ti_Data;
            break;
        case FFTA_Volume:
            track->ft_Volume = (ULONG)t->ti_Data;
            break;
        case FFTA_Sink:
            track->ft_Sink = (struct FFElement *)t->ti_Data;
            break;
        default:
            break;
        }
    }
    return 0;
}
