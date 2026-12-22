/*
 * SPDX-License-Identifier: BSD-2-Clause
 * SPDX-FileCopyrightText: Copyright 2026 amigazen project
 *
 * Copyright (c) 2026, amigazen project
 * All rights reserved.
 */

/*
 * replay.c - RePlay startup, libraries, main loop and commands.
 *
 * Everything the user can do (menu, key, button, ARexx) arrives at
 * RP_DoCommand(). The movie itself is owned by player.gadget: RePlay
 * opens media by setting PLAYER_Path / PLAYER_URL on the gadget while
 * the window is open (the gadget then calls OpenFFMovieA in our task),
 * drives it with PLAYERM_* methods, and drains engine events with
 * PLAYERM_HandleEvents whenever PLAYER_SignalMask fires. RePlay never
 * calls PollFFMovieEvent itself.
 *
 * A 5 Hz timer.device tick (INTUITICKS only arrive while the window is
 * active) refreshes the transport strip, time read-out and subtitles,
 * consumes live playback.gadget actions (scrub / volume drags) and
 * notices state changes such as end of stream for the playlist.
 *
 * Iconify: the movie keeps playing. PLAYER_Detached makes the engine's
 * video sink and visualiser let go of the window before it closes
 * (video is still decoded and paced, then dropped, so A/V stay in
 * step); on uniconify the gadget hands them the new window. If the
 * item ends while iconified the playlist advances on uniconify. With
 * a player.gadget too old for PLAYER_Detached a movie with video or a
 * visualiser is suspended instead (position remembered) and reopened.
 *
 * SysBase / DOSBase come from the SAS/C startup (LIB:c.o).
 */

#include <stdio.h>
#include <string.h>

#define RP_STRINGS_IMPLEMENT
#include "replay.h"

#include <graphics/gfx.h>
#include <graphics/rastport.h>
#include <intuition/intuitionbase.h>
#include <datatypes/datatypes.h>
#include <datatypes/datatypesclass.h>
#include <datatypes/pictureclass.h>
#include <libraries/asl.h>

#include <clib/alib_protos.h>
#include <proto/exec.h>
#include <proto/dos.h>
#include <proto/intuition.h>
#include <proto/graphics.h>
#include <proto/utility.h>
#include <proto/icon.h>
#include <proto/asl.h>
#include <proto/datatypes.h>
#include <proto/window.h>
#include <proto/layout.h>
#include <proto/button.h>
#include <proto/checkbox.h>
#include <proto/chooser.h>
#include <proto/listbrowser.h>
#include <proto/string.h>
#include <proto/integer.h>
#include <proto/label.h>
#include <proto/requester.h>
#include <proto/arexx.h>
#include <proto/fastforward.h>
#include <libraries/ffplugin.h>

static const char RP_VersionTag[] = "$VER: RePlay 1.0 (21.12.2026)";

/* SAS/C c.o swaps to a stack this big if the caller's is smaller. */
long __stack = 32768;

/* ------------------------------------------------------------------ */
/* Library bases                                                        */
/* ------------------------------------------------------------------ */
struct IntuitionBase *IntuitionBase = NULL;
struct GfxBase       *GfxBase = NULL;
struct Library       *UtilityBase = NULL;
struct Library       *IconBase = NULL;
struct Library       *AslBase = NULL;
struct Library       *DataTypesBase = NULL;
struct Library       *WindowBase = NULL;
struct Library       *LayoutBase = NULL;
struct Library       *ButtonBase = NULL;
struct Library       *CheckBoxBase = NULL;
struct Library       *ChooserBase = NULL;
struct Library       *ListBrowserBase = NULL;
struct Library       *StringBase = NULL;
struct Library       *IntegerBase = NULL;
struct Library       *LabelBase = NULL;
struct Library       *RequesterBase = NULL;
struct Library       *ARexxBase = NULL;
struct Library       *FastForwardBase = NULL;
static struct Library *PlayerGadgetBase = NULL;

struct RPApp *RPA = NULL;
static struct RPApp RPAppStore;

struct RPLibDef {
    CONST_STRPTR      ld_Name;
    ULONG             ld_Version;
    struct Library  **ld_Base;
    UBYTE             ld_Required;
};

static struct RPLibDef RPLibs[] = {
    { (CONST_STRPTR)"intuition.library",          39, (struct Library **)&IntuitionBase, 1 },
    { (CONST_STRPTR)"graphics.library",           39, (struct Library **)&GfxBase,       1 },
    { (CONST_STRPTR)"utility.library",            39, &UtilityBase,     1 },
    { (CONST_STRPTR)"icon.library",               39, &IconBase,        0 },
    { (CONST_STRPTR)"asl.library",                39, &AslBase,         0 },
    { (CONST_STRPTR)"datatypes.library",          39, &DataTypesBase,   0 },
    { (CONST_STRPTR)"window.class",               47, &WindowBase,      1 },
    { (CONST_STRPTR)"gadgets/layout.gadget",      44, &LayoutBase,      1 },
    { (CONST_STRPTR)"gadgets/button.gadget",      44, &ButtonBase,      1 },
    { (CONST_STRPTR)"gadgets/checkbox.gadget",    44, &CheckBoxBase,    1 },
    { (CONST_STRPTR)"gadgets/chooser.gadget",     44, &ChooserBase,     1 },
    { (CONST_STRPTR)"gadgets/listbrowser.gadget", 44, &ListBrowserBase, 1 },
    { (CONST_STRPTR)"gadgets/string.gadget",      44, &StringBase,      1 },
    { (CONST_STRPTR)"gadgets/integer.gadget",     44, &IntegerBase,     1 },
    { (CONST_STRPTR)"images/label.image",         44, &LabelBase,       1 },
    { (CONST_STRPTR)"requester.class",            44, &RequesterBase,   1 },
    { (CONST_STRPTR)"arexx.class",                44, &ARexxBase,       0 },
    { NULL, 0, NULL, 0 }
};

/* ------------------------------------------------------------------ */
/* Forward declarations                                                 */
/* ------------------------------------------------------------------ */
static void   RP_Fatal(CONST_STRPTR msg, CONST_STRPTR arg);
static BOOL   RP_OpenLibs(void);
static void   RP_CloseLibs(void);
static BOOL   RP_TimerOpen(struct RPApp *app);
static void   RP_TimerClose(struct RPApp *app);
static void   RP_TimerSend(struct RPApp *app);
static void   RP_Tick(struct RPApp *app);
static void   RP_HandlePlayerEvents(struct RPApp *app);
static void   RP_HandleMainInput(struct RPApp *app);
static void   RP_HandleKey(struct RPApp *app, ULONG code, BOOL raw);
static void   RP_MenuPick(struct RPApp *app, UWORD code);
static void   RP_ConsumePlaybackAction(struct RPApp *app);
static void   RP_CheckState(struct RPApp *app);
static void   RP_CheckFormat(struct RPApp *app);
static void   RP_Iconify(struct RPApp *app);
static void   RP_Snapshot(struct RPApp *app);
static void   RP_OpenFiles(struct RPApp *app, BOOL replace);
static void   RP_OpenURL(struct RPApp *app, BOOL replace);
static void   RP_PlayRecent(struct RPApp *app, ULONG index);
static void   RP_ToggleTrack(struct RPApp *app, ULONG kind);
static void   RP_SetFit(struct RPApp *app, ULONG mode);
static void   RP_RememberWindow(struct RPApp *app);
static void   RP_ParseArgs(struct RPApp *app, int argc, char **argv);
static void   RP_MovieErrorText(struct RPApp *app);
static ULONG __ASM__ __SAVE_DS__ RP_AppMsgFunc(__REG__(a0, struct Hook *hook),
    __REG__(a2, Object *winobj), __REG__(a1, struct AppMessage *amsg));

/* ------------------------------------------------------------------ */
/* Small string helpers (shared)                                        */
/* ------------------------------------------------------------------ */
ULONG
RP_StrLen(CONST_STRPTR s)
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

void
RP_CopyStr(STRPTR dst, CONST_STRPTR src, ULONG size)
{
    ULONG i;

    if (dst == NULL || size == 0) {
        return;
    }
    i = 0;
    if (src != NULL) {
        while (src[i] != '\0' && i + 1 < size) {
            dst[i] = src[i];
            i++;
        }
    }
    dst[i] = '\0';
}

STRPTR
RP_StrDup(CONST_STRPTR s)
{
    STRPTR d;
    ULONG n;

    if (s == NULL) {
        return NULL;
    }
    n = RP_StrLen(s) + 1;
    d = (STRPTR)AllocVec(n, MEMF_ANY);
    if (d != NULL) {
        CopyMem((APTR)s, (APTR)d, n);
    }
    return d;
}

LONG
RP_StrToLong(CONST_STRPTR s, LONG def)
{
    LONG v;

    if (s == NULL || s[0] == '\0') {
        return def;
    }
    if (StrToLong((STRPTR)s, &v) < 0) {
        return def;
    }
    return v;
}

BOOL
RP_IsURL(CONST_STRPTR path)
{
    ULONG i;

    if (path == NULL) {
        return FALSE;
    }
    /* scheme "://" where scheme is 2+ letters (keeps "DH0:" a path) */
    for (i = 0; path[i] != '\0'; i++) {
        UBYTE c;

        c = (UBYTE)path[i];
        if (c == ':') {
            return (BOOL)(i >= 2 && path[i + 1] == '/' && path[i + 2] == '/');
        }
        if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
              (i > 0 && ((c >= '0' && c <= '9') || c == '+' || c == '-' ||
                         c == '.')))) {
            return FALSE;
        }
    }
    return FALSE;
}

void
RP_FormatClock(STRPTR dst, ULONG secs)
{
    ULONG h;
    ULONG m;
    ULONG s;

    h = secs / 3600UL;
    m = (secs / 60UL) % 60UL;
    s = secs % 60UL;
    if (h != 0) {
        sprintf((char *)dst, "%lu:%02lu:%02lu", h, m, s);
    } else {
        sprintf((char *)dst, "%lu:%02lu", m, s);
    }
}

/* ------------------------------------------------------------------ */
/* Movie access                                                         */
/* ------------------------------------------------------------------ */
struct FFMovie *
RP_Movie(struct RPApp *app)
{
    ULONG m;

    m = 0;
    if (app->ra_Player != NULL) {
        GetAttr(PLAYER_Movie, app->ra_Player, &m);
    }
    return (struct FFMovie *)m;
}

ULONG
RP_GetState(struct RPApp *app)
{
    struct FFMovie *m;

    m = RP_Movie(app);
    if (m == NULL) {
        return RP_STATE_NONE;
    }
    return GetFFMovieState(m);
}

