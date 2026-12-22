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
 * ff_pipeline.c - build and run linear audio pipelines (MVP)
 */

#include <exec/types.h>
#include <exec/memory.h>
#include <exec/io.h>
#include <exec/ports.h>
#include <proto/exec.h>
#include <proto/dos.h>
#include <proto/utility.h>
#include <dos/dos.h>
#include <dos/dosextens.h>
#include <dos/dostags.h>
#include <devices/timer.h>

#include <libraries/ffplugin.h>
#include <libraries/fastforward.h>
#include <fastforward/ff_internal.h>
#include <fastforward/ff_builtin.h>

extern struct Library *UtilityBase;

/* Largest demux packet the router accepts when a video stream is routed. */
#define FF_VIDEO_PKT_MAX  (640UL * 480UL * 4UL)

/* Consecutive empty demux packets before going back to the source. */
#define FF_EMPTY_PULL_MAX 8

static ULONG FFDemuxStreamCount(struct FFPipelineNode *demux);
static void FFLogDemuxStreams(struct FastForwardBase *base,
    struct FFPipelineNode *demux);
static LONG FFOpenNode(struct FastForwardBase *base, struct FFPipeline *pipe,
    struct FFPipelineNode *node, struct FFPlugin *plug);
static void FFCloseNode(struct FFPipelineNode *node);
static struct FFPlugin *FFNextVideoSink(struct FFPlugin *after);
static ULONG FFVideoFrameBytes(struct FFPipeline *pipe);
static LONG FFOpenVideoSink(struct FastForwardBase *base,
    struct FFPipeline *pipe, struct FFPlugin **vsink);
static LONG FFRunAudioChain(struct FastForwardBase *base, struct FFPipeline *pipe);
static LONG FFRunVideoChain(struct FastForwardBase *base, struct FFPipeline *pipe);
static UBYTE FFMimeIsVideoContainer(CONST_STRPTR mime);
static void FFSelectStreams(struct FastForwardBase *base,
    struct FFPipeline *pipe, UBYTE is_video_container,
    ULONG *audio_fourcc, ULONG *video_fourcc);

#define FFDESTF_X      0x0001UL
#define FFDESTF_Y      0x0002UL
#define FFDESTF_WIDTH  0x0004UL
#define FFDESTF_HEIGHT 0x0008UL

/*
 * Returns 1 when the probe-reported mime denotes a container that
 * carries (or may carry) a video track. Used by FFPipelineBuildFromFile
 * to gate (a) the demuxer-filter switch that asks for the audio track
 * on the linear chain, and (b) the parallel video-branch builder. Any
 * mime registered with the "video/" top-level type is treated as a
 * video container - this captures MOV ("video/quicktime"), AVI
 * ("video/avi"), MPEG-PS ("video/mpeg-ps") and CDXL ("video/x-cdxl")
 * today and is forward-compatible with any future video container that
 * registers a "video/..." mime. The actual demuxer's Probe has already
 * stamped fp_Mime by the time we get here, so checking the top-level
 * type is enough - we are NOT re-inspecting file contents.
 *
 * Before this generalisation FFPipelineBuildFromFile only special-cased
 * MOV: any other video container fell into the audio-only path, the
 * linear demux was asked for "track 0" (which CDXL interprets as
 * "primary = video"), the audio sink then received cdxl.codec's RGB24
 * frames and rejected each one as non-PCM. Treating every video/*
 * mime the same way makes CDXL (and any future container) work without
 * adding new per-format branches.
 */
static UBYTE
FFMimeIsVideoContainer(CONST_STRPTR mime)
{
    if (mime == NULL) {
        return 0;
    }
    return (UBYTE)(mime[0] == 'v' && mime[1] == 'i' && mime[2] == 'd' &&
                   mime[3] == 'e' && mime[4] == 'o' && mime[5] == '/');
}

/* ------------------------------------------------------------------ */
/* Video packet queue (router -> video chain Process)                   */
/* ------------------------------------------------------------------ */

/*
 * Copy src's metadata and payload into dst without disturbing dst's
 * allocation (fb_Data / fb_Capacity / fb_MemClass / fb_RefCount /
 * fb_Envelope are dst's own). Returns -1 if the payload does not fit.
 */
static LONG
FFBufferCopyInto(struct FFBuffer *dst, const struct FFBuffer *src)
{
    APTR data;
    ULONG cap;
    UBYTE memclass;
    UWORD refs;
    APTR env;

    if (src->fb_Size > dst->fb_Capacity) {
        return -1;
    }
    data = dst->fb_Data;
    cap = dst->fb_Capacity;
    memclass = dst->fb_MemClass;
    refs = dst->fb_RefCount;
    env = dst->fb_Envelope;
    CopyMem((APTR)src, (APTR)dst, sizeof(struct FFBuffer));
    dst->fb_Data = data;
    dst->fb_Capacity = cap;
    dst->fb_MemClass = memclass;
    dst->fb_RefCount = refs;
    dst->fb_Envelope = env;
    if (src->fb_Size > 0 && src->fb_Data != NULL) {
        CopyMem(src->fb_Data, data, src->fb_Size);
    }
    return 0;
}

/* Drop every queued packet and reopen the queue. Owner-side only. */
static void
FFVQReset(struct FastForwardBase *base, struct FFPipeline *pipe)
{
    struct FFPacketQueue *q;
    struct FFBuffer *b;

    q = &pipe->p_VQueue;
    ObtainSemaphore(&q->pq_Lock);
    while (q->pq_Count > 0) {
        b = q->pq_Slot[q->pq_Head];
        q->pq_Slot[q->pq_Head] = NULL;
        q->pq_Head = (UWORD)((q->pq_Head + 1) % FF_VQ_SLOTS);
        q->pq_Count--;
        FFBufferFree(&base->fb_Host, b);
    }
    q->pq_Head = 0;
    q->pq_Bytes = 0;
    q->pq_Eof = 0;
    q->pq_Closed = 0;
    ReleaseSemaphore(&q->pq_Lock);
}

/*
 * Router side: queue a copy of pkt for the video chain. Blocks (polling
 * every tick) while the queue is full. The clock is wall-time driven
 * (FFCK_TIMER), so the video chain keeps draining even if audio stalls
 * and this cannot deadlock. Returns -1 when stopped; packets are
 * silently dropped once the video chain has exited.
 */
static LONG
FFVQPut(struct FastForwardBase *base, struct FFPipeline *pipe,
    const struct FFBuffer *pkt)
{
    struct FFPacketQueue *q;
    struct FFBuffer *nb;
    ULONG size;

    q = &pipe->p_VQueue;
    size = pkt->fb_Size;
    for (;;) {
        if (pipe->p_Stop != 0) {
            return -1;
        }
        if (q->pq_Closed != 0) {
            return 0;
        }
        ObtainSemaphore(&q->pq_Lock);
        if (q->pq_Count < FF_VQ_SLOTS &&
            (q->pq_Count == 0 || q->pq_Bytes + size <= FF_VQ_MAX_BYTES)) {
            ReleaseSemaphore(&q->pq_Lock);
            break;
        }
        ReleaseSemaphore(&q->pq_Lock);
        Delay(1);
    }

    nb = FFBufferAlloc(&base->fb_Host, (size > 0) ? size : 4UL);
    if (nb == NULL) {
        return 0;                      /* drop the packet, keep going */
    }
    if (FFBufferCopyInto(nb, pkt) != 0) {
        FFBufferFree(&base->fb_Host, nb);
        return 0;
    }
    ObtainSemaphore(&q->pq_Lock);
    q->pq_Slot[(q->pq_Head + q->pq_Count) % FF_VQ_SLOTS] = nb;
    q->pq_Count++;
    q->pq_Bytes += size;
    ReleaseSemaphore(&q->pq_Lock);
    return 0;
}

static void
FFVQSetEof(struct FFPipeline *pipe)
{
    ObtainSemaphore(&pipe->p_VQueue.pq_Lock);
    pipe->p_VQueue.pq_Eof = 1;
    ReleaseSemaphore(&pipe->p_VQueue.pq_Lock);
}

/*
 * Video side: take the next packet into dst (copying into dst's own
 * storage). Returns 1 with a packet, 0 at end of stream, -1 if stopped.
 * A packet larger than dst is dropped (counted as a skipped frame).
 */
static LONG
FFVQGet(struct FastForwardBase *base, struct FFPipeline *pipe,
    struct FFBuffer *dst)
{
    struct FFPacketQueue *q;
    struct FFBuffer *b;
    LONG rc;

    q = &pipe->p_VQueue;
    for (;;) {
        if (pipe->p_Stop != 0) {
            return -1;
        }
        ObtainSemaphore(&q->pq_Lock);
        if (q->pq_Count > 0) {
            b = q->pq_Slot[q->pq_Head];
            q->pq_Slot[q->pq_Head] = NULL;
            q->pq_Head = (UWORD)((q->pq_Head + 1) % FF_VQ_SLOTS);
            q->pq_Count--;
            q->pq_Bytes -= b->fb_Size;
            ReleaseSemaphore(&q->pq_Lock);
            rc = FFBufferCopyInto(dst, b);
            FFBufferFree(&base->fb_Host, b);
            if (rc == 0) {
                return 1;
            }
            continue;
        }
        if (q->pq_Eof != 0) {
            ReleaseSemaphore(&q->pq_Lock);
            return 0;
        }
        ReleaseSemaphore(&q->pq_Lock);
        Delay(1);
    }
}

/*
 * First decoded frame: publish its size on the owning movie and post
 * FFEV_FORMAT. Push-fed demuxers (raw MPEG, program streams) cannot
 * answer FFT_Width / FFT_Height at open time because they have not
 * seen any data yet, so clients size their video area from this event.
 */
static void
FFPipelineAnnounceFormat(struct FastForwardBase *base,
    struct FFPipeline *pipe, ULONG w, ULONG h)
{
    struct Node *n;
    struct FFMovie *m;
    struct FFMovie *found;

    if (base == NULL || pipe == NULL || pipe->p_Graph == NULL ||
        w == 0 || h == 0) {
        return;
    }
    found = NULL;
    Forbid();
    for (n = base->fb_Movies.lh_Head; n->ln_Succ != NULL; n = n->ln_Succ) {
        m = (struct FFMovie *)n;
        if (m->fm_Graph == pipe->p_Graph) {
            found = m;
            break;
        }
    }
    Permit();
    if (found == NULL ||
        (found->fm_Width == w && found->fm_Height == h)) {
        return;
    }
    found->fm_Width = w;
    found->fm_Height = h;
    FFEventPost(found, FFEV_FORMAT, NULL, NULL);
}

/*
 * Debug level meter for the audio chain: peak and mean absolute sample
 * of the PCM handed to the sink, one line about every two seconds of
 * audio and one for the first buffer of each run. Used to tell whether
 * a loudness change (for example after a seek) comes from the decoded
 * PCM or from the output device. Debug log level only.
 */
struct FFLevelMeter {
    ULONG lm_Frames;     /* frames in the current window */
    ULONG lm_SumAbs;     /* sum of per-frame mean |sample| */
    ULONG lm_Window;     /* windows logged this run */
    UWORD lm_Peak;       /* largest |sample| in the window */
    UWORD lm_Pad;
};

static void
FFLevelMeterAdd(struct FastForwardBase *base, struct FFLevelMeter *lm,
    const struct FFBuffer *out)
{
    const UBYTE *d;
    ULONG ch;
    ULONG frames;
    ULONG i;
    ULONG c;
    ULONG rate;
    ULONG fsum;
    LONG v;
    UBYTE le;

    if (out->fb_Type != FFBT_PCM || out->fb_Data == NULL ||
        out->fb_Audio.af_Bits != 16 || out->fb_Audio.af_Channels == 0) {
        return;
    }
    ch = out->fb_Audio.af_Channels;
    le = (UBYTE)(out->fb_Audio.af_Format == FFAF_S16LE);
    frames = out->fb_Size / (ch * 2UL);
    d = (const UBYTE *)out->fb_Data;
    for (i = 0; i < frames; i++) {
        fsum = 0;
        for (c = 0; c < ch; c++) {
            if (le) {
                v = (LONG)(WORD)((UWORD)d[0] | ((UWORD)d[1] << 8));
            } else {
                v = (LONG)(WORD)(((UWORD)d[0] << 8) | (UWORD)d[1]);
            }
            d += 2;
            if (v < 0) {
                v = -v;
            }
            if ((ULONG)v > (ULONG)lm->lm_Peak) {
                lm->lm_Peak = (UWORD)((v > 65535L) ? 65535L : v);
            }
            fsum += (ULONG)v;
        }
        lm->lm_SumAbs += fsum / ch;
    }
    lm->lm_Frames += frames;
    rate = out->fb_Audio.af_SampleRate;
    if (rate == 0) {
        rate = 22050;
    }
    if (lm->lm_Window == 0 || lm->lm_Frames >= rate * 2UL) {
        if (lm->lm_Frames > 0) {
            FFLogDebug(base, "pipeline", "audio level window=%lu frames=%lu"
                " peak=%lu mean=%lu rate=%lu ch=%lu fmt=%lu",
                lm->lm_Window, lm->lm_Frames, (ULONG)lm->lm_Peak,
                lm->lm_SumAbs / lm->lm_Frames, rate, ch,
                (ULONG)out->fb_Audio.af_Format);
        }
        lm->lm_Window++;
        lm->lm_Frames = 0;
        lm->lm_SumAbs = 0;
        lm->lm_Peak = 0;
    }
}

/*
 * Audio side of the visualiser: keep the last FF_VIS_FRAMES frames of
 * the buffer just handed to the sink (16-bit PCM only), as mono or
 * stereo. A plain copy under a semaphore: cheap enough per buffer.
 */
static void
FFVisTap(struct FFPipeline *pipe, const struct FFBuffer *out)
{
    const UBYTE *d;
    ULONG ch;
    ULONG frames;
    ULONG start;
    ULONG i;
    ULONG o;
    WORD l;
    WORD rr;
    UBYTE le;

    if (out->fb_Data == NULL || out->fb_Audio.af_Bits != 16 ||
        out->fb_Audio.af_Channels == 0) {
        return;
    }
    ch = out->fb_Audio.af_Channels;
    le = (UBYTE)(out->fb_Audio.af_Format == FFAF_S16LE);
    frames = out->fb_Size / (ch * 2UL);
    if (frames == 0) {
        return;
    }
    start = (frames > FF_VIS_FRAMES) ? frames - FF_VIS_FRAMES : 0;
    d = (const UBYTE *)out->fb_Data;
    ObtainSemaphore(&pipe->p_VisLock);
    o = 0;
    for (i = start; i < frames; i++) {
        const UBYTE *f = d + i * ch * 2UL;

        if (le) {
            l = (WORD)((UWORD)f[0] | ((UWORD)f[1] << 8));
            rr = (ch > 1) ? (WORD)((UWORD)f[2] | ((UWORD)f[3] << 8)) : l;
        } else {
            l = (WORD)(((UWORD)f[0] << 8) | (UWORD)f[1]);
            rr = (ch > 1) ? (WORD)(((UWORD)f[2] << 8) | (UWORD)f[3]) : l;
        }
        pipe->p_VisPcm[o++] = l;
        pipe->p_VisPcm[o++] = rr;
    }
    pipe->p_VisFrames = frames - start;
    pipe->p_VisRate = out->fb_Audio.af_SampleRate;
    pipe->p_VisChannels = 2;
    pipe->p_VisSeq++;
    ReleaseSemaphore(&pipe->p_VisLock);
}

