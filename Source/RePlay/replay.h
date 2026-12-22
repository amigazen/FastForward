/*
 * SPDX-License-Identifier: BSD-2-Clause
 * SPDX-FileCopyrightText: Copyright 2026 amigazen project
 *
 * Copyright (c) 2026, amigazen project
 * All rights reserved.
 */

/*
 * replay.h - RePlay, the ReAction media player for AmigaOS 3.2.
 *
 * Shared application state, command and gadget IDs and the cross-file
 * prototypes. RePlay is split into:
 *
 *   replay.c           startup (CLI / Workbench), libraries, main loop,
 *                      commands, movie open/close, iconify, snapshot
 *   replay_gui.c       main window (window.class + layout.gadget with
 *                      player.gadget / playback.gadget), menus,
 *                      requesters, status / subtitle / toggle updates
 *   replay_playlist.c  playlist model, playlist window, M3U / PLS
 *   replay_info.c      Media Information window
 *   replay_prefs.c     preferences (ENV: / ENVARC:) and their window
 *   replay_arexx.c     arexx.class host (port REPLAY, REPLAY.1, ...)
 *
 * All user-visible text lives in replay_strings.h.
 */

#ifndef REPLAY_H
#define REPLAY_H

#define INTUI_V36_NAMES_ONLY

#include <exec/types.h>
#include <exec/memory.h>
#include <exec/lists.h>
#include <exec/nodes.h>
#include <exec/ports.h>
#include <devices/timer.h>
#include <dos/dos.h>
#include <dos/dosextens.h>
#include <intuition/intuition.h>
#include <intuition/classes.h>
#include <intuition/classusr.h>
#include <intuition/gadgetclass.h>
#include <intuition/icclass.h>
#include <libraries/gadtools.h>
#include <workbench/startup.h>
#include <workbench/workbench.h>
#include <utility/hooks.h>
#include <utility/tagitem.h>

#include <classes/window.h>
#include <classes/requester.h>
#include <classes/arexx.h>
#include <gadgets/layout.h>
#include <gadgets/button.h>
#include <gadgets/checkbox.h>
#include <gadgets/chooser.h>
#include <gadgets/listbrowser.h>
#include <gadgets/string.h>
#include <gadgets/integer.h>
#include <images/label.h>
#include <images/bevel.h>

#include <clib/compiler-specific.h>

#include <libraries/fastforward.h>

/* player.gadget public headers: INCLUDEDIR=/player.gadget (SCOPTIONS). */
#include "PlayerGClass.h"
#include "PlaybackGClass.h"

#include "replay_strings.h"

/* ------------------------------------------------------------------ */
/* Sizes and limits                                                     */
/* ------------------------------------------------------------------ */
#define RP_PATH_LEN      512    /* full path or URL                     */
#define RP_TITLE_LEN     128
#define RP_SCRTITLE_LEN  200    /* screen title: name, file, metadata */
#define RP_RECENT_MAX    8
#define RP_SUB_TEXT      160    /* subtitle cue, both lines             */
#define RP_SUB_LINE      96     /* one subtitle line as displayed       */
#define RP_STATUS_LEN    160
#define RP_VIS_H         72     /* visualiser band for audio-only files */
#define RP_TICK_MICROS   200000UL   /* UI tick: 5 Hz                    */
#define RP_VOL_STEP      0x1000UL   /* volume up / down step (1/16)     */
#define RP_VOL_MAX       0x10000UL

/* Repeat modes (prefs and playlist). */
#define RP_REPEAT_OFF    0
#define RP_REPEAT_ONE    1      /* loop the current item ("Loop")      */
#define RP_REPEAT_ALL    2

/* Window size after a video opens. */
#define RP_ZOOM_FIT      0      /* keep the window, scale into it      */
#define RP_ZOOM_1X       1
#define RP_ZOOM_2X       2

/* Movie engine state we never see from GetFFMovieState(). */
#define RP_STATE_NONE    0xFFFFFFFFUL

