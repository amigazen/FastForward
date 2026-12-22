/*
 * SPDX-License-Identifier: BSD-2-Clause
 * SPDX-FileCopyrightText: Copyright 2026 amigazen project
 *
 * Copyright (c) 2026, amigazen project
 * All rights reserved.
 */

/*
 * replay_strings.h - every user-visible RePlay string, in one table.
 *
 * The table is an X-macro list: RPS(id, "text"). The header includes
 * itself with RP_STRINGS_BODY defined to expand the list once into the
 * MSG_* enum and once (replay.c, RP_STRINGS_IMPLEMENT) into the string
 * array, so no single macro has to hold the whole table. Code reaches a string only through
 * RP_STR(MSG_x), so a locale.library catalog can later replace the
 * array lookup (GetCatalogStr(cat, id, RP_Strings[id])) without
 * touching any caller. Keep ids stable once a catalog exists.
 *
 * Menu shortcut keys are strings too (MSG_KEY_*), so a translation can
 * move them along with the labels.
 */

#ifdef RP_STRINGS_BODY

RPS(MSG_APP_NAME,          "RePlay")
RPS(MSG_WIN_TITLE_FMT,     "RePlay - %s")
RPS(MSG_ICON_TITLE,        "RePlay")
RPS(MSG_SCREEN_TITLE,      "FastForward RePlay")
/* menus: titles */
RPS(MSG_MENU_PROJECT,      "Project")
RPS(MSG_MENU_PLAYBACK,     "Playback")
RPS(MSG_MENU_AUDIO,        "Audio")
RPS(MSG_MENU_VIDEO,        "Video")
RPS(MSG_MENU_PLAYLIST,     "Playlist")
/* Project */
RPS(MSG_MI_OPEN,           "Open File...")
RPS(MSG_MI_OPENURL,        "Open URL...")
RPS(MSG_MI_RECENT,         "Recent")
RPS(MSG_MI_RECENT_EMPTY,   "(none)")
RPS(MSG_MI_RECENT_CLEAR,   "Clear Recent")
RPS(MSG_MI_CLOSE,          "Close")
RPS(MSG_MI_SNAPSHOT,       "Save Snapshot...")
RPS(MSG_MI_INFO,           "Media Information...")
RPS(MSG_MI_PREFS,          "Preferences...")
RPS(MSG_MI_ABOUT,          "About...")
RPS(MSG_MI_ICONIFY,        "Iconify")
RPS(MSG_MI_QUIT,           "Quit")
/* Playback */
RPS(MSG_MI_PLAYPAUSE,      "Play / Pause")
RPS(MSG_MI_STOP,           "Stop")
RPS(MSG_MI_START,          "Go to Start")
RPS(MSG_MI_BACK10,         "Back 10 s")
RPS(MSG_MI_FWD10,          "Forward 10 s")
RPS(MSG_MI_BACK60,         "Back 1 min")
RPS(MSG_MI_FWD60,          "Forward 1 min")
RPS(MSG_MI_FFWD,           "Fast Forward")
RPS(MSG_MI_REVERSE,        "Rewind")
RPS(MSG_MI_PREV,           "Previous")
RPS(MSG_MI_NEXT,           "Next")
RPS(MSG_MI_REPEAT,         "Repeat")
RPS(MSG_MI_REPEAT_OFF,     "Off")
RPS(MSG_MI_REPEAT_ONE,     "One (Loop)")
RPS(MSG_MI_REPEAT_ALL,     "All")
RPS(MSG_MI_SHUFFLE,        "Shuffle")
/* Audio */
RPS(MSG_MI_MUTE,           "Mute")
RPS(MSG_MI_VOLUP,          "Volume Up")
RPS(MSG_MI_VOLDOWN,        "Volume Down")
RPS(MSG_MI_AUDIO,          "Play Audio Track")
/* Video */
RPS(MSG_MI_VIDEO,          "Show Video")
RPS(MSG_MI_SUBS,           "Subtitles")
RPS(MSG_MI_VISUAL,         "Visualiser")
RPS(MSG_MI_FIT,            "Fit")
RPS(MSG_MI_FIT_LETTERBOX,  "Letterbox")
RPS(MSG_MI_FIT_STRETCH,    "Stretch")
RPS(MSG_MI_FIT_CENTER,     "Centre (1:1)")
RPS(MSG_MI_ZOOM,           "Window Size")
RPS(MSG_MI_ZOOM_1X,        "Video Size 1x")
RPS(MSG_MI_ZOOM_2X,        "Video Size 2x")
RPS(MSG_MI_ZOOM_FIT,       "Keep Window Size")
/* Playlist */
RPS(MSG_MI_PLAYLIST,       "Show Playlist...")
RPS(MSG_MI_PL_ADD,         "Add Files...")
RPS(MSG_MI_PL_ADDURL,      "Add URL...")
RPS(MSG_MI_PL_REMOVE,      "Remove Selected")
RPS(MSG_MI_PL_CLEAR,       "Clear")
RPS(MSG_MI_PL_LOAD,        "Load Playlist...")
RPS(MSG_MI_PL_SAVE,        "Save Playlist...")
/* menu shortcuts (Amiga-key) */
RPS(MSG_KEY_OPEN,          "O")
RPS(MSG_KEY_OPENURL,       "U")
RPS(MSG_KEY_CLOSE,         "K")
RPS(MSG_KEY_SNAPSHOT,      "F")
RPS(MSG_KEY_INFO,          "I")
RPS(MSG_KEY_ICONIFY,       "H")
RPS(MSG_KEY_QUIT,          "Q")
RPS(MSG_KEY_PLAYPAUSE,     "P")
RPS(MSG_KEY_STOP,          "S")
RPS(MSG_KEY_START,         "A")
RPS(MSG_KEY_BACK10,        "[")
RPS(MSG_KEY_FWD10,         "]")
RPS(MSG_KEY_BACK60,        "{")
RPS(MSG_KEY_FWD60,         "}")
RPS(MSG_KEY_PREV,          "B")
RPS(MSG_KEY_NEXT,          "N")
RPS(MSG_KEY_SHUFFLE,       "R")
RPS(MSG_KEY_LOOP,          "L")
RPS(MSG_KEY_MUTE,          "M")
RPS(MSG_KEY_VOLUP,         "+")
RPS(MSG_KEY_VOLDOWN,       "-")
RPS(MSG_KEY_VIDEO,         "V")
RPS(MSG_KEY_SUBS,          "T")
RPS(MSG_KEY_ZOOM_1X,       "1")
RPS(MSG_KEY_ZOOM_2X,       "2")
RPS(MSG_KEY_ZOOM_FIT,      "0")
RPS(MSG_KEY_PLAYLIST,      "Y")
/* main window */
RPS(MSG_GAD_VIDEO,         "Video")
RPS(MSG_GAD_AUDIO,         "Audio")
RPS(MSG_GAD_SUBS,          "Subtitles")
RPS(MSG_GAD_PREV,          "|<")
RPS(MSG_GAD_NEXT,          ">|")
RPS(MSG_GAD_LIST,          "List")
RPS(MSG_GAD_INFO,          "Info")
RPS(MSG_TIME_DOMAIN,       "00:00:00 / 00:00:00")
RPS(MSG_HINT_PLAYBACK,     "Transport, position and volume")
/* status line */
RPS(MSG_ST_READY,          "Ready - choose Project / Open File...")
RPS(MSG_ST_OPENING,        "Opening %s...")
RPS(MSG_ST_OPENED,         "Opened")
RPS(MSG_ST_PLAYING,        "Playing")
RPS(MSG_ST_PAUSED,         "Paused")
RPS(MSG_ST_STOPPED,        "Stopped")
RPS(MSG_ST_FINISHED,       "Finished")
RPS(MSG_ST_ERROR,          "Playback error")
RPS(MSG_ST_PREROLL,        "Buffering")
RPS(MSG_ST_STATE_FMT,      "%s - %s")
RPS(MSG_ST_OPENFAIL,       "Cannot open %s")
RPS(MSG_ST_NOSEEK,         "Seeking is not supported for this media")
RPS(MSG_ST_FFWD,           "Fast forward")
RPS(MSG_ST_REVERSE,        "Rewind")
RPS(MSG_ST_LOOP_ON,        "Repeat one (loop) on")
RPS(MSG_ST_LOOP_OFF,       "Repeat off")
RPS(MSG_ST_REPEAT_ALL,     "Repeat all")
RPS(MSG_ST_SHUFFLE_ON,     "Shuffle on")
RPS(MSG_ST_SHUFFLE_OFF,    "Shuffle off")
RPS(MSG_ST_VOLUME,         "Volume %s%%")
RPS(MSG_ST_MUTED,          "Muted")
RPS(MSG_ST_UNMUTED,        "Sound on")
RPS(MSG_ST_SNAPSHOT_OK,    "Snapshot saved to %s")
RPS(MSG_ST_ADDED,          "%s item(s) added to the playlist")
RPS(MSG_ST_END_OF_LIST,    "End of playlist")
RPS(MSG_ST_FIT,            "Fit: %s")
RPS(MSG_ST_PLAYLIST_SAVED, "Playlist saved to %s")
/* requesters */
RPS(MSG_REQ_OK,            "_Ok")
RPS(MSG_REQ_OKCANCEL,      "_Ok|_Cancel")
RPS(MSG_REQ_ERROR_TITLE,   "RePlay Error")
RPS(MSG_REQ_URL_TITLE,     "Open URL")
RPS(MSG_REQ_URL_BODY,      "Enter a stream address\n(http://, https://, rtsp://, hls://, file://):")
RPS(MSG_REQ_ABOUT_TITLE,   "About RePlay")
RPS(MSG_REQ_ABOUT_BODY,    "RePlay 1.0\n\nA ReAction media player for AmigaOS 3.2\nbuilt on fastforward.library,\nplayer.gadget and playback.gadget\n\nSpace play/pause, S stop, cursor keys seek,\nM mute, L loop, V video, T subtitles,\nN / B next / previous, P playlist, I info\n\nARexx port: %s")
RPS(MSG_ASL_OPEN,          "Open media files")
RPS(MSG_ASL_ADD,           "Add to playlist")
RPS(MSG_ASL_PLAY,          "Play")
RPS(MSG_ASL_LOADPL,        "Load playlist")
RPS(MSG_ASL_SAVEPL,        "Save playlist")
RPS(MSG_ASL_SNAPSHOT,      "Save snapshot as IFF ILBM")
RPS(MSG_ASL_PLUGDIR,       "Choose plugin drawer")
RPS(MSG_PAT_PLAYLIST,      "#?.(m3u|m3u8|pls)")
RPS(MSG_DEF_PLAYLIST,      "RePlay.m3u")
RPS(MSG_DEF_SNAPSHOT,      "RePlay_snapshot.iff")
/* errors */
RPS(MSG_ERR_LIB,           "Cannot open %s")
RPS(MSG_ERR_PLAYERCLASS,   "Cannot open gadgets/player.gadget.\nInstall it in SYS:Classes/Gadgets/.")
RPS(MSG_ERR_WINDOW,        "Cannot open the RePlay window")
RPS(MSG_ERR_OPEN_FMT,      "Cannot open\n%s\n\n%s")
RPS(MSG_ERR_CODE_FMT,      "FastForward error %s")
RPS(MSG_ERR_NOFRAME,       "There is no video frame to save.")
RPS(MSG_ERR_DEEPSCREEN,    "Snapshots need a screen with\n256 colours or fewer.")
RPS(MSG_ERR_SNAPSHOT,      "Could not save the snapshot.")
RPS(MSG_ERR_PLREAD,        "Cannot read the playlist\n%s")
RPS(MSG_ERR_PLWRITE,       "Cannot write the playlist\n%s")
RPS(MSG_ERR_PREFSWRITE,    "Cannot save the preferences.")
/* playlist window */
RPS(MSG_PL_TITLE,          "RePlay Playlist")
RPS(MSG_PL_COL_TITLE,      "Title")
RPS(MSG_PL_COL_TIME,       "Time")
RPS(MSG_PL_ADD,            "_Add...")
RPS(MSG_PL_REMOVE,         "_Remove")
RPS(MSG_PL_CLEAR,          "C_lear")
RPS(MSG_PL_LOAD,           "L_oad...")
RPS(MSG_PL_SAVE,           "_Save...")
RPS(MSG_PL_PLAY,           "_Play")
RPS(MSG_PL_UP,             "Up")
RPS(MSG_PL_DOWN,           "Down")
RPS(MSG_PL_REPEAT,         "Repeat")
RPS(MSG_PL_SHUFFLE,        "S_huffle")
RPS(MSG_PL_CURRENT,        ">")
/* information window */
RPS(MSG_INFO_TITLE,        "RePlay Media Information")
RPS(MSG_INFO_COL_FIELD,    "Field")
RPS(MSG_INFO_COL_VALUE,    "Value")
RPS(MSG_INFO_NOMOVIE,      "No media loaded")
RPS(MSG_INFO_FILE,         "File")
RPS(MSG_INFO_LOCATION,     "Location")
RPS(MSG_INFO_META_TITLE,   "Title")
RPS(MSG_INFO_META_ARTIST,  "Artist")
RPS(MSG_INFO_META_ALBUM,   "Album")
RPS(MSG_INFO_META_DATE,    "Date")
RPS(MSG_INFO_META_GENRE,   "Genre")
RPS(MSG_INFO_META_COMMENT, "Comment")
RPS(MSG_INFO_META_COPYRIGHT, "Copyright")
RPS(MSG_INFO_META_MIME,    "Format")
RPS(MSG_INFO_STATE,        "State")
RPS(MSG_INFO_POSITION,     "Position")
RPS(MSG_INFO_SEEKABLE,     "Seekable")
RPS(MSG_INFO_STREAM_FMT,   "Stream %s")
RPS(MSG_INFO_KIND_AUDIO,   "Audio")
RPS(MSG_INFO_KIND_VIDEO,   "Video")
RPS(MSG_INFO_KIND_SUB,     "Subtitle")
RPS(MSG_INFO_KIND_DATA,    "Data")
RPS(MSG_INFO_KIND_MIDI,    "MIDI")
RPS(MSG_INFO_KIND_OTHER,   "Other")
RPS(MSG_INFO_OFF,          " (off)")
RPS(MSG_INFO_SUBFILE,      "Subtitles")
RPS(MSG_INFO_STATS,        "Live statistics")
RPS(MSG_INFO_AUDIO_RATE,   "Audio bitrate")
RPS(MSG_INFO_VIDEO_RATE,   "Video bitrate")
RPS(MSG_INFO_FPS,          "Frame rate")
RPS(MSG_INFO_FRAMES,       "Frames decoded")
RPS(MSG_INFO_DROPPED,      "Frames dropped")
RPS(MSG_INFO_DRIFT,        "A/V drift")
RPS(MSG_INFO_CLOCK,        "Clock")
RPS(MSG_INFO_PIPELINE,     "Pipeline")
RPS(MSG_INFO_YES,          "Yes")
RPS(MSG_INFO_NO,           "No")
/* preferences window */
RPS(MSG_PR_TITLE,          "RePlay Preferences")
RPS(MSG_PR_GROUP_PLAY,     "Playback")
RPS(MSG_PR_GROUP_SYSTEM,   "System")
RPS(MSG_PR_FIT,            "_Fit mode")
RPS(MSG_PR_ZOOM,           "_Window size")
RPS(MSG_PR_REPEAT,         "_Repeat")
RPS(MSG_PR_SHUFFLE,        "S_huffle")
RPS(MSG_PR_VISUAL,         "_Visualiser for audio")
RPS(MSG_PR_ALBUMART,       "Show album ar_t")
RPS(MSG_PR_SUBS,           "S_ubtitles when available")
RPS(MSG_PR_AHI,            "_AHI unit")
RPS(MSG_PR_PLUGDIR,        "_Plugin drawer")
RPS(MSG_PR_REMEMBER,       "R_emember window position")
RPS(MSG_PR_SAVE,           "_Save")
RPS(MSG_PR_USE,            "_Use")
RPS(MSG_PR_CANCEL,         "_Cancel")
RPS(MSG_PR_GETDIR,         "...")
RPS(MSG_ZOOM_FIT,          "Keep")
RPS(MSG_ZOOM_1X,           "Video 1x")
RPS(MSG_ZOOM_2X,           "Video 2x")
/* ARexx results */
RPS(MSG_RX_PLAYING,        "PLAYING")
RPS(MSG_RX_PAUSED,         "PAUSED")
RPS(MSG_RX_STOPPED,        "STOPPED")
RPS(MSG_RX_FINISHED,       "FINISHED")
RPS(MSG_RX_OPENED,         "OPENED")
RPS(MSG_RX_ERROR,          "ERROR")
RPS(MSG_RX_NONE,           "NONE")
/* CLI */
RPS(MSG_CLI_USAGE,         "Usage: RePlay [FILES ...] [PUBSCREEN name] [PLAYLIST file] [MUTE] [LOOP] [SHUFFLE] [INFO] [DEBUG] [TRACE]\n")

#else /* !RP_STRINGS_BODY */

#ifndef REPLAY_STRINGS_H
#define REPLAY_STRINGS_H

/* MSG_* ids */
#define RPS(id, text) id,
#define RP_STRINGS_BODY
enum {
#include "replay_strings.h"
    MSG_COUNT
};
#undef RP_STRINGS_BODY
#undef RPS

extern const char *const RP_Strings[];

#define RP_STR(id) ((STRPTR)RP_Strings[(id)])

#ifdef RP_STRINGS_IMPLEMENT
#define RPS(id, text) text,
#define RP_STRINGS_BODY
const char *const RP_Strings[] = {
#include "replay_strings.h"
    ""
};
#undef RP_STRINGS_BODY
#undef RPS
#endif /* RP_STRINGS_IMPLEMENT */

#endif /* REPLAY_STRINGS_H */
#endif /* RP_STRINGS_BODY */