ULONG
RP_GetPosition(struct RPApp *app)
{
    ULONG v;

    v = 0;
    if (app->ra_Player != NULL && RP_Movie(app) != NULL) {
        GetAttr(PLAYER_Position, app->ra_Player, &v);
    }
    return v;
}

ULONG
RP_GetDuration(struct RPApp *app)
{
    ULONG v;

    v = 0;
    if (app->ra_Player != NULL && RP_Movie(app) != NULL) {
        GetAttr(PLAYER_Duration, app->ra_Player, &v);
    }
    return v;
}

static BOOL
RP_Seekable(struct RPApp *app)
{
    struct FFMovie *m;
    struct TagItem q[2];
    ULONG seekable;

    m = RP_Movie(app);
    if (m == NULL) {
        return FALSE;
    }
    seekable = TRUE;
    q[0].ti_Tag = FFMT_Seekable;
    q[0].ti_Data = (ULONG)&seekable;
    q[1].ti_Tag = TAG_DONE;
    q[1].ti_Data = 0;
    GetFFMovieAttrsA(m, q);
    return (BOOL)(seekable != 0);
}

void
RP_SeekTo(struct RPApp *app, ULONG ms)
{
    struct plmSeek sk;
    ULONG dur;

    if (RP_Movie(app) == NULL) {
        return;
    }
    if (!RP_Seekable(app)) {
        RP_SetStatus(app, RP_STR(MSG_ST_NOSEEK));
        return;
    }
    dur = RP_GetDuration(app);
    if (dur > 1000UL && ms > dur - 1000UL) {
        ms = dur - 1000UL;
    }
    sk.MethodID = PLAYERM_Seek;
    sk.plm_Time = ms;
    sk.plm_Flags = 0;
    RP_Log(FFLOG_DEBUG, (CONST_STRPTR)"seek to=%lums dur=%lums", ms, dur);
    DoMethodA(app->ra_Player, (Msg)&sk);
    app->ra_LastSecond = 0xFFFFFFFFUL;
    RP_UpdateTime(app, TRUE);
    RP_UpdateSubtitles(app, TRUE);
    RP_RefreshPlayback(app);
}

void
RP_SeekRelative(struct RPApp *app, LONG seconds)
{
    LONG ms;

    if (RP_Movie(app) == NULL) {
        return;
    }
    ms = (LONG)RP_GetPosition(app) + seconds * 1000L;
    if (ms < 0) {
        ms = 0;
    }
    RP_SeekTo(app, (ULONG)ms);
}

void
RP_SetVolume(struct RPApp *app, ULONG vol)
{
    UBYTE buf[16];

    if (vol > RP_VOL_MAX) {
        vol = RP_VOL_MAX;
    }
    app->ra_Prefs.pr_Volume = vol;
    if (app->ra_Player != NULL) {
        RP_SetGad(app->ra_Player, app->ra_Win, PLAYER_Volume, vol, TAG_DONE);
    }
    RP_RefreshPlayback(app);
    sprintf((char *)buf, "%lu", (vol * 100UL + 0x8000UL) >> 16);
    RP_SetStatusFmt(app, MSG_ST_VOLUME, buf);
}

ULONG
RP_GetVolume(struct RPApp *app)
{
    ULONG v;

    v = app->ra_Prefs.pr_Volume;
    if (app->ra_Player != NULL) {
        GetAttr(PLAYER_Volume, app->ra_Player, &v);
    }
    return v;
}

void
RP_SetMute(struct RPApp *app, BOOL mute)
{
    app->ra_Prefs.pr_Mute = mute ? 1 : 0;
    if (app->ra_Player != NULL) {
        RP_SetGad(app->ra_Player, app->ra_Win, PLAYER_Mute, (ULONG)mute,
            TAG_DONE);
    }
    RP_RefreshPlayback(app);
    RP_SetStatus(app, RP_STR(mute ? MSG_ST_MUTED : MSG_ST_UNMUTED));
    RP_SyncMenus(app);
}

BOOL
RP_GetMute(struct RPApp *app)
{
    ULONG v;

    v = app->ra_Prefs.pr_Mute;
    if (app->ra_Player != NULL) {
        GetAttr(PLAYER_Mute, app->ra_Player, &v);
    }
    return (BOOL)(v != 0);
}

/* Repeat one = the gadget's own end-of-stream loop (no gap). */
void
RP_ApplyRepeat(struct RPApp *app)
{
    if (app->ra_Player != NULL) {
        RP_SetGad(app->ra_Player, app->ra_Win, PLAYER_Loop,
            (ULONG)(app->ra_Prefs.pr_Repeat == RP_REPEAT_ONE), TAG_DONE);
    }
    RP_SyncMenus(app);
    RP_PLSyncControls(app);
}

void
RP_AddRecent(struct RPApp *app, CONST_STRPTR path)
{
    struct RPPrefs *p;
    LONG i;
    LONG found;
    UBYTE tmp[RP_PATH_LEN];

    p = &app->ra_Prefs;
    if (path == NULL || path[0] == '\0') {
        return;
    }
    RP_CopyStr(tmp, path, sizeof(tmp));
    found = RP_RECENT_MAX - 1;
    for (i = 0; i < RP_RECENT_MAX; i++) {
        if (Stricmp((STRPTR)p->pr_Recent[i], (STRPTR)tmp) == 0) {
            found = i;
            break;
        }
    }
    if (found == 0 && p->pr_Recent[0][0] != '\0') {
        return;                         /* already first */
    }
    for (i = found; i > 0; i--) {
        CopyMem(p->pr_Recent[i - 1], p->pr_Recent[i], RP_PATH_LEN);
    }
    RP_CopyStr(p->pr_Recent[0], tmp, RP_PATH_LEN);
    RP_RebuildMenus(app);
}

/* ------------------------------------------------------------------ */
/* Movie open / close                                                   */
/* ------------------------------------------------------------------ */
static void
RP_MovieErrorText(struct RPApp *app)
{
    struct FFErrorInfo info;
    ULONG code;
    UBYTE num[16];

    app->ra_ErrText[0] = '\0';
    info.ei_StructSize = sizeof(info);
    info.ei_Code = 0;
    info.ei_Subsystem = 0;
    info.ei_Operation = 0;
    info.ei_Component = NULL;
    info.ei_Function = NULL;
    info.ei_Message.fs_Data = NULL;
    info.ei_Message.fs_Length = 0;
    info.ei_Message.fs_Capacity = 0;
    info.ei_Message.fs_Encoding = 0;
    info.ei_Message.fs_Flags = 0;
    if (FastForwardBase != NULL) {
        GetFFLastError(&info);
    }
    if (info.ei_Message.fs_Data != NULL && info.ei_Message.fs_Length != 0) {
        RP_CopyStr(app->ra_ErrText, info.ei_Message.fs_Data,
            sizeof(app->ra_ErrText));
        return;
    }
    code = 0;
    if (app->ra_Player != NULL) {
        GetAttr(PLAYER_LastError, app->ra_Player, &code);
    }
    if ((LONG)code == 0) {
        code = (ULONG)info.ei_Code;
    }
    sprintf((char *)num, "%ld", (LONG)code);
    sprintf((char *)app->ra_ErrText, (char *)RP_STR(MSG_ERR_CODE_FMT),
        (char *)num);
}

/* Identities of the two visualisers RePlay chooses between. */
#define RP_VIS_SCOPE     "org.amigazen.scope.visual"
#define RP_VIS_ALBUMART  "org.amigazen.albumart.visual"

/* TRUE when an FFK_VISUAL plugin with this identity is installed. */
static BOOL
RP_HaveVisual(CONST_STRPTR name)
{
    struct FFPlugin *p;

    if (FastForwardBase == NULL) {
        return FALSE;
    }
    for (p = NextFFPlugin(NULL); p != NULL; p = NextFFPlugin(p)) {
        if (p->p_Kind == FFK_VISUAL && p->p_Name != NULL &&
            Stricmp((STRPTR)p->p_Name, (STRPTR)name) == 0) {
            return TRUE;
        }
    }
    return FALSE;
}

/*
 * PLAYER_Visual for the next open: NULL with the visualiser off, else
 * album art (pr_AlbumArt) or the scope. A missing albumart.visual
 * falls back to the scope, a missing scope to the first visualiser
 * installed ("") - the engine shows none for a name it cannot find.
 */
static STRPTR
RP_VisualName(struct RPApp *app)
{
    if (!app->ra_Prefs.pr_Visualiser) {
        return NULL;
    }
    if (app->ra_Prefs.pr_AlbumArt &&
        RP_HaveVisual((CONST_STRPTR)RP_VIS_ALBUMART)) {
        return (STRPTR)RP_VIS_ALBUMART;
    }
    if (RP_HaveVisual((CONST_STRPTR)RP_VIS_SCOPE)) {
        return (STRPTR)RP_VIS_SCOPE;
    }
    return (STRPTR)"";
}

static void
RP_ResetMovieFlags(struct RPApp *app)
{
    app->ra_HasMovie = 0;
    app->ra_HasVideo = 0;
    app->ra_HasAudio = 0;
    app->ra_HasSubs = 0;
    app->ra_SizeDone = 0;
    app->ra_VisualActive = 0;
    app->ra_LastState = RP_STATE_NONE;
    app->ra_PlayRate = FF_RATE_PLAY;
    app->ra_LastSecond = 0xFFFFFFFFUL;
    app->ra_SubShown[0] = '\0';
}

/*
 * Open path (file or URL) in the player gadget. startMs > 0 seeks
 * there first; play starts playback. Returns 0 or an FFERR_* code (the
 * reason is left in ra_ErrText and on the status line).
 */