/* ------------------------------------------------------------------ */
/* Commands: menu items, keys, buttons and ARexx all go through        */
/* RP_DoCommand().                                                      */
/* ------------------------------------------------------------------ */
enum {
    RP_CMD_NONE = 0,
    /* Project */
    RP_CMD_OPEN,
    RP_CMD_OPENURL,
    RP_CMD_CLOSE,
    RP_CMD_SNAPSHOT,
    RP_CMD_INFO,
    RP_CMD_PREFS,
    RP_CMD_ABOUT,
    RP_CMD_ICONIFY,
    RP_CMD_QUIT,
    RP_CMD_RECENT_CLEAR,
    /* Playback */
    RP_CMD_PLAYPAUSE,
    RP_CMD_STOP,
    RP_CMD_START,
    RP_CMD_BACK10,
    RP_CMD_FWD10,
    RP_CMD_BACK60,
    RP_CMD_FWD60,
    RP_CMD_FFWD,
    RP_CMD_REVERSE,
    RP_CMD_PREV,
    RP_CMD_NEXT,
    RP_CMD_LOOP,            /* toggles RP_REPEAT_ONE <-> OFF */
    RP_CMD_REPEAT_OFF,
    RP_CMD_REPEAT_ONE,
    RP_CMD_REPEAT_ALL,
    RP_CMD_SHUFFLE,
    /* Audio */
    RP_CMD_MUTE,
    RP_CMD_VOLUP,
    RP_CMD_VOLDOWN,
    RP_CMD_AUDIO,           /* audio track on / off */
    /* Video */
    RP_CMD_VIDEO,
    RP_CMD_SUBS,
    RP_CMD_VISUAL,
    RP_CMD_FIT_LETTERBOX,
    RP_CMD_FIT_STRETCH,
    RP_CMD_FIT_CENTER,
    RP_CMD_FIT_CYCLE,
    RP_CMD_ZOOM_1X,
    RP_CMD_ZOOM_2X,
    RP_CMD_ZOOM_FIT,
    /* Playlist */
    RP_CMD_PLAYLIST,
    RP_CMD_PL_ADD,
    RP_CMD_PL_ADDURL,
    RP_CMD_PL_REMOVE,
    RP_CMD_PL_CLEAR,
    RP_CMD_PL_LOAD,
    RP_CMD_PL_SAVE,
    RP_CMD_COUNT
};
/* Project / Recent items carry RP_CMD_RECENT_BASE + index. */
#define RP_CMD_RECENT_BASE   200

/* ------------------------------------------------------------------ */
/* Gadget IDs (WMHI_GADGETUP low word)                                   */
/* ------------------------------------------------------------------ */
enum {
    GID_NONE = 0,
    /* main window */
    GID_PLAYER,
    GID_PLAYBACK,
    GID_STATUS,
    GID_TIME,
    GID_SUB1,
    GID_SUB2,
    GID_CHK_VIDEO,
    GID_CHK_AUDIO,
    GID_CHK_SUBS,
    GID_PREV,
    GID_NEXT,
    GID_LIST,
    GID_INFO,
    /* playlist window */
    GID_PL_LIST,
    GID_PL_ADD,
    GID_PL_REMOVE,
    GID_PL_CLEAR,
    GID_PL_LOAD,
    GID_PL_SAVE,
    GID_PL_PLAY,
    GID_PL_UP,
    GID_PL_DOWN,
    GID_PL_REPEAT,
    GID_PL_SHUFFLE,
    /* information window */
    GID_INFO_LIST,
    /* preferences window */
    GID_PR_FIT,
    GID_PR_ZOOM,
    GID_PR_REPEAT,
    GID_PR_SHUFFLE,
    GID_PR_VISUAL,
    GID_PR_ALBUMART,
    GID_PR_SUBS,
    GID_PR_AHI,
    GID_PR_PLUGDIR,
    GID_PR_PLUGDIR_GET,
    GID_PR_REMEMBER,
    GID_PR_SAVE,
    GID_PR_USE,
    GID_PR_CANCEL
};

