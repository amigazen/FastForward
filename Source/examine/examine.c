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
 * examine.c - FastForward Examine (Shell media inspector).
 *
 * Examine is a CLI tool that reports everything fastforward.library can
 * tell you about a media file without playing it: the container/demuxer,
 * the streams it carries (audio / video / subtitle), the timeline, the
 * frame geometry, the creator's metadata tags, and - crucially - which
 * of the *installed* plugins would actually be used to play the file in
 * any fastforward.library-based player. When a stream has no compatible
 * decoder installed, Examine says so and names the kind of plugin that
 * would be required.
 *
 * Design mirrors datatypes.library/Examples/DTConvert (and Source/play):
 *
 *   - The SAS/C C-runtime startup opens DOSBase and prepares the CLI
 *     command line before main() is entered.
 *   - main() uses AmigaDOS ReadArgs() (NOT argc/argv) to parse a proper
 *     ReadArgs template so the standard "?" help, multi-argument file
 *     lists and keyword forms all work the way a Shell user expects.
 *   - The library does the heavy lifting; Examine is a thin reporter.
 *
 * Inspection strategy and its honest limits
 * -----------------------------------------
 * Examine combines two public entry points to build its report:
 *
 *   1. ProbeFFMediaA() - a cheap (or, with heavy recognition, a slightly
 *      deeper) sniff that returns the container MIME, the demuxer that
 *      claimed the file, a confidence score, the duration and the set of
 *      stream kinds present (audio / video / subtitle) plus geometry and
 *      audio parameters. This is the authoritative source for "what is
 *      the container and what streams does it hold".
 *
 *   2. OpenFFMovieA(..., FFMT_AutoPlay, FALSE) - builds the real playback
 *      graph (source -> demux -> codec -> sink) without starting it. The
 *      graph builder performs the exact codec selection a player would,
 *      so afterwards we can ask the movie which concrete plugins were
 *      bound via the FFMT_Pipeline* inspector attributes and describe
 *      each element with GetFFElementAttrsA(). It also exposes the
 *      creator metadata tag list (FFMETA_*) and a refined duration /
 *      geometry / audio format.
 *
 * Two properties of the engine shape how we phrase the codec verdict:
 *
 *   - The VIDEO branch of the pipeline is only built when a video codec
 *     matching the stream's fourcc is actually installed (ff_pipeline.c
 *     tears the branch down otherwise). Therefore "container has video"
 *     plus "no video sink bound" is a reliable signal that no compatible
 *     video decoder is installed - we report it as such and suggest the
 *     plugin kind needed.
 *
 *   - The AUDIO branch deliberately falls back to "any registered codec"
 *     so the chain always opens cleanly even when the exact audio codec
 *     is missing (the demuxer then EOFs the wrong track immediately).
 *     The public Track/Movie API does not expose the per-stream codec
 *     fourcc, so Examine cannot, from outside the library, prove that
 *     the bound audio decoder is the *correct* one for the stream. We
 *     therefore report the bound audio decoder element and flag the
 *     caveat. If OpenFFMovieA() fails outright, the structured error
 *     from GetFFLastError() is surfaced - that is the definitive
 *     "this file cannot be played as installed" path.
 *
 * The installed-plugin registry is fully walkable from an application
 * via NextFFPlugin(); the PLUGINS switch dumps it grouped by kind so the
 * user can see exactly which demuxers / codecs / sinks are present and
 * cross-reference Examine's suggestions against what is installed.
 *
 * Usage:
 *     Examine file.mov                       inspect one file
 *     Examine a.wav b.avi c.mp3              inspect several
 *     Examine file.mov FULL                  add per-element detail + registry
 *     Examine file.mov QUICK                 header sniff only (no graph build)
 *     Examine PLUGINS                        list installed plugins only
 *     Examine file.mov PLUGINDIR FF:plugins  use a specific plugin directory
 *     Examine ?                              show the ReadArgs template
 */

#include <exec/types.h>
#include <exec/memory.h>
#include <exec/libraries.h>
#include <exec/execbase.h>

#include <dos/dos.h>
#include <dos/rdargs.h>

#include <proto/exec.h>
#include <proto/dos.h>

#include <libraries/fastforward.h>
#include <libraries/ffplugin.h>
#include <proto/fastforward.h>

/* ------------------------------------------------------------------ */
/* Version string (AmigaDOS Version command / $VER scanner)            */
/* ------------------------------------------------------------------ */
UBYTE *VersionString =
    (UBYTE *)"$VER: Examine 1.0 (7.6.2026) FastForward media inspector";