LONG
RP_OpenMedia(struct RPApp *app, CONST_STRPTR path, BOOL isURL,
    ULONG startMs, BOOL play)
{
    struct FFMovie *m;
    struct TagItem q[4];
    ULONG hasV;
    ULONG hasA;
    ULONG hasS;
    ULONG v;
    STRPTR title;
    UBYTE name[RP_PATH_LEN];

    if (path == NULL || path[0] == '\0' || app->ra_Player == NULL) {
        return FFERR_NOTFOUND;
    }
    if (app->ra_Win == NULL) {
        RP_Uniconify(app);
        if (app->ra_Win == NULL) {
            return FFERR_NOWINDOW;
        }
    }
    /* path may point at ra_CurPath / ra_ResumePath: copy first. */
    RP_CopyStr(name, path, sizeof(name));

    RP_ResetMovieFlags(app);
    app->ra_ErrText[0] = '\0';
    RP_SetStatusFmt(app, MSG_ST_OPENING, FilePart(name));

    /* Options that apply at open (PLAYER_Visual is read by the open). */
    RP_SetGad(app->ra_Player, app->ra_Win,
        PLAYER_AutoPlay, FALSE,
        PLAYER_Loop, (ULONG)(app->ra_Prefs.pr_Repeat == RP_REPEAT_ONE),
        PLAYER_FitMode, app->ra_Prefs.pr_FitMode,
        PLAYER_Visual, (ULONG)RP_VisualName(app),
        PLAYER_VisualHeight, (ULONG)RP_VIS_H,
        PLAYER_Volume, app->ra_Prefs.pr_Volume,
        PLAYER_Mute, app->ra_Prefs.pr_Mute,
        PLAYER_PlayRate, (ULONG)FF_RATE_PLAY,
        TAG_DONE);

    RP_SetBusy(app, TRUE);
    RP_SetGad(app->ra_Player, app->ra_Win,
        isURL ? PLAYER_URL : PLAYER_Path, (ULONG)name, TAG_DONE);
    RP_SetBusy(app, FALSE);

    m = RP_Movie(app);
    if (m == NULL) {
        RP_MovieErrorText(app);
        RP_Log(FFLOG_ERROR, (CONST_STRPTR)"open '%s' failed: %s",
            (ULONG)name, (ULONG)app->ra_ErrText);
        /* Release the failed source so a later redraw cannot retry it. */
        RP_SetGad(app->ra_Player, app->ra_Win, PLAYER_Path, 0UL, TAG_DONE);
        app->ra_CurPath[0] = '\0';
        app->ra_CurTitle[0] = '\0';
        RP_SetStatusFmt(app, MSG_ST_OPENFAIL, FilePart(name));
        RP_UpdateWindowTitle(app);
        RP_UpdateToggles(app);
        RP_RefreshPlayback(app);
        return FFERR_FORMAT;
    }

    app->ra_HasMovie = 1;
    RP_CopyStr(app->ra_CurPath, name, sizeof(app->ra_CurPath));
    app->ra_CurIsURL = isURL ? 1 : 0;

    hasV = 0;
    hasA = 0;
    hasS = 0;
    q[0].ti_Tag = FFMT_HasVideo;
    q[0].ti_Data = (ULONG)&hasV;
    q[1].ti_Tag = FFMT_HasAudio;
    q[1].ti_Data = (ULONG)&hasA;
    q[2].ti_Tag = FFMT_HasSubtitle;
    q[2].ti_Data = (ULONG)&hasS;
    q[3].ti_Tag = TAG_DONE;
    q[3].ti_Data = 0;
    GetFFMovieAttrsA(m, q);
    v = 0;
    GetAttr(PLAYER_HasVideo, app->ra_Player, &v);
    if (v) {
        hasV = TRUE;
    }
    app->ra_HasVideo = hasV ? 1 : 0;
    app->ra_HasAudio = hasA ? 1 : 0;
    app->ra_HasSubs = hasS ? 1 : 0;
    app->ra_SubsOn = (UBYTE)(app->ra_Prefs.pr_Subtitles ? 1 : 0);
    app->ra_VisualActive = (UBYTE)(!app->ra_HasVideo &&
        app->ra_Prefs.pr_Visualiser);

    title = NULL;
    GetAttr(PLAYER_Title, app->ra_Player, (ULONG *)&title);
    if (title != NULL && title[0] != '\0') {
        RP_CopyStr(app->ra_CurTitle, title, sizeof(app->ra_CurTitle));
    } else {
        RP_CopyStr(app->ra_CurTitle, isURL ? name : (UBYTE *)FilePart(name),
            sizeof(app->ra_CurTitle));
    }

    RP_Log(FFLOG_DEBUG, (CONST_STRPTR)"open '%s' video=%ld audio=%ld subs=%ld",
        (ULONG)name, (LONG)app->ra_HasVideo, (LONG)app->ra_HasAudio,
        (LONG)app->ra_HasSubs);
    RP_SetAudioLayout(app, (BOOL)!app->ra_HasVideo);
    RP_SetSubtitleBand(app, (BOOL)(app->ra_HasSubs && app->ra_SubsOn));
    RP_CheckFormat(app);

    if (startMs != 0) {
        RP_SeekTo(app, startMs);
    }
    if (play) {
        DoMethod(app->ra_Player, PLAYERM_Play);
    }

    RP_AddRecent(app, name);
    RP_PLSetCurrentInfo(app, app->ra_CurTitle, RP_GetDuration(app));
    RP_UpdateWindowTitle(app);
    RP_UpdateToggles(app);
    RP_SyncMenus(app);
    app->ra_LastSecond = 0xFFFFFFFFUL;
    RP_UpdateTime(app, TRUE);
    RP_RefreshPlayback(app);
    RP_CheckState(app);
    RP_InfoRefresh(app, TRUE);
    return 0;
}

void
RP_CloseMedia(struct RPApp *app)
{
    if (app->ra_Player != NULL) {
        RP_SetGad(app->ra_Player, app->ra_Win, PLAYER_Path, 0UL, TAG_DONE);
    }
    RP_ResetMovieFlags(app);
    app->ra_CurPath[0] = '\0';
    app->ra_CurTitle[0] = '\0';
    app->ra_ResumeValid = 0;
    RP_SetSubtitleBand(app, FALSE);
    RP_UpdateWindowTitle(app);
    RP_UpdateToggles(app);
    RP_SyncMenus(app);
    RP_UpdateTime(app, TRUE);
    RP_RefreshPlayback(app);
    RP_SetStatus(app, RP_STR(MSG_ST_READY));
    RP_InfoRefresh(app, TRUE);
}

/* Reopen the current item at the current position (visualiser toggle). */
void
RP_ReopenCurrent(struct RPApp *app)
{
    UBYTE path[RP_PATH_LEN];
    ULONG pos;
    BOOL playing;
    BOOL isURL;

    if (!app->ra_HasMovie) {
        return;
    }
    RP_CopyStr(path, app->ra_CurPath, sizeof(path));
    isURL = (BOOL)app->ra_CurIsURL;
    pos = RP_Seekable(app) ? RP_GetPosition(app) : 0;
    playing = (BOOL)(RP_GetState(app) == FFMS_PLAYING);
    RP_OpenMedia(app, path, isURL, pos, playing);
}

/*
 * Late format facts: the frame size arrives with FFEV_FORMAT, after
 * the open. Fit the window once per movie.
 */
static void
RP_CheckFormat(struct RPApp *app)
{
    ULONG w;
    ULONG h;

    if (!app->ra_HasMovie || app->ra_SizeDone || app->ra_Win == NULL) {
        return;
    }
    w = 0;
    h = 0;
    GetAttr(PLAYER_Width, app->ra_Player, &w);
    GetAttr(PLAYER_Height, app->ra_Player, &h);
    if (w == 0 || h == 0) {
        return;
    }
    app->ra_SizeDone = 1;
    if (!app->ra_HasVideo) {
        app->ra_HasVideo = 1;
        app->ra_VisualActive = 0;
        RP_SetAudioLayout(app, FALSE);
        RP_UpdateToggles(app);
    }
    RP_FitWindowToVideo(app);
}

/* ------------------------------------------------------------------ */
/* Engine events and state                                              */
/* ------------------------------------------------------------------ */
static void
RP_HandlePlayerEvents(struct RPApp *app)
{
    struct plmHandleEvents phe;

    if (app->ra_Player == NULL) {
        return;
    }
    phe.MethodID = PLAYERM_HandleEvents;
    phe.plm_GInfo = NULL;
    DoMethodA(app->ra_Player, (Msg)&phe);
    RP_CheckFormat(app);
    RP_CheckState(app);
}

static void
RP_CheckState(struct RPApp *app)
{
    ULONG state;
    ULONG msg;
    UBYTE buf[RP_STATUS_LEN];

    if (!app->ra_HasMovie) {
        return;
    }
    state = RP_GetState(app);
    if (state == app->ra_LastState) {
        return;
    }
    RP_Log(FFLOG_DEBUG, (CONST_STRPTR)"state %ld -> %ld",
        (LONG)app->ra_LastState, (LONG)state);
    app->ra_LastState = state;
    switch (state) {
    case FFMS_PLAYING:
        msg = MSG_ST_PLAYING;
        break;
    case FFMS_PAUSED:
        msg = MSG_ST_PAUSED;
        break;
    case FFMS_PREROLL:
        msg = MSG_ST_PREROLL;
        break;
    case FFMS_FINISHED:
        msg = MSG_ST_FINISHED;
        break;
    case FFMS_ERROR:
        msg = MSG_ST_ERROR;
        break;
    case FFMS_OPENED:
        msg = MSG_ST_OPENED;
        break;
    default:
        msg = MSG_ST_STOPPED;
        break;
    }
    if (app->ra_PlayRate > FF_RATE_PLAY && state == FFMS_PLAYING) {
        msg = MSG_ST_FFWD;
    } else if (app->ra_PlayRate < 0 && state == FFMS_PLAYING) {
        msg = MSG_ST_REVERSE;
    }
    sprintf((char *)buf, (char *)RP_STR(MSG_ST_STATE_FMT),
        (char *)RP_STR(msg), (char *)app->ra_CurTitle);
    RP_SetStatus(app, buf);
    RP_RefreshPlayback(app);

    if (state == FFMS_FINISHED || state == FFMS_ERROR) {
        if (state == FFMS_ERROR) {
            /* Stop after a whole pass of items that fail mid-stream. */
            RP_PLMarkCurrentFailed(app);
            app->ra_FailStreak++;
            if ((LONG)app->ra_FailStreak >= app->ra_Count) {
                return;
            }
        } else {
            app->ra_FailStreak = 0;
        }
        if (app->ra_Iconified) {
            app->ra_PendingAdvance = 1;
        } else {
            RP_PLItemEnded(app);
        }
    }
}

/*
 * playback.gadget never touches the engine from input.device: it
 * stores PB_Action and the host dispatches it here, in our task.
 */