/* ------------------------------------------------------------------ */
/* Preferences (replay_prefs.c)                                          */
/* ------------------------------------------------------------------ */
struct RPPrefs {
    ULONG pr_FitMode;           /* PLFM_*                               */
    ULONG pr_Zoom;              /* RP_ZOOM_*                            */
    ULONG pr_Repeat;            /* RP_REPEAT_*                          */
    ULONG pr_Shuffle;           /* BOOL                                 */
    ULONG pr_Visualiser;        /* BOOL                                 */
    ULONG pr_AlbumArt;          /* BOOL: albumart.visual, not the scope */
    ULONG pr_Subtitles;         /* BOOL: subtitles on when available    */
    ULONG pr_AHIUnit;           /* 0..3                                 */
    ULONG pr_RememberPos;       /* BOOL                                 */
    ULONG pr_Volume;            /* 0..0x10000                           */
    ULONG pr_Mute;              /* BOOL                                 */
    LONG  pr_WinLeft;           /* -1 = centre                          */
    LONG  pr_WinTop;
    LONG  pr_WinWidth;          /* inner size, 0 = default              */
    LONG  pr_WinHeight;
    UBYTE pr_PluginDir[256];    /* extra plugin drawer, "" = none       */
    UBYTE pr_LastDrawer[256];   /* last ASL drawer                       */
    UBYTE pr_Recent[RP_RECENT_MAX][RP_PATH_LEN];
};

/* ------------------------------------------------------------------ */
/* Playlist entry (replay_playlist.c)                                    */
/* ------------------------------------------------------------------ */
struct RPEntry {
    struct MinNode pe_Node;
    STRPTR         pe_Path;         /* AllocVec'd copy                  */
    UBYTE          pe_Title[RP_TITLE_LEN]; /* "" = use the file part    */
    UBYTE          pe_DurText[16];  /* "m:ss" for the list               */
    ULONG          pe_Duration;     /* ms, 0 = unknown                   */
    UBYTE          pe_IsURL;
    UBYTE          pe_Played;       /* shuffle bookkeeping               */
    UBYTE          pe_Failed;       /* last open failed                  */
    UBYTE          pe_Pad;
};

/* ------------------------------------------------------------------ */
/* Application                                                           */
/* ------------------------------------------------------------------ */
struct RPApp {
    /* screen and ports */
    struct Screen     *ra_Screen;       /* locked public screen          */
    UBYTE              ra_PubName[MAXPUBSCREENNAME + 1];
    struct MsgPort    *ra_AppPort;      /* iconify + AppWindow drops     */
    struct Hook        ra_AppMsgHook;

    /* main window */
    Object            *ra_WinObj;
    struct Window     *ra_Win;          /* NULL while iconified          */
    Object            *ra_Root;         /* top layout                    */
    Object            *ra_Controls;     /* layout under the video        */
    Object            *ra_Player;       /* player.gadget                 */
    Object            *ra_Playback;     /* playback.gadget               */
    Object            *ra_SubHolder;    /* empty unless subtitles        */
    Object            *ra_SubGroup;
    Object            *ra_SubLine[2];
    Object            *ra_Status;
    Object            *ra_Time;
    Object            *ra_ChkVideo;
    Object            *ra_ChkAudio;
    Object            *ra_ChkSubs;
    Object            *ra_StateModel;   /* player -> playback mirror     */
    Object            *ra_StateIC;
    struct NewMenu    *ra_NewMenu;
    UBYTE              ra_WinTitle[RP_TITLE_LEN + 16];
    UBYTE              ra_ScrTitle[RP_SCRTITLE_LEN]; /* screen title bar */
    UBYTE              ra_StatusText[RP_STATUS_LEN];
    UBYTE              ra_TimeText[32];
    UBYTE              ra_SubText[2][RP_SUB_LINE];
    UBYTE              ra_SubShown[RP_SUB_TEXT];
    ULONG              ra_LastSecond;
    ULONG              ra_PlayerMinH;   /* current player child height   */
    UBYTE              ra_AudioLayout;  /* player collapsed to vis band  */
    UBYTE              ra_Iconified;
    UBYTE              ra_PLWasOpen;    /* reopen after uniconify        */
    UBYTE              ra_InfoWasOpen;