/*
 * Visual Process: about 25 times a second, hand the newest snapshot to
 * the FFK_VISUAL plugin. Runs beside the audio chain until p_Stop or
 * p_VisStop; drawing time never holds up audio.
 */
static void
FFRunVisualChain(struct FastForwardBase *base, struct FFPipeline *pipe)
{
    struct FFBuffer *buf;
    WORD *pcm;
    ULONG lastSeq;
    ULONG bytes;

    (void)base;
    bytes = FF_VIS_FRAMES * 2UL * sizeof(WORD);
    buf = (struct FFBuffer *)AllocMem(sizeof(struct FFBuffer),
        MEMF_CLEAR | MEMF_ANY);
    pcm = (WORD *)AllocMem(bytes, MEMF_CLEAR | MEMF_ANY);
    if (buf == NULL || pcm == NULL) {
        goto done;
    }
    lastSeq = pipe->p_VisSeq;
    while (pipe->p_Stop == 0 && pipe->p_VisStop == 0) {
        Delay(2);
        if (pipe->p_VisSeq == lastSeq) {
            continue;
        }
        ObtainSemaphore(&pipe->p_VisLock);
        lastSeq = pipe->p_VisSeq;
        CopyMem(pipe->p_VisPcm, pcm, pipe->p_VisFrames * 2UL * sizeof(WORD));
        buf->fb_Size = pipe->p_VisFrames * 2UL * sizeof(WORD);
        buf->fb_Audio.af_SampleRate = pipe->p_VisRate;
        ReleaseSemaphore(&pipe->p_VisLock);
        buf->fb_Data = (APTR)pcm;
        buf->fb_Type = FFBT_PCM;
        buf->fb_Flags = 0;
        buf->fb_Audio.af_Channels = 2;
        buf->fb_Audio.af_Bits = 16;
        buf->fb_Audio.af_Format = FFAF_S16BE;   /* native on 68k */
        /* Under p_TargetLock: the host may be moving us to a new window. */
        ObtainSemaphore(&pipe->p_TargetLock);
        if ((pipe->p_Detached & FFPD_VISUAL) == 0 &&
            pipe->pn_Visual.pn_Plugin->p_Push != NULL) {
            pipe->pn_Visual.pn_Plugin->p_Push(pipe->pn_Visual.pn_Instance,
                buf);
        }
        ReleaseSemaphore(&pipe->p_TargetLock);
    }
done:
    if (pcm != NULL) {
        FreeMem(pcm, bytes);
    }
    if (buf != NULL) {
        FreeMem(buf, sizeof(struct FFBuffer));
    }
}

struct FFVideoChainCtx {
    struct FastForwardBase *vc_Base;
    struct FFPipeline      *vc_Pipe;
    struct Task            *vc_Parent;     /* parent to signal on exit */
    ULONG                   vc_DoneMask;   /* (1<<sigbit) sent on exit  */
    UBYTE                   vc_Visual;     /* run the visualiser loop   */
};

static VOID __SAVE_DS__
FFVideoChainEntry(VOID)
{
    struct Process *self;
    struct FFVideoChainCtx *ctx;

    self = (struct Process *)FindTask(NULL);
    ctx = (struct FFVideoChainCtx *)self->pr_Task.tc_UserData;
    if (ctx != NULL && ctx->vc_Base != NULL && ctx->vc_Pipe != NULL) {
        if (ctx->vc_Visual) {
            FFRunVisualChain(ctx->vc_Base, ctx->vc_Pipe);
        } else {
            FFRunVideoChain(ctx->vc_Base, ctx->vc_Pipe);
        }
    }
    /*
     * Signal the parent that the video Process has fully exited
     * its work loop. Without this the parent's Wait() never wakes
     * up - the previous code passed (ULONG)vproc to Wait(), which
     * is a kernel-space pointer reinterpreted as an arbitrary
     * signal mask. That mask only ever clears if some unrelated
     * signal coincidentally matches the pointer bits, so on most
     * runs the parent froze forever holding pipeline resources
     * - the system-deadlock symptom we were chasing. Using a real
     * dedicated signal cleared at AllocSignal time guarantees a
     * single-shot wake on a bit nothing else writes to.
     */
    if (ctx != NULL) {
        FFClientRemoveAlias(ctx->vc_Base, &self->pr_Task);
    }
    /* Exit in Forbid (no Permit): the parent must not free the
     * pipeline or let the library expunge while this Process is
     * still executing library code. Exec ends the Forbid when the
     * task is removed. */
    Forbid();
    if (ctx != NULL && ctx->vc_Parent != NULL && ctx->vc_DoneMask != 0) {
        Signal(ctx->vc_Parent, ctx->vc_DoneMask);
    }
}

struct FFPipeline *
FFPipelineCreate(struct FastForwardBase *base, struct TagItem *tags)
{
    struct FFPipeline *pipe;

    if (base == NULL) {
        return NULL;
    }

    pipe = (struct FFPipeline *)AllocMem(sizeof(struct FFPipeline),
        MEMF_CLEAR | MEMF_ANY);
    if (pipe == NULL) {
        return NULL;
    }

    pipe->p_RingSize = FF_DEFAULT_RING;
    pipe->p_AHIUnit = 0;
    pipe->p_Volume = 0x10000UL;
    pipe->p_Stop = 0;
    pipe->p_LogLevel = FFClientLogLevel(base);
    pipe->p_AudioStream = 0;
    pipe->p_VideoStream = -1;
    InitSemaphore(&pipe->p_VQueue.pq_Lock);
    InitSemaphore(&pipe->p_VisLock);
    InitSemaphore(&pipe->p_TargetLock);
    pipe->p_VisualHeight = 64;
    FFSubtitleInit(pipe);

    if (tags != NULL) {
        pipe->p_RingSize = GetTagData(FFT_RingBufferSize,
            FF_DEFAULT_RING, tags);
        pipe->p_AHIUnit = GetTagData(FFT_AHIUnit, 0UL, tags);
        pipe->p_Volume = GetTagData(FFT_Volume, 0x10000UL, tags);
        pipe->p_Window = (APTR)GetTagData(FFMT_Window, 0UL, tags);
        pipe->p_RastPort = (APTR)GetTagData(FFMT_RastPort, 0UL, tags);
        pipe->p_BitMap = (APTR)GetTagData(FFMT_BitMap, 0UL, tags);
        {
            STRPTR vn;

            vn = (STRPTR)GetTagData(FFMT_Visual, 0UL, tags);
            if (vn != NULL) {
                pipe->p_VisualName = (STRPTR)AllocMem(FFStrLen(vn) + 1,
                    MEMF_ANY);
                if (pipe->p_VisualName != NULL) {
                    FFStrCopy(pipe->p_VisualName, vn);
                }
            }
            pipe->p_VisualHeight = GetTagData(FFMT_VisualHeight, 64UL,
                tags);
        }
        if (FindTagItem(FFMT_DestX, tags) != NULL) {
            pipe->p_DestX = (LONG)GetTagData(FFMT_DestX, 0UL, tags);
            pipe->p_DestFlags |= FFDESTF_X;
        }
        if (FindTagItem(FFMT_DestY, tags) != NULL) {
            pipe->p_DestY = (LONG)GetTagData(FFMT_DestY, 0UL, tags);
            pipe->p_DestFlags |= FFDESTF_Y;
        }
        if (FindTagItem(FFMT_DestWidth, tags) != NULL) {
            pipe->p_DestWidth = GetTagData(FFMT_DestWidth, 0UL, tags);
            pipe->p_DestFlags |= FFDESTF_WIDTH;
        }
        if (FindTagItem(FFMT_DestHeight, tags) != NULL) {
            pipe->p_DestHeight = GetTagData(FFMT_DestHeight, 0UL, tags);
            pipe->p_DestFlags |= FFDESTF_HEIGHT;
        }
    }

    return pipe;
}

void
FFPipelineDestroy(struct FastForwardBase *base, struct FFPipeline *pipe)
{
    if (pipe == NULL) {
        return;
    }

    if (base != NULL) {
        FFVQReset(base, pipe);
    }
    /*
     * The visual first: it may hold p_Picture, whose bytes belong to
     * the demuxer.
     */
    FFCloseNode(&pipe->pn_Visual);
    FFCloseNode(&pipe->pn_Sink);
    FFCloseNode(&pipe->pn_Codec);
    FFCloseNode(&pipe->pn_Demux);
    FFCloseNode(&pipe->pn_Source);
    FFCloseNode(&pipe->pn_VideoSink);
    FFCloseNode(&pipe->pn_VideoCodec);
    FFCloseNode(&pipe->pn_VideoDemux);
    if (pipe->p_VisualName != NULL) {
        FreeMem(pipe->p_VisualName, FFStrLen(pipe->p_VisualName) + 1);
        pipe->p_VisualName = NULL;
    }
    FFSubtitleFree(pipe);

    if (pipe->p_Path != NULL) {
        FreeMem(pipe->p_Path, FFStrLen(pipe->p_Path) + 1);
        pipe->p_Path = NULL;
    }

    FreeMem(pipe, sizeof(struct FFPipeline));
}

/*
 * Configure the audio sink (unit, volume) and ask it for its output
 * limits, then pass those to the audio codec so it can decode no more
 * than the sink can play (FFT_AudioSink* -> FFT_Decode*).
 */
static void
FFConfigureAudioOut(struct FastForwardBase *base, struct FFPipeline *pipe)
{
    struct TagItem sink_tags[5];
    struct TagItem codec_tags[3];
    ULONG maxRate;
    ULONG maxChans;

    maxRate = 0;
    maxChans = 0;
    if (pipe->pn_Sink.pn_Instance != NULL &&
        pipe->pn_Sink.pn_Plugin->p_Configure != NULL) {
        sink_tags[0].ti_Tag = FFT_AHIUnit;
        sink_tags[0].ti_Data = pipe->p_AHIUnit;
        sink_tags[1].ti_Tag = FFT_Volume;
        sink_tags[1].ti_Data = pipe->p_Volume;
        sink_tags[2].ti_Tag = FFT_AudioSinkMaxRate;
        sink_tags[2].ti_Data = (ULONG)&maxRate;
        sink_tags[3].ti_Tag = FFT_AudioSinkMaxChannels;
        sink_tags[3].ti_Data = (ULONG)&maxChans;
        sink_tags[4].ti_Tag = TAG_DONE;
        sink_tags[4].ti_Data = 0;
        pipe->pn_Sink.pn_Plugin->p_Configure(
            pipe->pn_Sink.pn_Instance, sink_tags);
    }
    FFLogDebug(base, "pipeline", "audio sink limits rate=%lu chans=%lu",
        maxRate, maxChans);
    if (pipe->pn_Codec.pn_Instance != NULL &&
        pipe->pn_Codec.pn_Plugin->p_Configure != NULL) {
        codec_tags[0].ti_Tag = FFT_DecodeMaxRate;
        codec_tags[0].ti_Data = maxRate;
        codec_tags[1].ti_Tag = FFT_DecodeMaxChannels;
        codec_tags[1].ti_Data = maxChans;
        codec_tags[2].ti_Tag = TAG_DONE;
        codec_tags[2].ti_Data = 0;
        pipe->pn_Codec.pn_Plugin->p_Configure(
            pipe->pn_Codec.pn_Instance, codec_tags);
    }
}