static void
RP_ConsumePlaybackAction(struct RPApp *app)
{
    ULONG action;

    if (app->ra_Playback == NULL || app->ra_Win == NULL) {
        return;
    }
    action = 0;
    GetAttr(PB_Action, app->ra_Playback, &action);
    if (action == 0) {
        return;
    }
    SetGadgetAttrs((struct Gadget *)app->ra_Playback, app->ra_Win, NULL,
        PB_Action, 0UL, TAG_DONE);
    if (RP_Movie(app) == NULL) {
        /* Transport with nothing loaded: Play starts the playlist. */
        if (action == PBM_Play || action == PBM_TogglePlayPause) {
            RP_DoCommand(app, RP_CMD_PLAYPAUSE);
        }
        return;
    }
    if ((action == PBM_SeekTo || action == PBM_Rewind ||
         action == PBM_FastForward) && !RP_Seekable(app)) {
        RP_SetStatus(app, RP_STR(MSG_ST_NOSEEK));
        RP_RefreshPlayback(app);
        return;
    }
    if (action == PBM_Play || action == PBM_TogglePlayPause) {
        if (app->ra_PlayRate != FF_RATE_PLAY) {
            app->ra_PlayRate = FF_RATE_PLAY;
            RP_SetGad(app->ra_Player, app->ra_Win, PLAYER_PlayRate,
                (ULONG)FF_RATE_PLAY, TAG_DONE);
        }
        if (RP_GetState(app) == FFMS_FINISHED) {
            RP_SeekTo(app, 0);
            DoMethod(app->ra_Player, PLAYERM_Play);
            action = 0;
        }
    }
    if (action != 0) {
        DoMethod(app->ra_Playback, action);
    }
    if (action == PBM_SetVolume) {
        ULONG v;

        v = app->ra_Prefs.pr_Volume;
        GetAttr(PLAYER_Volume, app->ra_Player, &v);
        app->ra_Prefs.pr_Volume = v;
    } else if (action == PBM_ToggleMute) {
        app->ra_Prefs.pr_Mute = RP_GetMute(app) ? 1 : 0;
        RP_SyncMenus(app);
    }
    app->ra_LastSecond = 0xFFFFFFFFUL;
    RP_RefreshPlayback(app);
    RP_UpdateTime(app, TRUE);
    RP_UpdateSubtitles(app, TRUE);
    RP_CheckState(app);
}

/* ------------------------------------------------------------------ */
/* UI tick                                                              */
/* ------------------------------------------------------------------ */
static BOOL
RP_TimerOpen(struct RPApp *app)
{
    app->ra_TimerPort = CreateMsgPort();
    if (app->ra_TimerPort == NULL) {
        return FALSE;
    }
    app->ra_TimerReq = (struct timerequest *)CreateIORequest(
        app->ra_TimerPort, sizeof(struct timerequest));
    if (app->ra_TimerReq == NULL) {
        return FALSE;
    }
    if (OpenDevice((STRPTR)TIMERNAME, UNIT_VBLANK,
            (struct IORequest *)app->ra_TimerReq, 0) != 0) {
        return FALSE;
    }
    app->ra_TimerOpen = 1;
    return TRUE;
}

static void
RP_TimerSend(struct RPApp *app)
{
    if (!app->ra_TimerOpen || app->ra_TimerPending) {
        return;
    }
    app->ra_TimerReq->tr_node.io_Command = TR_ADDREQUEST;
    app->ra_TimerReq->tr_time.tv_secs = 0;
    app->ra_TimerReq->tr_time.tv_micro = RP_TICK_MICROS;
    SendIO((struct IORequest *)app->ra_TimerReq);
    app->ra_TimerPending = 1;
}

static void
RP_TimerClose(struct RPApp *app)
{
    if (app->ra_TimerOpen) {
        if (app->ra_TimerPending) {
            AbortIO((struct IORequest *)app->ra_TimerReq);
            WaitIO((struct IORequest *)app->ra_TimerReq);
            app->ra_TimerPending = 0;
        }
        CloseDevice((struct IORequest *)app->ra_TimerReq);
        app->ra_TimerOpen = 0;
    }
    if (app->ra_TimerReq != NULL) {
        DeleteIORequest((struct IORequest *)app->ra_TimerReq);
        app->ra_TimerReq = NULL;
    }
    if (app->ra_TimerPort != NULL) {
        DeleteMsgPort(app->ra_TimerPort);
        app->ra_TimerPort = NULL;
    }
}

static void
RP_Tick(struct RPApp *app)
{
    app->ra_TickCount++;
    if (app->ra_Iconified) {
        /* Audio kept playing: still notice the end of the stream. */
        if (app->ra_HasMovie) {
            RP_HandlePlayerEvents(app);
        }
        return;
    }
    if (app->ra_Win == NULL) {
        return;
    }
    RP_ConsumePlaybackAction(app);
    if (app->ra_HasMovie) {
        RP_CheckFormat(app);
        RP_CheckState(app);
        RP_RefreshPlayback(app);
        RP_UpdateTime(app, FALSE);
        RP_UpdateSubtitles(app, FALSE);
    }
    if (app->ra_InfoWin != NULL && (app->ra_TickCount % 5UL) == 0) {
        RP_InfoRefresh(app, FALSE);
    }
}

/* ------------------------------------------------------------------ */
/* Commands                                                             */
/* ------------------------------------------------------------------ */
static void
RP_ToggleTrack(struct RPApp *app, ULONG kind)
{
    struct FFMovie *m;
    struct FFTrack *t;
    struct TagItem q[2];
    ULONG count;
    ULONG i;
    ULONG k;
    ULONG en;
    LONG target;

    m = RP_Movie(app);
    if (m == NULL) {
        return;
    }
    target = -1;
    count = GetFFTrackCount(m);
    for (i = 0; i < count; i++) {
        t = GetFFTrack(m, i);
        if (t == NULL) {
            continue;
        }
        k = 0;
        en = 0;
        q[0].ti_Tag = FFTA_Kind;
        q[0].ti_Data = (ULONG)&k;
        q[1].ti_Tag = TAG_DONE;
        q[1].ti_Data = 0;
        GetFFTrackAttrsA(t, q);
        if (k != kind) {
            continue;
        }
        if (target < 0) {
            q[0].ti_Tag = FFTA_Enabled;
            q[0].ti_Data = (ULONG)&en;
            GetFFTrackAttrsA(t, q);
            target = en ? 0 : 1;        /* first track decides */
        }
        q[0].ti_Tag = FFTA_Enabled;
        q[0].ti_Data = (ULONG)target;
        SetFFTrackAttrsA(t, q);
    }
    if (kind == FFTK_VIDEO && target == 0 && app->ra_Win != NULL) {
        /* Blank the last frame. */
        RefreshGList((struct Gadget *)app->ra_Player, app->ra_Win, NULL, 1);
    }
    RP_UpdateToggles(app);
    RP_SyncMenus(app);
    RP_InfoRefresh(app, TRUE);
}

BOOL
RP_TrackEnabled(struct RPApp *app, ULONG kind, BOOL *present)
{
    struct FFMovie *m;
    struct FFTrack *t;
    struct TagItem q[2];
    ULONG count;
    ULONG i;
    ULONG k;
    ULONG en;

    if (present != NULL) {
        *present = FALSE;
    }
    m = RP_Movie(app);
    if (m == NULL) {
        return FALSE;
    }
    count = GetFFTrackCount(m);
    for (i = 0; i < count; i++) {
        t = GetFFTrack(m, i);
        if (t == NULL) {
            continue;
        }
        k = 0;
        q[0].ti_Tag = FFTA_Kind;
        q[0].ti_Data = (ULONG)&k;
        q[1].ti_Tag = TAG_DONE;
        q[1].ti_Data = 0;
        GetFFTrackAttrsA(t, q);
        if (k == kind) {
            if (present != NULL) {
                *present = TRUE;
            }
            en = 0;
            q[0].ti_Tag = FFTA_Enabled;
            q[0].ti_Data = (ULONG)&en;
            GetFFTrackAttrsA(t, q);
            return (BOOL)(en != 0);
        }
    }
    return FALSE;
}

static void
RP_SetFit(struct RPApp *app, ULONG mode)
{
    if (mode > PLFM_CENTER) {
        mode = PLFM_LETTERBOX;
    }
    app->ra_Prefs.pr_FitMode = mode;
    if (app->ra_Player != NULL) {
        RP_SetGad(app->ra_Player, app->ra_Win, PLAYER_FitMode, mode, TAG_DONE);
        if (app->ra_Win != NULL) {
            RefreshGList((struct Gadget *)app->ra_Player, app->ra_Win, NULL, 1);
        }
    }
    RP_SetStatusFmt(app, MSG_ST_FIT, RP_STR(mode == PLFM_STRETCH ?
        MSG_MI_FIT_STRETCH : (mode == PLFM_CENTER ? MSG_MI_FIT_CENTER :
        MSG_MI_FIT_LETTERBOX)));
    RP_SyncMenus(app);
}

static void
RP_OpenFiles(struct RPApp *app, BOOL replace)
{
    LONG before;
    LONG added;
    UBYTE buf[RP_PATH_LEN];
    UBYTE num[16];

    before = app->ra_Count;
    buf[0] = '\0';
    /* Replace: the first file the user confirms clears the list. */
    app->ra_ClearOnAdd = (UBYTE)(replace ? 1 : 0);
    added = RP_FileRequest(app, app->ra_Win,
        RP_STR(replace ? MSG_ASL_OPEN : MSG_ASL_ADD), NULL, FALSE, TRUE,
        FALSE, buf, sizeof(buf), RP_PLAddCallback);
    app->ra_ClearOnAdd = 0;
    if (added <= 0) {
        return;
    }
    if (replace) {
        if (app->ra_Count > 0) {
            RP_PLPlayIndex(app, app->ra_Prefs.pr_Shuffle ?
                RP_PLRandomIndex(app) : 0, TRUE);
        }
        return;
    }
    sprintf((char *)num, "%ld", app->ra_Count - before);
    RP_SetStatusFmt(app, MSG_ST_ADDED, num);
    if (!app->ra_HasMovie && before < app->ra_Count) {
        RP_PLPlayIndex(app, before, TRUE);
    }
}

static void
RP_OpenURL(struct RPApp *app, BOOL replace)
{
    UBYTE url[RP_PATH_LEN];

    url[0] = '\0';
    if (!RP_AskURL(app, url, sizeof(url)) || url[0] == '\0') {
        return;
    }
    if (replace) {
        RP_PLClear(app);
    }
    if (RP_PLAdd(app, url, NULL, 0) == NULL) {
        return;
    }
    if (replace || !app->ra_HasMovie) {
        RP_PLPlayIndex(app, app->ra_Count - 1, TRUE);
    }
}

static void
RP_PlayRecent(struct RPApp *app, ULONG index)
{
    UBYTE path[RP_PATH_LEN];

    if (index >= RP_RECENT_MAX || app->ra_Prefs.pr_Recent[index][0] == '\0') {
        return;
    }
    RP_CopyStr(path, app->ra_Prefs.pr_Recent[index], sizeof(path));
    RP_PLClear(app);
    if (RP_PLAddPath(app, path) > 0) {
        RP_PLPlayIndex(app, 0, TRUE);
    }
}