/* ------------------------------------------------------------------ */
/* Library bases.                                                       */
/*                                                                      */
/* SysBase / DOSBase come from the SAS/C C-runtime startup before main  */
/* runs (same convention as DTConvert and Source/play). FastForwardBase */
/* is the implicit base the #pragma libcall lines in                    */
/* <pragmas/fastforward_pragmas.h> load into A6, so it must be a global  */
/* of exactly this name.                                                 */
/* ------------------------------------------------------------------ */
extern struct ExecBase   *SysBase;
extern struct DosLibrary *DOSBase;

struct Library *FastForwardBase = NULL;

/* ------------------------------------------------------------------ */
/* ReadArgs template                                                    */
/* ------------------------------------------------------------------ */
#define TEMPLATE "FILE/M,FULL/S,QUICK/S,PLUGINS/S,PLUGINDIR/K"

#define OPT_FILE       0   /* (STRPTR *) NULL-terminated array (/M)  */
#define OPT_FULL       1   /* (BOOL) verbose: element detail + list  */
#define OPT_QUICK      2   /* (BOOL) probe only, do not open movie   */
#define OPT_PLUGINS    3   /* (BOOL) dump installed plugin registry  */
#define OPT_PLUGINDIR  4   /* (STRPTR) plugin directory override     */
#define OPT_COUNT      5

/* Engine version Examine asks OpenLibrary() for. */
#define EXAMINE_FFVERSION  FF_API_VERSION

/* ------------------------------------------------------------------ */
/* Small string helpers (self-contained, app-side).                    */
/* ------------------------------------------------------------------ */
static ULONG
ExStrLen(CONST_STRPTR s)
{
    ULONG n;

    n = 0;
    if (s != NULL) {
        while (s[n] != '\0') {
            n++;
        }
    }
    return n;
}

static LONG
ExToLower(LONG c)
{
    if (c >= 'A' && c <= 'Z') {
        return c + ('a' - 'A');
    }
    return c;
}

static LONG
ExStrEqNoCase(CONST_STRPTR a, CONST_STRPTR b)
{
    if (a == NULL || b == NULL) {
        return 0;
    }
    while (*a != '\0' && *b != '\0') {
        if (ExToLower((LONG)(UBYTE)*a) != ExToLower((LONG)(UBYTE)*b)) {
            return 0;
        }
        a++;
        b++;
    }
    return (*a == '\0' && *b == '\0');
}

/* ------------------------------------------------------------------ */
/* Pretty-printers                                                      */
/* ------------------------------------------------------------------ */

/*
 * Print an FFTime duration (microseconds) as H:MM:SS.cc. A zero or
 * FFTIME_NONE duration is reported as "unknown" because demuxers that
 * cannot seek often cannot report a length either. MulDivFFTime keeps
 * this strictly C89 (no 64-bit types) and correct past 71 minutes.
 */
static void
ExPrintDuration(const struct FFTime *t)
{
    struct FFTime q;
    ULONG totalsec;
    ULONG hours;
    ULONG mins;
    ULONG secs;
    ULONG cs;

    if (t == NULL || FFTIME_IS_NONE(t) || FFTIME_IS_ZERO(t) ||
        FFTIME_IS_NEG(t)) {
        Printf("unknown");
        return;
    }

    MulDivFFTime(&q, t, 1UL, FF_USEC_PER_SEC);
    totalsec = FFTIME_USEC_SAT(&q);
    MulDivFFTime(&q, t, 1UL, 10000UL);
    cs = FFTIME_USEC_SAT(&q) % 100UL;

    hours = totalsec / 3600UL;
    mins = (totalsec / 60UL) % 60UL;
    secs = totalsec % 60UL;

    Printf("%ld:%02ld:%02ld.%02ld", hours, mins, secs, cs);
}

static CONST_STRPTR
ExTrackKindName(ULONG kind)
{
    switch (kind) {
    case FFTK_AUDIO:    return "audio";
    case FFTK_VIDEO:    return "video";
    case FFTK_DATA:     return "data";
    case FFTK_MIDI:     return "midi";
    case FFTK_SUBTITLE: return "subtitle";
    default:            return "unknown";
    }
}

static CONST_STRPTR
ExPluginKindName(UWORD kind)
{
    switch (kind) {
    case FFK_SOURCE: return "source";
    case FFK_DEMUX:  return "demuxer";
    case FFK_CODEC:  return "codec";
    case FFK_FILTER: return "filter";
    case FFK_SINK:   return "sink";
    case FFK_MUX:    return "muxer";
    case FFK_CLOCK:  return "clock";
    default:         return "?";
    }
}