    /* current movie */
    UBYTE              ra_CurPath[RP_PATH_LEN];
    UBYTE              ra_CurTitle[RP_TITLE_LEN];
    UBYTE              ra_CurIsURL;
    UBYTE              ra_HasMovie;
    UBYTE              ra_HasVideo;
    UBYTE              ra_HasAudio;
    UBYTE              ra_HasSubs;
    UBYTE              ra_SubsOn;
    UBYTE              ra_SizeDone;     /* window fitted to the video    */
    UBYTE              ra_VisualActive; /* visualiser requested at open  */
    ULONG              ra_LastState;
    LONG               ra_PlayRate;

    /* suspended movie (iconify, visualiser toggle) */
    UBYTE              ra_ResumeValid;
    UBYTE              ra_ResumeIsURL;
    UBYTE              ra_ResumePlaying;
    UBYTE              ra_PendingAdvance; /* item ended while iconified  */
    UBYTE              ra_Detached;   /* movie playing without the window */
    UBYTE              ra_ResumePath[RP_PATH_LEN];
    ULONG              ra_ResumePos;

    /* playlist */
    struct MinList     ra_Playlist;
    LONG               ra_Count;
    LONG               ra_Current;      /* -1 = none                     */
    ULONG              ra_FailStreak;
    ULONG              ra_Random;
    Object            *ra_PLWinObj;
    struct Window     *ra_PLWin;
    Object            *ra_PLList;
    Object            *ra_PLRepeat;
    Object            *ra_PLShuffle;
    struct List        ra_PLLabels;
    struct ColumnInfo  ra_PLColumns[4];
    STRPTR             ra_RepeatLabels[4];

    /* media information window */
    Object            *ra_InfoWinObj;
    struct Window     *ra_InfoWin;
    Object            *ra_InfoList;
    struct List        ra_InfoLabels;
    struct ColumnInfo  ra_InfoColumns[3];
    ULONG              ra_InfoRows;
    ULONG              ra_InfoTick;
    ULONG              ra_InfoPrevDropped;
    ULONG              ra_InfoPrevPos;

    /* preferences */
    struct RPPrefs     ra_Prefs;
    Object            *ra_PrefsWinObj;
    struct Window     *ra_PrefsWin;
    Object            *ra_PrFit;
    Object            *ra_PrZoom;
    Object            *ra_PrRepeat;
    Object            *ra_PrShuffle;
    Object            *ra_PrVisual;
    Object            *ra_PrAlbumArt;
    Object            *ra_PrSubs;
    Object            *ra_PrAHI;
    Object            *ra_PrPlugDir;
    Object            *ra_PrRemember;
    STRPTR             ra_FitLabels[4];
    STRPTR             ra_ZoomLabels[4];
    STRPTR             ra_PrRepeatLabels[4];

    /* requester.class object (about, URL, errors) */
    Object            *ra_ReqObj;
    UBYTE              ra_URLBuf[RP_PATH_LEN];

    /* arexx.class host */
    Object            *ra_RexxObj;
    UBYTE              ra_RexxResult[RP_PATH_LEN];

    /* UI tick */
    struct MsgPort    *ra_TimerPort;
    struct timerequest *ra_TimerReq;
    UBYTE              ra_TimerOpen;
    UBYTE              ra_TimerPending;
    UBYTE              ra_Quit;
    UBYTE              ra_Debug;      /* 0, FFLOG_DEBUG or FFLOG_TRACE */
    ULONG              ra_TickCount;

    /* misc */
    UBYTE              ra_ErrText[RP_STATUS_LEN];   /* last open failure */
    LONG               ra_DropPlay;     /* play after AppWindow drop     */
    UBYTE              ra_StartPlaylist[RP_PATH_LEN];
    UBYTE              ra_StartInfo;    /* INFO/S                        */
    UBYTE              ra_ClearOnAdd;   /* Open: first add clears list   */
    ULONG              ra_PBSig[5];     /* last painted transport state  */
    UBYTE              ra_RexxPortName[32];
};