ULONG
RP_DoCommand(struct RPApp *app, ULONG cmd)
{
    ULONG state;

    if (cmd >= RP_CMD_RECENT_BASE &&
        cmd < RP_CMD_RECENT_BASE + RP_RECENT_MAX) {
        RP_PlayRecent(app, cmd - RP_CMD_RECENT_BASE);
        return 0;
    }
    state = RP_GetState(app);
    switch (cmd) {
    /* Project */
    case RP_CMD_OPEN:
        RP_OpenFiles(app, TRUE);
        break;
    case RP_CMD_OPENURL:
        RP_OpenURL(app, TRUE);
        break;
    case RP_CMD_CLOSE:
        RP_CloseMedia(app);
        break;
    case RP_CMD_SNAPSHOT:
        RP_Snapshot(app);
        break;
    case RP_CMD_INFO:
        RP_InfoOpen(app);
        break;
    case RP_CMD_PREFS:
        RP_PrefsOpenWindow(app);
        break;
    case RP_CMD_ABOUT:
        RP_About(app);
        break;
    case RP_CMD_ICONIFY:
        RP_Iconify(app);
        break;
    case RP_CMD_QUIT:
        app->ra_Quit = 1;
        break;
    case RP_CMD_RECENT_CLEAR:
        {
            ULONG i;

            for (i = 0; i < RP_RECENT_MAX; i++) {
                app->ra_Prefs.pr_Recent[i][0] = '\0';
            }
            RP_RebuildMenus(app);
        }
        break;

    /* Playback */
    case RP_CMD_PLAYPAUSE:
        if (state == RP_STATE_NONE) {
            if (app->ra_Count > 0) {
                RP_PLPlayIndex(app, app->ra_Current >= 0 ?
                    app->ra_Current : 0, TRUE);
            } else {
                RP_OpenFiles(app, TRUE);
            }
            break;
        }
        if (app->ra_PlayRate != FF_RATE_PLAY) {
            app->ra_PlayRate = FF_RATE_PLAY;
            RP_SetGad(app->ra_Player, app->ra_Win, PLAYER_PlayRate,
                (ULONG)FF_RATE_PLAY, TAG_DONE);
            if (state == FFMS_PLAYING) {
                app->ra_LastState = RP_STATE_NONE;
                break;                  /* back to normal speed */
            }
        }
        if (state == FFMS_PLAYING || state == FFMS_PREROLL) {
            DoMethod(app->ra_Player, PLAYERM_Pause);
        } else {
            if (state == FFMS_FINISHED) {
                RP_SeekTo(app, 0);
            }
            DoMethod(app->ra_Player, PLAYERM_Play);
        }
        break;
    case RP_CMD_STOP:
        if (state != RP_STATE_NONE) {
            app->ra_PlayRate = FF_RATE_PLAY;
            RP_SetGad(app->ra_Player, app->ra_Win, PLAYER_PlayRate,
                (ULONG)FF_RATE_PLAY, TAG_DONE);
            DoMethod(app->ra_Player, PLAYERM_Stop);
            if (RP_Seekable(app)) {
                RP_SeekTo(app, 0);
            }
        }
        break;
    case RP_CMD_START:
        RP_SeekTo(app, 0);
        break;
    case RP_CMD_BACK10:
        RP_SeekRelative(app, -10);
        break;
    case RP_CMD_FWD10:
        RP_SeekRelative(app, 10);
        break;
    case RP_CMD_BACK60:
        RP_SeekRelative(app, -60);
        break;
    case RP_CMD_FWD60:
        RP_SeekRelative(app, 60);
        break;
    case RP_CMD_FFWD:
    case RP_CMD_REVERSE:
        if (state != RP_STATE_NONE) {
            /*
             * PLAYER_PlayRate -> FFMT_PlayRate. Whether the pipeline
             * honours it is up to the engine (see TODO.md).
             */
            app->ra_PlayRate = (cmd == RP_CMD_FFWD) ? FF_RATE_FF_2X :
                FF_RATE_REWIND_2X;
            RP_SetGad(app->ra_Player, app->ra_Win, PLAYER_PlayRate,
                (ULONG)app->ra_PlayRate, TAG_DONE);
            if (state != FFMS_PLAYING) {
                DoMethod(app->ra_Player, PLAYERM_Play);
            }
            app->ra_LastState = RP_STATE_NONE;
            RP_SetStatus(app, RP_STR(cmd == RP_CMD_FFWD ? MSG_ST_FFWD :
                MSG_ST_REVERSE));
        }
        break;
    case RP_CMD_PREV:
        if (state != RP_STATE_NONE && RP_GetPosition(app) > 3000UL &&
            RP_Seekable(app)) {
            RP_SeekTo(app, 0);
        } else {
            RP_PLPrev(app);
        }
        break;
    case RP_CMD_NEXT:
        RP_PLNext(app, TRUE);
        break;
    case RP_CMD_LOOP:
        app->ra_Prefs.pr_Repeat = (app->ra_Prefs.pr_Repeat == RP_REPEAT_ONE) ?
            RP_REPEAT_OFF : RP_REPEAT_ONE;
        RP_ApplyRepeat(app);
        RP_SetStatus(app, RP_STR(app->ra_Prefs.pr_Repeat == RP_REPEAT_ONE ?
            MSG_ST_LOOP_ON : MSG_ST_LOOP_OFF));
        break;
    case RP_CMD_REPEAT_OFF:
    case RP_CMD_REPEAT_ONE:
    case RP_CMD_REPEAT_ALL:
        app->ra_Prefs.pr_Repeat = cmd - RP_CMD_REPEAT_OFF;
        RP_ApplyRepeat(app);
        RP_SetStatus(app, RP_STR(cmd == RP_CMD_REPEAT_ALL ?
            MSG_ST_REPEAT_ALL : (cmd == RP_CMD_REPEAT_ONE ? MSG_ST_LOOP_ON :
            MSG_ST_LOOP_OFF)));
        break;
    case RP_CMD_SHUFFLE:
        app->ra_Prefs.pr_Shuffle = app->ra_Prefs.pr_Shuffle ? 0 : 1;
        RP_PLResetShuffle(app);
        RP_SyncMenus(app);
        RP_PLSyncControls(app);
        RP_SetStatus(app, RP_STR(app->ra_Prefs.pr_Shuffle ?
            MSG_ST_SHUFFLE_ON : MSG_ST_SHUFFLE_OFF));
        break;

    /* Audio */
    case RP_CMD_MUTE:
        RP_SetMute(app, (BOOL)!RP_GetMute(app));
        break;
    case RP_CMD_VOLUP:
        RP_SetVolume(app, RP_GetVolume(app) + RP_VOL_STEP);
        break;
    case RP_CMD_VOLDOWN:
        {
            ULONG v;

            v = RP_GetVolume(app);
            RP_SetVolume(app, v > RP_VOL_STEP ? v - RP_VOL_STEP : 0);
        }
        break;
    case RP_CMD_AUDIO:
        RP_ToggleTrack(app, FFTK_AUDIO);
        break;

    /* Video */
    case RP_CMD_VIDEO:
        RP_ToggleTrack(app, FFTK_VIDEO);
        break;
    case RP_CMD_SUBS:
        if (app->ra_HasSubs) {
            app->ra_SubsOn = (UBYTE)!app->ra_SubsOn;
            RP_SetSubtitleBand(app, (BOOL)app->ra_SubsOn);
            RP_UpdateSubtitles(app, TRUE);
        }
        app->ra_Prefs.pr_Subtitles = app->ra_HasSubs ? app->ra_SubsOn :
            (app->ra_Prefs.pr_Subtitles ? 0 : 1);
        RP_UpdateToggles(app);
        RP_SyncMenus(app);
        break;
    case RP_CMD_VISUAL:
        app->ra_Prefs.pr_Visualiser = app->ra_Prefs.pr_Visualiser ? 0 : 1;
        RP_SyncMenus(app);
        if (app->ra_HasMovie && !app->ra_HasVideo) {
            /* The visualiser is chosen when the movie opens. */
            RP_ReopenCurrent(app);
        }
        break;
    case RP_CMD_FIT_LETTERBOX:
        RP_SetFit(app, PLFM_LETTERBOX);
        break;
    case RP_CMD_FIT_STRETCH:
        RP_SetFit(app, PLFM_STRETCH);
        break;
    case RP_CMD_FIT_CENTER:
        RP_SetFit(app, PLFM_CENTER);
        break;
    case RP_CMD_FIT_CYCLE:
        RP_SetFit(app, (app->ra_Prefs.pr_FitMode + 1) % 3);
        break;
    case RP_CMD_ZOOM_1X:
    case RP_CMD_ZOOM_2X:
    case RP_CMD_ZOOM_FIT:
        app->ra_Prefs.pr_Zoom = (cmd == RP_CMD_ZOOM_1X) ? RP_ZOOM_1X :
            ((cmd == RP_CMD_ZOOM_2X) ? RP_ZOOM_2X : RP_ZOOM_FIT);
        RP_SyncMenus(app);
        RP_FitWindowToVideo(app);
        break;

    /* Playlist */
    case RP_CMD_PLAYLIST:
        if (app->ra_PLWin != NULL) {
            RP_PLCloseWindow(app);
        } else {
            RP_PLOpenWindow(app);
        }
        break;
    case RP_CMD_PL_ADD:
        RP_OpenFiles(app, FALSE);
        break;
    case RP_CMD_PL_ADDURL:
        RP_OpenURL(app, FALSE);
        break;
    case RP_CMD_PL_REMOVE:
        RP_PLRemoveSelected(app);
        break;
    case RP_CMD_PL_CLEAR:
        RP_PLClear(app);
        break;
    case RP_CMD_PL_LOAD:
        RP_PLLoadAsk(app);
        break;
    case RP_CMD_PL_SAVE:
        RP_PLSaveAsk(app);
        break;
    default:
        break;
    }
    return 0;
}