static CONST_STRPTR
ExPixelFormatName(ULONG pf)
{
    switch (pf) {
    case FFVF_NONE:    return "none";
    case FFVF_RGB24:   return "RGB24";
    case FFVF_ARGB32:  return "ARGB32";
    case FFVF_RGB565:  return "RGB565";
    case FFVF_YUV420P: return "YUV420P";
    case FFVF_YUV422:  return "YUV422";
    case FFVF_CHUNKY8: return "CHUNKY8";
    case FFVF_PLANAR:  return "PLANAR";
    default:           return "?";
    }
}

/* Print the FFC_* capability flags as short tokens. */
static void
ExPrintCaps(ULONG caps)
{
    LONG first;

    first = 1;
    if ((caps & FFC_AUDIO) != 0)     { Printf("%saudio", first ? "" : ","); first = 0; }
    if ((caps & FFC_VIDEO) != 0)     { Printf("%svideo", first ? "" : ","); first = 0; }
    if ((caps & FFC_IMAGE) != 0)     { Printf("%simage", first ? "" : ","); first = 0; }
    if ((caps & FFC_SUBTITLE) != 0)  { Printf("%ssubtitle", first ? "" : ","); first = 0; }
    if ((caps & FFC_DATA) != 0)      { Printf("%sdata", first ? "" : ","); first = 0; }
    if ((caps & FFC_ENCODER) != 0)   { Printf("%sencoder", first ? "" : ","); first = 0; }
    if ((caps & FFC_SEEK) != 0)      { Printf("%sseek", first ? "" : ","); first = 0; }
    if ((caps & FFC_LIVE) != 0)      { Printf("%slive", first ? "" : ","); first = 0; }
    if ((caps & FFC_REENTRANT) != 0) { Printf("%sreentrant", first ? "" : ","); first = 0; }
    if ((caps & FFC_CLOCK_SLAVE) != 0) { Printf("%sclock-slave", first ? "" : ","); first = 0; }
    if (first) {
        Printf("none");
    }
}

/* ------------------------------------------------------------------ */
/* Movie helpers                                                        */
/* ------------------------------------------------------------------ */

/*
 * Query a single string metadata field. FFMETA_String reads the key
 * named by FFMETA_Key in the same tag list, so we must pass both in one
 * call (GetTagData scans the whole list for FFMETA_Key). Returns the
 * library-owned string (do not free) or NULL when the tag is absent.
 */
static STRPTR
ExGetMeta(struct FFMovie *movie, ULONG key)
{
    struct TagItem t[3];
    STRPTR s;

    s = NULL;
    t[0].ti_Tag = FFMETA_Key;    t[0].ti_Data = key;
    t[1].ti_Tag = FFMETA_String; t[1].ti_Data = (ULONG)&s;
    t[2].ti_Tag = TAG_DONE;      t[2].ti_Data = 0;
    GetFFMovieAttrsA(movie, t);
    return s;
}

/* Print one metadata line only when the field is present and non-empty. */
static void
ExPrintMetaLine(struct FFMovie *movie, CONST_STRPTR label, ULONG key)
{
    STRPTR s;

    s = ExGetMeta(movie, key);
    if (s != NULL && s[0] != '\0') {
        Printf("    %-12s %s\n", (ULONG)label, (ULONG)s);
    }
}

/*
 * Describe one bound pipeline element (source / demux / codec / sink).
 * Returns TRUE when the element existed and was described, FALSE when
 * the slot was empty (so the caller can phrase a "missing" verdict).
 */
static LONG
ExDescribeElement(CONST_STRPTR label, struct FFElement *e, LONG full)
{
    struct TagItem etags[6];
    STRPTR desc;
    ULONG kind;
    ULONG ver;
    ULONG caps;

    if (e == NULL) {
        Printf("    %-12s (none bound)\n", (ULONG)label);
        return 0;
    }

    desc = NULL;
    kind = 0;
    ver = 0;
    caps = 0;
    etags[0].ti_Tag = FFE_Description;   etags[0].ti_Data = (ULONG)&desc;
    etags[1].ti_Tag = FFE_Kind;          etags[1].ti_Data = (ULONG)&kind;
    etags[2].ti_Tag = FFE_PluginVersion; etags[2].ti_Data = (ULONG)&ver;
    etags[3].ti_Tag = FFE_Caps;          etags[3].ti_Data = (ULONG)&caps;
    etags[4].ti_Tag = TAG_DONE;          etags[4].ti_Data = 0;
    GetFFElementAttrsA(e, etags);

    Printf("    %-12s %s  (%s v%ld.%ld)\n",
        (ULONG)label,
        (ULONG)(desc != NULL ? desc : (STRPTR)"(unnamed)"),
        (ULONG)ExPluginKindName((UWORD)kind),
        (ver >> 16) & 0xFFFF, ver & 0xFFFF);

    if (full) {
        Printf("                 caps: ");
        ExPrintCaps(caps);
        Printf("\n");
    }
    return 1;
}