/* The one application instance (hooks and ARexx callbacks need it). */
extern struct RPApp *RPA;

/* Library bases opened in replay.c (proto headers declare the rest). */
extern struct Library *FastForwardBase;

/* ------------------------------------------------------------------ */
/* replay.c                                                              */
/* ------------------------------------------------------------------ */
ULONG  RP_DoCommand(struct RPApp *app, ULONG cmd);
LONG   RP_OpenMedia(struct RPApp *app, CONST_STRPTR path, BOOL isURL,
           ULONG startMs, BOOL play);
void   RP_CloseMedia(struct RPApp *app);
void   RP_ReopenCurrent(struct RPApp *app);
void   RP_Uniconify(struct RPApp *app);
struct FFMovie *RP_Movie(struct RPApp *app);
ULONG  RP_GetState(struct RPApp *app);
ULONG  RP_GetPosition(struct RPApp *app);
ULONG  RP_GetDuration(struct RPApp *app);
void   RP_SeekTo(struct RPApp *app, ULONG ms);
void   RP_SeekRelative(struct RPApp *app, LONG seconds);
void   RP_SetVolume(struct RPApp *app, ULONG vol);
ULONG  RP_GetVolume(struct RPApp *app);
void   RP_SetMute(struct RPApp *app, BOOL mute);
BOOL   RP_GetMute(struct RPApp *app);
BOOL   RP_TrackEnabled(struct RPApp *app, ULONG kind, BOOL *present);
void   RP_ApplyRepeat(struct RPApp *app);
void   RP_AddRecent(struct RPApp *app, CONST_STRPTR path);
BOOL   RP_IsURL(CONST_STRPTR path);
void   RP_FormatClock(STRPTR dst, ULONG secs);
void   RP_CopyStr(STRPTR dst, CONST_STRPTR src, ULONG size);
ULONG  RP_StrLen(CONST_STRPTR s);
STRPTR RP_StrDup(CONST_STRPTR s);
LONG   RP_StrToLong(CONST_STRPTR s, LONG def);

/* ------------------------------------------------------------------ */
/* replay_gui.c                                                          */
/* ------------------------------------------------------------------ */
BOOL   RP_CreateMainWindow(struct RPApp *app);
void   RP_DisposeMainWindow(struct RPApp *app);
struct Window *RP_OpenMainWindow(struct RPApp *app);
void   RP_RebuildMenus(struct RPApp *app);
void   RP_SyncMenus(struct RPApp *app);
void   RP_SetStatus(struct RPApp *app, CONST_STRPTR text);
/* Diagnostics: fastforward.library's log (LogFF), off unless DEBUG/TRACE. */
void   RP_Log(ULONG level, CONST_STRPTR fmt, ...);
void   RP_SetStatusFmt(struct RPApp *app, ULONG msg, CONST_STRPTR arg);
void   RP_UpdateTime(struct RPApp *app, BOOL force);
void   RP_UpdateSubtitles(struct RPApp *app, BOOL force);
void   RP_UpdateToggles(struct RPApp *app);
void   RP_UpdateWindowTitle(struct RPApp *app);
void   RP_UpdateScreenTitle(struct RPApp *app);
void   RP_SetSubtitleBand(struct RPApp *app, BOOL on);
void   RP_SetAudioLayout(struct RPApp *app, BOOL audioOnly);
void   RP_FitWindowToVideo(struct RPApp *app);
void   RP_RefreshPlayback(struct RPApp *app);
ULONG  RP_SetGadA(Object *o, struct Window *w, struct TagItem *tags);
ULONG  RP_SetGad(Object *o, struct Window *w, ULONG tag1, ...);
LONG   RP_Request(struct RPApp *app, struct Window *ref, CONST_STRPTR title,
           CONST_STRPTR body, CONST_STRPTR gadgets);