/* ------------------------------------------------------------------ */
/* Snapshot: the video box as an IFF ILBM through picture.datatype      */
/* ------------------------------------------------------------------ */
static void
RP_Snapshot(struct RPApp *app)
{
    struct Window *win;
    struct IBox *box;
    struct BitMap *bm;
    struct RastPort rp;
    struct BitMapHeader *bmh;
    struct ColorRegister *cregs;
    ULONG *cr;
    ULONG *rgb;
    Object *dto;
    BPTR fh;
    ULONG depth;
    ULONG ncol;
    ULONG modeid;
    ULONG i;
    ULONG ok;
    UBYTE file[RP_PATH_LEN];

    win = app->ra_Win;
    box = NULL;
    if (app->ra_Player != NULL && RP_Movie(app) != NULL) {
        GetAttr(PLAYER_VideoBox, app->ra_Player, (ULONG *)&box);
    }
    if (win == NULL || box == NULL || box->Width <= 0 || box->Height <= 0 ||
        !app->ra_HasVideo) {
        RP_ErrorReq(app, RP_STR(MSG_ERR_NOFRAME));
        return;
    }
    if (DataTypesBase == NULL) {
        RP_ErrorReq(app, RP_STR(MSG_ERR_SNAPSHOT));
        return;
    }
    depth = GetBitMapAttr(win->RPort->BitMap, BMA_DEPTH);
    if (depth == 0 || depth > 8) {
        RP_ErrorReq(app, RP_STR(MSG_ERR_DEEPSCREEN));
        return;
    }
    RP_CopyStr(file, RP_STR(MSG_DEF_SNAPSHOT), sizeof(file));
    if (RP_FileRequest(app, win, RP_STR(MSG_ASL_SNAPSHOT), NULL, TRUE, FALSE,
            FALSE, file, sizeof(file), NULL) <= 0) {
        return;
    }

    bm = AllocBitMap((ULONG)box->Width, (ULONG)box->Height, depth,
        BMF_CLEAR, NULL);
    if (bm == NULL) {
        RP_ErrorReq(app, RP_STR(MSG_ERR_SNAPSHOT));
        return;
    }
    InitRastPort(&rp);
    rp.BitMap = bm;
    ClipBlit(win->RPort, box->Left, box->Top, &rp, 0, 0, box->Width,
        box->Height, 0xC0);

    ncol = 1UL << depth;
    modeid = GetVPModeID(&win->WScreen->ViewPort);
    dto = NewDTObject(NULL,
        DTA_SourceType, DTST_RAM,
        DTA_GroupID, GID_PICTURE,
        PDTA_NumColors, ncol,
        PDTA_BitMap, (ULONG)bm,
        PDTA_ModeID, modeid,
        TAG_DONE);
    if (dto == NULL) {
        FreeBitMap(bm);
        RP_ErrorReq(app, RP_STR(MSG_ERR_SNAPSHOT));
        return;
    }
    /* bm now belongs to the object. */
    bmh = NULL;
    cregs = NULL;
    cr = NULL;
    GetDTAttrs(dto,
        PDTA_BitMapHeader, (ULONG)&bmh,
        PDTA_ColorRegisters, (ULONG)&cregs,
        PDTA_CRegs, (ULONG)&cr,
        TAG_DONE);
    ok = 0;
    if (bmh != NULL) {
        bmh->bmh_Left = 0;
        bmh->bmh_Top = 0;
        bmh->bmh_Width = (UWORD)box->Width;
        bmh->bmh_Height = (UWORD)box->Height;
        bmh->bmh_Depth = (UBYTE)depth;
        bmh->bmh_Masking = mskNone;
        bmh->bmh_Compression = cmpByteRun1;
        bmh->bmh_Transparent = 0;
        bmh->bmh_XAspect = 1;
        bmh->bmh_YAspect = 1;
        bmh->bmh_PageWidth = (WORD)box->Width;
        bmh->bmh_PageHeight = (WORD)box->Height;
        rgb = (ULONG *)AllocVec(ncol * 3UL * sizeof(ULONG), MEMF_ANY);
        if (rgb != NULL) {
            GetRGB32(win->WScreen->ViewPort.ColorMap, 0, ncol, rgb);
            for (i = 0; i < ncol; i++) {
                if (cregs != NULL) {
                    cregs[i].red = (UBYTE)(rgb[i * 3] >> 24);
                    cregs[i].green = (UBYTE)(rgb[i * 3 + 1] >> 24);
                    cregs[i].blue = (UBYTE)(rgb[i * 3 + 2] >> 24);
                }
                if (cr != NULL) {
                    cr[i * 3] = rgb[i * 3];
                    cr[i * 3 + 1] = rgb[i * 3 + 1];
                    cr[i * 3 + 2] = rgb[i * 3 + 2];
                }
            }
            FreeVec(rgb);
            fh = Open((STRPTR)file, MODE_NEWFILE);
            if (fh != 0) {
                ok = DoDTMethod(dto, NULL, NULL, DTM_WRITE, NULL, fh,
                    DTWM_IFF, NULL);
                Close(fh);
                if (!ok) {
                    DeleteFile((STRPTR)file);
                }
            }
        }
    }
    DisposeDTObject(dto);
    if (ok) {
        RP_SetStatusFmt(app, MSG_ST_SNAPSHOT_OK, file);
    } else {
        RP_ErrorReq(app, RP_STR(MSG_ERR_SNAPSHOT));
    }
}

/* ------------------------------------------------------------------ */
/* Iconify                                                              */
/* ------------------------------------------------------------------ */
static void
RP_RememberWindow(struct RPApp *app)
{
    struct Window *w;

    w = app->ra_Win;
    if (w == NULL) {
        return;
    }
    app->ra_Prefs.pr_WinLeft = w->LeftEdge;
    app->ra_Prefs.pr_WinTop = w->TopEdge;
    app->ra_Prefs.pr_WinWidth = w->Width - w->BorderLeft - w->BorderRight;
    app->ra_Prefs.pr_WinHeight = w->Height - w->BorderTop - w->BorderBottom;
}

static void
RP_Iconify(struct RPApp *app)
{
    if (app->ra_Iconified || app->ra_WinObj == NULL || app->ra_Win == NULL) {
        return;
    }
    RP_RememberWindow(app);
    app->ra_PLWasOpen = (UBYTE)(app->ra_PLWin != NULL);
    app->ra_InfoWasOpen = (UBYTE)(app->ra_InfoWin != NULL);
    RP_PLCloseWindow(app);
    RP_InfoClose(app);
    RP_PrefsCloseWindow(app);

    app->ra_ResumeValid = 0;
    if (app->ra_HasMovie) {
        ULONG det;

        /*
         * Keep playing without the window. SetAttrs, not SetGadgetAttrs:
         * the detach waits for a frame being drawn into the window,
         * which must not happen under Intuition's locks.
         */
        RP_SetGad(app->ra_Player, NULL, PLAYER_Detached, TRUE, TAG_DONE);
        det = 0;
        GetAttr(PLAYER_Detached, app->ra_Player, &det);
        app->ra_Detached = (UBYTE)(det ? 1 : 0);
    }
    if (app->ra_HasMovie && !app->ra_Detached &&
        (app->ra_HasVideo || app->ra_VisualActive)) {
        /* Old gadget: both draw into the window, suspend and reopen. */
        RP_CopyStr(app->ra_ResumePath, app->ra_CurPath,
            sizeof(app->ra_ResumePath));
        app->ra_ResumeIsURL = app->ra_CurIsURL;
        app->ra_ResumePos = RP_Seekable(app) ? RP_GetPosition(app) : 0;
        app->ra_ResumePlaying = (UBYTE)(RP_GetState(app) == FFMS_PLAYING);
        RP_SetGad(app->ra_Player, app->ra_Win, PLAYER_Path, 0UL, TAG_DONE);
        RP_ResetMovieFlags(app);
        app->ra_ResumeValid = 1;
    }
    RP_Log(FFLOG_DEBUG, (CONST_STRPTR)"iconify movie=%ld detached=%ld"
        " reopen=%ld", (LONG)app->ra_HasMovie, (LONG)app->ra_Detached,
        (LONG)app->ra_ResumeValid);
    DoMethod(app->ra_WinObj, WM_ICONIFY);
    app->ra_Win = NULL;
    app->ra_Iconified = 1;
}

void
RP_Uniconify(struct RPApp *app)
{
    if (!app->ra_Iconified) {
        return;
    }
    if (RP_OpenMainWindow(app) == NULL) {
        RP_Log(FFLOG_ERROR, (CONST_STRPTR)"uniconify: window did not open");
        return;
    }
    app->ra_Iconified = 0;
    RP_Log(FFLOG_DEBUG, (CONST_STRPTR)"uniconify detached=%ld reopen=%ld",
        (LONG)app->ra_Detached, (LONG)app->ra_ResumeValid);
    if (app->ra_Detached) {
        /* The window is open and laid out: give it back to the movie. */
        app->ra_Detached = 0;
        RP_SetGad(app->ra_Player, NULL, PLAYER_Detached, FALSE, TAG_DONE);
    }
    if (app->ra_ResumeValid) {
        UBYTE path[RP_PATH_LEN];

        app->ra_ResumeValid = 0;
        RP_CopyStr(path, app->ra_ResumePath, sizeof(path));
        RP_OpenMedia(app, path, (BOOL)app->ra_ResumeIsURL, app->ra_ResumePos,
            (BOOL)app->ra_ResumePlaying);
    } else {
        RP_UpdateWindowTitle(app);
        RP_UpdateToggles(app);
        RP_RefreshPlayback(app);
        RP_UpdateTime(app, TRUE);
        if (app->ra_HasMovie) {
            RP_SetSubtitleBand(app, (BOOL)(app->ra_HasSubs && app->ra_SubsOn));
        }
    }
    if (app->ra_PendingAdvance) {
        app->ra_PendingAdvance = 0;
        RP_PLItemEnded(app);
    }
    if (app->ra_PLWasOpen) {
        RP_PLOpenWindow(app);
    }
    if (app->ra_InfoWasOpen) {
        RP_InfoOpen(app);
    }
}

/* ------------------------------------------------------------------ */
/* AppWindow drops (called from WM_HANDLEINPUT, in our task)            */
/* ------------------------------------------------------------------ */
static ULONG __ASM__ __SAVE_DS__
RP_AppMsgFunc(__REG__(a0, struct Hook *hook), __REG__(a2, Object *winobj),
    __REG__(a1, struct AppMessage *amsg))
{
    struct RPApp *app;
    struct WBArg *wa;
    LONG i;
    LONG first;
    UBYTE path[RP_PATH_LEN];

    app = (struct RPApp *)hook->h_Data;
    (void)winobj;
    if (app == NULL || amsg == NULL) {
        return 0;
    }
    first = app->ra_Count;
    wa = amsg->am_ArgList;
    for (i = 0; i < amsg->am_NumArgs; i++, wa++) {
        if (wa->wa_Lock == 0) {
            continue;
        }
        if (!NameFromLock(wa->wa_Lock, (STRPTR)path, sizeof(path))) {
            continue;
        }
        if (wa->wa_Name != NULL && wa->wa_Name[0] != '\0') {
            if (!AddPart((STRPTR)path, (STRPTR)wa->wa_Name, sizeof(path))) {
                continue;
            }
        }
        RP_PLAddPath(app, path);
    }
    if (app->ra_Count > first) {
        UBYTE num[16];

        sprintf((char *)num, "%ld", app->ra_Count - first);
        RP_SetStatusFmt(app, MSG_ST_ADDED, num);
        /* Opening a movie from inside WM_HANDLEINPUT is deferred. */
        if (!app->ra_HasMovie) {
            app->ra_DropPlay = first;
        }
    }
    return 0;
}

