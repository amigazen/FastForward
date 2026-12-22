# fastforward.library Developer Guide (SDK)

This guide walks application developers, plugin authors and tool
builders through the practical use of `fastforward.library` V1. It
accompanies the function reference (`SDK/Doc/fastforward.doc`) and the
architectural design notes (`Docs/ARCHITECTURE.md`,
`Docs/PLUGIN_GUIDE.md`).

If you are new to the engine, the high-level conceptual model is:

  * A **Movie** is a high-level handle to one media stream (a file, a
    URL, a memory buffer, an application-supplied byte stream). Movies
    are the player-app surface — you Open one, Play it, Wait for events
    on its signal mask, and Close it. Created with `OpenFFMovieA()` and
    disposed with `CloseFFMovie()`.
  * A **Track** is one substream inside a movie (audio track 0, video
    track 0, subtitle stream, MIDI track, ...). Tracks are obtained via
    `GetFFTrack()`; per-track mute, volume, language and custom sinks
    are set via `SetFFTrackAttrsA()`.
  * A **Graph** is the low-level filter-graph surface for editors,
    transcoders and sequencers. A graph is a set of **Elements**
    linked by their typed **Pads**. Created with `CreateFFGraphA()` and
    disposed with `DeleteFFGraph()`.
  * An **Element** is one stage in the graph - a source, a demuxer, a
    codec, a filter, a mixer, a sink. Elements are instances of
    registered **Plugins**.
  * A **Pad** is a typed endpoint on an Element: `src` for outputs,
    `sink` for inputs; demuxers add per-track pads named `audio`,
    `video`, `subtitle`, `data`. `LinkFFPads()` wires them.
  * A **Clock** is the timing reference shared by every Element in a
    Graph. Backends: `FFCK_TIMER` (timer.device, default),
    `FFCK_REALTIME` (realtime.library Conductor for sequencers / NLE),
    `FFCK_AUDIO` (slave to the audio sink's sample clock) and
    `FFCK_EXTERNAL` (driven by the application).
  * A **Plugin** is the unit of distribution: a `LoadSeg`'d binary
    living in `LIBS:FastForward/Plugins/` (or wherever the
    `FastForward:` assign points) that exposes one or more `FFPlugin`
    records of a given kind (source, demux, codec, filter, sink, mux,
    clock). Built-in plugins (file source, PCM demux, PCM codec, AHI
    sink, callback sink, memory source) are registered automatically.

The library coexists with `datatypes.library` and `mediatypes.library`.
Still images (PNG, ILBM, JPEG, GIF, etc.) belong on datatypes /
mediatypes; FastForward is the engine for timed media (audio, video,
subtitles, MIDI) and the streaming / async / pipeline plumbing those
need.

---

## Table of contents

1. [Getting started](#1-getting-started)
2. [Movie API: a player in one screen](#2-movie-api-a-player-in-one-screen)
3. [Tape-deck transport](#3-tape-deck-transport)
4. [Track introspection and per-track control](#4-track-introspection-and-per-track-control)
5. [Graph API: editors, sequencers, transcoders](#5-graph-api-editors-sequencers-transcoders)
6. [Custom sinks: rendering inside your app](#6-custom-sinks-rendering-inside-your-app)
7. [Render targets and video output](#7-render-targets-and-video-output)
8. [Clock and synchronisation](#8-clock-and-synchronisation)
9. [Events](#9-events)
10. [Metadata](#10-metadata)
11. [Media probe (file managers, browsers)](#11-media-probe-file-managers-browsers)
12. [Thumbnails and still images](#12-thumbnails-and-still-images)
13. [Errors and cancellation](#13-errors-and-cancellation)
14. [Per-element tasks and Conductor synchronisation](#14-per-element-tasks-and-conductor-synchronisation)
15. [Buffer memory classes](#15-buffer-memory-classes)
16. [Chunky-to-planar helper (AGA / OCS / ECS sinks)](#16-chunky-to-planar-helper-aga--ocs--ecs-sinks)
17. [Memory-safe counted buffers (`FFString`, `FFData`)](#17-memory-safe-counted-buffers-ffstring-ffdata)
18. [Plugin authoring](#18-plugin-authoring)
19. [mediatypes.library integration](#19-mediatypeslibrary-integration)
20. [Reference: enums, error codes, transport rates](#20-reference-enums-error-codes-transport-rates)

Appendices:

* [A. Quick recipes](#appendix-a-quick-recipes)
* [B. Integration cheatsheet](#appendix-b-integration-cheatsheet)

---

## 1. Getting started

### 1.1 Opening the library

```c
#include <libraries/fastforward.h>
#include <proto/fastforward.h>

struct Library *FastForwardBase = NULL;

FastForwardBase = FF_OpenLibrary(FF_API_VERSION);
if (FastForwardBase == NULL) {
    /* fall back to datatypes.library, or fail */
}

LoadFFPlugins(NULL);    /* uses the resolved default plugin directory */
...
UnloadFFPlugins();
FF_CloseLibrary(FastForwardBase);
```

`FF_OpenLibrary()` is a convenience macro defined in
`<libraries/fastforward.h>` that expands to
`OpenLibrary("fastforward.library", v)`. The library base is implicit
at every LVO trap (same model as `exec.library`,
`intuition.library`, `datatypes.library`); the `#pragma libcall` lines
in `<pragmas/fastforward_pragmas.h>` load the global `FastForwardBase`
into A6 before each call.

A version that does not satisfy `FF_API_VERSION` means an older
library or none installed.

### 1.2 Build / link

  * Headers
    * `Source/include/libraries/fastforward.h` - types, tags, opaque
      handles
    * `Source/include/libraries/ffplugin.h` - plugin ABI, buffer
      types, events
    * `Source/include/fastforward/ff_c2p.h` - chunky-to-planar helper
    * `Source/include/fastforward/ff_string.h` - inline counted-buffer
      helpers
  * Prototypes / pragmas
    * `Source/include/clib/fastforward_protos.h`
    * `Source/include/pragmas/fastforward_pragmas.h`
    * `Source/include/proto/fastforward.h` (pulls in both)
  * No `amiga.lib` varargs glue is required - the public API uses
    `*A`-suffix tag-list entry points, and SAS/C 6.x gets the matching
    `#pragma tagcall` varargs forms; gcc / vbcc users get
    compound-literal macros in `<clib/fastforward_protos.h>`.

### 1.3 Library layout on disk

```
LIBS:fastforward.library
LIBS:FastForward/Plugins/file.source
LIBS:FastForward/Plugins/pcm.demux
LIBS:FastForward/Plugins/ahi.sink
LIBS:FastForward/Plugins/...
ENV:FastForward/Plugins                 (override default plugin dir)
FastForward:                            (logical assign; optional)
```

`LoadFFPlugins(NULL)` resolves the default plugin directory once at
library-open time using:

  1. ENV variable `FastForward/Plugins`
  2. logical assign `FastForward:` (plugins live in
     `FastForward:Plugins/`)
  3. fallback `LIBS:FastForward/Plugins`

No path is compiled into the library. Packagers and end users move
plugins wherever they like by editing the assign or the ENV variable;
applications never need to know.

### 1.4 House style

FastForward is written exclusively against the Amiga ROM / NDK API
surface - no libc, no POSIX types:

  * `<string.h>` is replaced by inline helpers in
    `<fastforward/ff_string.h>` that wrap `CopyMem` plus
    `utility.library` `Stricmp` for case-insensitive matches.
  * `struct TimeVal` and `struct TimeRequest` from `<devices/timer.h>`
    (with `__USE_NEW_TIMEVAL__`) - never POSIX `timeval` /
    `timerequest`.
  * Tag lists are walked through `utility.library` (`GetTagData`,
    `FindTagItem`, `NextTagItem`, `FilterTagItems`).
  * Signals not callbacks. Apps `Wait()` on the movie's signal mask
    exactly the way they `Wait()` on an Intuition `IDCMP` port.

---

## 2. Movie API: a player in one screen

The Movie API is the recommended surface for player applications. It
hides demuxer / codec selection, sink plumbing, and pipeline
construction behind a single tag-list-driven open call.

```c
struct FFMovie *m;
ULONG mask, signals;
struct FFEvent ev;

struct TagItem mtags[] = {
    { FFMT_Path,     (ULONG)"work:song.wav" },
    { FFMT_AutoPlay, TRUE                   },
    { FFMT_Volume,   0x10000                },
    { TAG_DONE,      0                      }
};

m = OpenFFMovieA(mtags);
if (m == NULL) { /* GetFFLastError() */ exit(20); }

mask = GetFFMovieSignalMask(m);

while (GetFFMovieState(m) == FFMS_PLAYING ||
       GetFFMovieState(m) == FFMS_PREROLL) {
    signals = Wait(mask | SIGBREAKF_CTRL_C);
    if (signals & SIGBREAKF_CTRL_C) {
        StopFFMovie(m);
        break;
    }
    while (PollFFMovieEvent(m, &ev) > 0) {
        if (ev.fe_Kind == FFEV_EOS) goto done;
    }
}
done:
CloseFFMovie(m);
```

### 2.1 Source selection

`OpenFFMovieA()` accepts one source tag from each of these mutually
exclusive groups:

| Tag(s) | Source |
|--------|--------|
| `FFMT_Path` | DOS file path |
| `FFMT_FileHandle` | Already-open `BPTR`; engine takes ownership |
| `FFMT_URL` | Network location (http/rtsp/hls) — needs network source plugin |
| `FFMT_MemData` + `FFMT_MemSize` | In-memory buffer via built-in `mem.source` |
| `FFMT_IOCallbacks` + `FFMT_IOUserData` | App-supplied read/seek/close (browser cache, RTSP shim) |

For network sources `FFMT_Timeout`, `FFMT_UserAgent`,
`FFMT_ProxyServer` and `FFMT_ProxyPort` are forwarded to the
underlying source plugin.

### 2.2 Synchronous vs asynchronous open

`OpenFFMovieA()` blocks by default - it returns once the source has
been opened, format identified and tracks enumerated. For network or
slow sources, set `FFMT_AsyncOpen = TRUE` and `FFMT_OpenSignal =
sigbit` to receive a notification when the open completes; the call
returns immediately with the movie in `FFMS_OPENED` (or `FFMS_ERROR`).

`CancelFFMovie()` aborts a hung or in-flight open and posts an
`FFEV_ERROR` event with `FFERR_CANCELLED`.

### 2.3 Disposal

```c
CloseFFMovie(m);
```

`CloseFFMovie()` tears down the playback Process, flushes all pipeline
buffers, closes any sinks the engine created, and frees the movie
record itself. Application-supplied sinks (`FFMT_AudioSink` /
`FFMT_VideoSink`) are detached but **not** disposed - the caller
retains ownership. `EjectFFMovie()` is a macro alias.

---

## 3. Tape-deck transport

FastForward is named for the tape metaphor and the API leans into it:
a movie is a tape, the engine is the deck, the application drives it
with the same controls a real-world deck has.

```c
PlayFFMovie(m);                  /* the Play button                       */
PauseFFMovie(m);                 /* the Pause button                      */
ResumeFFMovie(m);                /* alias of Play                         */
StopFFMovie(m);                  /* the Stop button                       */
RewindFFMovie(m);                /* Stop + seek to head ("rewind to 0")   */
EjectFFMovie(m);                 /* alias of CloseFFMovie                 */
SeekFFMovie(m, time, 0);         /* scrub the timeline                    */

FastForwardFFMovie(m);           /* play forward at 2x                    */
ReverseFFMovie(m);               /* play backward at 1x                   */
ScanFFMovie(m, FF_RATE_FF_4X);   /* arbitrary signed Q16.16 rate          */
ScanFFMovie(m, FF_RATE_REWIND_8X);
ScanFFMovie(m, FF_RATE_SLOW_HALF);
```

`FFMT_PlayRate` is the underlying tag — signed Q16.16 ticks per clock
tick. `0x10000` is normal forward, `-0x10000` is normal reverse, `0` is
paused. The convenience macros expand to `SetFFMovieAttrsA()` calls so
any plugin that honours `FFMT_PlayRate` participates automatically;
codecs that only do 1x silently stay at 1x and the engine posts
`FFEV_QOS` so the application can grey out the affordances that aren't
supported.

Loop modes are exposed through `FFMT_LoopMode`:

| Value | Behaviour |
|-------|-----------|
| `FFLM_OFF` | Play once, stop at end. Default. |
| `FFLM_LOOP` | Return to start at end. |
| `FFLM_PINGPONG` | Alternate forward / reverse at boundaries. |
| `FFLM_REGION` | Loop between `FFMT_LoopStart` and `FFMT_LoopEnd`. |

Region mode is what a music sequencer drops onto a clip: set
`FFMT_LoopStart` and `FFMT_LoopEnd` (in clock units), set
`FFMT_LoopMode = FFLM_REGION`, and the engine seeks back to start
whenever playback crosses end.

---

## 4. Track introspection and per-track control

Track ordering and metadata follow QuickTime's `Movie/Track` model:
the demuxer enumerates independent substreams (audio, video, subtitle,
MIDI, data) and exposes them as `FFTrack` handles.

```c
ULONG count = GetFFTrackCount(m);
ULONG i;
for (i = 0; i < count; i++) {
    struct FFTrack *t = GetFFTrack(m, i);
    ULONG kind = 0;
    STRPTR desc = NULL, lang = NULL, codec = NULL;
    struct TagItem qtags[] = {
        { FFTA_Kind,        (ULONG)&kind  },
        { FFTA_Description, (ULONG)&desc  },
        { FFTA_Language,    (ULONG)&lang  },
        { FFTA_CodecName,   (ULONG)&codec },
        { TAG_DONE, 0 }
    };
    GetFFTrackAttrsA(t, qtags);
    /* kind == FFTK_AUDIO / FFTK_VIDEO / FFTK_DATA / FFTK_MIDI / FFTK_SUBTITLE */
}
```

Per-track mute / solo / volume / custom sink:

```c
struct TagItem stags[] = {
    { FFTA_Mute,    TRUE         },
    { FFTA_Volume,  0x8000       },        /* 50% */
    { FFTA_Sink,    (ULONG)mySink },       /* FFElement * */
    { TAG_DONE, 0 }
};
SetFFTrackAttrsA(t, stags);
```

A "solo" UI button is implemented by muting every track except the
selected one.

---

## 5. Graph API: editors, sequencers, transcoders

The Graph API is the low-level surface for code that wants to wire
arbitrary elements together: non-linear editors, transcoders, music
sequencers, live mixers, anything that needs more than the default
linear `source -> demux -> codec -> sink` chain.

### 5.1 Building a graph by hand

```c
struct FFGraph *g = CreateFFGraphA(NULL);

/* Add elements by name, identifier, kind, or explicit FFPlugin pointer. */
struct TagItem srcTags[] = {
    { FFE_Name, (ULONG)"FastForward file source" },
    { TAG_DONE, 0 }
};
struct FFElement *src = NewFFElementA(g, srcTags);

struct TagItem demuxTags[] = {
    { FFE_Kind, FFK_DEMUX },
    { FFE_Mime, (ULONG)"audio/wav" },
    { TAG_DONE, 0 }
};
struct FFElement *demux = NewFFElementA(g, demuxTags);

/* Wire pads. Each element exposes "src" (output) and/or "sink" (input). */
LinkFFPads(GetFFElementPad(src,   FFPAD_SRC),
           GetFFElementPad(demux, FFPAD_SINK));
```

Configure individual elements with `SetFFElementAttrsA()` (file path,
AHI unit, volume, encoder bitrate, ...) and start the graph with
`RunFFGraph()`. `StopFFGraph()` is safe to call from a signal handler
or another task.

### 5.2 Auto-build a default pipeline

`BuildFFGraphFromFileA()` is a shortcut: returns a populated graph
(`source -> demux -> codec -> sink`) for a path. Useful when you want
the auto-detected chain but plan to swap the sink for a callback or
transcoder element.

```c
struct FFGraph *g = BuildFFGraphFromFileA("work:foo.wav", NULL);
struct FFElement *defaultSink = /* find the FFK_SINK element */;
DisposeFFElement(defaultSink);
struct FFElement *myMux = NewFFElementA(g, /* FFK_MUX tags */);
LinkFFPads(/* codec src */, GetFFElementPad(myMux, FFPAD_SINK));
RunFFGraph(g);
```

### 5.3 Graph layout for an editor or mixer

```
   track A: file_source -> demux -> codec -+
                                            +-> mixer -> ahi_sink
   track B: file_source -> demux -> codec -+
```

Mixer is itself an `FFElement` with two sink pads and one src pad.
Editors free elements with `DisposeFFElement()` and rewire pads with
`UnlinkFFPad()` / `LinkFFPads()`. The graph's master clock keeps every
element timestamp-synchronised.

### 5.4 Disposal

```c
DeleteFFGraph(g);
```

`DeleteFFGraph()` calls `StopFFGraph()` if needed, disposes every
element it owns, and tears down all inter-element links.

---

## 6. Custom sinks: rendering inside your app

A non-linear editor wants every decoded video frame in a `RastPort`. A
waveform widget wants every PCM block. A music sequencer wants samples
available for offline mixing. Use the built-in callback sink.

```c
LONG OnAudio(APTR user, APTR data, ULONG size,
             struct FFAudioFormat *af, ULONG ts) {
    /* hand 'data' (size bytes, format 'af', timestamp 'ts') to your widget */
    return 0;
}
LONG OnVideo(APTR user, APTR data, ULONG size,
             struct FFVideoFormat *vf, ULONG ts) {
    /* WritePixelArray() into your window's RastPort */
    return 0;
}

struct FFCallbacks cb;
cb.cb_OnFormat   = NULL;
cb.cb_OnAudio    = OnAudio;
cb.cb_OnVideo    = OnVideo;
cb.cb_OnSubtitle = NULL;
cb.cb_OnEvent    = NULL;
cb.cb_UserData   = my_widget;

struct FFElement *sink = NewFFCallbackSinkA(g, &cb, NULL);
```

Wire the callback sink as the audio or video sink of a Movie:

```c
struct TagItem mtags[] = {
    { FFMT_Path,      (ULONG)path },
    { FFMT_AudioSink, (ULONG)sink },
    { TAG_DONE, 0 }
};
movie = OpenFFMovieA(mtags);
```

The callback runs on the player Process. Heavy work (Intuition,
WritePixelArray into a deep mode, blocking DOS calls) should be
deferred via a message port back to your main task.

---

## 7. Render targets and video output

Apps that want video drawn into one of their own Intuition surfaces
hand it over via render-target hint tags on `OpenFFMovieA()` or
`SetFFMovieAttrsA()`. FastForward routes the right pointer to whichever
video sink ends up bound to the movie.

| Tag | Type | Use |
|-----|------|-----|
| `FFMT_Window` | `struct Window *` | Render into the window's RastPort and re-use its IDCMP for resize events. |
| `FFMT_Screen` | `struct Screen *` | Render full-screen on a custom screen. |
| `FFMT_RastPort` | `struct RastPort *` | Explicit RastPort target. |
| `FFMT_BitMap` | `struct BitMap *` | Pre-allocated planar BitMap. Hand-rolled C2P sinks bind to this directly. |
| `FFMT_DestX/Y` | `LONG` | Destination top-left in the RastPort's coordinate space. Defaults to the window's inner top-left when `FFMT_Window` is set. |
| `FFMT_DestWidth/Height` | `ULONG` | Maximum destination rectangle. Zero means use the frame size. |

The hints are advisory - if no video sink ends up plumbed for the
stream (audio-only file, video-track disabled, ...) the hint is
silently ignored.

For native AGA / OCS / ECS sinks the helper of choice is the
chunky-to-planar engine in section [16](#16-chunky-to-planar-helper-aga--ocs--ecs-sinks).

---

## 8. Clock and synchronisation

Every Graph carries a master `FFClock`. Four backends:

| Kind | Backend | Use |
|------|---------|-----|
| `FFCK_TIMER` | `timer.device` `UNIT_MICROHZ` (`ReadEClock`) | Default. ~1us resolution. |
| `FFCK_REALTIME` | `realtime.library` Conductor | Sequencers / NLE timelines that share tempo with CAMD, OctaMED, Bars&Pipes. |
| `FFCK_AUDIO` | Slaves to the audio sink's sample clock | A/V sync. |
| `FFCK_EXTERNAL` | App calls `SetFFClockTime()` itself | Mixer authoring tools. |

Tags on `CreateFFClockA()`:

| Tag | Use |
|-----|-----|
| `FFCT_Kind` | `FFCK_*` |
| `FFCT_Conductor` | `realtime.library` Conductor for `FFCK_REALTIME`. |
| `FFCT_ConductorName` | Look up an existing named Conductor (CAMD, OctaMED). |
| `FFCT_TickRate` | Tick rate hint (PPQN). |
| `FFCT_Tempo` | BPM * 1000. |
| `FFCT_ExternalSync` | `TRUE`: this clock's Player becomes the external sync source. |
| `FFCT_PlayerHandle` | `(struct Player **)`, output: receives the realtime.library Player. |

### 8.1 Driving a sequencer manually

```c
struct TagItem ctags[] = {
    { FFCT_Kind,      FFCK_REALTIME },
    { FFCT_TickRate,  192            },     /* PPQN */
    { FFCT_Tempo,     120000         },     /* 120.000 BPM */
    { TAG_DONE, 0 }
};
struct FFClock *clock = CreateFFClockA(ctags);
StartFFClock(clock);

while (running) {
    struct FFTime next;
    GetFFClockTime(clock, &next);            /* usec, never wraps */
    FFTIME_ADD_USEC(&next, usec_per_tick);    /* schedule next note */
    WaitFFClock(clock, &next, SIGBREAKF_CTRL_C);
}
```

`WaitFFClock()` returns the bitmask of received signals, so
`Wait()`-style multiplexing on Ctrl-C, IDCMP, MIDI input, et cetera
works as usual.

### 8.2 External sync sources

`realtime.library` allows exactly one `Player` per Conductor to be the
external sync source. That Player calls `ExternalSync(player,
minTime, maxTime)` to constrain conductor time, and every other Player
(including FastForward's) follows. On Amiga the natural sources are:

  * **SMPTE timecode** from a hardware genlock or video card (NLE deck control)
  * **MIDI clock** from external sequencer hardware via CAMD
  * **AHI sample clock** when audio is the timing master
  * **LTC / wordclock** from a pro audio interface card
  * **Network sync** (NTP, RTSP timestamps) for cross-machine playback

Two integration patterns are supported.

**Pattern A — FastForward is the timing master.** The application
asks FastForward to become the external sync source. Our internal
Player is created with `PLAYER_ExtSync = TRUE`, the Player handle is
returned via `FFCT_PlayerHandle`, and the application calls
`ExternalSync()` on it from its own time source:

```c
struct Player *player = NULL;
struct TagItem ctags[] = {
    { FFCT_Kind,           FFCK_REALTIME              },
    { FFCT_ConductorName,  (ULONG)"FastForward.Conductor" },
    { FFCT_ExternalSync,   TRUE                       },
    { FFCT_PlayerHandle,   (ULONG)&player             }, /* out */
    { FFCT_TickRate,       192                        }, /* PPQN */
    { TAG_DONE, 0 }
};
struct FFClock *clock = CreateFFClockA(ctags);

/* In the audio interrupt or SMPTE reader: */
LONG hw_now = ReadHardwareTime();
ExternalSync(player, hw_now, hw_now);   /* clamp conductor to hw clock */
```

**Pattern B — A third party owns the Conductor.** Bars&Pipes,
OctaMED, CAMD's metronome, or a custom genlock driver has already
created a named Conductor and is calling `ExternalSync()` on its own
Player. FastForward attaches to that Conductor by name and slaves to
it automatically:

```c
struct TagItem ctags[] = {
    { FFCT_Kind,          FFCK_REALTIME             },
    { FFCT_ConductorName, (ULONG)"BarsAndPipes"     }, /* the master */
    { TAG_DONE, 0 }
};
struct FFClock *clock = CreateFFClockA(ctags);
/* No FFCT_ExternalSync: we are a follower, not the master.       */
/* Every FFElement that uses FFE_SyncToConductor will now wake up */
/* in lock-step with whatever drives BarsAndPipes' conductor.     */
```

This is the same model every realtime.library client uses. CAMD's
MIDI clock follows it, OctaMED's transport follows it, and now
FastForward graphs do too.

---

## 9. Events

Plugins post `FFEvent` records (format change, seek complete,
end-of-stream, decoded metadata tags, QoS feedback, structured errors)
onto the owning Movie. The application drains them on its own task by
waiting on the Movie's signal mask:

```c
ULONG mask = GetFFMovieSignalMask(movie);
ULONG signals;
struct FFEvent ev;

signals = Wait(mask | mywindowmask | SIGBREAKF_CTRL_C);
while (PollFFMovieEvent(movie, &ev) > 0) {
    switch (ev.fe_Kind) {
    case FFEV_EOS:     /* loop or open next */                    break;
    case FFEV_FORMAT:  /* renegotiate; re-query track attrs */    break;
    case FFEV_SEEK:    /* seek completed */                       break;
    case FFEV_FLUSH:   /* upstream flushed */                     break;
    case FFEV_TAGS:    /* ev.fe_Tags: ID3 / Vorbis comment */     break;
    case FFEV_QOS:     /* dropped frames; widen ring buffers */   break;
    case FFEV_PROGRESS:/* buffering / transcode progress */       break;
    case FFEV_NETWORK: /* source went online / offline */         break;
    case FFEV_ERROR:   /* structured error report */              break;
    }
}
```

Plugins call `host->fh_PostEvent(element, &event)` to push events;
the engine attributes them to the Movie that owns the graph.

---

## 10. Metadata

Movie metadata is queried with `GetFFMovieAttrsA()` using a
request / response pair on `FFMETA_Key` plus `FFMETA_String` (for
text) or `FFMETA_Long` (for numeric).

```c
STRPTR artist = NULL;

GetFFMovieAttrsA(movie,
    FFMETA_Key,    FFMETA_Artist,
    FFMETA_String, (ULONG)&artist,
    TAG_DONE);
```

Keys: `FFMETA_Title`, `FFMETA_Artist`, `FFMETA_Album`, `FFMETA_Genre`,
`FFMETA_Comment`, `FFMETA_Copyright`, `FFMETA_Date`, `FFMETA_Language`,
`FFMETA_CodecName`, `FFMETA_BitRate`, `FFMETA_Mime`.

Demuxers post richer tag dumps via `FFEV_TAGS` events during playback;
applications drain them through `PollFFMovieEvent()`.

For canonical 4CC metadata interoperable with photo / catalogue tools,
build the movie's mediatypes object instead and use the full
`metadataclass.h` API. FastForward exposes the player-relevant subset;
mediatypes owns the long tail (cover art, GPS, ID3 round-trip,
sidecars, etc.).

---

## 11. Media probe (file managers, browsers)

Probe without building a playback graph:

```c
struct FFMediaInfo *info;
STRPTR mime;
ULONG duration, tracks;

info = ProbeFFMediaA(
    FFPG_Path, "Work:Tunes/song.wav",
    FFPG_Recognition, FFREC_LIGHT,
    TAG_DONE);

GetFFMediaInfoAttrsA(info,
    FFPG_Mime,       (ULONG)&mime,
    FFPG_Duration,   (ULONG)&duration,
    FFPG_TrackCount, (ULONG)&tracks,
    TAG_DONE);

FreeFFMediaInfo(info);
```

Sources accepted by `ProbeFFMediaA()`:

| Tag | Use |
|-----|-----|
| `FFPG_Path` | Local file |
| `FFPG_FileHandle` | Already-open `BPTR` |
| `FFPG_MemData` + `FFPG_MemSize` | Buffer already in RAM |
| `FFPG_URL` | Extension / MIME guess before a network source connects |

`FFREC_LIGHT` sniffs headers only. `FFREC_HEAVY` opens the demuxer
briefly to learn duration when `p_QueryDuration` exists.

Probe attributes available via `GetFFMediaInfoAttrsA()`:

`FFPG_Mime`, `FFPG_Score` (0..100), `FFPG_Duration`,
`FFPG_TrackCount`, `FFPG_HasAudio`, `FFPG_HasVideo`,
`FFPG_HasSubtitle`, `FFPG_Seekable`, `FFPG_Width`, `FFPG_Height`,
`FFPG_SampleRate`, `FFPG_Channels`, `FFPG_Title`, `FFPG_DemuxerName`.

---

## 12. Thumbnails and still images

`DecodeFFThumbnailA()` decodes one video frame when a video codec
plugin is available:

```c
struct FFFrameResult *frame = DecodeFFThumbnailA(
    FFTH_Path,        path,
    FFTH_Time,        durationUsec / 2,    /* halfway through */
    FFTH_Width,       320,
    FFTH_Height,      240,
    FFTH_PixelFormat, FFVF_RGB24,
    TAG_DONE);

if (frame != NULL) {
    /* frame->fr_Data is fr_Width x fr_Height pixels, stride fr_Stride */
    WritePixelArray(frame->fr_Data, 0, 0, frame->fr_Stride,
                    rp, x, y, frame->fr_Width, frame->fr_Height,
                    RECTFMT_RGB);
    FreeFFFrameResult(frame);
}
```

**Still bitmaps** (PNG, ILBM, JPEG, GIF) should use `datatypes.library`
(`ReadDTObjectA`) for Workbench and file-manager previews until
`png.codec` / `ilbm.codec` plugins land. `DecodeFFThumbnailA()`
returns `NULL` with `FFERR_NOTSUPPORTED` and a message directing apps
to datatypes for those MIME types.

**Animated GIFs** are timed media: future `gif.demux` exposes them as
a video track with frame delays in `FFImageFormat`. Until then,
`gifanim.datatype` covers icon/preview use.

**Subtitle files** (`.srt`, `.ssa`) are `FFTK_SUBTITLE` tracks decoded
by `srt.codec` / `ssa.codec` plugins producing `FFBT_SUBTITLE` buffers
with `FFSubtitleFormat` timing. Plain `.txt` viewing remains a
datatypes concern.

---

## 13. Errors and cancellation

```c
struct FFErrorInfo err;

if (OpenFFMovieA(...) == NULL) {
    GetFFLastError(&err);
    /* err.ei_Code, err.ei_Message, err.ei_Component */
}

CancelFFMovie(movie);   /* abort streaming / hung open */
```

`GetFFLastError()` returns a per-task structured error record - same
model as `IoErr()` on `dos.library`. The component / function names
in the record name the originating engine subsystem or plugin so the
application can include them in error dialogues without having to
maintain its own translation table.

Error codes:

| Code | Meaning |
|------|---------|
| `FFERR_NONE` (0) | Success |
| `FFERR_NOMEM` (-1) | Out of memory |
| `FFERR_NODEV` (-2) | Device unavailable |
| `FFERR_FORMAT` (-3) | Unrecognised container |
| `FFERR_CODEC` (-4) | Codec failure |
| `FFERR_STREAM` (-5) | Stream error |
| `FFERR_SYNC` (-6) | Synchronisation failure |
| `FFERR_BUFFER` (-7) | Buffer underrun / overflow |
| `FFERR_NOTOPEN` (-8) | Object not open |
| `FFERR_NOWINDOW` (-9) | Render target missing |
| `FFERR_HARDWARE` (-10) | Hardware error |
| `FFERR_DECODE` (-11) | Decoder rejected data |
| `FFERR_NETWORK` (-12) | Network failure |
| `FFERR_TIMEOUT` (-13) | Operation timed out |
| `FFERR_NOTSEEKABLE` (-14) | Source cannot seek |
| `FFERR_CANCELLED` (-15) | Cancelled by caller |
| `FFERR_NOTFOUND` (-16) | Resource not found |
| `FFERR_NOTSUPPORTED` (-17) | Feature unsupported |

---

## 14. Per-element tasks and Conductor synchronisation

FastForward maps the BeOS Media Kit's node-per-thread topology onto
Exec primitives. Every `FFElement` defaults to `FFER_INLINE` so
existing linear graphs keep working unchanged; heavy elements opt
into a dedicated Task by passing tags at creation time:

```c
struct TagItem etags[] = {
    { FFE_Plugin,           (ULONG)plugin },
    { FFE_RunMode,          FFER_TASK     },  /* Exec Task, no DOS calls */
    { FFE_TaskPriority,     5             },  /* nice and quick */
    { FFE_StackSize,        16384         },
    { FFE_SyncToConductor,  TRUE          },  /* slave to graph's master clock */
    { FFE_PoolDepth,        4             },  /* 4 buffers in flight per link */
    { TAG_DONE, 0 }
};
struct FFElement *e = NewFFElementA(graph, etags);
```

| Tag | Meaning |
|-----|---------|
| `FFE_RunMode = FFER_INLINE` | Run on caller's task. Default. Zero overhead, single-thread linear graphs. |
| `FFE_RunMode = FFER_TASK` | Dedicated Exec Task. Use for codecs, filters, mixers - anything CPU-bound that should not stall its neighbours. |
| `FFE_RunMode = FFER_PROCESS` | Dedicated DOS Process via `CreateNewProc`. Use for sources and sinks that call `Lock`, `Read`, `OpenDevice` etc. |
| `FFE_TaskPriority` | `BYTE` priority (-128..+127). Default 0. Audio sinks usually +5; demuxers 0; speculative decoders -5. |
| `FFE_StackSize` | Bytes; default 8192. Increase for stack-heavy codecs. |
| `FFE_SyncToConductor` | `BOOL`. When set, FastForward attaches a `realtime.library` Player to the graph's master Conductor and signals the element's task on `PLAYER_AlarmSigBit` at frame boundaries. The BeOS `BTimeSource` pattern done with the Amiga primitive that already exists. Use it on producers (sources, decoders) so they wake at the right time instead of as fast as they can push. |
| `FFE_PoolDepth` | Number of buffers in the per-link ring. 2 is the minimum (double-buffer); 4 is the default; deeper rings absorb more jitter at the cost of more RAM. |

When the graph runs, `RunFFGraph()` walks the element list, starts a
Task for every element whose `FFE_RunMode` is non-INLINE, allocates
per-element message ports and per-link buffer pools, and - for any
element that asked for `FFE_SyncToConductor` - creates a Player
attached to the graph's Conductor. `StopFFGraph()` signals every
running task to exit and tears the plumbing down.

### 14.1 When to use task mode versus inline

| Use case | Recommended layout |
|----------|--------------------|
| Simple WAV / AIFF player | All `FFER_INLINE`. The MVP audio path is single-thread by design — task overhead would be pure waste. |
| MP3 + AHI on a 68040 | Codec `FFER_TASK`, AHI sink `FFER_PROCESS`. Decoder runs ahead of the sink; sink pulls from the buffer pool when DMA needs more samples. |
| NLE timeline | Each track as its own `FFER_TASK`, all attached to the same Conductor with `FFE_SyncToConductor`. Track heads stay sample-accurate even when one track's decoder briefly stalls. |
| Music sequencer | Producers (synth, sampler) `FFER_TASK` with `FFE_SyncToConductor`, mixer `FFER_TASK`, AHI sink `FFER_PROCESS`. The Conductor is shared with OctaMED / CAMD so external transport drives the lot. |
| Network stream | Source `FFER_PROCESS` (DOS-side socket I/O), demux `FFER_TASK` (parse ahead, absorb jitter via deeper `FFE_PoolDepth`), codec `FFER_TASK`, sink `FFER_PROCESS`. |

### 14.2 Topology granularity rule of thumb

Exec context switching is fast on classic Amiga hardware but it is
**not** free. Every `FFER_TASK` / `FFER_PROCESS` boundary costs
roughly one `Signal` and one `Wait` per buffer plus the cache
disturbance of a context flush. On a stock 68030 a five-stage
fine-grained pipeline (`source → demux → filter A → filter B → codec
→ sink`, each on its own task) can spend more cycles in `Signal` /
`WaitPort` than in actual decode work; the asynchronicity win is
overwhelmed by the per-frame switching cost.

Recommended pattern on classic 68k:

  * **Default everything to `FFER_INLINE`.** The graph builder honours
    that; a single caller-task slice runs `Pull → Decode → Filter`
    sequentially with no port traffic at all.
  * **Cross task boundaries only where you actually want the
    asynchrony**: disk / network I/O on the source, the AHI / video
    sink (so it can run at high priority), or one CPU-heavy codec
    that wants to pace ahead of its consumer.
  * **Treat fine-grained per-filter tasks as a 68060 / RTG luxury.**
    They are the right answer when the cost of a context switch is
    dwarfed by the cost of the work between switches; they are the
    wrong answer when the work between switches is itself short.
  * The **AHI sink** is the canonical example of where the boundary
    pays off: it is `FFER_PROCESS` (because `OpenDevice` wants DOS
    context), it bumps its own task priority once playback starts so
    an Intuition window-drag cannot starve it, and it pulls from the
    pool whenever AHI's mixer hook fires. Everything upstream can
    stay `FFER_INLINE` if the codec is light enough.

The framework gives you the asynchronous primitives; the graph
builder does **not** silently fold elements together to "save context
switches". Pick the layout that suits your hardware and your
workload, and audit it on the slowest CPU you intend to support.

---

## 15. Buffer memory classes

Every `FFBuffer` carries an `fb_MemClass` field telling the engine
which memory pool `fb_Data` was drawn from. Plugins that allocate
buffers via `FFHost.fh_AllocBufferClass(host, size, memclass)` get the
right pool automatically:

| `FFBM_*` | Selects | Use |
|----------|---------|-----|
| `FFBM_FAST` | `MEMF_FAST \| MEMF_PUBLIC` | Decoder / filter / demuxer buffers — CPU work area |
| `FFBM_CHIP` | `MEMF_CHIP \| MEMF_PUBLIC` | DMA targets: AHI sample buffers (Paula), blitter sources, copperlists |
| `FFBM_LOCAL` | `MEMF_LOCAL` (24-bit then Chip on 1 MB systems) | 24-bit-addressable buffers for legacy DMA-capable hardware |
| `FFBM_ANY` | `MEMF_ANY` | Engine picks whatever is available |
| `FFBM_VRAM` | RTG card-local memory (Picasso96 / CGX) when available, falls back to `FFBM_FAST` today | Future video sinks: decode straight into the framebuffer with no Zorro round-trip. Reserved as a stable hint so plugins written today keep working when the RTG-aware allocator lands. |

The cardinal rule: **only the final sink stage requests Chip RAM.**
Decoders, filters, and codecs all stay in Fast RAM, where the 68k is
fastest. The AHI sink converts at the last possible moment into a
Chip-RAM ring buffer that Paula DMAs from with zero CPU cost; native
AGA / OCS / ECS video sinks decode into Fast-RAM chunky buffers and
call `RenderFFC2P()` to scatter the result into the Chip-RAM
playfield planes; RTG sinks skip C2P entirely and write chunky
straight into `FFBM_VRAM`. The graph never copies bytes between Fast
and Chip more than once per stream.

### 15.1 Refcount and fan-out

`FFBuffer` carries a `fb_RefCount` (initialised to 1 on acquire).
When you fan a buffer out to two consumers (demux → audio + video,
source → tee → two filters), each consumer that wants to keep the
buffer alive past return calls `FFHost.fh_RetainBuffer(buf)` and
later `FFHost.fh_ReleaseBuffer(host, buf)`. The buffer recycles to
its free port (or, for non-pooled buffers, calls `FFBufferFree`) only
when the count reaches zero. Plugins that consume in lock-step with
their input do not touch the refcount at all.

---

## 16. Chunky-to-planar helper (AGA / OCS / ECS sinks)

Native chipset video sinks need to turn 8-bit chunky frames (decoded
in Fast RAM) into planar Chip-RAM bitmaps the copper / blitter can
display. FastForward ships a hyper-optimised helper for this hot
path so every video plugin does not reinvent it. Include
`<fastforward/ff_c2p.h>` for the request struct, tags, and flags.

Typical sink setup:

```c
struct FFC2PContext *c2p;
struct FFC2PRequest  req;

c2p = CreateFFC2P(
    FFC2PT_BitMap,        playfield,
    FFC2PT_AssumeAligned, TRUE,           /* full-frame blits */
    TAG_DONE);

req.cr_Chunky   = buf->fb_Data;           /* FFBM_FAST decode buffer */
req.cr_StartX   = 0;
req.cr_StartY   = 0;
req.cr_Width    = width;
req.cr_Height   = height;
req.cr_SrcModulo = width;                 /* tight rows; omit when
                                             cr_Width == stride */
req.cr_Flags    = FFC2PF_NO_TRAILING_RMW; /* full-width overwrite */
RenderFFC2P(c2p, &req);
```

Plugins receive the same three functions through `FFHost.fh_C2PCreate`
/ `fh_C2PRender` / `fh_C2PDispose` so they never need to link against
a separate C2P library. `CreateFFC2P` selects the backend once from
`SysBase->AttnFlags`: 68020+ uses the register-pack path for the
full-byte body, while 68000 / 68010 uses the bitspread fallback. The
engine still builds the 2 KiB bitspread lookup table once per library
open because both backends use it for leading / trailing partial-byte
edges.

| API | Purpose |
|-----|---------|
| `CreateFFC2PA(tags)` | Bind to a `struct BitMap *`, cache plane pointers. Returns opaque `FFC2PContext *`. |
| `RenderFFC2P(ctx, &req)` | Blit one chunky rectangle into the bound bitmap. Returns `FFC2P_OK` or negative `FFC2P_*`. |
| `DeleteFFC2P(ctx)` | Free the context; shared table stays until library expunge. |

Per-call flags (`cr_Flags`):

| Flag | Effect |
|------|--------|
| `FFC2PF_NO_TRAILING_RMW` | Skip read-modify-write on the right edge (full-width overwrite, the common case for a full-frame video sink). |
| `FFC2PF_NO_LEADING_RMW` | Same for the left edge. |
| `FFC2PF_REENTRANT` | Caller promises this context is only ever touched by the calling task; engine skips the `Forbid()` it would otherwise wrap around the cached plane-pointer array. |

RTG note: Picasso96 / CGX framebuffers are chunky — those sinks use
`FFBM_VRAM` and `memcpy`, not this helper.

The engine does **not** manage double-buffer flipping itself: that is a
compositor concern best done with a copperlist (cheap) or
`AllocSpriteData` / `SetRGB32` / etc. The C2P helper produces correct
planar data inside the bitmap the caller hands it; the caller swaps
front / back planes via plane-pointer rewrites in a copperlist when
it wants a clean tear-free flip.

---

## 17. Memory-safe counted buffers (`FFString`, `FFData`)

Plugin code touches untrusted bytes by definition - a malformed
container should never overrun a C buffer in the host. The public ABI
therefore exposes two counted-buffer types and a set of inline helpers
in `<fastforward/ff_string.h>`:

```c
struct FFString {
    STRPTR  fs_Data;
    ULONG   fs_Length;     /* used bytes, not counting any trailing NUL */
    ULONG   fs_Capacity;   /* allocated bytes; 0 == borrowed view       */
    UWORD   fs_Encoding;   /* FFSE_LATIN1 / FFSE_UTF8 / FFSE_LOCAL / ...*/
    UWORD   fs_Flags;      /* FFSF_OWNED / FFSF_NUL_TERMINATED /        */
                           /* FFSF_READONLY / FFSF_TRUNCATED            */
};

struct FFData {
    APTR    fd_Data;
    ULONG   fd_Length;
    ULONG   fd_Capacity;
    ULONG   fd_Flags;
};
```

Two modes of use:

**Borrowed (zero-copy view)** — wrap a pointer you already trust:

```c
struct FFString title;
FFBorrowCString(&title, "Song Title", FFSE_LATIN1);
/* title now points at the literal; FFDisposeStringAlloc is a no-op */
```

**Owned (allocated, bounded)** — give the library a buffer of fixed
capacity it can fill safely:

```c
struct FFString *name = FFNewStringAlloc(64, FFSE_LATIN1);
FFCopyIntoString(name, src_bytes, src_length);
if (name->fs_Flags & FFSF_TRUNCATED) {
    /* tag came in longer than 63 bytes - we still have a valid
       NUL-terminated prefix in name->fs_Data and the truncation
       was deliberate */
}
FFDisposeStringAlloc(name);
```

`FFCopyIntoString` never writes past `fs_Capacity-1`, always
NUL-terminates, and sets `FFSF_TRUNCATED` when the source did not
fit. `FFCopyIntoData` is the binary equivalent for codec private
data, demux header bytes, packet payloads etc.

Other inline helpers worth knowing:

| Helper | Purpose |
|--------|---------|
| `FFBorrowData(d, ptr, len)` | Wrap counted bytes you already own |
| `FFBorrowString(s, ptr, len, enc)` | Wrap counted text with a known encoding |
| `FFStringIsEmpty(s)` | TRUE if NULL or zero-length |
| `FFStringEqual(a, b)` | Byte-exact equality on length-prefix |
| `FFNewDataAlloc(cap)` / `FFDisposeDataAlloc(d)` | Bounded byte buffer |

Rules of thumb for plugin authors:

  1. Never call `FFStrCopy()` on data that came out of a media file.
     Use `FFCopyIntoString()` into an owned `FFString`, or
     `FFCopyIntoData()` into an owned `FFData`.
  2. Treat container header fields, codec private blobs, and metadata
     tag strings as **counted from byte one** - they have an explicit
     length on disk; respect it.
  3. When returning a value to the host, prefer `FFBorrow*` for
     memory you own and `FFNew*Alloc` for memory you allocate fresh.
  4. `FFSF_OWNED` is the single bit that tells `FFDispose*Alloc`
     whether to call `FreeMem`, so mixing owned and borrowed views
     inside the same code path is safe.

`STRPTR` is still used at the boundary where AmigaOS expects it
(filenames, assigns, tag values for `OpenLibrary`-style calls) and
for fixed-size identifier fields inside structs like
`FFErrorInfo.ei_Component`. Anywhere the library accepts or returns
text *derived from media content*, the counted form is the safe path.

---

## 18. Plugin authoring

`Source/include/libraries/ffplugin.h` is the plugin contract. A
plugin is a `LoadSeg` binary that begins with `FFPluginHead` (security
word `0x70FF4E75`, id `'FFPI'`) and exposes one or more `FFPlugin`
records. The implemented plugin sources live flat in
`Source/plugins/`; binary names use the plugin kind as the extension,
e.g. `pcm.demux`, `pcm.codec`, `file.source`, `ahi.sink`.

### 18.1 Plugin kinds

| Kind | Number | Mandatory entry points | Optional |
|------|--------|------------------------|----------|
| `FFK_SOURCE` | 1 | `Open`, `Pull`, `Close` | `Seek`, `QueryDuration` |
| `FFK_DEMUX` | 2 | `Open`, `Push`, `Pull`, `Close` | `Seek` |
| `FFK_CODEC` | 3 | `Open`, `Push`, `Pull`, `Close` | |
| `FFK_FILTER` | 4 | `Open`, `Push`, `Pull`, `Close` | |
| `FFK_SINK` | 5 | `Open`, `Push`, `Close` | |
| `FFK_MUX` | 6 | `Open`, `Push`, `Pull`, `Close` | |
| `FFK_CLOCK` | 7 | Defined by clock plugin contract | |

### 18.2 Capability flags

Plugins advertise the `FFC_*` capability bitmask in `p_Caps`:

| Flag | Meaning |
|------|---------|
| `FFC_AUDIO` | Plugin handles audio data |
| `FFC_VIDEO` | Plugin handles video data |
| `FFC_REENTRANT` | Multiple instances safe; properties may change at runtime |
| `FFC_ENCODER` | Codec encodes as well as decodes |
| `FFC_SEEK` | Supports random-access seek |
| `FFC_CLOCK_SLAVE` | Plugin can drive the master clock |
| `FFC_DATA` | Generic data (subtitles, MIDI) |
| `FFC_LIVE` | Live / non-seekable stream |
| `FFC_IMAGE` | Still or animated image |
| `FFC_SUBTITLE` | Timed text overlay |

### 18.3 Host services

Plugins receive an `FFHost` struct with allocator, logger, library
opener, current clock pointer, event poster, pooled buffer allocator
and the chunky-to-planar helpers. State lives in `FFInstance.fi_Private`;
reentrancy is automatic because every `Open` allocates a fresh
instance.

### 18.4 GPL plugins

GPL engines (faad2, libmpeg2, lame, optional liba52) ship as separate
plugin binaries that the engine loads at runtime; they are never
linked into `fastforward.library` or non-GPL plugins. All plugin
binaries live in the same `LIBS:FastForward/Plugins/` directory
regardless of licence — distribution boundaries are handled at
packaging time, not at runtime.

See `Docs/PLUGIN_GUIDE.md` for the full plugin authoring tutorial.

---

## 19. mediatypes.library integration

`mediatypes.library` owns media-type identification (MIME / format
kind) and the BOOPSI object surface. FastForward owns the multimedia
pipeline runtime. The two libraries are designed to be used together:

  * For format / MIME identification, applications hand bytes to
    `SniffMediaTypeA()` / `ExamineMT()` (mediatypes) rather than
    reinventing detection in FastForward.
  * For full multimedia playback / transcoding / mixing, a mediatypes
    object identifies the format and exposes substreams via
    `containerclass.h`; the object then builds a FastForward Graph and
    hands execution off — `fastforward.library` provides typed FIFO
    endpoints, demuxers, decoders, renderers, sinks.
  * Conversely, FastForward defers to mediatypes for format
    recognition. Until `mediatypes.library` ships, the engine falls
    back to a small built-in sniffer.

In practice a player application can use either surface:

  * Use FastForward directly (`OpenFFMovieA`) when you only need to
    play a single file, you don't care about generic BOOPSI dispatch,
    and you don't need cover-art / sidecar / Workbench integration.
  * Use mediatypes (`NewMTObjectA`) when you want a uniform handle to
    a piece of media, with full metadata, sidecar persistence,
    catalogue-tool support, optional `datatypes.library`
    interoperability, and an *optional* hand-off to FastForward when
    real playback is requested.

---

## 20. Reference: enums, error codes, transport rates

### 20.1 Movie state (`GetFFMovieState`)

| State | Value | Meaning |
|-------|-------|---------|
| `FFMS_STOPPED` | 0 | Opened but not yet started |
| `FFMS_OPENED` | 1 | Synchronous open completed |
| `FFMS_PREROLL` | 2 | Filling buffers before play |
| `FFMS_PLAYING` | 3 | Actively decoding and presenting |
| `FFMS_PAUSED` | 4 | Decoding suspended at position |
| `FFMS_FINISHED` | 5 | Reached EOS without error |
| `FFMS_ERROR` | 6 | Playback aborted; see `GetFFLastError()` |

### 20.2 Track kinds (`FFTA_Kind`)

| Kind | Value |
|------|-------|
| `FFTK_AUDIO` | 1 |
| `FFTK_VIDEO` | 2 |
| `FFTK_DATA` | 3 |
| `FFTK_MIDI` | 4 |
| `FFTK_SUBTITLE` | 5 |

### 20.3 Source kinds (`FFSO_Kind`)

| Kind | Value | Use |
|------|-------|-----|
| `FFSK_FILE` | 1 | DOS file |
| `FFSK_URL` | 2 | Network location |
| `FFSK_MEMORY` | 3 | In-memory buffer |
| `FFSK_CALLBACK` | 4 | `FFIOCallbacks` byte stream |

### 20.4 Clock kinds (`FFCT_Kind`)

| Kind | Value | Backend |
|------|-------|---------|
| `FFCK_TIMER` | 1 | `timer.device` `EUNIT_MICROHZ` |
| `FFCK_REALTIME` | 2 | `realtime.library` Conductor |
| `FFCK_AUDIO` | 3 | Audio sink sample clock |
| `FFCK_EXTERNAL` | 4 | App-driven |

### 20.5 Seek / control flags (`SeekFFMovie`)

| Flag | Meaning |
|------|---------|
| `FFCF_FLUSH` | Discard pending buffers before seeking |
| `FFCF_KEYFRAME` | Snap to the nearest keyframe |
| `FFCF_BACKWARD` | Prefer seeking backwards over forwards |
| `FFCF_ACCURATE` | Decode forward from keyframe to land on the exact frame |

### 20.6 Transport rate presets (`FFMT_PlayRate`, signed Q16.16)

| Constant | Hex | Meaning |
|----------|-----|---------|
| `FF_RATE_STOP` | `0x00000000` | Stop / pause |
| `FF_RATE_PAUSE` | `0x00000000` | Alias for STOP |
| `FF_RATE_PLAY` | `0x00010000` | Normal forward (1.0) |
| `FF_RATE_FF_2X` | `0x00020000` | Fast-forward 2x |
| `FF_RATE_FF_4X` | `0x00040000` | Fast-forward 4x |
| `FF_RATE_FF_8X` | `0x00080000` | Fast-forward 8x |
| `FF_RATE_SLOW_HALF` | `0x00008000` | Slow motion (0.5) |
| `FF_RATE_REVERSE` | `-0x00010000` | Normal reverse |
| `FF_RATE_REWIND_2X` | `-0x00020000` | Rewind 2x |
| `FF_RATE_REWIND_4X` | `-0x00040000` | Rewind 4x |
| `FF_RATE_REWIND_8X` | `-0x00080000` | Rewind 8x |

### 20.7 Loop modes (`FFMT_LoopMode`)

| Mode | Value | Behaviour |
|------|-------|-----------|
| `FFLM_OFF` | 0 | Play once, stop at end |
| `FFLM_LOOP` | 1 | Return to start at end |
| `FFLM_PINGPONG` | 2 | Alternate forward / reverse at boundaries |
| `FFLM_REGION` | 3 | Loop between `FFMT_LoopStart` and `FFMT_LoopEnd` |

### 20.8 Event kinds (`FFEvent.fe_Kind`)

| Kind | Value | Carried payload |
|------|-------|-----------------|
| `FFEV_FORMAT` | 1 | Format change negotiation |
| `FFEV_SEEK` | 2 | Downstream seek completed |
| `FFEV_FLUSH` | 3 | Upstream flushed pending data |
| `FFEV_EOS` | 4 | End of stream |
| `FFEV_TAGS` | 5 | Metadata tag list available |
| `FFEV_QOS` | 6 | Quality-of-service feedback |
| `FFEV_PROGRESS` | 7 | Buffering / transcode progress |
| `FFEV_NETWORK` | 8 | Network state change |
| `FFEV_ERROR` | 9 | Structured error posted to movie |

### 20.9 Probe recognition (`FFPG_Recognition`)

| Mode | Value | Behaviour |
|------|-------|-----------|
| `FFREC_LIGHT` | 0 | Header sniff only; fast |
| `FFREC_HEAVY` | 1 | Open demuxer briefly for duration / tracks |

### 20.10 Buffer types (`FFBuffer.fb_Type`)

| Type | Value | Use |
|------|-------|-----|
| `FFBT_UNKNOWN` | 0 | Untyped / placeholder |
| `FFBT_PACKET` | 1 | Opaque container packet |
| `FFBT_PCM` | 2 | Decoded PCM audio |
| `FFBT_VIDEO` | 3 | Decoded video frame |
| `FFBT_DATA` | 4 | Generic data |
| `FFBT_EVENT` | 5 | Control event, no payload |
| `FFBT_SUBTITLE` | 6 | Timed text cue (see `FFSubtitleFormat`) |
| `FFBT_IMAGE` | 7 | Still or animated frame (see `FFImageFormat`) |
| `FFBT_TEXT` | 8 | Plain untimed text chunk |

### 20.11 Log levels (`SetFFLogLevel`)

| Level | Value | Behaviour |
|-------|-------|-----------|
| `FFLOG_NONE` | 0 | Silence |
| `FFLOG_ERROR` | 1 | Errors only |
| `FFLOG_WARN` | 2 | Warnings and errors (default) |
| `FFLOG_INFO` | 3 | Informational notices |
| `FFLOG_DEBUG` | 4 | Verbose internal traces |

---

## Appendix A: Quick recipes

### A.1 Play an audio file in 30 lines of C

```c
#include <libraries/fastforward.h>
#include <proto/fastforward.h>
#include <proto/exec.h>
#include <dos/dos.h>

struct Library *FastForwardBase;

int main(int argc, char **argv)
{
    struct FFMovie *m;
    ULONG mask, signals;
    struct FFEvent ev;

    if (argc < 2) return 5;

    FastForwardBase = FF_OpenLibrary(FF_API_VERSION);
    if (!FastForwardBase) return 20;
    LoadFFPlugins(NULL);

    m = OpenFFMovie(FFMT_Path,     (ULONG)argv[1],
                    FFMT_AutoPlay, TRUE);
    if (!m) goto out;

    mask = GetFFMovieSignalMask(m);
    while (GetFFMovieState(m) == FFMS_PLAYING ||
           GetFFMovieState(m) == FFMS_PREROLL) {
        signals = Wait(mask | SIGBREAKF_CTRL_C);
        if (signals & SIGBREAKF_CTRL_C) { StopFFMovie(m); break; }
        while (PollFFMovieEvent(m, &ev) > 0)
            if (ev.fe_Kind == FFEV_EOS) goto done;
    }
done:
    CloseFFMovie(m);
out:
    UnloadFFPlugins();
    FF_CloseLibrary(FastForwardBase);
    return 0;
}
```

### A.2 Background music for a game (looped)

```c
movie = OpenFFMovie(
    FFMT_Path,     (ULONG)"music:level1.mod",
    FFMT_AutoPlay, TRUE,
    FFMT_LoopMode, FFLM_LOOP,
    FFMT_Volume,   0x8000);   /* 50% so SFX bury it cleanly */
```

### A.3 Show a poster frame for a video file

```c
struct FFTime at;
struct FFFrameResult *frame;

FFTIME_SET_USEC(&at, 5 * FF_USEC_PER_SEC);   /* 5 seconds in */
frame = DecodeFFThumbnail(
    FFTH_Path,        clipPath,
    FFTH_Time,        &at,
    FFTH_Width,       160,
    FFTH_Height,      120,
    FFTH_PixelFormat, FFVF_RGB24);
if (frame) {
    WritePixelArray(frame->fr_Data, 0, 0, frame->fr_Stride,
                    rp, x, y, frame->fr_Width, frame->fr_Height,
                    RECTFMT_RGB);
    FreeFFFrameResult(frame);
}
```

### A.4 Probe a folder and populate a file-manager listing

```c
struct ExAllControl *ctrl = AllocDosObject(DOS_EXALLCONTROL, NULL);
/* ... ExAll loop omitted ... */
for (each entry e) {
    struct FFMediaInfo *info = ProbeFFMedia(
        FFPG_Path,        e->ed_Name,
        FFPG_Recognition, FFREC_LIGHT);
    if (info) {
        STRPTR mime = NULL;
        ULONG  dur  = 0;
        GetFFMediaInfoAttrs(info,
            FFPG_Mime,     (ULONG)&mime,
            FFPG_Duration, (ULONG)&dur);
        AddRow(e->ed_Name, mime, dur);
        FreeFFMediaInfo(info);
    }
}
```

### A.5 Cancel a stuck network open

```c
movie = OpenFFMovie(FFMT_URL, (ULONG)"http://example.com/foo.mp4",
                    FFMT_AsyncOpen, TRUE,
                    FFMT_OpenSignal, openSig);
/* user clicks Cancel before the OpenSignal fires */
CancelFFMovie(movie);
CloseFFMovie(movie);
```

### A.6 Render decoded audio into your own widget

```c
LONG OnAudio(APTR user, APTR data, ULONG size,
             struct FFAudioFormat *af, ULONG ts) {
    Waveform_Append((Waveform *)user, data, size, af->af_SampleRate);
    return 0;
}

struct FFCallbacks cb = { NULL, OnAudio, NULL, NULL, NULL, my_widget };
struct FFGraph    *g  = BuildFFGraphFromFile(path, TAG_DONE);
struct FFElement  *sink = NewFFCallbackSink(g, &cb, TAG_DONE);
/* find and replace the default audio sink with `sink`, then run */
RunFFGraph(g);
```

### A.7 Transcode a file in five lines

```c
struct FFGraph *g = BuildFFGraphFromFile("in.wav", TAG_DONE);
/* find the default sink and dispose it; install a file mux instead */
ReplaceWithFileMux(g, "out.aiff");
RunFFGraph(g);
WaitForGraphCompletion(g);
DeleteFFGraph(g);
```

### A.8 Tempo-quantised sequencer step

```c
struct FFClock *clk = CreateFFClock(
    FFCT_Kind,     FFCK_REALTIME,
    FFCT_TickRate, 192,                 /* PPQN */
    FFCT_Tempo,    140000);             /* 140 BPM */
StartFFClock(clk);

while (running) {
    ULONG now  = GetFFClockTime(clk);
    ULONG sigs = WaitFFClock(clk, now + 1, midiInSig | SIGBREAKF_CTRL_C);
    if (sigs & SIGBREAKF_CTRL_C) break;
    if (sigs & midiInSig) Drain_MidiInput();
    Trigger_NextStep(now + 1);
}
```

---

## Appendix B: Integration cheatsheet

| Goal | Recipe |
|------|--------|
| Play a file | Open Movie with `FFMT_Path` and `FFMT_AutoPlay`. Wait on signal mask. |
| Background music for a game | Same, plus `FFMT_LoopMode = FFLM_LOOP`. |
| Custom video output | `NewFFCallbackSinkA()`, pass via `FFMT_VideoSink`. |
| Waveform display | `FFMT_AudioSink` = callback sink. Hand samples to a widget. |
| Transcoder | `BuildFFGraphFromFileA()`, replace sink with a file mux element, run graph. |
| NLE timeline | `CreateFFGraphA()`, multiple sources via mixer / compositor element, master `FFClock` `FFCK_REALTIME`. |
| Sequencer | `CreateFFClockA(FFCK_REALTIME)`, dispatch events with `WaitFFClock()`. |
| File manager preview | `ProbeFFMediaA()` for metadata; still images via `datatypes.library`; timed media via `DecodeFFThumbnailA()` when a video decoder exists. |
| Browser / streaming | `OpenFFMovieA(FFMT_URL, url, ...)` today; `http.source` / `hls.demux` plugins supply bytes later. |
| Cancel network open | `CancelFFMovie()` signals the player process and posts `FFEV_ERROR`. |
| Tape-deck rewind | `RewindFFMovie(m)` (composes `StopFFMovie` + `SeekFFMovie(m, 0, 0)`). |
| Fast-forward 4x | `ScanFFMovie(m, FF_RATE_FF_4X)`. |
| AGA video sink | Decode chunky into `FFBM_FAST`, call `RenderFFC2P()` into `FFBM_CHIP` BitMap, rewrite copperlist plane pointers to double-buffer. |
| RTG video sink | Decode chunky directly into `FFBM_VRAM`, `memcpy` straight into the framebuffer. |
| Counted strings | Use `<fastforward/ff_string.h>` `FFCopyIntoString()` / `FFNewStringAlloc()` for any text coming out of a media file. |