LONG
FFPipelineBuildFromFile(struct FastForwardBase *base, struct FFPipeline *pipe,
    CONST_STRPTR path)
{
    struct FFProbe probe;
    struct FFPlugin *demux;
    struct FFPlugin *source;
    struct FFPlugin *codec;
    struct FFPlugin *sink;
    ULONG pathlen;
    LONG io;
    struct TagItem cfg_tags[3];
    struct TagItem demux_tags[6];
    struct TagItem vsink_tags[12];
    struct TagItem vcodec_tags[4];
    ULONG sink_caps;
    ULONG sink_pref;
    UBYTE is_video_container;
    ULONG track_fourcc;
    ULONG video_fourcc;
    struct FFCodecSetup track_setup;
    ULONG i;

    if (base == NULL || pipe == NULL || path == NULL) {
        return -1;
    }

    is_video_container = 0;
    track_fourcc = 0;
    video_fourcc = 0;
    pipe->p_AudioStream = 0;
    pipe->p_VideoStream = -1;
    track_setup.cs_CodecFourCC = 0;
    track_setup.cs_CodecTag = 0;
    track_setup.cs_BlockAlign = 0;
    track_setup.cs_ExtraData = NULL;
    track_setup.cs_ExtraDataLen = 0;
    track_setup.cs_Flags = 0;
    i = 0;

    pathlen = FFStrLen(path);
    pipe->p_Path = (STRPTR)AllocMem(pathlen + 1, MEMF_ANY);
    if (pipe->p_Path == NULL) {
        FFSetLastError(base, FFERR_NOMEM, "ff_pipeline",
            "FFPipelineBuildFromFile", "no memory for path");
        return -1;
    }
    FFStrCopy(pipe->p_Path, path);

    if (!FFSniffPath(path, &probe)) {
        /*
         * FFSniffPath only fetches bytes for local files; HTTP(S) URLs
         * seed fp_Path without a local Open(). A 0 return means Open()
         * failed or the file was empty.
         */
        io = IoErr();
        if (FFPathIsHttpUrl(path)) {
            FFSetLastError(base, FFERR_NOTOPEN, "ff_pipeline",
                "FFPipelineBuildFromFile",
                "HTTP URL not accepted");
        } else if (io != 0) {
            FFSetLastError(base, FFERR_NOTOPEN, "ff_pipeline",
                "FFPipelineBuildFromFile",
                "Open() failed - check path / volume");
        } else {
            FFSetLastError(base, FFERR_FORMAT, "ff_pipeline",
                "FFPipelineBuildFromFile",
                "file is empty or unreadable");
        }
        return -1;
    }

    source = FFRegistryFindSource(base, &probe);
    demux = FFRegistryFindDemux(base, &probe);
    sink = FFRegistryFindSink(base, FFC_AUDIO);
    codec = NULL;

    /*
     * Detect any "video/*" container so the linear chain is built as an
     * audio-only path (with filter=1 / track-kind audio) and the
     * parallel video branch is constructed below. Previously this only
     * fired for MOV; CDXL and other video containers fell into the
     * non-MOV branch, the linear demux was asked for "track 0", and
     * the CDXL demuxer happily emitted video frames into the audio
     * sink which then rejected each one as non-PCM.
     */
    if (FFMimeIsVideoContainer(probe.fp_Mime)) {
        is_video_container = 1;
    }

    if (source == NULL) {
        FFSetLastError(base, FFERR_NOTSUPPORTED, "ff_pipeline",
            "FFPipelineBuildFromFile", "no FFK_SOURCE plugin registered");
        return -1;
    }
    if (demux == NULL) {
        FFSetLastError(base, FFERR_NOTSUPPORTED, "ff_pipeline",
            "FFPipelineBuildFromFile",
            "no FFK_DEMUX plugin claimed this file");
        return -1;
    }
    if (sink == NULL) {
        FFSetLastError(base, FFERR_NOTSUPPORTED, "ff_pipeline",
            "FFPipelineBuildFromFile", "no FFK_SINK plugin registered");
        return -1;
    }

    if (FFOpenNode(base, pipe, &pipe->pn_Source, source) < 0) {
        FFSetLastError(base, FFERR_NOMEM, "ff_pipeline",
            "FFPipelineBuildFromFile", "source plugin Open failed");
        return -1;
    }
    if (FFOpenNode(base, pipe, &pipe->pn_Demux, demux) < 0) {
        FFSetLastError(base, FFERR_NOMEM, "ff_pipeline",
            "FFPipelineBuildFromFile", "demux plugin Open failed");
        return -1;
    }

    /*
     * Trace every plugin Configure call so a crash inside p_Configure
     * can be pinned to the exact plugin (each line is flushed).
     */
    FF_TRACE((base, "pipeline", "build: all nodes opened"));

    if (pipe->pn_Source.pn_Instance != NULL &&
        pipe->pn_Source.pn_Plugin->p_Configure != NULL) {
        cfg_tags[0].ti_Tag = FFT_Path;
        cfg_tags[0].ti_Data = (ULONG)path;
        cfg_tags[1].ti_Tag = TAG_DONE;
        cfg_tags[1].ti_Data = 0;

        FF_TRACE((base, "pipeline", "Configure source pConfigure=%lx",
            (ULONG)pipe->pn_Source.pn_Plugin->p_Configure));
        pipe->pn_Source.pn_Plugin->p_Configure(
            pipe->pn_Source.pn_Instance, cfg_tags);
        FF_TRACE((base, "pipeline", "Configure source done"));
    }

    if (pipe->pn_Demux.pn_Instance != NULL &&
        pipe->pn_Demux.pn_Plugin->p_Configure != NULL) {
        LONG dcfg;
        demux_tags[0].ti_Tag = FFT_Path;
        demux_tags[0].ti_Data = (ULONG)path;
        demux_tags[1].ti_Tag = FFT_Mime;
        demux_tags[1].ti_Data = (ULONG)probe.fp_Mime;
        demux_tags[2].ti_Tag = FFT_TrackKind;
        /*
         * Phase 2: one demuxer per file, unfiltered (track-kind 0).
         * Every packet carries fb_Stream; FFRunAudioChain routes
         * p_AudioStream to the audio codec and p_VideoStream to the
         * video chain, and drops the rest.
         */
        demux_tags[2].ti_Data = 0UL;    /* all streams; router picks */
        demux_tags[3].ti_Tag = FFT_TrackCodecFourCC;
        demux_tags[3].ti_Data = (ULONG)&track_fourcc;
        demux_tags[4].ti_Tag = FFT_TrackCodecSetup;
        demux_tags[4].ti_Data = (ULONG)&track_setup;
        demux_tags[5].ti_Tag = TAG_DONE;
        demux_tags[5].ti_Data = 0;

        FF_TRACE((base, "pipeline", "Configure demux pConfigure=%lx",
            (ULONG)pipe->pn_Demux.pn_Plugin->p_Configure));

        dcfg = pipe->pn_Demux.pn_Plugin->p_Configure(
            pipe->pn_Demux.pn_Instance, demux_tags);
        if (track_setup.cs_CodecFourCC != 0) {
            track_fourcc = track_setup.cs_CodecFourCC;
        }

        FFLogDebug(base, "pipeline", "Configure demux rc=%ld fourcc=%lx",
            dcfg, track_fourcc);
        if (dcfg == 0) {
            FFLogDemuxStreams(base, &pipe->pn_Demux);
        }

        /*
         * If the demuxer rejected configuration (bad file, no moov,
         * unsupported atoms, ...) bail out now with a clear error.
         * Continuing would call FFRegistryFindByKind(FFK_CODEC) and
         * pick whatever happens to be first in the plugin list -
         * that is how the trace showed Sorenson SVQ1 being selected
         * for an audio chain when MovConfigure had silently failed.
         */
        if (dcfg < 0) {
            FFSetLastError(base, FFERR_FORMAT, "ff_pipeline",
                "FFPipelineBuildFromFile",
                "demuxer rejected file");
            return -1;
        }
        FFSelectStreams(base, pipe, is_video_container, &track_fourcc,
            &video_fourcc);
    }
    /*
     * Sidecar "<name>.srt" replaces any embedded text stream (the user
     * put it there on purpose); its cues are all in memory, so the
     * router then has nothing to collect.
     */
    if (FFSubtitleLoadSidecar(base, pipe, path) > 0) {
        pipe->p_SubStream = -1;
    }

    if (track_fourcc != 0) {
        /*
         * Codec for the selected audio stream. For a video container
         * without a decodable audio stream FFSelectStreams left
         * track_fourcc 0 and p_AudioStream -1; the fallback below then
         * opens a placeholder codec that the router never feeds.
         */
        codec = FFRegistryFindCodecByFourCC(base, track_fourcc);
        /*
         * An audio-only file whose stream we cannot decode must fail
         * here. Falling through to "any codec" fed MP3 data into the
         * QuickTime RLE video decoder and hung the player.
         */
        if (codec == NULL && !is_video_container) {
            UBYTE msg[48];
            ULONG k;
            CopyMem((APTR)"no codec for fourcc '????'", (APTR)msg, 27);
            for (k = 0; k < 4; k++) {
                UBYTE c;
                c = (UBYTE)((track_fourcc >> (24 - 8 * k)) & 0xFF);
                msg[21 + k] = (UBYTE)((c >= 32 && c <= 126) ? c : '?');
            }
            FFSetLastError(base, FFERR_NOTSUPPORTED, "ff_pipeline",
                "FFPipelineBuildFromFile", (CONST_STRPTR)msg);
            return -1;
        }
    }
    if (codec == NULL && !is_video_container) {
        FFSetLastError(base, FFERR_NOTSUPPORTED, "ff_pipeline",
            "FFPipelineBuildFromFile", "no codec for the audio stream");
        return -1;
    }
    if (codec == NULL) {
        /*
         * Video container without a decodable audio stream. Open a
         * placeholder so the graph keeps its four elements; the router
         * never routes a packet to it (p_AudioStream = -1).
         * TODO: drop the audio branch entirely instead.
         */
        pipe->p_AudioStream = -1;
        codec = FFRegistryFindByKind(base, FFK_CODEC);
    }
    if (codec == NULL) {
        FFSetLastError(base, FFERR_NOTSUPPORTED, "ff_pipeline",
            "FFPipelineBuildFromFile", "no FFK_CODEC plugin registered");
        return -1;
    }
    if (FFOpenNode(base, pipe, &pipe->pn_Codec, codec) < 0) {
        FFSetLastError(base, FFERR_NOMEM, "ff_pipeline",
            "FFPipelineBuildFromFile", "codec plugin Open failed");
        return -1;
    }
    if (FFOpenNode(base, pipe, &pipe->pn_Sink, sink) < 0) {
        FFSetLastError(base, FFERR_NOMEM, "ff_pipeline",
            "FFPipelineBuildFromFile", "sink plugin Open failed");
        return -1;
    }

    FFConfigureAudioOut(base, pipe);

    /* Every node must carry a live instance from here on. */
    FF_TRACE((base, "pipeline", "build done src=%lx demux=%lx codec=%lx"
        " sink=%lx", (ULONG)pipe->pn_Source.pn_Instance,
        (ULONG)pipe->pn_Demux.pn_Instance, (ULONG)pipe->pn_Codec.pn_Instance,
        (ULONG)pipe->pn_Sink.pn_Instance));

    /*
     * Optional parallel video branch for any video container (MOV,
     * AVI, CDXL, MPEG-PS, ...). A second demux instance filtered to
     * the video track (FFT_TrackKind = 2) feeds a fourcc-selected
     * codec and the planar.sink plugin. If the demuxer can't produce
     * a video track (e.g. audio-only WAV / AIFF would never end up
     * here because FFMimeIsVideoContainer() returns 0 for them) the
     * branch is torn down at Configure time and the audio chain
     * still runs unencumbered.
     */
    if (is_video_container && pipe->p_VideoStream >= 0) {
        struct FFPlugin *vcodec;
        struct FFPlugin *vsink;
        LONG vrc;

        vsink = FFRegistryFindByName(base,
            (STRPTR)"FastForward video sink");
        vcodec = FFRegistryFindCodecByFourCC(base, video_fourcc);
        FFLogDebug(base, "pipeline", "video branch stream=%ld fourcc=%lx"
            " vcodec=%lx vsink=%lx", pipe->p_VideoStream,
            video_fourcc, (ULONG)vcodec, (ULONG)vsink);
        if (vsink == NULL || vcodec == NULL) {
            pipe->p_VideoStream = -1;
            goto skip_video_branch;
        }
                if (vcodec != NULL &&
                    FFOpenNode(base, pipe, &pipe->pn_VideoCodec, vcodec) == 0 &&
                    FFOpenVideoSink(base, pipe, &vsink) == 0) {
                    if (pipe->pn_VideoSink.pn_Plugin->p_Configure != NULL) {
                        i = 0;
                        vsink_tags[i].ti_Tag = FFMT_Window;
                        vsink_tags[i++].ti_Data = (ULONG)pipe->p_Window;
                        vsink_tags[i].ti_Tag = FFMT_RastPort;
                        vsink_tags[i++].ti_Data = (ULONG)pipe->p_RastPort;
                        vsink_tags[i].ti_Tag = FFMT_BitMap;
                        vsink_tags[i++].ti_Data = (ULONG)pipe->p_BitMap;
                        if ((pipe->p_DestFlags & FFDESTF_X) != 0) {
                            vsink_tags[i].ti_Tag = FFMT_DestX;
                            vsink_tags[i++].ti_Data = (ULONG)pipe->p_DestX;
                        }
                        if ((pipe->p_DestFlags & FFDESTF_Y) != 0) {
                            vsink_tags[i].ti_Tag = FFMT_DestY;
                            vsink_tags[i++].ti_Data = (ULONG)pipe->p_DestY;
                        }
                        if ((pipe->p_DestFlags & FFDESTF_WIDTH) != 0) {
                            vsink_tags[i].ti_Tag = FFMT_DestWidth;
                            vsink_tags[i++].ti_Data = pipe->p_DestWidth;
                        }
                        if ((pipe->p_DestFlags & FFDESTF_HEIGHT) != 0) {
                            vsink_tags[i].ti_Tag = FFMT_DestHeight;
                            vsink_tags[i++].ti_Data = pipe->p_DestHeight;
                        }
                        sink_caps = 0;
                        sink_pref = FFVF_RGB24;
                        vsink_tags[i].ti_Tag = FFT_VideoSinkCaps;
                        vsink_tags[i++].ti_Data = (ULONG)&sink_caps;
                        vsink_tags[i].ti_Tag = FFT_VideoPreferredFormat;
                        vsink_tags[i++].ti_Data = (ULONG)&sink_pref;
                        vsink_tags[i].ti_Tag = TAG_DONE;
                        vsink_tags[i].ti_Data = 0;
                        FF_TRACE((base, "pipeline", "Configure video sink"
                            " pConfigure=%lx", (ULONG)pipe->pn_VideoSink
                                .pn_Plugin->p_Configure));
                        vrc = pipe->pn_VideoSink.pn_Plugin->p_Configure(
                            pipe->pn_VideoSink.pn_Instance, vsink_tags);
                        /*
                         * Several plugins share the video sink role
                         * (planar.sink, rtg.sink) and each takes only
                         * the targets it can draw: one that declines
                         * fails Configure, and the next is tried.
                         */
                        while (vrc != 0) {
                            FFLogDebug(base, "pipeline", "video sink '%s'"
                                " declined the target rc=%ld",
                                (ULONG)(vsink->p_Name != NULL ?
                                    vsink->p_Name : (STRPTR)"?"), vrc);
                            FFCloseNode(&pipe->pn_VideoSink);
                            vsink = FFNextVideoSink(vsink);
                            if (FFOpenVideoSink(base, pipe, &vsink) != 0 ||
                                vsink->p_Configure == NULL) {
                                vsink = NULL;
                                break;
                            }
                            sink_caps = 0;
                            sink_pref = FFVF_RGB24;
                            vrc = vsink->p_Configure(
                                pipe->pn_VideoSink.pn_Instance, vsink_tags);
                        }
                        if (vsink == NULL) {
                            FFLogWarn(base, "pipeline", "no video sink takes"
                                " this target, video off");
                            FFCloseNode(&pipe->pn_VideoSink);
                            FFCloseNode(&pipe->pn_VideoCodec);
                            pipe->p_VideoStream = -1;
                            goto skip_video_branch;
                        }
                        FFLogDebug(base, "pipeline", "video sink '%s'"
                            " configured caps=%lx pref=%lx",
                            (ULONG)(vsink->p_Name != NULL ?
                                vsink->p_Name : (STRPTR)"?"),
                            sink_caps, sink_pref);
                        if (pipe->pn_VideoCodec.pn_Plugin != NULL &&
                            pipe->pn_VideoCodec.pn_Plugin->p_Configure
                                != NULL) {
                            i = 0;
                            vcodec_tags[i].ti_Tag = FFT_DecodeVideoCaps;
                            vcodec_tags[i++].ti_Data = sink_caps;
                            vcodec_tags[i].ti_Tag = FFT_DecodePreferredFormat;
                            vcodec_tags[i++].ti_Data = sink_pref;
                            vcodec_tags[i].ti_Tag = TAG_DONE;
                            vcodec_tags[i].ti_Data = 0;
                            pipe->pn_VideoCodec.pn_Plugin->p_Configure(
                                pipe->pn_VideoCodec.pn_Instance,
                                vcodec_tags);
                        }
                    }
                } else {
                    FFLogWarn(base, "pipeline", "video branch off:"
                        " codec/sink open failed fourcc=%lx",
                        video_fourcc);
                    FFCloseNode(&pipe->pn_VideoSink);
                    FFCloseNode(&pipe->pn_VideoCodec);
                    pipe->p_VideoStream = -1;
                }
skip_video_branch:
        FF_TRACE((base, "pipeline", "video branch done stream=%ld",
            pipe->p_VideoStream));
    }

    /*
     * No video: open the requested visualiser on the same window. It
     * is driven by FFRunVisualChain while the audio chain plays.
     */
    if (pipe->p_VideoStream < 0 && pipe->p_VisualName != NULL &&
        (pipe->p_Window != NULL || pipe->p_RastPort != NULL)) {
        struct FFPlugin *vis;
        struct TagItem vtags[9];
        struct TagItem pq[2];
        ULONG vi;

        /* Embedded cover art, handed to the visual as FFMT_Picture. */
        if (pipe->pn_Demux.pn_Instance != NULL &&
            pipe->pn_Demux.pn_Plugin != NULL &&
            pipe->pn_Demux.pn_Plugin->p_QueryFormat != NULL) {
            pq[0].ti_Tag = FFMETA_Picture;
            pq[0].ti_Data = (ULONG)&pipe->p_Picture;
            pq[1].ti_Tag = TAG_DONE;
            pq[1].ti_Data = 0;
            if (pipe->pn_Demux.pn_Plugin->p_QueryFormat(
                    pipe->pn_Demux.pn_Instance, pq) != 0 ||
                pipe->p_Picture.fp_Data == NULL ||
                pipe->p_Picture.fp_Size == 0) {
                FFFillBytes(&pipe->p_Picture, sizeof(struct FFPicture), 0);
            }
            FFLogDebug(base, "pipeline", "cover art %s %lu bytes type %lu",
                (ULONG)(pipe->p_Picture.fp_Mime != NULL ?
                    pipe->p_Picture.fp_Mime : (STRPTR)"-"),
                pipe->p_Picture.fp_Size, pipe->p_Picture.fp_Type);
        }

        vis = FFRegistryFindVisual(base, pipe->p_VisualName);
        if (vis != NULL &&
            FFOpenNode(base, pipe, &pipe->pn_Visual, vis) == 0) {
            vi = 0;
            vtags[vi].ti_Tag = FFMT_Window;
            vtags[vi++].ti_Data = (ULONG)pipe->p_Window;
            vtags[vi].ti_Tag = FFMT_RastPort;
            vtags[vi++].ti_Data = (ULONG)pipe->p_RastPort;
            vtags[vi].ti_Tag = FFMT_VisualHeight;
            vtags[vi++].ti_Data = pipe->p_VisualHeight;
            /*
             * A host that gave a viewport box (player.gadget) gets the
             * visual drawn inside it instead of at the window's top.
             */
            if ((pipe->p_DestFlags & FFDESTF_WIDTH) &&
                (pipe->p_DestFlags & FFDESTF_HEIGHT)) {
                vtags[vi].ti_Tag = FFMT_DestX;
                vtags[vi++].ti_Data = (ULONG)pipe->p_DestX;
                vtags[vi].ti_Tag = FFMT_DestY;
                vtags[vi++].ti_Data = (ULONG)pipe->p_DestY;
                vtags[vi].ti_Tag = FFMT_DestWidth;
                vtags[vi++].ti_Data = pipe->p_DestWidth;
                vtags[vi].ti_Tag = FFMT_DestHeight;
                vtags[vi++].ti_Data = pipe->p_DestHeight;
            }
            if (pipe->p_Picture.fp_Data != NULL) {
                vtags[vi].ti_Tag = FFMT_Picture;
                vtags[vi++].ti_Data = (ULONG)&pipe->p_Picture;
            }
            vtags[vi].ti_Tag = TAG_DONE;
            vtags[vi].ti_Data = 0;
            if (vis->p_Configure != NULL &&
                vis->p_Configure(pipe->pn_Visual.pn_Instance, vtags) < 0) {
                FFCloseNode(&pipe->pn_Visual);
            }
        }
        FFLogDebug(base, "pipeline", "visual '%s' plugin=%lx inst=%lx",
            (ULONG)pipe->p_VisualName, (ULONG)vis,
            (ULONG)pipe->pn_Visual.pn_Instance);
    }

    return 0;
}

