# RePlay

RePlay is a media player for AmigaOS 3.2, built entirely from ReAction
classes: window.class, layout.gadget, listbrowser, chooser, requester.class,
arexx.class and FastForward's own player.gadget / playback.gadget. It does
what Play does and adds a playlist, a Media Information window,
preferences, an ARexx port and iconify.

## Features

- A resizable, font-sensitive window. The video sits on top and the
  transport strip below it (play/pause, stop, skip, scrub bar, time,
  volume, mute). Below that is a row with Previous / Next, Video / Audio /
  Subtitles toggles, the status line, the time and the List / Info buttons.
- Video is letterboxed, stretched or shown 1:1 centred (Video / Fit).
  Window Size fits the window to the video at 1x or 2x, or keeps the
  window as it is.
- Audio-only files collapse the window to a visualiser band (Video /
  Visualiser, 72 pixels) above the controls. With "Show album art" on
  (the default) the file's embedded cover art, decoded by your picture
  datatypes, sits left of the oscilloscope (albumart.visual); files
  without art, or a system without albumart.visual, get the scope.
- When the movie has subtitles (a sidecar `.srt` or a text stream), they
  show in a two-line band above the transport.
- Open File (ASL, multi-select), Open URL (http, https, rtsp, hls ...),
  and a Recent submenu that is kept between runs.
- Drop files or drawers on the window to add them to the playlist.
- The playlist window lists title and time. You can add, remove, clear and
  reorder items, and double-click (or press Return) to play one. Repeat
  can be off, one (loop) or all, and Shuffle is available. Playlists load
  and save as M3U (`#EXTINF`) or PLS. At the end of an item the next one
  starts. Items that will not open are skipped, but only once round the
  list.
- Media Information shows the file, its metadata (title, artist, album,
  date, genre, comment, copyright, format), every stream (codec, size,
  frame rate, sample rate, channels, language, on/off) and live
  statistics. The statistics are bitrates, frame rate, frames decoded and
  dropped, A/V drift, the clock and the pipeline elements. They refresh
  every second.
- Save Snapshot writes the current video area to an IFF ILBM through
  datatypes.library (screens of 256 colours or fewer).
- Iconify uses the title-bar gadget or Project / Iconify. Playback goes
  on while iconified (video keeps time and is shown again, like the
  visualiser, when you reopen the window). If the item ends while
  iconified, the playlist moves on when you reopen the window.
- The window position and size, the volume, the recent files and the
  last drawer are remembered between runs.

## Keys

| Key | Action |
| --- | --- |
| Space, Return | Play / pause |
| S | Stop |
| Cursor left / right | Back / forward 10 s |
| Cursor down / up | Back / forward 1 min |
| `<` `>` | Rewind / fast forward (needs engine rate support) |
| N / B | Next / previous item |
| M | Mute |
| + / - | Volume up / down |
| L | Loop (repeat one) on / off |
| R | Shuffle |
| V | Show video on / off |
| T | Subtitles on / off |
| F | Cycle fit mode |
| 1 / 2 / 0, Z | Window size 1x / 2x / keep; Z toggles 1x and 2x |
| P | Playlist window |
| I | Media Information |
| O | Open File |
| Help | About |
| Q, Esc | Quit |

The menus have Amiga-key shortcuts as well: O, U (URL), K (close),
F (snapshot), I, H (iconify), Q, P, S, A (start), `[` `]` `{` `}`, B, N,
L, R, M, `+` `-`, V, T, 1, 2, 0 and Y (playlist).

## ARexx

The first RePlay opens the port `REPLAY`, and further copies open
`REPLAY.1`, `REPLAY.2` and so on. The About requester shows the port name.

| Command | Result |
| --- | --- |
| `OPEN FILE/A` | Replace the playlist with a file, drawer, playlist or URL, then play it |
| `ADD FILE/A` | Append to the playlist (starts it if nothing is loaded) |
| `PLAY`, `PAUSE`, `STOP` | Transport |
| `SEEK TIME/A/N,RELATIVE/S` | Seek to TIME seconds, or by TIME seconds with RELATIVE |
| `VOLUME LEVEL/N` | Set the volume (0–100); RESULT is the volume |
| `MUTE ON/S,OFF/S` | Mute on, off or toggle; RESULT is 1 when muted |
| `NEXT`, `PREV`, `CLEAR` | Playlist |
| `GETPOS`, `GETDURATION` | Seconds |
| `GETSTATE` | `PLAYING` `PAUSED` `STOPPED` `FINISHED` `OPENED` `ERROR` `NONE` |
| `GETTITLE` | Title of the current item |
| `SHOW` | Uniconify and bring the window to the front |
| `QUIT` | Quit |

RC is 0 on success, 5 when there is nothing to act on and 10 on failure.

```rexx
/* Play a file and report its length */
ADDRESS REPLAY
OPTIONS RESULTS
OPEN '"Work:Music/song.mp3"'
GETDURATION
SAY 'Duration:' RESULT 's'
```

## Starting

CLI template:

    RePlay FILES/M,PUBSCREEN/K,PLAYLIST/K,MUTE/S,LOOP/S,SHUFFLE/S,INFO/S,DEBUG/S,TRACE/S

Files and drawers are queued and the first one plays. `PLAYLIST` loads
an M3U or PLS file, `INFO` opens Media Information and `DEBUG` turns on
FastForward debug logging to the shell RePlay was started from; `TRACE`
adds per-buffer detail (see Docs/LOGGING.md). RePlay prints nothing
otherwise.

From Workbench you can double-click RePlay, select project icons and
shift-double-click RePlay, or give projects RePlay as their default tool.
The tooltypes `PUBSCREEN=`, `PLAYLIST=`, `MUTE`, `LOOP`, `SHUFFLE`,
`INFO`, `DEBUG` and `TRACE` work like the CLI options.

## Preferences

Project / Preferences sets the fit mode, the window size, repeat,
shuffle, the visualiser and album art (`ALBUMART`), subtitles, the AHI
unit, an extra plugin drawer and whether the window position is
remembered. Save writes
`ENVARC:RePlay.prefs` and `ENV:RePlay.prefs`; Use writes only `ENV:`.
Changes made from the menus last for the current session only. The file
holds plain `KEY=VALUE` lines. AHI unit and plugin drawer changes apply
the next time RePlay starts.

## Requirements

- AmigaOS 3.2 (window.class 47 and the 3.2 ReAction classes)
- `LIBS:fastforward.library` and its plugins
- `SYS:Classes/Gadgets/player.gadget` (also holds playback.gadget)
- AHI for sound

## Build and install

With SAS/C 6.58:

    1> cd FastForward/Source/RePlay
    1> smake
    1> smake install

`SCOPTIONS` adds `/include` (FastForward headers) and `/player.gadget`
(gadget headers) to the include path. `smake install` copies `RePlay`
and `RePlay.info` to `FastForward/SYS/Utilities/`. Install player.gadget
with `smake install` in `Source/player.gadget`.

## Files

| File | Contents |
| --- | --- |
| `replay.c` | startup, libraries, main loop, commands, open/close, iconify, snapshot |
| `replay_gui.c` | main window, menus, requesters, status / time / subtitles |
| `replay_playlist.c` | playlist model and window, M3U / PLS |
| `replay_info.c` | Media Information window |
| `replay_prefs.c` | preferences file and window |
| `replay_arexx.c` | ARexx port |
| `replay.h` | shared state and prototypes |
| `replay_strings.h` | every user-visible string |

Known gaps are listed in `FastForward/TODO.md` (RePlay section).