/* ------------------------------------------------------------------ */
/* Codec-need suggestion                                                */
/*                                                                      */
/* Maps the container MIME to the kind of decoder a player would need   */
/* when none is installed. Deliberately conservative: it names the      */
/* conventional plugin(s) for the common Amiga-relevant containers and  */
/* otherwise gives a generic hint. Used both when OpenFFMovieA() fails  */
/* and when an individual stream has no bound decoder.                   */
/* ------------------------------------------------------------------ */
static CONST_STRPTR
ExSuggestForMime(CONST_STRPTR mime)
{
    if (mime == NULL) {
        return "a demuxer/codec plugin for this container";
    }
    if (ExStrEqNoCase(mime, FF_MIME_MP3)) {
        return "mpegaudio.codec";
    }
    if (ExStrEqNoCase(mime, FF_MIME_AAC)) {
        return "aac.codec (GPL aux plugin)";
    }
    if (ExStrEqNoCase(mime, FF_MIME_AC3)) {
        return "a52.codec (GPL aux plugin)";
    }
    if (ExStrEqNoCase(mime, FF_MIME_FLAC)) {
        return "flac.codec";
    }
    if (ExStrEqNoCase(mime, FF_MIME_VORBIS) ||
        ExStrEqNoCase(mime, FF_MIME_OGG)) {
        return "vorbis.codec (or opus.codec)";
    }
    if (ExStrEqNoCase(mime, FF_MIME_OPUS)) {
        return "opus.codec";
    }
    if (ExStrEqNoCase(mime, FF_MIME_ALAC)) {
        return "alac.codec";
    }
    if (ExStrEqNoCase(mime, FF_MIME_MOV) ||
        ExStrEqNoCase(mime, FF_MIME_AVI)) {
        return "matching audio (pcm/ima4/...) and video "
               "(cvid/msvc/svq1/...) codecs";
    }
    if (ExStrEqNoCase(mime, FF_MIME_MPEGPS) ||
        ExStrEqNoCase(mime, FF_MIME_TS)) {
        return "mpegvideo.codec + mpegaudio.codec";
    }
    if (ExStrEqNoCase(mime, FF_MIME_MKV) ||
        ExStrEqNoCase(mime, FF_MIME_WEBM)) {
        return "the codecs for the Matroska tracks "
               "(vorbis/opus/aac + a video codec)";
    }
    if (ExStrEqNoCase(mime, FF_MIME_THEORA)) {
        return "theora.codec";
    }
    return "a codec plugin for this MIME type";
}

/* ------------------------------------------------------------------ */
/* Installed-plugin registry dump                                       */
/* ------------------------------------------------------------------ */

/*
 * Walk the registry once printing only plugins of the requested kind.
 * Returns the number printed so the caller can omit empty sections.
 */
static ULONG
ExDumpKind(UWORD kind, LONG full)
{
    struct FFPlugin *p;
    CONST_STRPTR *types;
    ULONG count;
    LONG firsttype;

    count = 0;
    p = NextFFPlugin(NULL);
    while (p != NULL) {
        if (p->p_Kind == kind) {
            if (count == 0) {
                Printf("  %s plugins:\n", (ULONG)ExPluginKindName(kind));
            }
            count++;
            Printf("    %-28s v%ld.%ld",
                (ULONG)(p->p_Description != NULL ?
                    p->p_Description : (STRPTR)"(unnamed)"),
                (ULONG)p->p_PluginVersion,
                (ULONG)p->p_PluginRevision);
            Printf("  caps=");
            ExPrintCaps(p->p_Caps);
            Printf("\n");

            if (full && p->p_HandledTypes != NULL) {
                Printf("        handles: ");
                firsttype = 1;
                for (types = p->p_HandledTypes; *types != NULL; types++) {
                    Printf("%s%s", firsttype ? "" : ", ", (ULONG)*types);
                    firsttype = 0;
                }
                Printf("\n");
            }
        }
        p = NextFFPlugin(p);
    }
    return count;
}

static void
ExDumpRegistry(LONG full)
{
    Printf("Installed fastforward.library plugins:\n");
    ExDumpKind(FFK_SOURCE, full);
    ExDumpKind(FFK_DEMUX, full);
    ExDumpKind(FFK_CODEC, full);
    ExDumpKind(FFK_FILTER, full);
    ExDumpKind(FFK_SINK, full);
    ExDumpKind(FFK_MUX, full);
    ExDumpKind(FFK_CLOCK, full);
    Printf("\n");
}