LONG
FFPipelineBuildFromMemory(struct FastForwardBase *base, struct FFPipeline *pipe,
    APTR data, ULONG size, struct FFProbe *probe)
{
    struct FFPlugin *source;
    struct FFPlugin *demux;
    struct FFPlugin *codec;
    struct FFPlugin *sink;
    struct TagItem cfg_tags[3];
    struct TagItem demux_tags[3];

    if (base == NULL || pipe == NULL || data == NULL || size == 0 ||
        probe == NULL) {
        return -1;
    }

    source = FFRegistryFindByName(base, "FastForward memory source");
    if (source == NULL) {
        source = FFRegistryFindByKind(base, FFK_SOURCE);
    }
    demux = FFRegistryFindDemux(base, probe);
    codec = FFRegistryFindByKind(base, FFK_CODEC);
    sink = FFRegistryFindSink(base, FFC_AUDIO);

    if (source == NULL || demux == NULL || codec == NULL || sink == NULL) {
        return -1;
    }

    if (FFOpenNode(base, pipe, &pipe->pn_Source, source) < 0) {
        return -1;
    }
    if (FFOpenNode(base, pipe, &pipe->pn_Demux, demux) < 0) {
        return -1;
    }
    if (FFOpenNode(base, pipe, &pipe->pn_Codec, codec) < 0) {
        return -1;
    }
    if (FFOpenNode(base, pipe, &pipe->pn_Sink, sink) < 0) {
        return -1;
    }

    if (pipe->pn_Source.pn_Instance != NULL &&
        pipe->pn_Source.pn_Plugin->p_Configure != NULL) {
        cfg_tags[0].ti_Tag = FFSO_MemData;
        cfg_tags[0].ti_Data = (ULONG)data;
        cfg_tags[1].ti_Tag = FFSO_MemSize;
        cfg_tags[1].ti_Data = size;
        cfg_tags[2].ti_Tag = TAG_DONE;
        cfg_tags[2].ti_Data = 0;
        pipe->pn_Source.pn_Plugin->p_Configure(
            pipe->pn_Source.pn_Instance, cfg_tags);
    }

    if (pipe->pn_Demux.pn_Instance != NULL &&
        pipe->pn_Demux.pn_Plugin->p_Configure != NULL) {
        demux_tags[0].ti_Tag = FFT_Mime;
        demux_tags[0].ti_Data = (ULONG)probe->fp_Mime;
        demux_tags[1].ti_Tag = FFSO_MemSize;
        demux_tags[1].ti_Data = size;
        demux_tags[2].ti_Tag = TAG_DONE;
        demux_tags[2].ti_Data = 0;
        pipe->pn_Demux.pn_Plugin->p_Configure(
            pipe->pn_Demux.pn_Instance, demux_tags);
    }

    FFConfigureAudioOut(base, pipe);

    return 0;
}

/*
 * Audio-only run with a visualiser: the visual loop gets its own small
 * Process (same bootstrap as the video chain) and is stopped and joined
 * when the audio chain returns.
 */
static LONG
FFRunWithVisual(struct FastForwardBase *base, struct FFPipeline *pipe)
{
    struct FFVideoChainCtx *vctx;
    struct TagItem vptags[6];
    struct Process *vproc;
    LONG doneSig;
    ULONG doneMask;
    LONG result;

    doneSig = AllocSignal(-1);
    if (doneSig < 0) {
        return FFRunAudioChain(base, pipe);
    }
    doneMask = 1UL << (ULONG)doneSig;
    vctx = (struct FFVideoChainCtx *)AllocMem(
        sizeof(struct FFVideoChainCtx), MEMF_CLEAR | MEMF_ANY);
    if (vctx == NULL) {
        FreeSignal(doneSig);
        return FFRunAudioChain(base, pipe);
    }
    vctx->vc_Base = base;
    vctx->vc_Pipe = pipe;
    vctx->vc_Parent = FindTask(NULL);
    vctx->vc_DoneMask = doneMask;
    vctx->vc_Visual = 1;
    pipe->p_VisStop = 0;

    vptags[0].ti_Tag = NP_Entry;
    vptags[0].ti_Data = (ULONG)FFVideoChainEntry;
    vptags[1].ti_Tag = NP_Name;
    vptags[1].ti_Data = (ULONG)"FastForward Visual";
    vptags[2].ti_Tag = NP_StackSize;
    vptags[2].ti_Data = 8192UL;
    vptags[3].ti_Tag = NP_Output;
    vptags[3].ti_Data = (ULONG)Output();
    vptags[4].ti_Tag = NP_CloseOutput;
    vptags[4].ti_Data = (ULONG)FALSE;
    vptags[5].ti_Tag = TAG_DONE;
    vptags[5].ti_Data = 0;
    Forbid();
    vproc = CreateNewProc(vptags);
    if (vproc != NULL) {
        vproc->pr_Task.tc_UserData = (APTR)vctx;
        FFClientAddAlias(base, &vproc->pr_Task, FFClientCurrent(base));
    }
    Permit();

    result = FFRunAudioChain(base, pipe);

    if (vproc != NULL) {
        pipe->p_VisStop = 1;
        Wait(doneMask);
    }
    FreeMem(vctx, sizeof(struct FFVideoChainCtx));
    FreeSignal(doneSig);
    return result;
}

LONG
FFPipelineRun(struct FastForwardBase *base, struct FFPipeline *pipe)
{
    struct FFVideoChainCtx *vctx;
    struct TagItem vptags[6];
    struct Process *vproc;
    BPTR parentOutput;
    LONG doneSig;
    ULONG doneMask;
    LONG result;

    if (base == NULL || pipe == NULL) {
        return -1;
    }

    FF_TRACE((base, "pipeline", "run pipe=%lx vDemux=%lx vCodec=%lx"
        " vSink=%lx", (ULONG)pipe,
        (ULONG)pipe->pn_VideoDemux.pn_Instance,
        (ULONG)pipe->pn_VideoCodec.pn_Instance,
        (ULONG)pipe->pn_VideoSink.pn_Instance));

    /*
     * p_Stop is NOT cleared here. The caller arms the run before the
     * runner starts (FFMoviePlay before CreateNewProc, RunFFGraph before
     * FFGraphRun). Clearing it here lost a Pause/Seek/Close that arrived
     * while a freshly created player Process was still starting up: the
     * player then never stopped, its join timed out and it was left
     * running on a graph that was about to be freed.
     */

    /*
     * Video queue for this run. After a rewind (p_Discont) it starts
     * empty; on resume from pause it keeps the packets the demuxer has
     * already handed over, otherwise those bytes are lost and the
     * decoder sees a spliced stream. Until the video Process is known
     * to be running the queue is closed, so the router drops video
     * packets instead of blocking on a queue nobody drains.
     */
    if (pipe->p_Discont != 0) {
        FFVQReset(base, pipe);
    }
    ObtainSemaphore(&pipe->p_VQueue.pq_Lock);
    pipe->p_VQueue.pq_Eof = 0;
    pipe->p_VQueue.pq_Closed = 1;
    ReleaseSemaphore(&pipe->p_VQueue.pq_Lock);

    if (pipe->pn_VideoCodec.pn_Instance == NULL ||
        pipe->p_VideoStream < 0 ||
        pipe->pn_VideoSink.pn_Instance == NULL) {
        FF_TRACE((base, "pipeline", "run audio-only visual=%lx",
            (ULONG)pipe->pn_Visual.pn_Instance));
        if (pipe->pn_Visual.pn_Instance != NULL) {
            return FFRunWithVisual(base, pipe);
        }
        return FFRunAudioChain(base, pipe);
    }

    FF_TRACE((base, "pipeline", "run with video chain"));

    /*
     * Reserve a dedicated wake-up signal for the video Process's
     * exit before we spawn it, so the parent can Wait() on exactly
     * one bit and nothing else. Falling back to the single-task
     * path on signal-allocation failure keeps playback usable on
     * deeply nested embedders that have exhausted their 32 bits.
     */
    doneSig = AllocSignal(-1);
    if (doneSig < 0) {
        return FFRunAudioChain(base, pipe);
    }
    doneMask = 1UL << (ULONG)doneSig;

    vctx = (struct FFVideoChainCtx *)AllocMem(
        sizeof(struct FFVideoChainCtx), MEMF_CLEAR | MEMF_ANY);
    if (vctx == NULL) {
        FreeSignal(doneSig);
        return FFRunAudioChain(base, pipe);
    }
    vctx->vc_Base = base;
    vctx->vc_Pipe = pipe;
    vctx->vc_Parent = FindTask(NULL);
    vctx->vc_DoneMask = doneMask;

    parentOutput = Output();
    vptags[0].ti_Tag = NP_Entry;
    vptags[0].ti_Data = (ULONG)FFVideoChainEntry;
    vptags[1].ti_Tag = NP_Name;
    vptags[1].ti_Data = (ULONG)"FastForward Video";
    vptags[2].ti_Tag = NP_StackSize;
    vptags[2].ti_Data = 32768UL;
    vptags[3].ti_Tag = NP_Output;
    vptags[3].ti_Data = (ULONG)parentOutput;
    vptags[4].ti_Tag = NP_CloseOutput;
    vptags[4].ti_Data = (ULONG)FALSE;
    vptags[5].ti_Tag = TAG_DONE;
    vptags[5].ti_Data = 0;
    /*
     * Bracket CreateNewProc + tc_UserData install with Forbid() so
     * the video Process cannot start running before we have stashed
     * its context pointer. Without this the child's FindTask()->
     * tc_UserData read can race the parent's assignment and find
     * stale data, which then crashes FFVideoChainEntry.
     */
    pipe->p_VQueue.pq_Closed = 0;
    Forbid();
    vproc = CreateNewProc(vptags);
    if (vproc != NULL) {
        vproc->pr_Task.tc_UserData = (APTR)vctx;
        FFClientAddAlias(base, &vproc->pr_Task, FFClientCurrent(base));
    }
    Permit();

    if (vproc == NULL) {
        /*
         * Process spawn failed - the engine still has to play
         * audio, so run the audio chain inline and tear down the
         * pre-allocated signal / context cleanly afterwards.
         */
        pipe->p_VQueue.pq_Closed = 1;
        result = FFRunAudioChain(base, pipe);
        FreeMem(vctx, sizeof(struct FFVideoChainCtx));
        FreeSignal(doneSig);
        return result;
    }

    result = FFRunAudioChain(base, pipe);
    /*
     * The router has read the whole file: let the video chain drain.
     * Not on a user stop / pause - the codec would flush and treat the
     * stream as ended, which breaks a resume.
     */
    if (pipe->p_Stop == 0) {
        FFVQSetEof(pipe);
    }
    /*
     * Do NOT set pipe->p_Stop = 1 here. The audio chain may finish
     * (EOF) long before the video chain - in the extreme case the
     * file is video-only and the audio chain hits EOF instantly.
     * Forcing p_Stop = 1 on audio return killed the video chain on
     * its first frame and left the parent waiting forever on
     * doneMask (which never gets signalled because the video task
     * had silently exited mid-block instead of running to its own
     * demux EOF). The video chain stops itself when its demuxer
     * reports EOF; the user-initiated path goes through
     * FFPipelineStop which sets p_Stop explicitly.
     */
    FF_TRACE((base, "pipeline", "audio done rc=%ld, waiting for video"
        " doneMask=%lx", (LONG)result, doneMask));
    /*
     * Block on the dedicated done signal that FFVideoChainEntry
     * sends just before returning to dos.library's exit path. By
     * the time Wait() returns, the child Process has exited its
     * work loop and any references it held into vctx are gone -
     * dos.library still owns the dying Process structure itself,
     * but that does not touch vctx, so the FreeMem below is safe.
     */
    Wait(doneMask);
    FF_TRACE((base, "pipeline", "video chain done"));
    FreeMem(vctx, sizeof(struct FFVideoChainCtx));
    FreeSignal(doneSig);
    /* Queued packets are kept for a resume; a rewind or destroy drops them. */
    ObtainSemaphore(&pipe->p_VQueue.pq_Lock);
    pipe->p_VQueue.pq_Closed = 1;
    ReleaseSemaphore(&pipe->p_VQueue.pq_Lock);
    return result;
}