void   RP_ErrorReq(struct RPApp *app, CONST_STRPTR body);
BOOL   RP_AskURL(struct RPApp *app, STRPTR buf, ULONG size);
void   RP_About(struct RPApp *app);
LONG   RP_FileRequest(struct RPApp *app, struct Window *ref,
           CONST_STRPTR title, CONST_STRPTR pattern, BOOL save,
           BOOL multi, BOOL drawersOnly, STRPTR out, ULONG outSize,
           LONG (*each)(struct RPApp *, CONST_STRPTR));
void   RP_SetBusy(struct RPApp *app, BOOL busy);

/* ------------------------------------------------------------------ */
/* replay_playlist.c                                                     */
/* ------------------------------------------------------------------ */
void   RP_PLInit(struct RPApp *app);
void   RP_PLFree(struct RPApp *app);
struct RPEntry *RP_PLAdd(struct RPApp *app, CONST_STRPTR path,
           CONST_STRPTR title, ULONG durMs);
LONG   RP_PLAddPath(struct RPApp *app, CONST_STRPTR path);
LONG   RP_PLAddCallback(struct RPApp *app, CONST_STRPTR path);
void   RP_PLRemove(struct RPApp *app, LONG index);
void   RP_PLClear(struct RPApp *app);
struct RPEntry *RP_PLGet(struct RPApp *app, LONG index);
LONG   RP_PLPlayIndex(struct RPApp *app, LONG index, BOOL user);
LONG   RP_PLRandomIndex(struct RPApp *app);
void   RP_PLResetShuffle(struct RPApp *app);
void   RP_PLMarkCurrentFailed(struct RPApp *app);
void   RP_PLRemoveSelected(struct RPApp *app);
void   RP_PLLoadAsk(struct RPApp *app);
void   RP_PLSaveAsk(struct RPApp *app);
BOOL   RP_PLNext(struct RPApp *app, BOOL userAction);
BOOL   RP_PLPrev(struct RPApp *app);
void   RP_PLItemEnded(struct RPApp *app);
void   RP_PLSetCurrentInfo(struct RPApp *app, CONST_STRPTR title,
           ULONG durMs);
LONG   RP_PLLoad(struct RPApp *app, CONST_STRPTR file);
LONG   RP_PLSave(struct RPApp *app, CONST_STRPTR file);
void   RP_PLRefresh(struct RPApp *app);
BOOL   RP_PLOpenWindow(struct RPApp *app);
void   RP_PLCloseWindow(struct RPApp *app);
void   RP_PLHandleInput(struct RPApp *app);
ULONG  RP_PLSigMask(struct RPApp *app);
void   RP_PLSyncControls(struct RPApp *app);

/* ------------------------------------------------------------------ */
/* replay_info.c                                                         */
/* ------------------------------------------------------------------ */
BOOL   RP_InfoOpen(struct RPApp *app);
void   RP_InfoClose(struct RPApp *app);
void   RP_InfoHandleInput(struct RPApp *app);
void   RP_InfoRefresh(struct RPApp *app, BOOL force);
ULONG  RP_InfoSigMask(struct RPApp *app);

/* ------------------------------------------------------------------ */
/* replay_prefs.c                                                        */
/* ------------------------------------------------------------------ */
void   RP_PrefsDefaults(struct RPPrefs *p);
BOOL   RP_PrefsLoad(struct RPPrefs *p);
BOOL   RP_PrefsSave(struct RPPrefs *p, BOOL envarc);
BOOL   RP_PrefsSaveSession(struct RPApp *app);
BOOL   RP_PrefsOpenWindow(struct RPApp *app);
void   RP_PrefsCloseWindow(struct RPApp *app);
void   RP_PrefsHandleInput(struct RPApp *app);
ULONG  RP_PrefsSigMask(struct RPApp *app);

/* ------------------------------------------------------------------ */
/* replay_arexx.c                                                        */
/* ------------------------------------------------------------------ */
BOOL   RP_RexxInit(struct RPApp *app);
void   RP_RexxExit(struct RPApp *app);
void   RP_RexxHandle(struct RPApp *app);
ULONG  RP_RexxSigMask(struct RPApp *app);

#endif /* REPLAY_H */