/* ------------------------------------------------------------------ */
/* Structured error reporting                                           */
/* ------------------------------------------------------------------ */
static void
ExPrintLastError(CONST_STRPTR context)
{
    struct FFErrorInfo info;

    info.ei_StructSize = sizeof(info);
    info.ei_Code = 0;
    info.ei_Message.fs_Data = NULL;
    info.ei_Message.fs_Length = 0;
    info.ei_Component = NULL;
    GetFFLastError(&info);

    Printf("  %s failed: ", (ULONG)context);
    if (info.ei_Message.fs_Data != NULL && info.ei_Message.fs_Length != 0) {
        Printf("%s", (ULONG)info.ei_Message.fs_Data);
    } else {
        Printf("error %ld", info.ei_Code);
    }
    if (info.ei_Component != NULL) {
        Printf(" [%s]", (ULONG)info.ei_Component);
    }
    Printf("\n");
}

/* ------------------------------------------------------------------ */
/* Track listing                                                        */
/* ------------------------------------------------------------------ */
static void
ExDescribeTracks(struct FFMovie *movie)
{
    ULONG count;
    ULONG i;
    struct FFTrack *t;
    ULONG kind;
    STRPTR desc;
    struct FFAudioFormat *af;
    struct FFVideoFormat *vf;
    struct FFTime dur;
    struct TagItem qtags[6];

    count = GetFFTrackCount(movie);
    Printf("  Tracks (%ld):\n", count);
    if (count == 0) {
        Printf("    (the high-level Movie layer exposes no per-stream "
            "track views for this file)\n");
        return;
    }

    for (i = 0; i < count; i++) {
        t = GetFFTrack(movie, i);
        if (t == NULL) {
            continue;
        }
        kind = 0;
        desc = NULL;
        af = NULL;
        vf = NULL;
        FFTIME_SET_NONE(&dur);

        qtags[0].ti_Tag = FFTA_Kind;        qtags[0].ti_Data = (ULONG)&kind;
        qtags[1].ti_Tag = FFTA_Description; qtags[1].ti_Data = (ULONG)&desc;
        qtags[2].ti_Tag = FFTA_AudioFormat; qtags[2].ti_Data = (ULONG)&af;
        qtags[3].ti_Tag = FFTA_VideoFormat; qtags[3].ti_Data = (ULONG)&vf;
        qtags[4].ti_Tag = FFTA_Duration;    qtags[4].ti_Data = (ULONG)&dur;
        qtags[5].ti_Tag = TAG_DONE;         qtags[5].ti_Data = 0;
        GetFFTrackAttrsA(t, qtags);

        Printf("    [%ld] %-8s %s",
            i,
            (ULONG)ExTrackKindName(kind),
            (ULONG)(desc != NULL ? desc : (STRPTR)""));

        if (af != NULL && af->af_SampleRate != 0) {
            Printf("  %ld Hz, %ld ch, %ld-bit",
                af->af_SampleRate,
                (ULONG)af->af_Channels,
                (ULONG)af->af_Bits);
        }
        if (vf != NULL && vf->vf_Width != 0) {
            Printf("  %ldx%ld %s",
                vf->vf_Width, vf->vf_Height,
                (ULONG)ExPixelFormatName(vf->vf_PixelFormat));
            if (vf->vf_FrameRateDen != 0) {
                Printf(" @ %ld/%ld fps",
                    vf->vf_FrameRateNum, vf->vf_FrameRateDen);
            }
        }
        if (!FFTIME_IS_NONE(&dur) && !FFTIME_IS_ZERO(&dur)) {
            Printf("  dur ");
            ExPrintDuration(&dur);
        }
        Printf("\n");
    }
}

/* ------------------------------------------------------------------ */
/* Per-file inspection                                                  */
/* ------------------------------------------------------------------ */

/*
 * The big one: probe the file, optionally open the playback graph, and
 * print the full report including the codec-availability verdict.
 */