/* ------------------------------------------------------------------ */
/* Main window input                                                    */
/* ------------------------------------------------------------------ */
static void
RP_MenuPick(struct RPApp *app, UWORD code)
{
    struct MenuItem *item;
    ULONG cmds[8];
    ULONG n;
    ULONG i;

    if (app->ra_Win == NULL || app->ra_Win->MenuStrip == NULL) {
        return;
    }
    /* Collect first: commands may rebuild the strip. */
    n = 0;
    while (code != MENUNULL && n < 8) {
        item = ItemAddress(app->ra_Win->MenuStrip, (ULONG)code);
        if (item == NULL) {
            break;
        }
        cmds[n++] = (ULONG)GTMENUITEM_USERDATA(item);
        code = item->NextSelect;
    }
    for (i = 0; i < n && !app->ra_Quit; i++) {
        if (cmds[i] != RP_CMD_NONE) {
            RP_DoCommand(app, cmds[i]);
        }
        if (app->ra_Win == NULL) {
            break;
        }
    }
}

static void
RP_HandleKey(struct RPApp *app, ULONG code, BOOL raw)
{
    ULONG cmd;

    cmd = RP_CMD_NONE;
    if (raw) {
        if (code & IECODE_UP_PREFIX) {
            return;
        }
        switch (code) {
        case 0x4C: cmd = RP_CMD_FWD60;  break;  /* cursor up    */
        case 0x4D: cmd = RP_CMD_BACK60; break;  /* cursor down  */
        case 0x4E: cmd = RP_CMD_FWD10;  break;  /* cursor right */
        case 0x4F: cmd = RP_CMD_BACK10; break;  /* cursor left  */
        case 0x5F: cmd = RP_CMD_ABOUT;  break;  /* Help         */
        default: break;
        }
    } else {
        switch (code) {
        case ' ':
        case 13:
            cmd = RP_CMD_PLAYPAUSE;
            break;
        case 's': case 'S': cmd = RP_CMD_STOP;      break;
        case 'm': case 'M': cmd = RP_CMD_MUTE;      break;
        case 'l': case 'L': cmd = RP_CMD_LOOP;      break;
        case 'v': case 'V': cmd = RP_CMD_VIDEO;     break;
        case 't': case 'T': cmd = RP_CMD_SUBS;      break;
        case 'i': case 'I': cmd = RP_CMD_INFO;      break;
        case 'n': case 'N': cmd = RP_CMD_NEXT;      break;
        case 'b': case 'B': cmd = RP_CMD_PREV;      break;
        case 'p': case 'P': cmd = RP_CMD_PLAYLIST;  break;
        case 'f': case 'F': cmd = RP_CMD_FIT_CYCLE; break;
        case 'o': case 'O': cmd = RP_CMD_OPEN;      break;
        case 'r': case 'R': cmd = RP_CMD_SHUFFLE;   break;
        case '1':           cmd = RP_CMD_ZOOM_1X;   break;
        case '2':           cmd = RP_CMD_ZOOM_2X;   break;
        case '0':           cmd = RP_CMD_ZOOM_FIT;  break;
        case 'z': case 'Z':
            cmd = (app->ra_Prefs.pr_Zoom == RP_ZOOM_1X) ? RP_CMD_ZOOM_2X :
                RP_CMD_ZOOM_1X;
            break;
        case '+': case '=': cmd = RP_CMD_VOLUP;     break;
        case '-':           cmd = RP_CMD_VOLDOWN;   break;
        case '<': case ',': cmd = RP_CMD_REVERSE;   break;
        case '>': case '.': cmd = RP_CMD_FFWD;      break;
        case 'q': case 'Q':
        case 27:
            cmd = RP_CMD_QUIT;
            break;
        default:
            break;
        }
    }
    if (cmd != RP_CMD_NONE) {
        RP_DoCommand(app, cmd);
    }
}

static void
RP_HandleMainInput(struct RPApp *app)
{
    ULONG result;
    UWORD code;

    while (app->ra_WinObj != NULL && !app->ra_Quit) {
        code = 0;
        result = DoMethod(app->ra_WinObj, WM_HANDLEINPUT, (ULONG)&code);
        if (result == WMHI_LASTMSG) {
            break;
        }
        switch (result & WMHI_CLASSMASK) {
        case WMHI_CLOSEWINDOW:
            app->ra_Quit = 1;
            break;
        case WMHI_GADGETUP:
            switch (result & WMHI_GADGETMASK) {
            case GID_PLAYBACK:
                RP_ConsumePlaybackAction(app);
                break;
            case GID_CHK_VIDEO:
                RP_DoCommand(app, RP_CMD_VIDEO);
                break;
            case GID_CHK_AUDIO:
                RP_DoCommand(app, RP_CMD_AUDIO);
                break;
            case GID_CHK_SUBS:
                RP_DoCommand(app, RP_CMD_SUBS);
                break;
            case GID_PREV:
                RP_DoCommand(app, RP_CMD_PREV);
                break;
            case GID_NEXT:
                RP_DoCommand(app, RP_CMD_NEXT);
                break;
            case GID_LIST:
                RP_DoCommand(app, RP_CMD_PLAYLIST);
                break;
            case GID_INFO:
                RP_DoCommand(app, RP_CMD_INFO);
                break;
            default:
                break;
            }
            break;
        case WMHI_MENUPICK:
            RP_MenuPick(app, (UWORD)(result & WMHI_MENUMASK));
            break;
        case WMHI_RAWKEY:
            RP_HandleKey(app, result & WMHI_KEYMASK, TRUE);
            break;
        case WMHI_VANILLAKEY:
            RP_HandleKey(app, result & WMHI_KEYMASK, FALSE);
            break;
        case WMHI_ICONIFY:
            RP_Iconify(app);
            break;
        case WMHI_UNICONIFY:
            RP_Uniconify(app);
            break;
        case WMHI_NEWSIZE:
            if (app->ra_Win != NULL && app->ra_HasMovie) {
                /* Let the gadget hand the engine its new box now. */
                RP_HandlePlayerEvents(app);
                RP_UpdateSubtitles(app, TRUE);
            }
            break;
        default:
            break;
        }
    }
    if (app->ra_DropPlay >= 0 && !app->ra_Quit) {
        LONG idx;

        idx = app->ra_DropPlay;
        app->ra_DropPlay = -1;
        RP_PLPlayIndex(app, idx, TRUE);
    }
}

/* ------------------------------------------------------------------ */
/* Diagnostics                                                          */
/* ------------------------------------------------------------------ */
/*
 * One line in fastforward.library's log ("replay" component): same
 * format and threshold as the engine and player.gadget, off unless
 * DEBUG/TRACE called SetFFLogLevel. RePlay prints nothing else; what the
 * user must see goes to the status line or a requester.
 */
void
RP_Log(ULONG level, CONST_STRPTR fmt, ...)
{
    if (FastForwardBase != NULL) {
        VLogFF(level, (CONST_STRPTR)"replay", fmt, (APTR)(&fmt + 1));
    }
}

/* ------------------------------------------------------------------ */
/* Libraries                                                            */
/* ------------------------------------------------------------------ */
static void
RP_Fatal(CONST_STRPTR msg, CONST_STRPTR arg)
{
    struct EasyStruct es;
    UBYTE buf[256];

    sprintf((char *)buf, (char *)msg, arg != NULL ? (char *)arg : "");
    if (IntuitionBase != NULL) {
        es.es_StructSize = sizeof(es);
        es.es_Flags = 0;
        es.es_Title = RP_STR(MSG_APP_NAME);
        es.es_TextFormat = (UBYTE *)"%s";
        es.es_GadgetFormat = RP_STR(MSG_REQ_OK) + 1;   /* skip '_' */
        EasyRequest(NULL, &es, NULL, (ULONG)buf);
    } else {
        Printf((STRPTR)"%s\n", (ULONG)buf);
    }
}

static BOOL
RP_OpenLibs(void)
{
    struct RPLibDef *ld;

    for (ld = RPLibs; ld->ld_Name != NULL; ld++) {
        *ld->ld_Base = OpenLibrary((STRPTR)ld->ld_Name, ld->ld_Version);
        if (*ld->ld_Base == NULL && ld->ld_Required) {
            RP_Fatal(RP_STR(MSG_ERR_LIB), ld->ld_Name);
            return FALSE;
        }
    }
    FastForwardBase = OpenLibrary((STRPTR)FASTFORWARDNAME, FF_API_VERSION);
    if (FastForwardBase == NULL) {
        RP_Fatal(RP_STR(MSG_ERR_LIB), (CONST_STRPTR)FASTFORWARDNAME);
        return FALSE;
    }
    /*
     * The disk class library holds both player.gadget and
     * playback.gadget; it registers them as public classes, so they
     * are created by name (NewObject(NULL, PLAYERCLASS, ...)).
     */
    PlayerGadgetBase = OpenLibrary((STRPTR)"gadgets/player.gadget", 1);
    if (PlayerGadgetBase == NULL) {
        RP_Fatal(RP_STR(MSG_ERR_PLAYERCLASS), NULL);
        return FALSE;
    }
    return TRUE;
}

static void
RP_CloseLibs(void)
{
    struct RPLibDef *ld;
    LONG n;
    LONG i;

    if (PlayerGadgetBase != NULL) {
        CloseLibrary(PlayerGadgetBase);
        PlayerGadgetBase = NULL;
    }
    if (FastForwardBase != NULL) {
        CloseLibrary(FastForwardBase);
        FastForwardBase = NULL;
    }
    n = 0;
    for (ld = RPLibs; ld->ld_Name != NULL; ld++) {
        n++;
    }
    for (i = n - 1; i >= 0; i--) {
        if (*RPLibs[i].ld_Base != NULL) {
            CloseLibrary(*RPLibs[i].ld_Base);
            *RPLibs[i].ld_Base = NULL;
        }
    }
}

/* ------------------------------------------------------------------ */
/* Startup arguments (CLI ReadArgs / Workbench tooltypes)               */
/* ------------------------------------------------------------------ */
#define RP_TEMPLATE \
    "FILES/M,PUBSCREEN/K,PLAYLIST/K,MUTE/S,LOOP/S,SHUFFLE/S,INFO/S,DEBUG/S," \
    "TRACE/S"

enum {
    RP_ARG_FILES,
    RP_ARG_PUBSCREEN,
    RP_ARG_PLAYLIST,
    RP_ARG_MUTE,
    RP_ARG_LOOP,
    RP_ARG_SHUFFLE,
    RP_ARG_INFO,
    RP_ARG_DEBUG,
    RP_ARG_TRACE,
    RP_ARG_COUNT
};