void
FFPipelineStop(struct FastForwardBase *base, struct FFPipeline *pipe)
{
    (void)base;

    if (pipe != NULL) {
        pipe->p_Stop = 1;
    }
}

static LONG
FFOpenNode(struct FastForwardBase *base, struct FFPipeline *pipe,
    struct FFPipelineNode *node, struct FFPlugin *plug)
{
    struct FFInstance *inst;

    if (node == NULL || plug == NULL || plug->p_Open == NULL) {
        return -1;
    }

    node->pn_Plugin = plug;
    node->pn_Instance = NULL;

    /*
     * Plugins opened for a graph get that graph's own FFHost (scoped
     * logging / stats / events); a free-standing pipeline (probe,
     * thumbnail) uses the engine-wide host.
     */
    FF_TRACE((base, "pipeline", "open node kind=%ld plug='%s' pOpen=%lx",
        (LONG)plug->p_Kind, plug->p_Description != NULL ?
            (STRPTR)plug->p_Description : (STRPTR)"(null)",
        (ULONG)plug->p_Open));

    inst = plug->p_Open((pipe != NULL && pipe->p_Graph != NULL) ?
        &pipe->p_Graph->fg_Host : &base->fb_Host);

    if (inst == NULL) {
        node->pn_Instance = NULL;
        FFLogDebug(base, "pipeline", "open node kind=%ld '%s' failed",
            (LONG)plug->p_Kind, plug->p_Description != NULL ?
                (STRPTR)plug->p_Description : (STRPTR)"(null)");
        return -1;
    }

    node->pn_Instance = inst;

    if (node->pn_Instance != NULL && pipe != NULL && pipe->p_Graph != NULL) {
        node->pn_Instance->fi_Clock = pipe->p_Graph->fg_Clock;
    }

    FF_TRACE((base, "pipeline", "open node kind=%ld inst=%lx graph=%lx"
        " clock=%lx", (LONG)plug->p_Kind, (ULONG)inst,
        (ULONG)((pipe != NULL) ? pipe->p_Graph : NULL),
        (ULONG)inst->fi_Clock));

    return 0;
}

static void
FFCloseNode(struct FFPipelineNode *node)
{
    struct FFElement *element;

    if (node == NULL) {
        return;
    }

    if (node->pn_Instance != NULL && node->pn_Plugin != NULL &&
        node->pn_Plugin->p_Close != NULL) {
        node->pn_Plugin->p_Close(node->pn_Instance);
    }

    /*
     * The pipeline node owns the FFInstance; the wrapping FFElement
     * created by FFGraphBuildFromFile only borrows the pointer so the
     * application can introspect the linear chain through the Graph
     * API. After we close the instance here we must scrub the element's
     * borrowed copy or FFGraphDestroy will call p_Close a second time on
     * freed memory during exit. Clearing the plugin pointer as well
     * lets FFElementDestroy short-circuit cleanly.
     */
    element = node->pn_Element;
    if (element != NULL) {
        element->fe_Instance = NULL;
        element->fe_Plugin = NULL;
    }

    node->pn_Instance = NULL;
    node->pn_Plugin = NULL;
}

/*
 * Bytes for one decoded frame of the routed video stream at the worst
 * output format (32 bits per pixel), from the demuxer's FFT_Width /
 * FFT_Height. 0 when the demuxer does not know them yet (push-fed
 * MPEG) or the size is implausible. Dimensions are rounded up to a
 * multiple of 16 (macroblock padding) and capped at 4096x4096.
 */
static ULONG
FFVideoFrameBytes(struct FFPipeline *pipe)
{
    struct FFPipelineNode *qn;
    struct TagItem qtags[3];
    ULONG w;
    ULONG h;

    qn = NULL;
    if (pipe->pn_VideoDemux.pn_Plugin != NULL &&
        pipe->pn_VideoDemux.pn_Plugin->p_QueryFormat != NULL &&
        pipe->pn_VideoDemux.pn_Instance != NULL) {
        qn = &pipe->pn_VideoDemux;
    } else if (pipe->pn_Demux.pn_Plugin != NULL &&
        pipe->pn_Demux.pn_Plugin->p_QueryFormat != NULL &&
        pipe->pn_Demux.pn_Instance != NULL) {
        qn = &pipe->pn_Demux;
    }
    if (qn == NULL) {
        return 0;
    }
    w = 0;
    h = 0;
    qtags[0].ti_Tag = FFT_Width;
    qtags[0].ti_Data = (ULONG)&w;
    qtags[1].ti_Tag = FFT_Height;
    qtags[1].ti_Data = (ULONG)&h;
    qtags[2].ti_Tag = TAG_DONE;
    qtags[2].ti_Data = 0;
    if (qn->pn_Plugin->p_QueryFormat(qn->pn_Instance, qtags) != 0 ||
        w == 0 || h == 0 || w > 4096UL || h > 4096UL) {
        return 0;
    }
    w = (w + 15UL) & ~15UL;
    h = (h + 15UL) & ~15UL;
    return w * h * 4UL;
}

/* The next plugin after `after' in the registry with the video sink role */
static struct FFPlugin *
FFNextVideoSink(struct FFPlugin *after)
{
    struct FFPlugin *p;

    if (after == NULL) {
        return NULL;
    }
    for (p = after->p_Next; p != NULL; p = p->p_Next) {
        if (p->p_Kind == FFK_SINK && p->p_Description != NULL &&
            FFStrEqualNoCase(p->p_Description,
                (CONST_STRPTR)"FastForward video sink")) {
            return p;
        }
    }
    return NULL;
}

/*
 * Open *vsink as the pipeline's video sink, or, if it will not open
 * (wasm/rtg.sink without warp.library, say), the next plugin with the
 * video sink role that does. *vsink is the one opened, or NULL.
 */
static LONG
FFOpenVideoSink(struct FastForwardBase *base, struct FFPipeline *pipe,
    struct FFPlugin **vsink)
{
    while (*vsink != NULL) {
        if (FFOpenNode(base, pipe, &pipe->pn_VideoSink, *vsink) == 0) {
            return 0;
        }
        FFCloseNode(&pipe->pn_VideoSink);
        *vsink = FFNextVideoSink(*vsink);
    }
    return -1;
}

static LONG FFRunAudioChainInner(struct FastForwardBase *base,
    struct FFPipeline *pipe);