static void
ExExamineFile(CONST_STRPTR path, LONG full, LONG quick)
{
    struct TagItem ptags[3];
    struct FFMediaInfo *info;
    struct FFPlugin *demux;
    struct TagItem dtags[3];

    Printf("============================================================\n");
    Printf("File: %s\n", (ULONG)path);
    Printf("============================================================\n");

    /*
     * Step 1: probe. Heavy recognition opens the demuxer briefly so the
     * duration / track layout is accurate; QUICK restricts us to the
     * fast header sniff. Either way the demuxer that claims the file is
     * the container's authoritative identification.
     */
    ptags[0].ti_Tag = FFPG_Path;        ptags[0].ti_Data = (ULONG)path;
    ptags[1].ti_Tag = FFPG_Recognition;
    ptags[1].ti_Data = quick ? FFREC_LIGHT : FFREC_HEAVY;
    ptags[2].ti_Tag = TAG_DONE;         ptags[2].ti_Data = 0;

    info = ProbeFFMediaA(ptags);
    if (info == NULL) {
        ExPrintLastError("Probe");
        Printf("  No installed demuxer recognised this file - it is "
            "either an unsupported container or not a media file.\n\n");
        return;
    }

    Printf("  Container : %s\n",
        (ULONG)(info->mi_DemuxerName != NULL ?
            info->mi_DemuxerName : (STRPTR)"(unknown demuxer)"));
    Printf("  MIME type : %s   (recognition score %ld/100)\n",
        (ULONG)(info->mi_Mime != NULL ? info->mi_Mime : (STRPTR)"?"),
        info->mi_Score);

    Printf("  Duration  : ");
    ExPrintDuration(&info->mi_Duration);
    Printf("\n");

    Printf("  Streams   : %ld declared (",
        info->mi_TrackCount);
    Printf("%saudio %svideo %ssubtitle)\n",
        info->mi_HasAudio ? "+" : "-",
        info->mi_HasVideo ? "+" : "-",
        info->mi_HasSubtitle ? "+" : "-");
    Printf("  Seekable  : %s\n",
        (ULONG)(info->mi_Seekable ? "yes" : "no"));

    if (info->mi_Width != 0 || info->mi_Height != 0) {
        Printf("  Geometry  : %ld x %ld\n", info->mi_Width, info->mi_Height);
    }
    if (info->mi_SampleRate != 0) {
        Printf("  Audio     : %ld Hz, %ld channel(s)\n",
            info->mi_SampleRate, (ULONG)info->mi_Channels);
    }
    if (info->mi_Title != NULL && info->mi_Title[0] != '\0') {
        Printf("  Title     : %s\n", (ULONG)info->mi_Title);
    }

    /*
     * Name the demuxer plugin (with version) that the engine bound to
     * the container's MIME type. The probe already proved a demuxer
     * exists; FindFFPluginA gives us the version detail.
     */
    if (info->mi_Mime != NULL) {
        dtags[0].ti_Tag = FFE_Kind; dtags[0].ti_Data = FFK_DEMUX;
        dtags[1].ti_Tag = FFE_Mime; dtags[1].ti_Data = (ULONG)info->mi_Mime;
        dtags[2].ti_Tag = TAG_DONE; dtags[2].ti_Data = 0;
        demux = FindFFPluginA(dtags);
        if (demux != NULL) {
            Printf("  Demuxer   : %s v%ld.%ld (installed)\n",
                (ULONG)(demux->p_Description != NULL ?
                    demux->p_Description : (STRPTR)"(unnamed)"),
                (ULONG)demux->p_PluginVersion,
                (ULONG)demux->p_PluginRevision);
        }
    }

    if (quick) {
        Printf("  (QUICK: header sniff only - codec binding not "
            "evaluated)\n\n");
        FreeFFMediaInfo(info);
        return;
    }

    /*
     * Step 2: open the playback graph without playing it. This performs
     * the real codec selection, populates the creator metadata and lets
     * us read back the bound pipeline elements.
     */
    {
        struct TagItem mtags[4];
        struct FFMovie *movie;
        struct TagItem qtags[16];
        ULONG i;
        struct FFTime duration;
        ULONG width;
        ULONG height;
        ULONG samplerate;
        ULONG channels;
        ULONG hasaudio;
        ULONG hasvideo;
        ULONG hassub;
        ULONG seekable;
        struct FFElement *src;
        struct FFElement *dmx;
        struct FFElement *codec;
        struct FFElement *asink;
        struct FFElement *vsink;

        mtags[0].ti_Tag = FFMT_Path;     mtags[0].ti_Data = (ULONG)path;
        mtags[1].ti_Tag = FFMT_AutoPlay; mtags[1].ti_Data = (ULONG)FALSE;
        mtags[2].ti_Tag = TAG_DONE;      mtags[2].ti_Data = 0;

        movie = OpenFFMovieA(mtags);
        if (movie == NULL) {
            Printf("\n  Playback graph could NOT be built:\n");
            ExPrintLastError("  OpenFFMovie");
            Printf("  This file cannot be played by the engine as "
                "currently installed.\n");
            Printf("  Likely required: %s\n",
                (ULONG)ExSuggestForMime(info->mi_Mime));
            Printf("\n");
            FreeFFMediaInfo(info);
            return;
        }

        /* Refined timeline / geometry / audio from the opened demuxer. */
        FFTIME_SET_NONE(&duration);
        width = 0;
        height = 0;
        samplerate = 0;
        channels = 0;
        hasaudio = 0;
        hasvideo = 0;
        hassub = 0;
        seekable = 0;
        src = NULL;
        dmx = NULL;
        codec = NULL;
        asink = NULL;
        vsink = NULL;

        i = 0;
        qtags[i].ti_Tag = FFMT_Duration;     qtags[i++].ti_Data = (ULONG)&duration;
        qtags[i].ti_Tag = FFMT_Width;        qtags[i++].ti_Data = (ULONG)&width;
        qtags[i].ti_Tag = FFMT_Height;       qtags[i++].ti_Data = (ULONG)&height;
        qtags[i].ti_Tag = FFMT_SampleRate;   qtags[i++].ti_Data = (ULONG)&samplerate;
        qtags[i].ti_Tag = FFMT_Channels;     qtags[i++].ti_Data = (ULONG)&channels;
        qtags[i].ti_Tag = FFMT_HasAudio;     qtags[i++].ti_Data = (ULONG)&hasaudio;
        qtags[i].ti_Tag = FFMT_HasVideo;     qtags[i++].ti_Data = (ULONG)&hasvideo;
        qtags[i].ti_Tag = FFMT_HasSubtitle;  qtags[i++].ti_Data = (ULONG)&hassub;
        qtags[i].ti_Tag = FFMT_Seekable;     qtags[i++].ti_Data = (ULONG)&seekable;
        qtags[i].ti_Tag = FFMT_PipelineSource;    qtags[i++].ti_Data = (ULONG)&src;
        qtags[i].ti_Tag = FFMT_PipelineDemux;     qtags[i++].ti_Data = (ULONG)&dmx;
        qtags[i].ti_Tag = FFMT_PipelineCodec;     qtags[i++].ti_Data = (ULONG)&codec;
        qtags[i].ti_Tag = FFMT_PipelineAudioSink; qtags[i++].ti_Data = (ULONG)&asink;
        qtags[i].ti_Tag = FFMT_PipelineVideoSink; qtags[i++].ti_Data = (ULONG)&vsink;
        qtags[i].ti_Tag = TAG_DONE;          qtags[i].ti_Data = 0;
        GetFFMovieAttrsA(movie, qtags);

        /* Timeline (refined). */
        Printf("\n  Timeline  : ");
        ExPrintDuration(&duration);
        Printf("  (%s)\n",
            (ULONG)(seekable ? "seekable" : "not seekable"));
        if (hasvideo && (width != 0 || height != 0)) {
            Printf("  Video size: %ld x %ld\n", width, height);
        }
        if (hasaudio && samplerate != 0) {
            Printf("  Audio fmt : %ld Hz, %ld channel(s)\n",
                samplerate, channels);
        }

        /* Creator / descriptive metadata tags. */
        Printf("\n  Metadata:\n");
        ExPrintMetaLine(movie, "Title", FFMETA_Title);
        ExPrintMetaLine(movie, "Artist", FFMETA_Artist);
        ExPrintMetaLine(movie, "Album", FFMETA_Album);
        ExPrintMetaLine(movie, "Genre", FFMETA_Genre);
        ExPrintMetaLine(movie, "Date", FFMETA_Date);
        ExPrintMetaLine(movie, "Comment", FFMETA_Comment);
        ExPrintMetaLine(movie, "Copyright", FFMETA_Copyright);
        ExPrintMetaLine(movie, "Language", FFMETA_Language);

        /* Bound pipeline elements (what a player would actually use). */
        Printf("\n  Playback pipeline (bound plugins):\n");
        ExDescribeElement("source", src, full);
        ExDescribeElement("demuxer", dmx, full);
        ExDescribeElement("audio dec", codec, full);
        ExDescribeElement("audio sink", asink, full);
        ExDescribeElement("video sink", vsink, full);

        /* High-level track views. */
        Printf("\n");
        ExDescribeTracks(movie);

        /*
         * Step 3: the verdict the user asked for - which installed codecs
         * will be used, or what is missing and what would be needed.
         */
        Printf("\n  Codec compatibility verdict:\n");

        /* Container demuxer: probe success already proved it is present. */
        Printf("    Container : OK - demuxer installed (%s).\n",
            (ULONG)(info->mi_DemuxerName != NULL ?
                info->mi_DemuxerName : (STRPTR)"present"));

        /*
         * Stream presence is taken from the probe (container-accurate)
         * rather than the movie's FFMT_HasAudio, which the engine sets
         * whenever a linear demux instance exists and is therefore
         * almost always TRUE even for video-only files.
         */
        /* Audio stream. */
        if (info->mi_HasAudio) {
            if (codec != NULL) {
                struct TagItem ctag[2];
                STRPTR cdesc;

                cdesc = NULL;
                ctag[0].ti_Tag = FFE_Description; ctag[0].ti_Data = (ULONG)&cdesc;
                ctag[1].ti_Tag = TAG_DONE;        ctag[1].ti_Data = 0;
                GetFFElementAttrsA(codec, ctag);
                Printf("    Audio     : will decode with %s.\n",
                    (ULONG)(cdesc != NULL ? cdesc : (STRPTR)"a bound codec"));
                /*
                 * Honesty note: the engine binds a fallback audio codec
                 * so the chain always opens; without per-stream fourcc
                 * exposure in the public API we cannot prove from here
                 * that the bound decoder matches the stream exactly.
                 */
                Printf("                (verify by ear; the engine binds "
                    "a fallback decoder when the exact one is absent)\n");
            } else {
                Printf("    Audio     : NO audio codec bound - need %s.\n",
                    (ULONG)ExSuggestForMime(info->mi_Mime));
            }
        }

        /* Video stream: video sink only exists if a video codec matched. */
        if (info->mi_HasVideo) {
            if (vsink != NULL) {
                Printf("    Video     : OK - a compatible video decoder is "
                    "installed and the video branch is ready.\n");
            } else {
                Printf("    Video     : NO compatible video codec installed "
                    "- need %s.\n",
                    (ULONG)ExSuggestForMime(info->mi_Mime));
            }
        }

        /* Subtitle stream. */
        if (info->mi_HasSubtitle) {
            struct TagItem stag[3];
            struct FFPlugin *sp;

            stag[0].ti_Tag = FFE_Kind; stag[0].ti_Data = FFK_CODEC;
            stag[1].ti_Tag = FFE_Mime; stag[1].ti_Data = (ULONG)info->mi_Mime;
            stag[2].ti_Tag = TAG_DONE; stag[2].ti_Data = 0;
            sp = FindFFPluginA(stag);
            if (sp != NULL) {
                Printf("    Subtitle  : OK - %s handles the subtitle track.\n",
                    (ULONG)(sp->p_Description != NULL ?
                        sp->p_Description : (STRPTR)"a codec"));
            } else {
                Printf("    Subtitle  : subtitle track present; rendered as "
                    "timed text by the player (no codec required).\n");
            }
        }

        CloseFFMovie(movie);
    }

    Printf("\n");
    FreeFFMediaInfo(info);
}