static void
RP_ApplyToolTypes(struct RPApp *app, struct DiskObject *dob)
{
    STRPTR s;
    UBYTE **tt;

    if (dob == NULL) {
        return;
    }
    tt = (UBYTE **)dob->do_ToolTypes;
    if (tt == NULL) {
        return;
    }
    s = (STRPTR)FindToolType((CONST_STRPTR *)tt, (STRPTR)"PUBSCREEN");
    if (s != NULL) {
        RP_CopyStr(app->ra_PubName, s, sizeof(app->ra_PubName));
    }
    s = (STRPTR)FindToolType((CONST_STRPTR *)tt, (STRPTR)"PLAYLIST");
    if (s != NULL) {
        RP_CopyStr(app->ra_StartPlaylist, s, sizeof(app->ra_StartPlaylist));
    }
    if (FindToolType((CONST_STRPTR *)tt, (STRPTR)"MUTE") != NULL) {
        app->ra_Prefs.pr_Mute = 1;
    }
    if (FindToolType((CONST_STRPTR *)tt, (STRPTR)"LOOP") != NULL) {
        app->ra_Prefs.pr_Repeat = RP_REPEAT_ONE;
    }
    if (FindToolType((CONST_STRPTR *)tt, (STRPTR)"SHUFFLE") != NULL) {
        app->ra_Prefs.pr_Shuffle = 1;
    }
    if (FindToolType((CONST_STRPTR *)tt, (STRPTR)"INFO") != NULL) {
        app->ra_StartInfo = 1;
    }
    if (FindToolType((CONST_STRPTR *)tt, (STRPTR)"DEBUG") != NULL) {
        app->ra_Debug = FFLOG_DEBUG;
    }
    if (FindToolType((CONST_STRPTR *)tt, (STRPTR)"TRACE") != NULL) {
        app->ra_Debug = FFLOG_TRACE;
    }
}

static void
RP_ParseArgs(struct RPApp *app, int argc, char **argv)
{
    if (argc == 0) {
        struct WBStartup *wbs;
        struct WBArg *wa;
        struct DiskObject *dob;
        BPTR old;
        LONG i;
        UBYTE path[RP_PATH_LEN];

        wbs = (struct WBStartup *)argv;
        if (wbs == NULL) {
            return;
        }
        wa = wbs->sm_ArgList;
        if (IconBase != NULL && wbs->sm_NumArgs > 0 && wa[0].wa_Lock != 0) {
            old = CurrentDir(wa[0].wa_Lock);
            dob = GetDiskObject((STRPTR)wa[0].wa_Name);
            if (dob != NULL) {
                RP_ApplyToolTypes(app, dob);
                FreeDiskObject(dob);
            }
            CurrentDir(old);
        }
        for (i = 1; i < wbs->sm_NumArgs; i++) {
            if (wa[i].wa_Lock == 0) {
                continue;
            }
            if (!NameFromLock(wa[i].wa_Lock, (STRPTR)path, sizeof(path))) {
                continue;
            }
            if (wa[i].wa_Name != NULL && wa[i].wa_Name[0] != '\0') {
                if (!AddPart((STRPTR)path, (STRPTR)wa[i].wa_Name,
                        sizeof(path))) {
                    continue;
                }
            }
            RP_PLAddPath(app, path);
        }
        return;
    }
    {
        LONG args[RP_ARG_COUNT];
        struct RDArgs *rda;
        STRPTR *files;
        LONG i;

        for (i = 0; i < RP_ARG_COUNT; i++) {
            args[i] = 0;
        }
        rda = ReadArgs((STRPTR)RP_TEMPLATE, args, NULL);
        if (rda == NULL) {
            PrintFault(IoErr(), (STRPTR)"RePlay");
            Printf(RP_STR(MSG_CLI_USAGE));
            app->ra_Quit = 1;
            return;
        }
        if (args[RP_ARG_PUBSCREEN] != 0) {
            RP_CopyStr(app->ra_PubName, (STRPTR)args[RP_ARG_PUBSCREEN],
                sizeof(app->ra_PubName));
        }
        if (args[RP_ARG_PLAYLIST] != 0) {
            RP_CopyStr(app->ra_StartPlaylist, (STRPTR)args[RP_ARG_PLAYLIST],
                sizeof(app->ra_StartPlaylist));
        }
        if (args[RP_ARG_MUTE]) {
            app->ra_Prefs.pr_Mute = 1;
        }
        if (args[RP_ARG_LOOP]) {
            app->ra_Prefs.pr_Repeat = RP_REPEAT_ONE;
        }
        if (args[RP_ARG_SHUFFLE]) {
            app->ra_Prefs.pr_Shuffle = 1;
        }
        if (args[RP_ARG_INFO]) {
            app->ra_StartInfo = 1;
        }
        if (args[RP_ARG_DEBUG]) {
            app->ra_Debug = FFLOG_DEBUG;
        }
        if (args[RP_ARG_TRACE]) {
            app->ra_Debug = FFLOG_TRACE;
        }
        files = (STRPTR *)args[RP_ARG_FILES];
        if (files != NULL) {
            for (i = 0; files[i] != NULL; i++) {
                RP_PLAddPath(app, files[i]);
            }
        }
        FreeArgs(rda);
    }
}

/* ------------------------------------------------------------------ */
/* main                                                                 */
/* ------------------------------------------------------------------ */
int
main(int argc, char **argv)
{
    struct RPApp *app;
    ULONG sigs;
    ULONG winSig;
    ULONG playerSig;
    ULONG timerSig;
    ULONG appSig;
    ULONG rexxSig;
    ULONG plSig;
    ULONG infoSig;
    ULONG prefsSig;
    int rc;

    (void)RP_VersionTag;
    rc = RETURN_FAIL;
    app = &RPAppStore;
    RPA = app;
    app->ra_Current = -1;
    app->ra_DropPlay = -1;
    app->ra_LastState = RP_STATE_NONE;
    app->ra_PlayRate = FF_RATE_PLAY;
    app->ra_Random = 0x2545F491UL;
    NewList(&app->ra_InfoLabels);
    RP_PLInit(app);

    if (!RP_OpenLibs()) {
        goto done;
    }
    RP_PrefsDefaults(&app->ra_Prefs);
    RP_PrefsLoad(&app->ra_Prefs);
    app->ra_Random ^= (ULONG)FindTask(NULL);

    RP_ParseArgs(app, argc, argv);
    if (app->ra_Quit) {
        goto done;
    }
    if (app->ra_Debug) {
        /* Engine, plugins, player.gadget and RePlay log to this shell. */
        SetFFLogLevel((ULONG)app->ra_Debug);
        RP_Log(FFLOG_DEBUG, (CONST_STRPTR)"start level=%ld", (LONG)app->ra_Debug);
    }
    if (app->ra_StartPlaylist[0] != '\0') {
        RP_PLLoad(app, app->ra_StartPlaylist);
    }

    app->ra_Screen = LockPubScreen(app->ra_PubName[0] != '\0' ?
        (STRPTR)app->ra_PubName : (STRPTR)NULL);
    if (app->ra_Screen == NULL) {
        app->ra_Screen = LockPubScreen(NULL);
    }
    if (app->ra_Screen == NULL) {
        RP_Fatal(RP_STR(MSG_ERR_WINDOW), NULL);
        goto done;
    }
    app->ra_AppPort = CreateMsgPort();
    if (app->ra_AppPort == NULL || !RP_TimerOpen(app)) {
        RP_Fatal(RP_STR(MSG_ERR_WINDOW), NULL);
        goto done;
    }
    app->ra_AppMsgHook.h_Entry = (ULONG (*)())RP_AppMsgFunc;
    app->ra_AppMsgHook.h_SubEntry = NULL;
    app->ra_AppMsgHook.h_Data = (APTR)app;

    if (!RP_CreateMainWindow(app) || RP_OpenMainWindow(app) == NULL) {
        RP_Fatal(RP_STR(MSG_ERR_WINDOW), NULL);
        goto done;
    }
    RP_RexxInit(app);                   /* optional */
    RP_SetStatus(app, RP_STR(MSG_ST_READY));
    RP_ApplyRepeat(app);
    RP_TimerSend(app);

    if (app->ra_Count > 0) {
        RP_PLPlayIndex(app, app->ra_Prefs.pr_Shuffle ?
            RP_PLRandomIndex(app) : 0, TRUE);
    }
    if (app->ra_StartInfo) {
        RP_InfoOpen(app);
    }

    rc = RETURN_OK;
    while (!app->ra_Quit) {
        winSig = 0;
        playerSig = 0;
        if (app->ra_WinObj != NULL) {
            GetAttr(WINDOW_SigMask, app->ra_WinObj, &winSig);
        }
        if (app->ra_Player != NULL) {
            GetAttr(PLAYER_SignalMask, app->ra_Player, &playerSig);
        }
        timerSig = app->ra_TimerOpen ?
            (1UL << app->ra_TimerPort->mp_SigBit) : 0;
        appSig = 1UL << app->ra_AppPort->mp_SigBit;
        rexxSig = RP_RexxSigMask(app);
        plSig = RP_PLSigMask(app);
        infoSig = RP_InfoSigMask(app);
        prefsSig = RP_PrefsSigMask(app);

        sigs = Wait(winSig | playerSig | timerSig | appSig | rexxSig |
            plSig | infoSig | prefsSig | SIGBREAKF_CTRL_C);

        if (sigs & SIGBREAKF_CTRL_C) {
            app->ra_Quit = 1;
            break;
        }
        if (playerSig != 0 && (sigs & playerSig) != 0) {
            RP_HandlePlayerEvents(app);
        }
        if (sigs & (winSig | appSig)) {
            RP_HandleMainInput(app);
        }
        if (plSig != 0 && (sigs & plSig) != 0) {
            RP_PLHandleInput(app);
        }
        if (infoSig != 0 && (sigs & infoSig) != 0) {
            RP_InfoHandleInput(app);
        }
        if (prefsSig != 0 && (sigs & prefsSig) != 0) {
            RP_PrefsHandleInput(app);
        }
        if (rexxSig != 0 && (sigs & rexxSig) != 0) {
            RP_RexxHandle(app);
        }
        if (timerSig != 0 && (sigs & timerSig) != 0) {
            if (GetMsg(app->ra_TimerPort) != NULL) {
                app->ra_TimerPending = 0;
            }
            RP_Tick(app);
            RP_TimerSend(app);
        }
    }

    /* Session state (recent files, window box, volume) for next time. */
    if (!app->ra_Iconified) {
        RP_RememberWindow(app);
    }
    app->ra_Prefs.pr_Volume = RP_GetVolume(app);
    RP_PrefsSaveSession(app);

done:
    RP_RexxExit(app);
    RP_PrefsCloseWindow(app);
    RP_InfoClose(app);
    RP_PLCloseWindow(app);
    RP_DisposeMainWindow(app);
    RP_PLFree(app);
    RP_TimerClose(app);
    if (app->ra_AppPort != NULL) {
        struct Message *m;

        while ((m = GetMsg(app->ra_AppPort)) != NULL) {
            ReplyMsg(m);
        }
        DeleteMsgPort(app->ra_AppPort);
        app->ra_AppPort = NULL;
    }
    if (app->ra_Screen != NULL) {
        UnlockPubScreen(NULL, app->ra_Screen);
        app->ra_Screen = NULL;
    }
    RP_CloseLibs();
    RPA = NULL;
    return rc;
}