static LONG
FFRunAudioChainInner(struct FastForwardBase *base, struct FFPipeline *pipe)
{
    struct FFBuffer *raw;
    struct FFBuffer *pcm;
    struct FFBuffer *out;
    LONG err;
    ULONG nSrc;
    ULONG nDemuxPush;
    ULONG nEmptyPull;
    ULONG pktSize;
    UBYTE srcEof;
    UBYTE audioDead;
    UBYTE drain;
    ULONG nDrain;
    ULONG nDemuxPull;
    ULONG nCodecPush;
    ULONG nCodecPull;
    ULONG nSink;
    ULONG sinkBytes;
    UBYTE debug;
    /*
     * Local "audio branch is done" latch. Previously the audio demux
     * setting pipe->p_Stop on its own EOF was what stopped this loop,
     * but that also killed the video Process. The new contract is:
     * audio EOF only stops AUDIO, video EOF only stops VIDEO; both
     * branches share p_Stop only for user-initiated stop. Without
     * this latch the outer source-push loop would happily push 170
     * more chunks at a demux that has already said it has no more
     * audio samples (see B5_battle2.mov, which is video-only), each
     * one logging "Pull EOF filter=1" before the source itself
     * finally hit EOF.
     */
    UBYTE audioDone;
    struct FFLevelMeter level;
    /*
     * Latched packet timestamp, carried from demux Pull across codec
     * Push/Pull and stamped onto the sink-bound output buffer. The
     * codec layer (pcm.codec today, and any future audio codec) does
     * not propagate fb_Timestamp from input to output: CodecPush only
     * caches the audio format and CodecPull writes fb_Size / fb_Type /
     * fb_Audio. Without this latch the audio sink saw fb_Timestamp = 0
     * on every chunk, computed usec = 0 + chunk_duration ~= 96 ms,
     * and called SetClockTime(96 ms) for all 247 chunks - which is
     * exactly the "Position stuck under one second while audio played
     * fully" symptom observed in output.txt. Mirrors the same pattern
     * used by FFRunVideoChain for its own video timestamp.
     */
    struct FFTime audioTs;
    /*
     * Cached FFElement pointers for the four pipeline slots. We snapshot
     * them once at the top of the run so the per-iteration counter bumps
     * are a single struct dereference + ULONG add - no extra null checks
     * in the inner loop, no chance of the pn_Element vanishing under us
     * mid-iteration. Any slot that lacks an FFElement (NewFFElementA was
     * not used, only the legacy plugin-direct path) simply gets NULL and
     * we skip the bump for that slot; nothing else changes.
     */
    struct FFElement *srcElem;
    struct FFElement *demuxElem;
    struct FFElement *codecElem;
    struct FFElement *sinkElem;

    /* Level meter (FFLevelMeterAdd) only runs at debug log level. */
    debug = (UBYTE)FF_LOG_ON(base, FFLOG_DEBUG);
    level.lm_Frames = 0;
    level.lm_SumAbs = 0;
    level.lm_Window = 0;
    level.lm_Peak = 0;
    level.lm_Pad = 0;

    FF_TRACE((base, "pipeline", "audio chain enter pipe=%lx src=%lx"
        " demux=%lx codec=%lx sink=%lx", (ULONG)pipe,
        (ULONG)pipe->pn_Source.pn_Instance, (ULONG)pipe->pn_Demux.pn_Instance,
        (ULONG)pipe->pn_Codec.pn_Instance, (ULONG)pipe->pn_Sink.pn_Instance));

    if (pipe->pn_Source.pn_Instance == NULL ||
        pipe->pn_Demux.pn_Instance == NULL ||
        pipe->pn_Codec.pn_Instance == NULL ||
        pipe->pn_Sink.pn_Instance == NULL) {
        FFLogError(base, "pipeline", "audio chain aborted:"
            " a pipeline node has no instance");
        return -1;
    }

    raw = FFBufferAlloc(&base->fb_Host, pipe->p_RingSize);
    /*
     * The demux packet buffer also carries video packets now (router),
     * and a video keyframe can be far larger than the audio ring (a
     * 720x486 QuickTime RLE keyframe is ~512 KB). Size it like the
     * video chain's buffers when a video stream is routed.
     */
    pktSize = pipe->p_RingSize;
    if (pipe->p_VideoStream >= 0 && pktSize < FF_VIDEO_PKT_MAX) {
        pktSize = FF_VIDEO_PKT_MAX;
    }
    pcm = FFBufferAlloc(&base->fb_Host, pktSize);
    out = FFBufferAlloc(&base->fb_Host, pipe->p_RingSize);

    if (raw == NULL || pcm == NULL || out == NULL) {
        FFLogError(base, "pipeline", "audio chain aborted: buffer alloc"
            " failed ringSize=%ld pkt=%lu raw=%lx pcm=%lx out=%lx",
            pipe->p_RingSize, pktSize,
            (ULONG)raw, (ULONG)pcm, (ULONG)out);
        FFBufferFree(&base->fb_Host, raw);
        FFBufferFree(&base->fb_Host, pcm);
        FFBufferFree(&base->fb_Host, out);
        return -1;
    }

    err = 0;
    nSrc = 0;
    nDemuxPush = 0;
    nEmptyPull = 0;
    srcEof = 0;
    audioDead = 0;
    drain = 0;
    nDemuxPull = 0;
    nCodecPush = 0;
    nCodecPull = 0;
    nSink = 0;
    sinkBytes = 0;
    audioDone = 0;
    FFTIME_SET_NONE(&audioTs);

    /*
     * Snapshot the four FFElement slots once. NewFFElementA wires
     * pn_Element when the host built the pipeline via the graph API; the
     * legacy direct-plugin path used by some tests leaves it NULL, in
     * which case we simply skip the stats bump for that slot.
     */
    srcElem   = pipe->pn_Source.pn_Element;
    demuxElem = pipe->pn_Demux.pn_Element;
    codecElem = pipe->pn_Codec.pn_Element;
    sinkElem  = pipe->pn_Sink.pn_Element;

    FFLogDebug(base, "pipeline", "start ring=%ld pkt=%lu discont=%ld"
        " astream=%ld vstream=%ld codec='%s' sink='%s'",
        pipe->p_RingSize, pktSize, (LONG)pipe->p_Discont,
        (LONG)pipe->p_AudioStream, (LONG)pipe->p_VideoStream,
        (ULONG)(pipe->pn_Codec.pn_Plugin->p_Description != NULL ?
            pipe->pn_Codec.pn_Plugin->p_Description : (STRPTR)"?"),
        (ULONG)(pipe->pn_Sink.pn_Plugin->p_Description != NULL ?
            pipe->pn_Sink.pn_Plugin->p_Description : (STRPTR)"?"));

    /*
     * After a rewind, tell the audio codec the timeline jumped so it
     * drops buffered input and end-of-stream state (mpegaudio.codec
     * keeps both).
     */
    if (pipe->p_Discont != 0) {
        pipe->p_Discont = 0;
        pcm->fb_Flags = FFBF_DISCONT;
        pcm->fb_Size = 0;
        pcm->fb_Type = FFBT_EVENT;
        /*
         * Only codecs that hold data across packets (FFC_DRAIN) get
         * the empty DISCONT event: many stateless codecs do not guard
         * against an empty buffer in Push.
         */
        if (pipe->p_AudioStream >= 0 &&
            (pipe->pn_Codec.pn_Plugin->p_Caps & FFC_DRAIN) != 0) {
            (void)pipe->pn_Codec.pn_Plugin->p_Push(
                pipe->pn_Codec.pn_Instance, pcm);
        }
        /*
         * Video codecs that hold data across packets (FFC_DRAIN, e.g.
         * MPEG picture reassembly) must drop it too, or the old tail
         * is spliced onto the rewound stream.
         */
        if (pipe->p_VideoStream >= 0 &&
            pipe->pn_VideoCodec.pn_Plugin != NULL &&
            (pipe->pn_VideoCodec.pn_Plugin->p_Caps & FFC_DRAIN) != 0) {
            pcm->fb_Stream = (UWORD)pipe->p_VideoStream;
            FFTIME_SET_NONE(&pcm->fb_Timestamp);
            (void)FFVQPut(base, pipe, pcm);
            pcm->fb_Stream = 0;
        }
    }

    while (pipe->p_Stop == 0 && audioDone == 0) {
        raw->fb_Flags = 0;
        if (pipe->pn_Source.pn_Plugin->p_Pull(
                pipe->pn_Source.pn_Instance, raw) < 0) {
            FFLogWarn(base, "pipeline", "source pull error iter=%ld", nSrc);
            break;
        }
        if (raw->fb_Flags & FFBF_EOF) {
            FFLogDebug(base, "pipeline", "source EOF iter=%ld size=%ld",
                nSrc, raw->fb_Size);
            /*
             * file.source delivers the file's last chunk WITH the EOF
             * flag. It used to be dropped here, losing the end of every
             * stream. Push it (flag and all) so the demuxer both gets
             * the data and learns the stream has ended, then drain.
             */
            srcEof = 1;
            if (raw->fb_Data == NULL) {
                raw->fb_Size = 0;
            }
        }
        nSrc++;
        /* Stats: source emitted a buffer of raw->fb_Size bytes downstream. */
        if (srcElem != NULL) {
            srcElem->fe_BuffersOut++;
            srcElem->fe_BytesOut += raw->fb_Size;
        }

        if (pipe->pn_Demux.pn_Plugin->p_Push(
                pipe->pn_Demux.pn_Instance, raw) < 0) {
            FFLogError(base, "pipeline", "demux push error iter=%ld",
                nDemuxPush);
            err = -1;
            break;
        }
        nDemuxPush++;
        /* Stats: demux accepted raw->fb_Size bytes on its input pad. */
        if (demuxElem != NULL) {
            demuxElem->fe_BuffersIn++;
            demuxElem->fe_BytesIn += raw->fb_Size;
        }

        for (;;) {
            if (pipe->p_Stop != 0) {
                break;
            }
            pcm->fb_Flags = 0;
            pcm->fb_Size = pktSize;
            pcm->fb_Stream = 0;          /* single-stream demuxers: 0 */
            if (pipe->pn_Demux.pn_Plugin->p_Pull(
                    pipe->pn_Demux.pn_Instance, pcm) < 0) {
                FFLogWarn(base, "pipeline", "demux pull err iter=%ld",
                    nDemuxPull);
                break;
            }
            if (pcm->fb_Flags & FFBF_EOF) {
                FFLogDebug(base, "pipeline", "demux EOF iter=%ld", nDemuxPull);
                /*
                 * Audio demux EOF only ends the AUDIO branch. Do NOT
                 * set pipe->p_Stop here: the video chain runs in its
                 * own Process and must keep playing until its own
                 * demux EOF. For audio-only files this loop already
                 * exits via break, and FFRunVideoChain is not called.
                 * For video-only files the audio chain reaches EOF
                 * almost instantly (no audio track) and previously
                 * killed the video chain on the first frame.
                 *
                 * Latch audioDone so the OUTER while-loop also stops
                 * pumping the source: continuing to read 65 KiB
                 * chunks just to push them at an EOF'd demuxer is
                 * what produced the 170-line "Pull EOF" wallpaper in
                 * the trace, and stole CPU from the video Process.
                 */
                audioDone = 1;
                drain = 1;
                break;
            }
            if (pcm->fb_Size == 0 && srcEof != 0) {
                /* Source finished and the demuxer has nothing left. */
                audioDone = 1;
                drain = 1;
                break;
            }
            if (pcm->fb_Size == 0) {
                /*
                 * Empty packet. Stream parsers (mpegaudio.demux, ...)
                 * mean "need more input": go back and pull the source.
                 * Demuxers that read the file themselves may also skip
                 * with an empty packet, so only give up after several
                 * in a row. Looping here unconditionally hung the
                 * player on every MP3 (the parser can never progress).
                 */
                nEmptyPull++;
                if (nEmptyPull >= FF_EMPTY_PULL_MAX) {
                    nEmptyPull = 0;
                    break;
                }
                continue;
            }
            nEmptyPull = 0;
            nDemuxPull++;
            /*
             * Router: video packets go to the video chain's queue,
             * the first text subtitle stream into the cue ring, the
             * selected audio stream continues below, every other
             * stream (second audio track, data) is dropped.
             */
            if (pipe->p_SubStream >= 0 &&
                (LONG)pcm->fb_Stream == pipe->p_SubStream) {
                FFSubtitlePush(pipe, pcm);
                continue;
            }
            if (pipe->p_VideoStream >= 0 &&
                (LONG)pcm->fb_Stream == pipe->p_VideoStream) {
                if (FFVQPut(base, pipe, pcm) < 0) {
                    break;               /* stopped */
                }
                continue;
            }
            if (audioDead != 0 || pipe->p_AudioStream < 0 ||
                (LONG)pcm->fb_Stream != pipe->p_AudioStream) {
                continue;
            }
            /*
             * Latch the demuxer's audio packet timestamp before pushing
             * into the codec. pcm.codec / any future audio codec will
             * not echo this field through to its Pull output buffer,
             * so we hold it locally and re-stamp the post-codec buffer
             * below. The audio sink uses out->fb_Timestamp as the base
             * for fh_SetClockTime() and the master playback clock; if
             * the timestamp is left at zero on every chunk the clock
             * never moves past one chunk_duration and the video chain
             * (which paces against the same clock) stalls until audio
             * EOF stops re-stamping fc_BasePos.
             */
            FFTIME_COPY(&audioTs, &pcm->fb_Timestamp);
            /* Stats: demux emitted pcm->fb_Size bytes downstream. */
            if (demuxElem != NULL) {
                demuxElem->fe_BuffersOut++;
                demuxElem->fe_BytesOut += pcm->fb_Size;
            }

            if (pipe->pn_Codec.pn_Plugin->p_Push(
                    pipe->pn_Codec.pn_Instance, pcm) < 0) {
                FFLogError(base, "pipeline", "codec push err iter=%ld",
                    nCodecPush);
                err = -1;
                /*
                 * Audio codec failure aborts the audio branch only.
                 * Setting pipe->p_Stop here would also kill the video
                 * Process that may still be decoding happily.
                 */
                audioDead = 1;
                if (pipe->p_VQueue.pq_Closed != 0) {
                    audioDone = 1;
                    break;
                }
                continue;
            }
            nCodecPush++;
            /* Stats: codec accepted pcm->fb_Size bytes on its input pad. */
            if (codecElem != NULL) {
                codecElem->fe_BuffersIn++;
                codecElem->fe_BytesIn += pcm->fb_Size;
            }

            out->fb_Flags = 0;
            out->fb_Size = pipe->p_RingSize;
            if (pipe->pn_Codec.pn_Plugin->p_Pull(
                    pipe->pn_Codec.pn_Instance, out) < 0) {
                FFLogError(base, "pipeline", "codec pull err iter=%ld",
                    nCodecPull);
                err = -1;
                audioDead = 1;
                if (pipe->p_VQueue.pq_Closed != 0) {
                    audioDone = 1;
                    break;
                }
                continue;
            }
            nCodecPull++;
            /*
             * Re-stamp the codec output buffer with the upstream
             * timestamp we latched above. AudioSinkPush reads this
             * to compute usec = fb_Timestamp + chunk_duration and
             * advances the master clock; without this assignment all
             * 247 chunks of an Amigaball.CDXL playback ended up
             * publishing the same ~96 ms clock value, which both
             * froze the inspector Position display and starved the
             * video chain's pacing loop.
             */
            FFTIME_COPY(&out->fb_Timestamp, &audioTs);
            /*
             * Audio track disabled: still decode and play (silence) so
             * the sink keeps driving the master clock for video.
             */
            if (pipe->p_AudioOff != 0 && out->fb_Data != NULL &&
                out->fb_Size != 0) {
                FFFillBytes(out->fb_Data, out->fb_Size, 0);
            }
            /* Stats: codec emitted out->fb_Size bytes downstream. */
            if (codecElem != NULL) {
                codecElem->fe_BuffersOut++;
                codecElem->fe_BytesOut += out->fb_Size;
            }

            if (pipe->pn_Sink.pn_Plugin->p_Push(
                    pipe->pn_Sink.pn_Instance, out) < 0) {
                FFLogError(base, "pipeline", "sink push err iter=%ld"
                    " size=%ld", nSink, out->fb_Size);
                err = -1;
                audioDead = 1;
                if (pipe->p_VQueue.pq_Closed != 0) {
                    audioDone = 1;
                    break;
                }
                continue;
            }
            sinkBytes += out->fb_Size;
            nSink++;
            if (debug) {
                FFLevelMeterAdd(base, &level, out);
            }
            if (pipe->pn_Visual.pn_Instance != NULL) {
                FFVisTap(pipe, out);
            }
            /* Stats: sink accepted out->fb_Size bytes for playback. */
            if (sinkElem != NULL) {
                sinkElem->fe_BuffersIn++;
                sinkElem->fe_BytesIn += out->fb_Size;
            }
        }

        if (pipe->p_Stop != 0 || audioDone != 0) {
            break;
        }
    }

    /*
     * End of stream: tell the codec, then pull until it has emitted
     * everything it still holds (mpegaudio.codec keeps a few KB of
     * compressed input queued). Only for FFC_DRAIN codecs: stateless
     * ones have nothing left and may not guard an empty Push.
     * Bounded so a codec that never reports empty cannot hang us.
     */
    if (drain != 0 && err == 0 && pipe->p_Stop == 0 &&
        audioDead == 0 && pipe->p_AudioStream >= 0 &&
        (pipe->pn_Codec.pn_Plugin->p_Caps & FFC_DRAIN) != 0) {
        pcm->fb_Flags = FFBF_EOF;
        pcm->fb_Size = 0;
        (void)pipe->pn_Codec.pn_Plugin->p_Push(
            pipe->pn_Codec.pn_Instance, pcm);
        for (nDrain = 0; nDrain < 256 && pipe->p_Stop == 0; nDrain++) {
            out->fb_Flags = 0;
            out->fb_Size = pipe->p_RingSize;
            if (pipe->pn_Codec.pn_Plugin->p_Pull(
                    pipe->pn_Codec.pn_Instance, out) < 0) {
                break;
            }
            if (out->fb_Size == 0) {
                break;
            }
            out->fb_Flags &= ~FFBF_EOF;
            FFTIME_COPY(&out->fb_Timestamp, &audioTs);
            if (pipe->pn_Sink.pn_Plugin->p_Push(
                    pipe->pn_Sink.pn_Instance, out) < 0) {
                break;
            }
            sinkBytes += out->fb_Size;
            nSink++;
        }
    }

    if (pipe->pn_Sink.pn_Plugin->p_Push != NULL) {
        out->fb_Flags = FFBF_EOF;
        out->fb_Size = 0;
        pipe->pn_Sink.pn_Plugin->p_Push(pipe->pn_Sink.pn_Instance, out);
    }

    FFLogDebug(base, "pipeline",
        "done err=%ld src=%ld demuxPush=%ld demuxPull=%ld"
        " codecPush=%ld codecPull=%ld sink=%ld sinkBytes=%ld",
        err, nSrc, nDemuxPush, nDemuxPull,
        nCodecPush, nCodecPull, nSink, sinkBytes);

    FFBufferFree(&base->fb_Host, raw);
    FFBufferFree(&base->fb_Host, pcm);
    FFBufferFree(&base->fb_Host, out);

    FF_TRACE((base, "pipeline", "audio chain buffers freed err=%ld", err));

    return err;
}

/*
 * Run the audio chain above normal priority. Every FastForward process
 * used to sit at 0 alongside the host application, so with the CPU
 * saturated by video decode Exec round-robined them and the audio
 * decode waited behind 80+ ms video frames: Paula's queue ran dry and
 * the sound spluttered. The audio chain is self-limiting - it sleeps in
 * the sink's WaitIO whenever Paula's queue is full - so a raised
 * priority only buys it the CPU it needs, never more.
 */
#define FF_AUDIO_CHAIN_PRI 2

static LONG
FFRunAudioChain(struct FastForwardBase *base, struct FFPipeline *pipe)
{
    struct Task *me;
    BYTE oldPri;
    LONG rc;

    me = FindTask(NULL);
    oldPri = SetTaskPri(me, FF_AUDIO_CHAIN_PRI);
    rc = FFRunAudioChainInner(base, pipe);
    SetTaskPri(me, (LONG)oldPri);
    return rc;
}

/*
 * Video chain profiling (debug log only): microseconds from the chain's
 * own timer request via TR_GETSYSTIME, low 32 bits (differences wrap
 * cleanly). Returns 0 when no timer is open.
 */
static ULONG
FFVNowUs(struct timerequest *req)
{
    if (req == NULL) {
        return 0UL;
    }
    req->tr_node.io_Command = TR_GETSYSTIME;
    DoIO((struct IORequest *)req);
    return (ULONG)req->tr_time.tv_secs * 1000000UL +
        (ULONG)req->tr_time.tv_micro;
}

/*
 * Video quality of service. vLag is how late the last frame was when it
 * reached the sink. Decoding, not rendering, is the expensive part on a
 * 68k, so the chain sheds load before the codec rather than letting the
 * sink throw away frames that were already paid for:
 *
 *   lag > FF_VQOS_HURRY_US   packets go to the codec with FFBF_HURRY,
 *                            which lets it skip unreferenced pictures.
 *   lag > FF_VQOS_DROP_US    a stream whose demuxer marks keyframes
 *                            drops packets until a keyframe that is not
 *                            itself too late. Without keyframe marks,
 *                            frames are flagged FFBF_RENDER_OPTIONAL so
 *                            the sink may skip drawing them.
 */
#define FF_VQOS_HURRY_US   80000UL
#define FF_VQOS_DROP_US   250000UL
/*
 * Dropping to a keyframe needs keyframes that actually recur: two seen
 * at most this far apart. QuickTime RLE marks only its first frame, and
 * waiting for a second one dropped the whole clip.
 */
#define FF_VQOS_MAXGOP_US 2000000UL
/* Give up dropping (and stop trying) when no keyframe comes this soon. */
#define FF_VQOS_GIVEUP_US 4000000UL