/* ------------------------------------------------------------------ */
/* main                                                                 */
/* ------------------------------------------------------------------ */
int
main(void)
{
    LONG opts[OPT_COUNT];
    struct RDArgs *rdargs;
    LONG rc;

    rc = RETURN_OK;

    if (((struct Library *)SysBase)->lib_Version < 37) {
        Printf("Examine requires AmigaOS 2.04 (V37) or newer.\n");
        return RETURN_FAIL;
    }

    /* Clear so optional switches default to FALSE and FILE to NULL. */
    {
        ULONG i;
        for (i = 0; i < OPT_COUNT; i++) {
            opts[i] = 0;
        }
    }

    rdargs = ReadArgs((STRPTR)TEMPLATE, opts, NULL);
    if (rdargs == NULL) {
        PrintFault(IoErr(), (STRPTR)"Examine");
        return RETURN_FAIL;
    }

    FastForwardBase = OpenLibrary((STRPTR)FASTFORWARDNAME, EXAMINE_FFVERSION);
    if (FastForwardBase == NULL) {
        Printf("Examine: cannot open %s v%ld.\n",
            (ULONG)FASTFORWARDNAME, (LONG)EXAMINE_FFVERSION);
        FreeArgs(rdargs);
        return RETURN_FAIL;
    }

    /*
     * Populate the registry: built-in plugins plus any LoadSeg plugins
     * found in the supplied directory (or the engine's default when the
     * PLUGINDIR keyword is omitted). Without this the registry would be
     * empty and every codec verdict would read "missing".
     */
    LoadFFPlugins((CONST_STRPTR)opts[OPT_PLUGINDIR]);

    if (opts[OPT_PLUGINS]) {
        ExDumpRegistry((LONG)opts[OPT_FULL]);
    }

    if (opts[OPT_FILE] != 0) {
        STRPTR *files;

        files = (STRPTR *)opts[OPT_FILE];
        while (*files != NULL) {
            ExExamineFile((CONST_STRPTR)*files,
                (LONG)opts[OPT_FULL], (LONG)opts[OPT_QUICK]);
            files++;
        }
    } else if (!opts[OPT_PLUGINS]) {
        Printf("Examine: no file given.\n");
        Printf("Usage: Examine %s\n", (ULONG)TEMPLATE);
        Printf("  e.g. Examine movie.mov FULL\n");
        Printf("       Examine PLUGINS\n");
        rc = RETURN_WARN;
    }

    UnloadFFPlugins();
    CloseLibrary(FastForwardBase);
    FastForwardBase = NULL;
    FreeArgs(rdargs);

    return (int)rc;
}