static LONG
FFRunVideoChain(struct FastForwardBase *base, struct FFPipeline *pipe)
{
    struct FFBuffer *pkt;
    struct FFBuffer *out;
    LONG err;
    ULONG nDemuxPull;
    ULONG nCodecPush;
    ULONG nCodecPull;
    ULONG nSinkPush;
    ULONG nPaced;
    ULONG vidBufSize;
    ULONG ringSize;
    struct FFTime frameTs;
    struct FFTime outTs;
    UBYTE vEof;
    struct FFTime nowTs;
    UBYTE more;
    LONG rc;
    UBYTE debug;
    struct FFClock *clock;
    /* Quality of service (see FF_VQOS_*). */
    ULONG vLag;
    ULONG pktLate;
    UBYTE vWasOff;       /* track was disabled: resume at a key */
    UBYTE pktGop;        /* this drop has run longer than a GOP */
    UBYTE vKeyAware;     /* keyframes recur closely: may drop to one */
    UBYTE vKeyGiveUp;    /* a drop waited too long: never drop again */
    UBYTE vDropping;
    ULONG vKeySeen;
    struct FFTime vLastKeyTs;
    struct FFTime vDropStartTs;  /* stream time the current drop began */
    ULONG nQosDrop;
    ULONG nHurry;
    ULONG nQosDropTotal;
    ULONG nHurryTotal;
    /*
     * Per-Process timer.device handle used purely for paced waits
     * inside this video chain. FFRunVideoChain runs as a sub-Process
     * spawned by FFPipelineRun, *not* on the task that called
     * FFClockCreate. The clock's own MsgPort had its mp_SigBit
     * allocated in (and mp_SigTask pointing at) the owner task, so
     * when timer.device replied to a TR_ADDREQUEST issued via that
     * port it signalled the owner, not this Process - and Wait()
     * here blocked forever on a bit that was never set in our task's
     * signal mask. (Observed in output.txt as the video chain
     * pulling exactly two frames - the first at ts=0 which skips
     * pacing, the second at ts=96689 us which entered the wait and
     * never came back, while audio happily drained all 247 chunks.)
     * Open a dedicated timer here so SendIO+Wait reply path is
     * routed to the Process that's actually waiting.
     */
    struct MsgPort *vTimerPort;
    struct timerequest *vTimerReq;
    LONG vTimerOpen;
    /* Debug profiling: time spent per stage, reported every 25 frames. */
    ULONG tMark;
    ULONG tNow;
    ULONG tDec;
    ULONG tWait;
    ULONG tSink;
    ULONG tWall;
    ULONG nLate;
    ULONG nWin;

    debug = (UBYTE)FF_LOG_ON(base, FFLOG_DEBUG);
    FF_TRACE((base, "pipeline", "video chain enter pipe=%lx", (ULONG)pipe));

    if (base == NULL || pipe == NULL) {
        return -1;
    }
    if (pipe->p_VideoStream < 0 ||
        pipe->pn_VideoCodec.pn_Instance == NULL ||
        pipe->pn_VideoSink.pn_Instance == NULL) {
        pipe->p_VQueue.pq_Closed = 1;
        FFLogWarn(base, "pipeline",
            "video chain missing node stream=%ld codec=%lx sink=%lx",
            pipe->p_VideoStream,
            (ULONG)pipe->pn_VideoCodec.pn_Instance,
            (ULONG)pipe->pn_VideoSink.pn_Instance);
        return -1;
    }

    /*
     * Video buffers must be sized for the decoded frame, not the
     * generic audio ring. A 320x240 RGB24 frame is 320*240*3 =
     * 230400 bytes, well past the default 65536 audio ring. Most
     * QuickTime clips today are at most 640x480 = 1.2 MiB at 32bpp;
     * size both pkt and out for that worst case. CvidPull / SVQ1Pull
     * compare fb_Size to their decoded byte count and return -1 if
     * the buffer is too small, so under-sizing here is what made
     * the video chain silently fail on the very first Pull.
     *
     * pkt also needs enough room for the compressed packet, which
     * for B-frame heavy streams can occasionally exceed the
     * default ring. Use the same generous size so demux Pull never
     * has to skip a too-big packet.
     */
    ringSize = pipe->p_RingSize;
    vidBufSize = 640UL * 480UL * 4UL;  /* RGB32 worst case */
    if (ringSize > vidBufSize) {
        vidBufSize = ringSize;
    }
    pkt = FFBufferAlloc(&base->fb_Host, vidBufSize);
    /*
     * The decoded frame can be far larger than 640x480: a 720p I420
     * frame (1.4 MB) or RGB32 frame (3.7 MB) did not fit, so those
     * streams failed on the first Pull. Size `out' from the stream's
     * dimensions when the demuxer knows them, falling back to the
     * old size if that much memory is not free.
     */
    out = NULL;
    {
        ULONG frameBytes;

        frameBytes = FFVideoFrameBytes(pipe);
        if (frameBytes > vidBufSize) {
            out = FFBufferAlloc(&base->fb_Host, frameBytes);
            if (out != NULL) {
                vidBufSize = frameBytes;
            }
        }
    }
    if (out == NULL) {
        out = FFBufferAlloc(&base->fb_Host, vidBufSize);
    }
    FF_TRACE((base, "pipeline",
        "video chain alloc pkt=%lx out=%lx capacity=%lu",
        (ULONG)pkt, (ULONG)out, vidBufSize));
    if (pkt == NULL || out == NULL) {
        pipe->p_VQueue.pq_Closed = 1;
        FFBufferFree(&base->fb_Host, pkt);
        FFBufferFree(&base->fb_Host, out);
        FFLogError(base, "pipeline",
            "video chain buffer alloc failed size=%lu", vidBufSize);
        return -1;
    }

    err = 0;
    vLag = 0;
    pktLate = 0;
    vWasOff = 0;
    vKeyAware = 0;
    vKeyGiveUp = 0;
    vDropping = 0;
    vKeySeen = 0;
    FFTIME_SET_NONE(&vLastKeyTs);
    FFTIME_SET_NONE(&vDropStartTs);
    nQosDrop = 0;
    nHurry = 0;
    nQosDropTotal = 0;
    nHurryTotal = 0;
    nDemuxPull = 0;
    nCodecPush = 0;
    nCodecPull = 0;
    nSinkPush = 0;
    vEof = 0;
    nPaced = 0;
    vTimerPort = NULL;
    vTimerReq = NULL;
    vTimerOpen = -1;
    /*
     * Resolve the graph clock once. The audio sink advances it via
     * fh_SetClockTime as samples drain, so we can pace video frames
     * against the master timeline by Wait()'ing until clock catches
     * up to each frame's fb_Timestamp. Without this loop the video
     * Process consumed all 247 frames in a single decode burst and
     * the sink dropped most of them (the output trace showed
     * "vchain done dPull=247 sPush=247" inside one second). A NULL
     * clock means we lost the graph back-pointer somewhere upstream;
     * fall back to running flat-out so audio-only mistakes do not
     * silently dead-lock the video Process.
     */
    clock = (pipe->p_Graph != NULL) ? pipe->p_Graph->fg_Clock : NULL;
    /*
     * FFGraphRun refreshes p_Graph and every instance's fi_Clock just
     * before calling FFPipelineRun(), but keep this local fallback too:
     * the video chain is intentionally a separate Process and should
     * still pace against the movie clock if a future caller enters
     * FFPipelineRun() directly or a custom graph builder omits p_Graph.
     */
    if (clock == NULL && pipe->pn_VideoSink.pn_Instance != NULL) {
        clock = pipe->pn_VideoSink.pn_Instance->fi_Clock;
    }
    if (clock == NULL && pipe->pn_VideoCodec.pn_Instance != NULL) {
        clock = pipe->pn_VideoCodec.pn_Instance->fi_Clock;
    }
    if (clock == NULL && pipe->pn_VideoDemux.pn_Instance != NULL) {
        clock = pipe->pn_VideoDemux.pn_Instance->fi_Clock;
    }

    /*
     * Allocate the per-Process pacing timer. CreateMsgPort allocates
     * a signal bit in *this* Process, so the reply Signal() from
     * timer.device will set a bit our Wait() can actually see. If
     * any of the three steps fail we leave vTimerReq NULL and the
     * pacing loop below falls back to "run flat-out" rather than
     * dead-locking on FFClockGetTime polls. CDXL Amigaball is a
     * pathological case (5-ish frames over the whole clip) so even
     * flat-out is preferable to no playback.
     */
    vTimerPort = CreateMsgPort();
    if (vTimerPort != NULL) {
        vTimerReq = (struct timerequest *)CreateIORequest(vTimerPort,
            sizeof(struct timerequest));
        if (vTimerReq != NULL) {
            vTimerOpen = OpenDevice((STRPTR)TIMERNAME,
                UNIT_MICROHZ, (struct IORequest *)vTimerReq, 0);
            if (vTimerOpen != 0) {
                DeleteIORequest((struct IORequest *)vTimerReq);
                vTimerReq = NULL;
                DeleteMsgPort(vTimerPort);
                vTimerPort = NULL;
            }
        } else {
            DeleteMsgPort(vTimerPort);
            vTimerPort = NULL;
        }
    }
    FF_TRACE((base, "pipeline", "video chain timer port=%lx req=%lx"
        " open=%ld clock=%lx", (ULONG)vTimerPort, (ULONG)vTimerReq,
        vTimerOpen, (ULONG)clock));
    tDec = 0;
    tWait = 0;
    tSink = 0;
    nLate = 0;
    nWin = 0;
    tWall = debug ? FFVNowUs(vTimerReq) : 0UL;
    tMark = tWall;
    while (pipe->p_Stop == 0) {
        /* Next video packet from the router (phase 2: no own demuxer). */
        rc = FFVQGet(base, pipe, pkt);
        if (rc < 0) {
            break;                       /* stopped */
        }
        if (rc == 0) {
            FFLogDebug(base, "pipeline", "video EOF packets=%lu", nDemuxPull);
            if (vEof != 0 ||
                (pipe->pn_VideoCodec.pn_Plugin->p_Caps & FFC_DRAIN) == 0) {
                break;
            }
            /*
             * Drain: hand the codec an empty EOF packet so a codec that
             * reassembles or reorders (MPEG video) emits what it holds.
             */
            vEof = 1;
            pkt->fb_Size = 0;
            pkt->fb_Flags = FFBF_EOF;
            pkt->fb_Type = FFBT_EVENT;
            FFTIME_SET_NONE(&pkt->fb_Timestamp);
        } else {
            nDemuxPull++;
            /*
             * Video track disabled: skip decoding entirely. Coming back
             * on, wait for a keyframe so the decoder has a reference.
             */
            if (pipe->p_VideoOff != 0) {
                vWasOff = 1;
                continue;
            }
            if (vWasOff != 0) {
                if ((pkt->fb_Flags & FFBF_KEYFRAME) == 0) {
                    continue;
                }
                vWasOff = 0;
                vLag = 0;
                vDropping = 0;
            }
            /* Quality of service: shed decode work when behind. */
            if (pkt->fb_Flags & FFBF_DISCONT) {
                vLag = 0;
                vDropping = 0;
            }
            if ((pkt->fb_Flags & FFBF_KEYFRAME) != 0 &&
                !FFTIME_IS_NONE(&pkt->fb_Timestamp)) {
                if (vKeySeen != 0 && vKeyGiveUp == 0 &&
                    FFTIME_CMP(&pkt->fb_Timestamp, &vLastKeyTs) > 0) {
                    struct FFTime g;

                    FFTIME_SUB(&g, &pkt->fb_Timestamp, &vLastKeyTs);
                    vKeyAware = (UBYTE)(FFTIME_USEC_SAT(&g) <=
                        FF_VQOS_MAXGOP_US);
                }
                vKeySeen++;
                FFTIME_COPY(&vLastKeyTs, &pkt->fb_Timestamp);
            }
            /*
             * Measured from where the drop began, not the last keyframe:
             * late keyframes are dropped too and would otherwise keep
             * restarting the give-up timer.
             */
            if (vDropping != 0 && !FFTIME_IS_NONE(&pkt->fb_Timestamp) &&
                !FFTIME_IS_NONE(&vDropStartTs) &&
                FFTIME_CMP(&pkt->fb_Timestamp, &vDropStartTs) > 0) {
                struct FFTime g;

                FFTIME_SUB(&g, &pkt->fb_Timestamp, &vDropStartTs);
                if (FFTIME_USEC_SAT(&g) > FF_VQOS_GIVEUP_US) {
                    /* Keyframes stopped coming: decode on from here. */
                    vDropping = 0;
                    vKeyAware = 0;
                    vKeyGiveUp = 1;
                    vLag = 0;
                    FFLogDebug(base, "pipeline",
                        "vqos give-up ts=%lu lag=%lu late=%lu key=%lu",
                        FFTIME_USEC_SAT(&pkt->fb_Timestamp), vLag, pktLate,
                        (ULONG)((pkt->fb_Flags & FFBF_KEYFRAME) != 0));
                }
            }
            if (vKeyAware != 0 && vLag > FF_VQOS_DROP_US && vDropping == 0) {
                vDropping = 1;
                FFTIME_COPY(&vDropStartTs, &pkt->fb_Timestamp);
                FFLogDebug(base, "pipeline",
                    "vqos drop-start ts=%lu lag=%lu late=%lu key=%lu",
                    FFTIME_USEC_SAT(&pkt->fb_Timestamp), vLag, pktLate,
                    (ULONG)((pkt->fb_Flags & FFBF_KEYFRAME) != 0));
            }
            if (vDropping != 0) {
                /*
                 * Resume at a keyframe that is still close to the
                 * clock; one already far behind (or any packet of an
                 * all-keyframe stream that is) goes too.
                 */
                pktLate = 0;
                if (clock != NULL && !FFTIME_IS_NONE(&pkt->fb_Timestamp)) {
                    FFClockGetTime(base, clock, &nowTs);
                    if (FFTIME_CMP(&pkt->fb_Timestamp, &nowTs) < 0) {
                        struct FFTime d;

                        FFTIME_SUB(&d, &nowTs, &pkt->fb_Timestamp);
                        pktLate = FFTIME_USEC_SAT(&d);
                    }
                }
                /*
                 * A keyframe also ends a drop that has already run a
                 * whole GOP: when the decoder cannot keep up even with
                 * keyframes alone, showing one per GOP beats a frozen
                 * picture.
                 */
                pktGop = 0;
                if (!FFTIME_IS_NONE(&pkt->fb_Timestamp) &&
                    !FFTIME_IS_NONE(&vDropStartTs) &&
                    FFTIME_CMP(&pkt->fb_Timestamp, &vDropStartTs) > 0) {
                    struct FFTime g;

                    FFTIME_SUB(&g, &pkt->fb_Timestamp, &vDropStartTs);
                    pktGop = (UBYTE)(FFTIME_USEC_SAT(&g) >
                        FF_VQOS_MAXGOP_US);
                }
                if ((pkt->fb_Flags & FFBF_KEYFRAME) != 0 &&
                    (pktLate <= FF_VQOS_DROP_US || pktGop != 0)) {
                    vDropping = 0;
                    vLag = 0;
                    FFLogDebug(base, "pipeline",
                        "vqos resume ts=%lu lag=%lu late=%lu key=%lu",
                        FFTIME_USEC_SAT(&pkt->fb_Timestamp), vLag, pktLate,
                        (ULONG)((pkt->fb_Flags & FFBF_KEYFRAME) != 0));
                } else {
                    nQosDrop++;
                    nQosDropTotal++;
                    continue;
                }
            }
            if (vLag > FF_VQOS_HURRY_US) {
                pkt->fb_Flags |= FFBF_HURRY;
                nHurry++;
                nHurryTotal++;
            }
        }
        /*
         * Latch the demuxer's frame timestamp before pushing into the
         * codec. cdxl.codec / cvid / svq1 emit a fresh fb_Video into
         * the output buffer via CopyMem on Pull and do not propagate
         * fb_Timestamp themselves (timing is the chain's job, not the
         * codec's). Forwarding it through frameTs lets the sink make
         * a drop-late decision and lets the FFClockWait below pace
         * presentation against the master clock - which is what
         * keeps the video-only file from blasting through every
         * frame in a single decode burst.
         */
        FFTIME_COPY(&frameTs, &pkt->fb_Timestamp);
        if (debug) {
            tMark = FFVNowUs(vTimerReq);
        }
        rc = pipe->pn_VideoCodec.pn_Plugin->p_Push(
            pipe->pn_VideoCodec.pn_Instance, pkt);
        if (rc < 0) {
            FFLogError(base, "pipeline",
                "video codec push error iter=%lu size=%lu",
                nCodecPush, pkt->fb_Size);
            err = -1;
            break;
        }
        nCodecPush++;
        /*
         * One packet may decode to several frames (raw MPEG video is
         * handed over in chunks): keep pulling while the codec sets
         * FFBF_MORE.
         */
        for (;;) {
        out->fb_Flags = 0;
        out->fb_Size = vidBufSize;
        FFTIME_SET_NONE(&out->fb_Timestamp);
        rc = pipe->pn_VideoCodec.pn_Plugin->p_Pull(
            pipe->pn_VideoCodec.pn_Instance, out);
        if (rc < 0) {
            FFLogError(base, "pipeline",
                "video codec pull error iter=%lu", nCodecPull);
            err = -1;
            break;
        }
        nCodecPull++;
        if (debug) {
            tNow = FFVNowUs(vTimerReq);
            tDec += tNow - tMark;
            tMark = tNow;
        }
        more = (UBYTE)((out->fb_Flags & FFBF_MORE) != 0);
        out->fb_Flags &= ~FFBF_MORE;
        if (out->fb_Size == 0) {
            if (more != 0) {
                continue;
            }
            break;
        }
        /*
         * The packet's timestamp wins; a codec stamps its own only for
         * streams without container timing (raw MPEG video).
         */
        if (!FFTIME_IS_NONE(&frameTs) || FFTIME_IS_NONE(&out->fb_Timestamp)) {
            FFTIME_COPY(&out->fb_Timestamp, &frameTs);
        }
        FFTIME_COPY(&outTs, &out->fb_Timestamp);
        /*
         * Pace presentation against the master clock. The audio sink
         * advances the clock by one PCM chunk's worth of microseconds
         * per CMD_WRITE, so frameTs > clock_now means "this frame
         * should not appear until the audio reaches that point in
         * the timeline". The wait below uses *this* Process's own
         * timer port (allocated above) and breaks every 50 ms so a
         * user-initiated stop (which raises pipe->p_Stop without
         * sending SIGBREAKF_CTRL_C to this Process) is observed in
         * good time. A NULL clock or NULL vTimerReq skips pacing and
         * runs flat-out: the original FFClockWait path was tried but
         * dead-locked because the clock's MsgPort lived on the owner
         * task, not on this Process - see vTimerPort comment above.
         */
        if (clock != NULL && vTimerReq != NULL && !FFTIME_IS_NONE(&outTs)) {
            ULONG delta;
            ULONG signals;
            struct FFTime d;

            FFClockGetTime(base, clock, &nowTs);
            if (FFTIME_CMP(&outTs, &nowTs) <= 0) {
                nLate++;
                FFTIME_SUB(&d, &nowTs, &outTs);
                vLag = FFTIME_USEC_SAT(&d);
                /*
                 * Far behind with no keyframes to skip to: the sink
                 * may skip drawing (it still shows one in a few).
                 */
                if (vKeyAware == 0 && vLag > FF_VQOS_DROP_US) {
                    out->fb_Flags |= FFBF_RENDER_OPTIONAL;
                }
            } else {
                vLag = 0;
            }
            while (pipe->p_Stop == 0 && FFTIME_CMP(&outTs, &nowTs) > 0) {
                FFTIME_SUB(&d, &outTs, &nowTs);
                delta = FFTIME_USEC_SAT(&d);
                if (delta > 50000UL) {
                    delta = 50000UL;
                }
                vTimerReq->tr_node.io_Command = TR_ADDREQUEST;
                vTimerReq->tr_time.tv_secs = 0;
                vTimerReq->tr_time.tv_micro = delta;
                SendIO((struct IORequest *)vTimerReq);
                signals = Wait((1L << vTimerPort->mp_SigBit) |
                    SIGBREAKF_CTRL_C);
                /*
                 * Abort the queued request whether we woke for the
                 * timer or for CTRL-C. AbortIO is harmless when the
                 * request has already completed (CheckIO non-NULL),
                 * but we still need the WaitIO to remove the message
                 * from our port and reclaim the IORequest before
                 * sending it again next iteration.
                 */
                if (CheckIO((struct IORequest *)vTimerReq) == NULL) {
                    AbortIO((struct IORequest *)vTimerReq);
                }
                WaitIO((struct IORequest *)vTimerReq);
                if (signals & SIGBREAKF_CTRL_C) {
                    pipe->p_Stop = 1;
                    break;
                }
                FFClockGetTime(base, clock, &nowTs);
            }
            nPaced++;
            if (pipe->p_Stop != 0) {
                break;
            }
        }
        if (debug) {
            tNow = FFVNowUs(vTimerReq);
            tWait += tNow - tMark;
            tMark = tNow;
        }
        /*
         * Under p_TargetLock so a detach (iconify) cannot close the
         * window under a frame being drawn. Detached: the frame was
         * decoded and paced, now it is dropped.
         */
        ObtainSemaphore(&pipe->p_TargetLock);
        if ((pipe->p_Detached & FFPD_VIDEO) != 0) {
            rc = 0;
        } else {
            rc = pipe->pn_VideoSink.pn_Plugin->p_Push(
                pipe->pn_VideoSink.pn_Instance, out);
        }
        ReleaseSemaphore(&pipe->p_TargetLock);
        if (debug) {
            tNow = FFVNowUs(vTimerReq);
            tSink += tNow - tMark;
            tMark = tNow;
            nWin++;
            if (nWin >= 25UL) {
                FFLogDebug(base, "pipeline", "vprof frames=%lu per-frame"
                    " decode=%lums sink=%lums wait=%lums late=%lu/%lu"
                    " lag=%lums qosdrop=%lu hurry=%lu fps=%lu.%lu",
                    nSinkPush + 1UL,
                    tDec / nWin / 1000UL, tSink / nWin / 1000UL,
                    tWait / nWin / 1000UL, nLate, nWin,
                    vLag / 1000UL, nQosDrop, nHurry,
                    (tNow - tWall) ? (nWin * 1000000UL) / (tNow - tWall)
                        : 0UL,
                    (tNow - tWall) ? ((nWin * 10000000UL) / (tNow - tWall))
                        % 10UL : 0UL);
                tDec = 0;
                tWait = 0;
                tSink = 0;
                nLate = 0;
                nWin = 0;
                nQosDrop = 0;
                nHurry = 0;
                tWall = tNow;
            }
        }
        if (rc < 0) {
            FFLogError(base, "pipeline",
                "video sink push error iter=%lu", nSinkPush);
            err = -1;
            break;
        }
        nSinkPush++;
        if (nSinkPush == 1) {
            FFPipelineAnnounceFormat(base, pipe, out->fb_Video.vf_Width,
                out->fb_Video.vf_Height);
        }
        if (more == 0) {
            break;
        }
        }
        if (err != 0 || pipe->p_Stop != 0 || vEof != 0) {
            break;
        }
    }

    /* Tell the router to stop queueing; it drops video from now on. */
    pipe->p_VQueue.pq_Closed = 1;

    if (pipe->pn_VideoSink.pn_Plugin->p_Push != NULL) {
        out->fb_Flags = FFBF_EOF;
        out->fb_Size = 0;
        pipe->pn_VideoSink.pn_Plugin->p_Push(
            pipe->pn_VideoSink.pn_Instance, out);
    }

    FFLogDebug(base, "pipeline",
        "video done err=%ld dPull=%lu cPush=%lu cPull=%lu sPush=%lu"
        " paced=%lu qosdrop=%lu hurry=%lu keyaware=%lu",
        err, nDemuxPull, nCodecPush, nCodecPull, nSinkPush,
        nPaced, nQosDropTotal, nHurryTotal, (ULONG)vKeyAware);

    FFBufferFree(&base->fb_Host, pkt);
    FFBufferFree(&base->fb_Host, out);
    /*
     * Tear the per-Process pacing timer down in reverse-creation
     * order: close the device first (it may still be holding the
     * IORequest's io_Device pointer), then dispose of the request,
     * then the port. CheckIO/AbortIO/WaitIO in the pacing loop
     * already guarantees the request is no longer pending.
     */
    if (vTimerReq != NULL && vTimerOpen == 0) {
        CloseDevice((struct IORequest *)vTimerReq);
    }
    if (vTimerReq != NULL) {
        DeleteIORequest((struct IORequest *)vTimerReq);
        vTimerReq = NULL;
    }
    if (vTimerPort != NULL) {
        DeleteMsgPort(vTimerPort);
        vTimerPort = NULL;
    }
    FF_TRACE((base, "pipeline", "video chain buffers freed err=%ld", err));
    return err;
}

/*
 * Stream enumeration (ABI v1). A demuxer without p_QueryFormat, or one
 * that does not answer FFT_StreamCount, is one audio stream (index 0).
 */
static ULONG
FFDemuxStreamCount(struct FFPipelineNode *demux)
{
    struct TagItem q[2];
    ULONG count;

    if (demux == NULL || demux->pn_Instance == NULL ||
        demux->pn_Plugin == NULL || demux->pn_Plugin->p_QueryFormat == NULL) {
        return 1UL;
    }
    count = 0;
    q[0].ti_Tag = FFT_StreamCount;
    q[0].ti_Data = (ULONG)&count;
    q[1].ti_Tag = TAG_DONE;
    q[1].ti_Data = 0;
    if (demux->pn_Plugin->p_QueryFormat(demux->pn_Instance, q) != 0 ||
        count == 0) {
        return 1UL;
    }
    return count;
}

static void
FFLogDemuxStreams(struct FastForwardBase *base, struct FFPipelineNode *demux)
{
    struct TagItem q[4];
    ULONG count;
    ULONG i;
    ULONG kind;
    ULONG fourcc;

    if (!FF_LOG_ON(base, FFLOG_DEBUG)) {
        return;
    }
    count = FFDemuxStreamCount(demux);
    for (i = 0; i < count; i++) {
        kind = FFTK_AUDIO;
        fourcc = 0;
        if (demux->pn_Plugin->p_QueryFormat != NULL) {
            q[0].ti_Tag = FFT_StreamIndex;
            q[0].ti_Data = i;
            q[1].ti_Tag = FFT_StreamKind;
            q[1].ti_Data = (ULONG)&kind;
            q[2].ti_Tag = FFT_StreamFourCC;
            q[2].ti_Data = (ULONG)&fourcc;
            q[3].ti_Tag = TAG_DONE;
            q[3].ti_Data = 0;
            demux->pn_Plugin->p_QueryFormat(demux->pn_Instance, q);
        }
        FFLogDebug(base, "pipeline", "demux stream %ld/%ld kind=%ld"
            " fourcc=%lx", i, count, kind, fourcc);
    }
}

/*
 * Phase 2 stream selection. The demuxer is configured for all streams;
 * pick the first audio stream and the first video stream that have a
 * registered codec. A demuxer that cannot enumerate streams is one
 * audio stream (index 0) whose fourcc came back from Configure.
 *
 * On return *audio_fourcc is the chosen audio stream's fourcc (0 if
 * none), *video_fourcc likewise, and pipe->p_AudioStream /
 * p_VideoStream are set (-1 = none).
 */
static void
FFSelectStreams(struct FastForwardBase *base, struct FFPipeline *pipe,
    UBYTE is_video_container, ULONG *audio_fourcc, ULONG *video_fourcc)
{
    struct FFPipelineNode *demux;
    struct TagItem q[4];
    ULONG count;
    ULONG i;
    ULONG kind;
    ULONG fourcc;
    ULONG first_audio_fourcc;

    demux = &pipe->pn_Demux;
    pipe->p_AudioStream = 0;
    pipe->p_VideoStream = -1;
    pipe->p_SubStream = -1;
    *video_fourcc = 0;
    if (demux->pn_Plugin == NULL || demux->pn_Plugin->p_QueryFormat == NULL) {
        return;                       /* legacy: stream 0, Configure fourcc */
    }
    count = FFDemuxStreamCount(demux);
    if (count <= 1 && !is_video_container) {
        return;                       /* single audio stream: as before */
    }

    pipe->p_AudioStream = -1;
    first_audio_fourcc = 0;
    for (i = 0; i < count; i++) {
        kind = 0;
        fourcc = 0;
        q[0].ti_Tag = FFT_StreamIndex;
        q[0].ti_Data = i;
        q[1].ti_Tag = FFT_StreamKind;
        q[1].ti_Data = (ULONG)&kind;
        q[2].ti_Tag = FFT_StreamFourCC;
        q[2].ti_Data = (ULONG)&fourcc;
        q[3].ti_Tag = TAG_DONE;
        q[3].ti_Data = 0;
        demux->pn_Plugin->p_QueryFormat(demux->pn_Instance, q);
        if (kind == FFTK_AUDIO && pipe->p_AudioStream < 0) {
            if (fourcc == 0 && count == 1) {
                fourcc = *audio_fourcc;   /* Configure's answer */
            }
            if (first_audio_fourcc == 0) {
                first_audio_fourcc = fourcc;
            }
            if (fourcc != 0 &&
                FFRegistryFindCodecByFourCC(base, fourcc) != NULL) {
                pipe->p_AudioStream = (LONG)i;
                *audio_fourcc = fourcc;
            }
        } else if (kind == FFTK_VIDEO && pipe->p_VideoStream < 0) {
            if (fourcc != 0 &&
                FFRegistryFindCodecByFourCC(base, fourcc) != NULL) {
                pipe->p_VideoStream = (LONG)i;
                *video_fourcc = fourcc;
            }
        } else if (kind == FFTK_SUBTITLE && pipe->p_SubStream < 0 &&
            FFSubtitleWanted(fourcc)) {
            /* Text only: decoded in-engine, no codec plugin needed. */
            pipe->p_SubStream = (LONG)i;
            pipe->p_SubFourCC = fourcc;
        }
    }
    if (pipe->p_AudioStream < 0) {
        /*
         * No decodable audio stream. An audio-only file still reports
         * the first audio fourcc so the caller's "no codec for ..."
         * error names it; a video container plays without sound.
         */
        *audio_fourcc = is_video_container ? 0UL : first_audio_fourcc;
    }

    FFLogDebug(base, "pipeline", "streams audio=%ld (%lx) video=%ld (%lx)"
        " subs=%ld (%lx)", pipe->p_AudioStream, *audio_fourcc,
        pipe->p_VideoStream, *video_fourcc,
        pipe->p_SubStream, pipe->p_SubFourCC);
}
