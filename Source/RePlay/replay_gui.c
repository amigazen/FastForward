/*
 * SPDX-License-Identifier: BSD-2-Clause
 * SPDX-FileCopyrightText: Copyright 2026 amigazen project
 *
 * Copyright (c) 2026, amigazen project
 * All rights reserved.
 */

/*
 * replay_gui.c - the RePlay main window and shared GUI helpers.
 *
 * Window layout (window.class + layout.gadget, font sensitive):
 *
 *   root (vertical, no outer spacing)
 *     player.gadget              video / visualiser; must be at the top
 *                                of the window interior because the
 *                                engine's visualiser draws there
 *     controls (vertical)
 *       subtitle holder          empty, or a two-line band while a
 *                                movie with subtitles is shown
 *       playback.gadget          transport, scrub bar, time, volume
 *       row (horizontal)         |< >|  [x]Video [x]Audio [x]Subtitles
 *                                status ................ time  List Info
 *
 * Audio-only media collapse the player child to the visualiser band
 * (LAYOUT_ModifyChild + WM_RETHINK) and shrink the window; video
 * media restore it and size the window to the video (Window Size).
 *
 * Menus are built at run time from RPMenuDefs into a NewMenu array
 * for WINDOW_NewMenu, so window.class recreates them on uniconify and
 * the Recent submenu can be rebuilt. Two arrays alternate so every
 * rebuild hands window.class a new pointer.
 */

#include <stdio.h>
#include <string.h>

#include "replay.h"

#include <graphics/text.h>
#include <libraries/asl.h>

#include <clib/alib_protos.h>
#include <proto/exec.h>
#include <proto/dos.h>
#include <proto/intuition.h>
#include <proto/graphics.h>
#include <proto/utility.h>
#include <proto/asl.h>
#include <proto/window.h>
#include <proto/layout.h>
#include <proto/button.h>
#include <proto/checkbox.h>
#include <proto/requester.h>
#include <proto/fastforward.h>

/* ------------------------------------------------------------------ */
/* Menu description                                                     */
/* ------------------------------------------------------------------ */
#define RPK_NONE      0xFFFF
#define RPM_CHECK     0x01      /* CHECKIT | MENUTOGGLE                 */
#define RPM_RADIO     0x02      /* CHECKIT, one of a group              */
#define RPM_RECENT    0xFE      /* md_Type: expand the Recent items     */

struct RPMenuDef {
    UBYTE md_Type;              /* NM_TITLE / NM_ITEM / NM_SUB / RPM_RECENT */
    UBYTE md_Flags;             /* RPM_*                                */
    UWORD md_Label;             /* MSG_*, or RPK_NONE for a bar         */
    UWORD md_Key;               /* MSG_KEY_* or RPK_NONE                */
    UWORD md_Cmd;               /* RP_CMD_*                             */
};

static const struct RPMenuDef RPMenuDefs[] = {
    { NM_TITLE, 0, MSG_MENU_PROJECT,      RPK_NONE,          RP_CMD_NONE },
    { NM_ITEM,  0, MSG_MI_OPEN,           MSG_KEY_OPEN,      RP_CMD_OPEN },
    { NM_ITEM,  0, MSG_MI_OPENURL,        MSG_KEY_OPENURL,   RP_CMD_OPENURL },
    { NM_ITEM,  0, MSG_MI_RECENT,         RPK_NONE,          RP_CMD_NONE },
    { RPM_RECENT, 0, RPK_NONE,            RPK_NONE,          RP_CMD_NONE },
    { NM_ITEM,  0, MSG_MI_CLOSE,          MSG_KEY_CLOSE,     RP_CMD_CLOSE },
    { NM_ITEM,  0, RPK_NONE,              RPK_NONE,          RP_CMD_NONE },
    { NM_ITEM,  0, MSG_MI_SNAPSHOT,       MSG_KEY_SNAPSHOT,  RP_CMD_SNAPSHOT },
    { NM_ITEM,  0, MSG_MI_INFO,           MSG_KEY_INFO,      RP_CMD_INFO },
    { NM_ITEM,  0, MSG_MI_PREFS,          RPK_NONE,          RP_CMD_PREFS },
    { NM_ITEM,  0, RPK_NONE,              RPK_NONE,          RP_CMD_NONE },
    { NM_ITEM,  0, MSG_MI_ABOUT,          RPK_NONE,          RP_CMD_ABOUT },
    { NM_ITEM,  0, MSG_MI_ICONIFY,        MSG_KEY_ICONIFY,   RP_CMD_ICONIFY },
    { NM_ITEM,  0, RPK_NONE,              RPK_NONE,          RP_CMD_NONE },
    { NM_ITEM,  0, MSG_MI_QUIT,           MSG_KEY_QUIT,      RP_CMD_QUIT },

    { NM_TITLE, 0, MSG_MENU_PLAYBACK,     RPK_NONE,          RP_CMD_NONE },
    { NM_ITEM,  0, MSG_MI_PLAYPAUSE,      MSG_KEY_PLAYPAUSE, RP_CMD_PLAYPAUSE },
    { NM_ITEM,  0, MSG_MI_STOP,           MSG_KEY_STOP,      RP_CMD_STOP },
    { NM_ITEM,  0, MSG_MI_START,          MSG_KEY_START,     RP_CMD_START },
    { NM_ITEM,  0, RPK_NONE,              RPK_NONE,          RP_CMD_NONE },
    { NM_ITEM,  0, MSG_MI_BACK10,         MSG_KEY_BACK10,    RP_CMD_BACK10 },
    { NM_ITEM,  0, MSG_MI_FWD10,          MSG_KEY_FWD10,     RP_CMD_FWD10 },
    { NM_ITEM,  0, MSG_MI_BACK60,         MSG_KEY_BACK60,    RP_CMD_BACK60 },
    { NM_ITEM,  0, MSG_MI_FWD60,          MSG_KEY_FWD60,     RP_CMD_FWD60 },
    { NM_ITEM,  0, MSG_MI_FFWD,           RPK_NONE,          RP_CMD_FFWD },
    { NM_ITEM,  0, MSG_MI_REVERSE,        RPK_NONE,          RP_CMD_REVERSE },
    { NM_ITEM,  0, RPK_NONE,              RPK_NONE,          RP_CMD_NONE },
    { NM_ITEM,  0, MSG_MI_PREV,           MSG_KEY_PREV,      RP_CMD_PREV },
    { NM_ITEM,  0, MSG_MI_NEXT,           MSG_KEY_NEXT,      RP_CMD_NEXT },
    { NM_ITEM,  0, RPK_NONE,              RPK_NONE,          RP_CMD_NONE },
    { NM_ITEM,  0, MSG_MI_REPEAT,         RPK_NONE,          RP_CMD_NONE },
    { NM_SUB,   RPM_RADIO, MSG_MI_REPEAT_OFF, RPK_NONE,      RP_CMD_REPEAT_OFF },
    { NM_SUB,   RPM_RADIO, MSG_MI_REPEAT_ONE, MSG_KEY_LOOP,  RP_CMD_REPEAT_ONE },
    { NM_SUB,   RPM_RADIO, MSG_MI_REPEAT_ALL, RPK_NONE,      RP_CMD_REPEAT_ALL },
    { NM_ITEM,  RPM_CHECK, MSG_MI_SHUFFLE, MSG_KEY_SHUFFLE,  RP_CMD_SHUFFLE },

    { NM_TITLE, 0, MSG_MENU_AUDIO,        RPK_NONE,          RP_CMD_NONE },
    { NM_ITEM,  RPM_CHECK, MSG_MI_MUTE,   MSG_KEY_MUTE,      RP_CMD_MUTE },
    { NM_ITEM,  0, MSG_MI_VOLUP,          MSG_KEY_VOLUP,     RP_CMD_VOLUP },
    { NM_ITEM,  0, MSG_MI_VOLDOWN,        MSG_KEY_VOLDOWN,   RP_CMD_VOLDOWN },
    { NM_ITEM,  0, RPK_NONE,              RPK_NONE,          RP_CMD_NONE },
    { NM_ITEM,  RPM_CHECK, MSG_MI_AUDIO,  RPK_NONE,          RP_CMD_AUDIO },

    { NM_TITLE, 0, MSG_MENU_VIDEO,        RPK_NONE,          RP_CMD_NONE },
    { NM_ITEM,  RPM_CHECK, MSG_MI_VIDEO,  MSG_KEY_VIDEO,     RP_CMD_VIDEO },
    { NM_ITEM,  RPM_CHECK, MSG_MI_SUBS,   MSG_KEY_SUBS,      RP_CMD_SUBS },
    { NM_ITEM,  RPM_CHECK, MSG_MI_VISUAL, RPK_NONE,          RP_CMD_VISUAL },
    { NM_ITEM,  0, RPK_NONE,              RPK_NONE,          RP_CMD_NONE },
    { NM_ITEM,  0, MSG_MI_FIT,            RPK_NONE,          RP_CMD_NONE },
    { NM_SUB,   RPM_RADIO, MSG_MI_FIT_LETTERBOX, RPK_NONE,   RP_CMD_FIT_LETTERBOX },
    { NM_SUB,   RPM_RADIO, MSG_MI_FIT_STRETCH,   RPK_NONE,   RP_CMD_FIT_STRETCH },
    { NM_SUB,   RPM_RADIO, MSG_MI_FIT_CENTER,    RPK_NONE,   RP_CMD_FIT_CENTER },
    { NM_ITEM,  0, MSG_MI_ZOOM,           RPK_NONE,          RP_CMD_NONE },
    { NM_SUB,   RPM_RADIO, MSG_MI_ZOOM_1X,  MSG_KEY_ZOOM_1X, RP_CMD_ZOOM_1X },
    { NM_SUB,   RPM_RADIO, MSG_MI_ZOOM_2X,  MSG_KEY_ZOOM_2X, RP_CMD_ZOOM_2X },
    { NM_SUB,   RPM_RADIO, MSG_MI_ZOOM_FIT, MSG_KEY_ZOOM_FIT, RP_CMD_ZOOM_FIT },

    { NM_TITLE, 0, MSG_MENU_PLAYLIST,     RPK_NONE,          RP_CMD_NONE },
    { NM_ITEM,  0, MSG_MI_PLAYLIST,       MSG_KEY_PLAYLIST,  RP_CMD_PLAYLIST },
    { NM_ITEM,  0, RPK_NONE,              RPK_NONE,          RP_CMD_NONE },
    { NM_ITEM,  0, MSG_MI_PL_ADD,         RPK_NONE,          RP_CMD_PL_ADD },
    { NM_ITEM,  0, MSG_MI_PL_ADDURL,      RPK_NONE,          RP_CMD_PL_ADDURL },
    { NM_ITEM,  0, MSG_MI_PL_REMOVE,      RPK_NONE,          RP_CMD_PL_REMOVE },
    { NM_ITEM,  0, MSG_MI_PL_CLEAR,       RPK_NONE,          RP_CMD_PL_CLEAR },
    { NM_ITEM,  0, RPK_NONE,              RPK_NONE,          RP_CMD_NONE },
    { NM_ITEM,  0, MSG_MI_PL_LOAD,        RPK_NONE,          RP_CMD_PL_LOAD },
    { NM_ITEM,  0, MSG_MI_PL_SAVE,        RPK_NONE,          RP_CMD_PL_SAVE },

    { NM_END,   0, RPK_NONE,              RPK_NONE,          RP_CMD_NONE }
};

#define RP_MENU_MAX  (sizeof(RPMenuDefs) / sizeof(RPMenuDefs[0]) + \
                      RP_RECENT_MAX + 4)

static struct NewMenu RPMenuBuf[2][RP_MENU_MAX];
static ULONG RPMenuCur = 0;

/* -1: not a check item, else 0 / 1. */
static LONG
RP_MenuChecked(struct RPApp *app, ULONG cmd)
{
    struct RPPrefs *p;

    p = &app->ra_Prefs;
    switch (cmd) {
    case RP_CMD_REPEAT_OFF:
        return p->pr_Repeat == RP_REPEAT_OFF;
    case RP_CMD_REPEAT_ONE:
        return p->pr_Repeat == RP_REPEAT_ONE;
    case RP_CMD_REPEAT_ALL:
        return p->pr_Repeat == RP_REPEAT_ALL;
    case RP_CMD_SHUFFLE:
        return p->pr_Shuffle != 0;
    case RP_CMD_MUTE:
        return p->pr_Mute != 0;
    case RP_CMD_AUDIO:
        return app->ra_HasMovie ? RP_TrackEnabled(app, FFTK_AUDIO, NULL) : 1;
    case RP_CMD_VIDEO:
        return app->ra_HasMovie ? RP_TrackEnabled(app, FFTK_VIDEO, NULL) : 1;
    case RP_CMD_SUBS:
        return app->ra_HasSubs ? app->ra_SubsOn : (p->pr_Subtitles != 0);
    case RP_CMD_VISUAL:
        return p->pr_Visualiser != 0;
    case RP_CMD_FIT_LETTERBOX:
        return p->pr_FitMode == PLFM_LETTERBOX;
    case RP_CMD_FIT_STRETCH:
        return p->pr_FitMode == PLFM_STRETCH;
    case RP_CMD_FIT_CENTER:
        return p->pr_FitMode == PLFM_CENTER;
    case RP_CMD_ZOOM_1X:
        return p->pr_Zoom == RP_ZOOM_1X;
    case RP_CMD_ZOOM_2X:
        return p->pr_Zoom == RP_ZOOM_2X;
    case RP_CMD_ZOOM_FIT:
        return p->pr_Zoom == RP_ZOOM_FIT;
    default:
        break;
    }
    return -1;
}

static void
RP_BuildMenu(struct RPApp *app, struct NewMenu *nm)
{
    const struct RPMenuDef *d;
    ULONG n;
    ULONG i;
    ULONG j;
    ULONG start;
    LONG on;

    n = 0;
    for (d = RPMenuDefs; d->md_Type != NM_END && n + 1 < RP_MENU_MAX; d++) {
        if (d->md_Type == RPM_RECENT) {
            BOOL any;

            any = FALSE;
            for (i = 0; i < RP_RECENT_MAX && n + 3 < RP_MENU_MAX; i++) {
                STRPTR path;

                path = (STRPTR)app->ra_Prefs.pr_Recent[i];
                if (path[0] == '\0') {
                    continue;
                }
                any = TRUE;
                nm[n].nm_Type = NM_SUB;
                nm[n].nm_Label = RP_IsURL(path) ? path : FilePart(path);
                if (nm[n].nm_Label == NULL || nm[n].nm_Label[0] == '\0') {
                    nm[n].nm_Label = path;
                }
                nm[n].nm_CommKey = NULL;
                nm[n].nm_Flags = 0;
                nm[n].nm_MutualExclude = 0;
                nm[n].nm_UserData = (APTR)(RP_CMD_RECENT_BASE + i);
                n++;
            }
            if (!any) {
                nm[n].nm_Type = NM_SUB;
                nm[n].nm_Label = RP_STR(MSG_MI_RECENT_EMPTY);
                nm[n].nm_CommKey = NULL;
                nm[n].nm_Flags = NM_ITEMDISABLED;
                nm[n].nm_MutualExclude = 0;
                nm[n].nm_UserData = (APTR)RP_CMD_NONE;
                n++;
            }
            nm[n].nm_Type = NM_SUB;
            nm[n].nm_Label = NM_BARLABEL;
            nm[n].nm_CommKey = NULL;
            nm[n].nm_Flags = 0;
            nm[n].nm_MutualExclude = 0;
            nm[n].nm_UserData = (APTR)RP_CMD_NONE;
            n++;
            nm[n].nm_Type = NM_SUB;
            nm[n].nm_Label = RP_STR(MSG_MI_RECENT_CLEAR);
            nm[n].nm_CommKey = NULL;
            nm[n].nm_Flags = any ? 0 : NM_ITEMDISABLED;
            nm[n].nm_MutualExclude = 0;
            nm[n].nm_UserData = (APTR)RP_CMD_RECENT_CLEAR;
            n++;
            continue;
        }
        nm[n].nm_Type = d->md_Type;
        nm[n].nm_Label = (d->md_Label == RPK_NONE) ? NM_BARLABEL :
            RP_STR(d->md_Label);
        nm[n].nm_CommKey = (d->md_Key == RPK_NONE) ? NULL : RP_STR(d->md_Key);
        nm[n].nm_Flags = 0;
        nm[n].nm_MutualExclude = 0;
        nm[n].nm_UserData = (APTR)(ULONG)d->md_Cmd;
        if (d->md_Flags & (RPM_CHECK | RPM_RADIO)) {
            nm[n].nm_Flags = CHECKIT;
            if (d->md_Flags & RPM_CHECK) {
                nm[n].nm_Flags |= MENUTOGGLE;
            }
            on = RP_MenuChecked(app, d->md_Cmd);
            if (on > 0) {
                nm[n].nm_Flags |= CHECKED;
            }
        }
        n++;
    }
    nm[n].nm_Type = NM_END;
    nm[n].nm_Label = NULL;
    nm[n].nm_CommKey = NULL;
    nm[n].nm_Flags = 0;
    nm[n].nm_MutualExclude = 0;
    nm[n].nm_UserData = NULL;

    /*
     * Radio groups are runs of NM_SUB radio items; MutualExclude bits
     * count positions within the submenu.
     */
    start = 0;
    for (i = 0; i < n; i++) {
        if (nm[i].nm_Type != NM_SUB) {
            start = i + 1;
            continue;
        }
        if ((nm[i].nm_Flags & CHECKIT) && !(nm[i].nm_Flags & MENUTOGGLE)) {
            for (j = start; j < n && nm[j].nm_Type == NM_SUB; j++) {
                if (j != i && (nm[j].nm_Flags & CHECKIT) &&
                    !(nm[j].nm_Flags & MENUTOGGLE) && j - start < 32) {
                    nm[i].nm_MutualExclude |= 1UL << (j - start);
                }
            }
        }
    }
}

void
RP_RebuildMenus(struct RPApp *app)
{
    RPMenuCur ^= 1;
    RP_BuildMenu(app, RPMenuBuf[RPMenuCur]);
    app->ra_NewMenu = RPMenuBuf[RPMenuCur];
    if (app->ra_WinObj != NULL) {
        SetAttrs(app->ra_WinObj, WINDOW_NewMenu, (ULONG)app->ra_NewMenu,
            TAG_DONE);
        if (app->ra_Win != NULL) {
            RP_SyncMenus(app);
        }
    }
}

static void
RP_SyncItems(struct RPApp *app, struct MenuItem *mi)
{
    ULONG cmd;
    LONG on;

    for (; mi != NULL; mi = mi->NextItem) {
        if (mi->SubItem != NULL) {
            RP_SyncItems(app, mi->SubItem);
        }
        if (!(mi->Flags & CHECKIT)) {
            continue;
        }
        cmd = (ULONG)GTMENUITEM_USERDATA(mi);
        on = RP_MenuChecked(app, cmd);
        if (on > 0) {
            mi->Flags |= CHECKED;
        } else if (on == 0) {
            mi->Flags &= ~CHECKED;
        }
    }
}

void
RP_SyncMenus(struct RPApp *app)
{
    struct NewMenu *nm;
    struct Window *w;
    struct Menu *strip;
    struct Menu *m;
    LONG on;

    /* The NewMenu array is what window.class rebuilds from. */
    nm = app->ra_NewMenu;
    if (nm != NULL) {
        for (; nm->nm_Type != NM_END; nm++) {
            if (!(nm->nm_Flags & CHECKIT)) {
                continue;
            }
            on = RP_MenuChecked(app, (ULONG)nm->nm_UserData);
            if (on > 0) {
                nm->nm_Flags |= CHECKED;
            } else if (on == 0) {
                nm->nm_Flags &= ~CHECKED;
            }
        }
    }
    w = app->ra_Win;
    if (w == NULL || w->MenuStrip == NULL) {
        return;
    }
    strip = w->MenuStrip;
    ClearMenuStrip(w);
    for (m = strip; m != NULL; m = m->NextMenu) {
        RP_SyncItems(app, m->FirstItem);
    }
    ResetMenuStrip(w, strip);
}

/* ------------------------------------------------------------------ */
/* Attribute helpers                                                    */
/* ------------------------------------------------------------------ */
ULONG
RP_SetGadA(Object *o, struct Window *w, struct TagItem *tags)
{
    ULONG rc;

    if (o == NULL) {
        return 0;
    }
    if (w != NULL) {
        rc = SetGadgetAttrsA((struct Gadget *)o, w, NULL, tags);
        if (rc != 0) {
            RefreshGList((struct Gadget *)o, w, NULL, 1);
        }
    } else {
        rc = SetAttrsA(o, tags);
    }
    return rc;
}

ULONG
RP_SetGad(Object *o, struct Window *w, ULONG tag1, ...)
{
    return RP_SetGadA(o, w, (struct TagItem *)&tag1);
}

void
RP_SetBusy(struct RPApp *app, BOOL busy)
{
    if (app->ra_Win == NULL) {
        return;
    }
    if (busy) {
        SetWindowPointer(app->ra_Win, WA_BusyPointer, TRUE,
            WA_PointerDelay, TRUE, TAG_DONE);
    } else {
        SetWindowPointer(app->ra_Win, TAG_DONE);
    }
}

/* ------------------------------------------------------------------ */
/* Text read-outs                                                       */
/* ------------------------------------------------------------------ */
void
RP_SetStatus(struct RPApp *app, CONST_STRPTR text)
{
    RP_CopyStr(app->ra_StatusText, text, sizeof(app->ra_StatusText));
    if (app->ra_Status != NULL) {
        RP_SetGad(app->ra_Status, app->ra_Win, GA_Text,
            (ULONG)app->ra_StatusText, TAG_DONE);
    }
}

void
RP_SetStatusFmt(struct RPApp *app, ULONG msg, CONST_STRPTR arg)
{
    UBYTE buf[RP_STATUS_LEN + RP_PATH_LEN];

    sprintf((char *)buf, (char *)RP_STR(msg),
        arg != NULL ? (char *)arg : "");
    RP_SetStatus(app, buf);
}

void
RP_UpdateTime(struct RPApp *app, BOOL force)
{
    ULONG pos;
    ULONG dur;
    ULONG sec;
    UBYTE a[16];
    UBYTE b[16];

    pos = 0;
    dur = 0;
    if (app->ra_HasMovie) {
        pos = RP_GetPosition(app);
        dur = RP_GetDuration(app);
    }
    sec = pos / 1000UL;
    if (!force && sec == app->ra_LastSecond) {
        return;
    }
    app->ra_LastSecond = sec;
    if (!app->ra_HasMovie) {
        app->ra_TimeText[0] = '\0';
    } else {
        RP_FormatClock(a, sec);
        if (dur != 0) {
            RP_FormatClock(b, dur / 1000UL);
            sprintf((char *)app->ra_TimeText, "%s / %s", (char *)a, (char *)b);
        } else {
            RP_CopyStr(app->ra_TimeText, a, sizeof(app->ra_TimeText));
        }
    }
    if (app->ra_Time != NULL) {
        RP_SetGad(app->ra_Time, app->ra_Win, GA_Text,
            (ULONG)app->ra_TimeText, TAG_DONE);
    }
}

void
RP_UpdateSubtitles(struct RPApp *app, BOOL force)
{
    struct TagItem q[2];
    struct FFMovie *m;
    STRPTR text;
    ULONG i;
    ULONG line;
    ULONG col;

    if (app->ra_SubGroup == NULL || app->ra_Win == NULL) {
        app->ra_SubShown[0] = '\0';
        return;
    }
    text = NULL;
    m = RP_Movie(app);
    if (m != NULL && app->ra_SubsOn) {
        q[0].ti_Tag = FFMT_SubtitleText;
        q[0].ti_Data = (ULONG)&text;
        q[1].ti_Tag = TAG_DONE;
        q[1].ti_Data = 0;
        GetFFMovieAttrsA(m, q);
    }
    if (text == NULL) {
        text = (STRPTR)"";
    }
    for (i = 0; text[i] != '\0' && i + 1 < RP_SUB_TEXT &&
        (UBYTE)text[i] == app->ra_SubShown[i]; i++) {
        ;
    }
    if (!force && app->ra_SubShown[i] == '\0' &&
        (text[i] == '\0' || i + 1 >= RP_SUB_TEXT)) {
        return;                         /* unchanged */
    }
    RP_CopyStr(app->ra_SubShown, text, sizeof(app->ra_SubShown));

    /* Two lines: the first line, then the rest joined with spaces. */
    app->ra_SubText[0][0] = '\0';
    app->ra_SubText[1][0] = '\0';
    line = 0;
    col = 0;
    for (i = 0; app->ra_SubShown[i] != '\0'; i++) {
        UBYTE c;

        c = app->ra_SubShown[i];
        if (c == '\r') {
            continue;
        }
        if (c == '\n') {
            if (line == 0) {
                app->ra_SubText[0][col] = '\0';
                line = 1;
                col = 0;
                continue;
            }
            c = ' ';
        }
        if (col + 1 < RP_SUB_LINE) {
            app->ra_SubText[line][col++] = c;
            app->ra_SubText[line][col] = '\0';
        }
    }
    for (i = 0; i < 2; i++) {
        if (app->ra_SubLine[i] != NULL) {
            RP_SetGad(app->ra_SubLine[i], app->ra_Win, GA_Text,
                (ULONG)app->ra_SubText[i], TAG_DONE);
        }
    }
}

void
RP_UpdateToggles(struct RPApp *app)
{
    BOOL hasV;
    BOOL hasA;
    BOOL onV;
    BOOL onA;

    onV = RP_TrackEnabled(app, FFTK_VIDEO, &hasV);
    onA = RP_TrackEnabled(app, FFTK_AUDIO, &hasA);
    if (app->ra_ChkVideo != NULL) {
        RP_SetGad(app->ra_ChkVideo, app->ra_Win,
            GA_Selected, (ULONG)(hasV && onV),
            GA_Disabled, (ULONG)!hasV, TAG_DONE);
    }
    if (app->ra_ChkAudio != NULL) {
        RP_SetGad(app->ra_ChkAudio, app->ra_Win,
            GA_Selected, (ULONG)(hasA && onA),
            GA_Disabled, (ULONG)!hasA, TAG_DONE);
    }
    if (app->ra_ChkSubs != NULL) {
        RP_SetGad(app->ra_ChkSubs, app->ra_Win,
            GA_Selected, (ULONG)(app->ra_HasSubs && app->ra_SubsOn),
            GA_Disabled, (ULONG)!app->ra_HasSubs, TAG_DONE);
    }
}

void
RP_UpdateWindowTitle(struct RPApp *app)
{
    if (app->ra_HasMovie && app->ra_CurTitle[0] != '\0') {
        UBYTE t[RP_TITLE_LEN];

        RP_CopyStr(t, app->ra_CurTitle, RP_TITLE_LEN - 12);
        sprintf((char *)app->ra_WinTitle, (char *)RP_STR(MSG_WIN_TITLE_FMT),
            (char *)t);
    } else {
        RP_CopyStr(app->ra_WinTitle, RP_STR(MSG_APP_NAME),
            sizeof(app->ra_WinTitle));
    }
    if (app->ra_WinObj != NULL) {
        SetAttrs(app->ra_WinObj, WA_Title, (ULONG)app->ra_WinTitle, TAG_DONE);
    }
    RP_UpdateScreenTitle(app);
}

/* Append " - " and src to dst (size dstLen), truncating to fit. */
static void
RP_TitleAppend(UBYTE *dst, ULONG dstLen, CONST_STRPTR src)
{
    ULONG n;
    ULONG room;

    if (src == NULL || src[0] == '\0') {
        return;
    }
    n = (ULONG)strlen((char *)dst);
    if (n + 4 >= dstLen) {
        return;
    }
    strcpy((char *)dst + n, " - ");
    n += 3;
    room = dstLen - n - 1;
    strncpy((char *)dst + n, (char *)src, room);
    dst[dstLen - 1] = '\0';
}

/*
 * Screen title while RePlay's window is active: the application name,
 * then the file and static metadata (artist / title tags, the first
 * video and audio stream, the duration). Set when a file opens or
 * closes only; nothing here changes while playing, so the screen
 * title bar is not redrawn during playback.
 */
void
RP_UpdateScreenTitle(struct RPApp *app)
{
    struct FFMovie *m;
    struct FFTrack *t;
    struct TagItem q[4];
    struct FFAudioFormat af;
    struct FFVideoFormat vf;
    STRPTR s;
    STRPTR artist;
    STRPTR codec;
    ULONG kind;
    ULONG i;
    ULONG n;
    ULONG len;
    ULONG dur;
    UBYTE haveV;
    UBYTE haveA;
    UBYTE part[96];
    UBYTE clock[16];

    RP_CopyStr(app->ra_ScrTitle, RP_STR(MSG_SCREEN_TITLE),
        sizeof(app->ra_ScrTitle));
    m = RP_Movie(app);
    if (app->ra_HasMovie && m != NULL) {
        RP_TitleAppend(app->ra_ScrTitle, sizeof(app->ra_ScrTitle),
            app->ra_CurIsURL ? app->ra_CurPath :
            (UBYTE *)FilePart(app->ra_CurPath));

        /* Tags: "Artist: Title", or whichever one is present. */
        artist = NULL;
        s = NULL;
        q[0].ti_Tag = FFMETA_Key;
        q[0].ti_Data = FFMETA_Artist;
        q[1].ti_Tag = FFMETA_String;
        q[1].ti_Data = (ULONG)&artist;
        q[2].ti_Tag = TAG_DONE;
        q[2].ti_Data = 0;
        GetFFMovieAttrsA(m, q);
        q[0].ti_Data = FFMETA_Title;
        q[1].ti_Data = (ULONG)&s;
        GetFFMovieAttrsA(m, q);
        part[0] = '\0';
        if (artist != NULL && artist[0] != '\0') {
            sprintf((char *)part, "%.40s", (char *)artist);
            if (s != NULL && s[0] != '\0') {
                strcat((char *)part, ": ");
            }
        }
        if (s != NULL && s[0] != '\0') {
            len = (ULONG)strlen((char *)part);
            sprintf((char *)part + len, "%.48s", (char *)s);
        }
        RP_TitleAppend(app->ra_ScrTitle, sizeof(app->ra_ScrTitle), part);

        /* First video and first audio stream. */
        haveV = 0;
        haveA = 0;
        n = GetFFTrackCount(m);
        for (i = 0; i < n && !(haveV && haveA); i++) {
            t = GetFFTrack(m, i);
            if (t == NULL) {
                continue;
            }
            kind = 0;
            codec = NULL;
            q[0].ti_Tag = FFTA_Kind;
            q[0].ti_Data = (ULONG)&kind;
            q[1].ti_Tag = FFTA_CodecName;
            q[1].ti_Data = (ULONG)&codec;
            q[2].ti_Tag = TAG_DONE;
            q[2].ti_Data = 0;
            GetFFTrackAttrsA(t, q);
            part[0] = '\0';
            if (kind == FFTK_VIDEO && !haveV) {
                haveV = 1;
                memset(&vf, 0, sizeof(vf));
                q[0].ti_Tag = FFTA_VideoFormat;
                q[0].ti_Data = (ULONG)&vf;
                q[1].ti_Tag = TAG_DONE;
                q[1].ti_Data = 0;
                GetFFTrackAttrsA(t, q);
                if (codec != NULL && codec[0] != '\0') {
                    sprintf((char *)part, "%.32s", (char *)codec);
                }
                if (vf.vf_Width != 0 && vf.vf_Height != 0) {
                    len = (ULONG)strlen((char *)part);
                    sprintf((char *)part + len, "%s%lux%lu",
                        (len != 0) ? " " : "", vf.vf_Width, vf.vf_Height);
                }
            } else if (kind == FFTK_AUDIO && !haveA) {
                haveA = 1;
                memset(&af, 0, sizeof(af));
                q[0].ti_Tag = FFTA_AudioFormat;
                q[0].ti_Data = (ULONG)&af;
                q[1].ti_Tag = TAG_DONE;
                q[1].ti_Data = 0;
                GetFFTrackAttrsA(t, q);
                if (codec != NULL && codec[0] != '\0') {
                    sprintf((char *)part, "%.32s", (char *)codec);
                }
                if (af.af_SampleRate != 0) {
                    len = (ULONG)strlen((char *)part);
                    sprintf((char *)part + len, "%s%lu.%lu kHz",
                        (len != 0) ? " " : "", af.af_SampleRate / 1000UL,
                        (af.af_SampleRate % 1000UL) / 100UL);
                }
                if (af.af_Channels == 1 || af.af_Channels == 2) {
                    strcat((char *)part,
                        (af.af_Channels == 1) ? " mono" : " stereo");
                } else if (af.af_Channels > 2) {
                    len = (ULONG)strlen((char *)part);
                    sprintf((char *)part + len, " %lu ch",
                        (ULONG)af.af_Channels);
                }
            }
            /* Later tracks of a kind already shown leave part empty. */
            RP_TitleAppend(app->ra_ScrTitle, sizeof(app->ra_ScrTitle),
                part);
        }

        dur = RP_GetDuration(app);
        if (dur != 0) {
            RP_FormatClock(clock, dur / 1000UL);
            RP_TitleAppend(app->ra_ScrTitle, sizeof(app->ra_ScrTitle),
                clock);
        }
    }
    if (app->ra_WinObj != NULL) {
        SetAttrs(app->ra_WinObj, WA_ScreenTitle, (ULONG)app->ra_ScrTitle,
            TAG_DONE);
    }
    if (app->ra_Win != NULL) {
        SetWindowTitles(app->ra_Win, (UBYTE *)~0UL, app->ra_ScrTitle);
    }
}

/* playback.gadget: re-poll the player, repaint when anything moved. */
void
RP_RefreshPlayback(struct RPApp *app)
{
    struct pbmRefresh pbr;
    ULONG sig[5];
    ULONG i;
    BOOL changed;

    if (app->ra_Playback == NULL) {
        return;
    }
    pbr.MethodID = PBM_Refresh;
    pbr.pbm_GInfo = NULL;
    DoMethodA(app->ra_Playback, (Msg)&pbr);
    if (app->ra_Win == NULL) {
        return;
    }
    sig[0] = 0;
    sig[1] = 0;
    sig[2] = 0;
    sig[3] = 0;
    sig[4] = 0;
    GetAttr(PB_Position, app->ra_Playback, &sig[0]);
    GetAttr(PB_Duration, app->ra_Playback, &sig[1]);
    GetAttr(PB_State, app->ra_Playback, &sig[2]);
    GetAttr(PB_Volume, app->ra_Playback, &sig[3]);
    GetAttr(PB_Mute, app->ra_Playback, &sig[4]);
    sig[0] /= 250UL;                    /* knob / clock granularity */
    changed = FALSE;
    for (i = 0; i < 5; i++) {
        if (sig[i] != app->ra_PBSig[i]) {
            app->ra_PBSig[i] = sig[i];
            changed = TRUE;
        }
    }
    if (changed) {
        RefreshGList((struct Gadget *)app->ra_Playback, app->ra_Win, NULL, 1);
    }
}

/* ------------------------------------------------------------------ */
/* Layout changes                                                       */
/* ------------------------------------------------------------------ */
static void
RP_Rethink(struct RPApp *app)
{
    if (app->ra_WinObj != NULL && app->ra_Win != NULL) {
        DoMethod(app->ra_WinObj, WM_RETHINK);
    }
}

void
RP_SetSubtitleBand(struct RPApp *app, BOOL on)
{
    Object *l0;
    Object *l1;
    Object *grp;

    if (app->ra_SubHolder == NULL || app->ra_Win == NULL) {
        return;                         /* reapplied on uniconify */
    }
    if (on && app->ra_SubGroup == NULL) {
        app->ra_SubText[0][0] = '\0';
        app->ra_SubText[1][0] = '\0';
        app->ra_SubShown[0] = '\0';
        l0 = NewObject(BUTTON_GetClass(), NULL,
            GA_ID, GID_SUB1,
            GA_ReadOnly, TRUE,
            GA_Underscore, 0,
            GA_Text, (ULONG)app->ra_SubText[0],
            BUTTON_BevelStyle, BVS_NONE,
            BUTTON_Justification, BCJ_CENTER,
            TAG_DONE);
        l1 = NewObject(BUTTON_GetClass(), NULL,
            GA_ID, GID_SUB2,
            GA_ReadOnly, TRUE,
            GA_Underscore, 0,
            GA_Text, (ULONG)app->ra_SubText[1],
            BUTTON_BevelStyle, BVS_NONE,
            BUTTON_Justification, BCJ_CENTER,
            TAG_DONE);
        if (l0 == NULL || l1 == NULL) {
            if (l0 != NULL) {
                DisposeObject(l0);
            }
            if (l1 != NULL) {
                DisposeObject(l1);
            }
            return;
        }
        grp = NewObject(LAYOUT_GetClass(), NULL,
            LAYOUT_Orientation, LAYOUT_ORIENT_VERT,
            LAYOUT_SpaceOuter, FALSE,
            LAYOUT_InnerSpacing, 0,
            LAYOUT_AddChild, (ULONG)l0,
            LAYOUT_AddChild, (ULONG)l1,
            TAG_DONE);
        if (grp == NULL) {
            /* layout.gadget may already own l0 / l1: leak, not crash. */
            return;
        }
        SetGadgetAttrs((struct Gadget *)app->ra_SubHolder, app->ra_Win, NULL,
            LAYOUT_AddChild, (ULONG)grp,
            CHILD_WeightedHeight, 0,
            TAG_DONE);
        app->ra_SubGroup = grp;
        app->ra_SubLine[0] = l0;
        app->ra_SubLine[1] = l1;
        RP_Rethink(app);
        RP_UpdateSubtitles(app, TRUE);
    } else if (!on && app->ra_SubGroup != NULL) {
        grp = app->ra_SubGroup;
        app->ra_SubGroup = NULL;
        app->ra_SubLine[0] = NULL;
        app->ra_SubLine[1] = NULL;
        /* LAYOUT_RemoveChild disposes the group and its two lines. */
        SetGadgetAttrs((struct Gadget *)app->ra_SubHolder, app->ra_Win, NULL,
            LAYOUT_RemoveChild, (ULONG)grp,
            TAG_DONE);
        app->ra_SubShown[0] = '\0';
        RP_Rethink(app);
    }
    RP_UpdateToggles(app);
}

void
RP_SetAudioLayout(struct RPApp *app, BOOL audioOnly)
{
    struct Window *w;
    ULONG minH;
    ULONG maxH;

    w = app->ra_Win;
    if (app->ra_Root == NULL || app->ra_Player == NULL || w == NULL) {
        return;
    }
    if (audioOnly) {
        /*
         * The visualiser band is a minimum: the window opens collapsed
         * to it, but a taller window gives the visualiser the space
         * (the gadget hands it the whole box). With no visualiser the
         * empty player area stays collapsed.
         */
        if (app->ra_Prefs.pr_Visualiser) {
            minH = RP_VIS_H;
            maxH = 16384;
        } else {
            minH = 4;
            maxH = 4;
        }
    } else {
        minH = 48;
        maxH = 16384;
    }
    if ((BOOL)app->ra_AudioLayout == audioOnly && app->ra_PlayerMinH == minH) {
        return;
    }
    app->ra_AudioLayout = (UBYTE)(audioOnly ? 1 : 0);
    app->ra_PlayerMinH = minH;
    SetGadgetAttrs((struct Gadget *)app->ra_Root, w, NULL,
        LAYOUT_ModifyChild, (ULONG)app->ra_Player,
        CHILD_MinHeight, minH,
        CHILD_MaxHeight, maxH,
        TAG_DONE);
    RP_Rethink(app);
    if (audioOnly && w->Height > w->MinHeight) {
        /* Collapse to the controls plus the visualiser band. */
        ChangeWindowBox(w, w->LeftEdge, w->TopEdge, w->Width, w->MinHeight);
    }
}

void
RP_FitWindowToVideo(struct RPApp *app)
{
    struct Window *w;
    struct Screen *s;
    struct Gadget *g;
    ULONG vw;
    ULONG vh;
    LONG tw;
    LONG th;
    LONG maxw;
    LONG maxh;
    LONG nw;
    LONG nh;
    LONG nl;
    LONG nt;
    ULONG z;

    w = app->ra_Win;
    z = app->ra_Prefs.pr_Zoom;
    if (w == NULL || !app->ra_HasVideo || app->ra_Player == NULL) {
        return;
    }
    g = (struct Gadget *)app->ra_Player;
    if (z == RP_ZOOM_FIT) {
        /* Keep the window, unless it is still collapsed from audio. */
        if (g->Height >= 64) {
            return;
        }
        z = RP_ZOOM_1X;
    }
    vw = 0;
    vh = 0;
    GetAttr(PLAYER_Width, app->ra_Player, &vw);
    GetAttr(PLAYER_Height, app->ra_Player, &vh);
    if (vw == 0 || vh == 0) {
        return;
    }
    s = w->WScreen;
    tw = (LONG)(vw * z);
    th = (LONG)(vh * z);
    maxw = (LONG)s->Width - ((LONG)w->Width - (LONG)g->Width);
    maxh = (LONG)s->Height - ((LONG)w->Height - (LONG)g->Height) -
        ((LONG)s->BarHeight + 1);
    if (maxw < 32 || maxh < 32) {
        return;
    }
    if (tw > maxw) {
        th = (LONG)(((ULONG)th * (ULONG)maxw) / (ULONG)tw);
        tw = maxw;
    }
    if (th > maxh) {
        tw = (LONG)(((ULONG)tw * (ULONG)maxh) / (ULONG)th);
        th = maxh;
    }
    nw = (LONG)w->Width + (tw - (LONG)g->Width);
    nh = (LONG)w->Height + (th - (LONG)g->Height);
    if (nw < (LONG)w->MinWidth) {
        nw = w->MinWidth;
    }
    if (nh < (LONG)w->MinHeight) {
        nh = w->MinHeight;
    }
    if (nw > (LONG)s->Width) {
        nw = s->Width;
    }
    if (nh > (LONG)s->Height) {
        nh = s->Height;
    }
    nl = w->LeftEdge;
    nt = w->TopEdge;
    if (nl + nw > (LONG)s->Width) {
        nl = (LONG)s->Width - nw;
    }
    if (nt + nh > (LONG)s->Height) {
        nt = (LONG)s->Height - nh;
    }
    if (nl < 0) {
        nl = 0;
    }
    if (nt < 0) {
        nt = 0;
    }
    if (nw != w->Width || nh != w->Height || nl != w->LeftEdge ||
        nt != w->TopEdge) {
        ChangeWindowBox(w, nl, nt, nw, nh);
    }
}

/* ------------------------------------------------------------------ */
/* Main window                                                          */
/* ------------------------------------------------------------------ */
static Object *
RP_NewTextButton(ULONG id, CONST_STRPTR text, BOOL readOnly, ULONG just)
{
    return NewObject(BUTTON_GetClass(), NULL,
        GA_ID, id,
        GA_RelVerify, (ULONG)!readOnly,
        GA_ReadOnly, (ULONG)readOnly,
        GA_Underscore, readOnly ? 0UL : (ULONG)'_',
        GA_Text, (ULONG)text,
        BUTTON_BevelStyle, readOnly ? BVS_NONE : BVS_BUTTON,
        BUTTON_Justification, just,
        TAG_DONE);
}

static Object *
RP_NewCheck(ULONG id, CONST_STRPTR text)
{
    return NewObject(CHECKBOX_GetClass(), NULL,
        GA_ID, id,
        GA_RelVerify, TRUE,
        GA_Text, (ULONG)text,
        GA_Selected, FALSE,
        GA_Disabled, TRUE,
        TAG_DONE);
}

BOOL
RP_CreateMainWindow(struct RPApp *app)
{
    Object *player;
    Object *playback;
    Object *prev;
    Object *next;
    Object *list;
    Object *info;
    Object *status;
    Object *timeo;
    Object *chkV;
    Object *chkA;
    Object *chkS;
    Object *holder;
    Object *row;
    Object *controls;
    Object *root;
    struct RPPrefs *p;
    ULONG strip;
    ULONG fontH;
    ULONG innerW;
    ULONG innerH;

    p = &app->ra_Prefs;
    RP_CopyStr(app->ra_ScrTitle, RP_STR(MSG_SCREEN_TITLE),
        sizeof(app->ra_ScrTitle));
    RP_CopyStr(app->ra_WinTitle, RP_STR(MSG_APP_NAME),
        sizeof(app->ra_WinTitle));
    RP_CopyStr(app->ra_StatusText, RP_STR(MSG_ST_READY),
        sizeof(app->ra_StatusText));
    app->ra_TimeText[0] = '\0';
    RPMenuCur = 0;
    RP_BuildMenu(app, RPMenuBuf[0]);
    app->ra_NewMenu = RPMenuBuf[0];

    player = NewObject(NULL, (STRPTR)PLAYERCLASS,
        GA_ID, GID_PLAYER,
        GA_RelVerify, TRUE,
        PLAYER_AutoPlay, FALSE,
        PLAYER_FitMode, p->pr_FitMode,
        PLAYER_Background, 1,
        PLAYER_AHIUnit, p->pr_AHIUnit,
        PLAYER_Volume, p->pr_Volume,
        PLAYER_Mute, p->pr_Mute,
        PLAYER_Loop, (ULONG)(p->pr_Repeat == RP_REPEAT_ONE),
        PLAYER_VisualHeight, (ULONG)RP_VIS_H,
        p->pr_PluginDir[0] != '\0' ? PLAYER_PluginDir : TAG_IGNORE,
            (ULONG)p->pr_PluginDir,
        TAG_DONE);
    if (player == NULL) {
        return FALSE;
    }
    playback = NewObject(NULL, (STRPTR)PLAYBACKCLASS,
        GA_ID, GID_PLAYBACK,
        GA_RelVerify, TRUE,
        GA_Immediate, TRUE,
        GA_FollowMouse, TRUE,
        PB_Player, (ULONG)player,
        PB_ShowScrub, TRUE,
        PB_ShowTime, TRUE,
        PB_ShowVolume, TRUE,
        PB_ShowMute, TRUE,
        PB_TimeScale, 1000UL,           /* player.gadget speaks ms */
        PB_HintInfo, (ULONG)RP_STR(MSG_HINT_PLAYBACK),
        TAG_DONE);
    prev = RP_NewTextButton(GID_PREV, RP_STR(MSG_GAD_PREV), FALSE, BCJ_CENTER);
    next = RP_NewTextButton(GID_NEXT, RP_STR(MSG_GAD_NEXT), FALSE, BCJ_CENTER);
    list = RP_NewTextButton(GID_LIST, RP_STR(MSG_GAD_LIST), FALSE, BCJ_CENTER);
    info = RP_NewTextButton(GID_INFO, RP_STR(MSG_GAD_INFO), FALSE, BCJ_CENTER);
    status = RP_NewTextButton(GID_STATUS, app->ra_StatusText, TRUE, BCJ_LEFT);
    timeo = NewObject(BUTTON_GetClass(), NULL,
        GA_ID, GID_TIME,
        GA_ReadOnly, TRUE,
        GA_Underscore, 0,
        GA_Text, (ULONG)app->ra_TimeText,
        BUTTON_BevelStyle, BVS_NONE,
        BUTTON_Justification, BCJ_RIGHT,
        BUTTON_DomainString, (ULONG)RP_STR(MSG_TIME_DOMAIN),
        TAG_DONE);
    chkV = RP_NewCheck(GID_CHK_VIDEO, RP_STR(MSG_GAD_VIDEO));
    chkA = RP_NewCheck(GID_CHK_AUDIO, RP_STR(MSG_GAD_AUDIO));
    chkS = RP_NewCheck(GID_CHK_SUBS, RP_STR(MSG_GAD_SUBS));
    holder = NewObject(LAYOUT_GetClass(), NULL,
        LAYOUT_Orientation, LAYOUT_ORIENT_VERT,
        LAYOUT_SpaceOuter, FALSE,
        LAYOUT_InnerSpacing, 0,
        TAG_DONE);
    if (playback == NULL || prev == NULL || next == NULL || list == NULL ||
        info == NULL || status == NULL || timeo == NULL || chkV == NULL ||
        chkA == NULL || chkS == NULL || holder == NULL) {
        Object *all[12];
        ULONG i;

        all[0] = playback; all[1] = prev; all[2] = next; all[3] = list;
        all[4] = info; all[5] = status; all[6] = timeo; all[7] = chkV;
        all[8] = chkA; all[9] = chkS; all[10] = holder; all[11] = player;
        for (i = 0; i < 12; i++) {
            if (all[i] != NULL) {
                DisposeObject(all[i]);
            }
        }
        return FALSE;
    }
    SetAttrs(player, PLAYER_Controls, (ULONG)playback, TAG_DONE);

    strip = 0;
    GetAttr(PB_StripHeight, playback, &strip);
    fontH = (app->ra_Screen != NULL && app->ra_Screen->Font != NULL) ?
        app->ra_Screen->Font->ta_YSize : 8;
    if (strip < fontH + 12) {
        strip = fontH + 12;
    }

    row = NewObject(LAYOUT_GetClass(), NULL,
        LAYOUT_Orientation, LAYOUT_ORIENT_HORIZ,
        LAYOUT_SpaceOuter, FALSE,
        LAYOUT_VertAlignment, LALIGN_CENTER,
        LAYOUT_AddChild, (ULONG)prev,
        CHILD_WeightedWidth, 0,
        LAYOUT_AddChild, (ULONG)next,
        CHILD_WeightedWidth, 0,
        LAYOUT_AddChild, (ULONG)chkV,
        CHILD_WeightedWidth, 0,
        LAYOUT_AddChild, (ULONG)chkA,
        CHILD_WeightedWidth, 0,
        LAYOUT_AddChild, (ULONG)chkS,
        CHILD_WeightedWidth, 0,
        LAYOUT_AddChild, (ULONG)status,
        CHILD_WeightedWidth, 100,
        CHILD_MinWidth, 40,
        LAYOUT_AddChild, (ULONG)timeo,
        CHILD_WeightedWidth, 0,
        LAYOUT_AddChild, (ULONG)list,
        CHILD_WeightedWidth, 0,
        LAYOUT_AddChild, (ULONG)info,
        CHILD_WeightedWidth, 0,
        TAG_DONE);
    if (row == NULL) {
        DisposeObject(holder);
        DisposeObject(playback);
        DisposeObject(player);
        return FALSE;                   /* buttons may be owned: no dispose */
    }
    controls = NewObject(LAYOUT_GetClass(), NULL,
        LAYOUT_Orientation, LAYOUT_ORIENT_VERT,
        LAYOUT_SpaceOuter, TRUE,
        LAYOUT_AddChild, (ULONG)holder,
        CHILD_WeightedHeight, 0,
        LAYOUT_AddChild, (ULONG)playback,
        CHILD_MinHeight, strip,
        CHILD_MaxHeight, strip,
        CHILD_WeightedHeight, 0,
        LAYOUT_AddChild, (ULONG)row,
        CHILD_WeightedHeight, 0,
        TAG_DONE);
    if (controls == NULL) {
        DisposeObject(player);
        return FALSE;
    }
    root = NewObject(LAYOUT_GetClass(), NULL,
        LAYOUT_Orientation, LAYOUT_ORIENT_VERT,
        LAYOUT_SpaceOuter, FALSE,
        LAYOUT_InnerSpacing, 0,
        LAYOUT_AddChild, (ULONG)player,
        CHILD_MinWidth, 200,
        CHILD_MinHeight, 48,
        CHILD_WeightedHeight, 100,
        LAYOUT_AddChild, (ULONG)controls,
        CHILD_WeightedHeight, 0,
        TAG_DONE);
    if (root == NULL) {
        return FALSE;
    }

    innerW = (p->pr_RememberPos && p->pr_WinWidth > 0) ?
        (ULONG)p->pr_WinWidth : 480UL;
    innerH = (p->pr_RememberPos && p->pr_WinHeight > 0) ?
        (ULONG)p->pr_WinHeight : 360UL;

    app->ra_WinObj = NewObject(WINDOW_GetClass(), NULL,
        WA_Title, (ULONG)app->ra_WinTitle,
        WA_ScreenTitle, (ULONG)app->ra_ScrTitle,
        WA_PubScreen, (ULONG)app->ra_Screen,
        WA_InnerWidth, innerW,
        WA_InnerHeight, innerH,
        (p->pr_RememberPos && p->pr_WinLeft >= 0) ? WA_Left : TAG_IGNORE,
            (ULONG)p->pr_WinLeft,
        (p->pr_RememberPos && p->pr_WinTop >= 0) ? WA_Top : TAG_IGNORE,
            (ULONG)p->pr_WinTop,
        (p->pr_RememberPos && p->pr_WinLeft >= 0) ? TAG_IGNORE :
            WINDOW_Position, WPOS_CENTERSCREEN,
        WA_DragBar, TRUE,
        WA_CloseGadget, TRUE,
        WA_DepthGadget, TRUE,
        WA_SizeGadget, TRUE,
        WA_SizeBBottom, TRUE,
        WA_Activate, TRUE,
        WA_NewLookMenus, TRUE,
        WA_SmartRefresh, TRUE,
        WA_IDCMP, IDCMP_GADGETUP | IDCMP_GADGETDOWN | IDCMP_CLOSEWINDOW |
            IDCMP_MENUPICK | IDCMP_RAWKEY | IDCMP_VANILLAKEY |
            IDCMP_NEWSIZE | IDCMP_CHANGEWINDOW,
        WINDOW_IconifyGadget, TRUE,
        WINDOW_IconTitle, (ULONG)RP_STR(MSG_ICON_TITLE),
        WINDOW_AppPort, (ULONG)app->ra_AppPort,
        WINDOW_AppWindow, TRUE,
        WINDOW_AppMsgHook, (ULONG)&app->ra_AppMsgHook,
        WINDOW_NewMenu, (ULONG)app->ra_NewMenu,
        WINDOW_Layout, (ULONG)root,
        TAG_DONE);
    if (app->ra_WinObj == NULL) {
        DisposeObject(root);
        return FALSE;
    }
    app->ra_Root = root;
    app->ra_Controls = controls;
    app->ra_Player = player;
    app->ra_Playback = playback;
    app->ra_SubHolder = holder;
    app->ra_SubGroup = NULL;
    app->ra_SubLine[0] = NULL;
    app->ra_SubLine[1] = NULL;
    app->ra_Status = status;
    app->ra_Time = timeo;
    app->ra_ChkVideo = chkV;
    app->ra_ChkAudio = chkA;
    app->ra_ChkSubs = chkS;
    app->ra_PlayerMinH = 48;
    app->ra_AudioLayout = 0;

    app->ra_ReqObj = NewObject(REQUESTER_GetClass(), NULL, TAG_DONE);
    return TRUE;
}

struct Window *
RP_OpenMainWindow(struct RPApp *app)
{
    struct Window *w;

    if (app->ra_WinObj == NULL) {
        return NULL;
    }
    w = (struct Window *)DoMethod(app->ra_WinObj, WM_OPEN, 0UL);
    app->ra_Win = w;
    if (w != NULL) {
        RP_SyncMenus(app);
        RP_UpdateToggles(app);
        RP_SetStatus(app, app->ra_StatusText);
        app->ra_PBSig[2] = 0xFFFFFFFFUL;
        RP_RefreshPlayback(app);
    }
    return w;
}

void
RP_DisposeMainWindow(struct RPApp *app)
{
    if (app->ra_Player != NULL) {
        /* Unlink the pair, then close the movie while the window lives. */
        SetAttrs(app->ra_Player, PLAYER_Controls, 0UL, TAG_DONE);
        if (app->ra_Playback != NULL) {
            SetAttrs(app->ra_Playback, PB_Player, 0UL, TAG_DONE);
        }
        RP_SetGad(app->ra_Player, app->ra_Win, PLAYER_Path, 0UL, TAG_DONE);
    }
    if (app->ra_WinObj != NULL) {
        DisposeObject(app->ra_WinObj);  /* window, layout and children */
        app->ra_WinObj = NULL;
    }
    app->ra_Win = NULL;
    app->ra_Root = NULL;
    app->ra_Controls = NULL;
    app->ra_Player = NULL;
    app->ra_Playback = NULL;
    app->ra_SubHolder = NULL;
    app->ra_SubGroup = NULL;
    app->ra_SubLine[0] = NULL;
    app->ra_SubLine[1] = NULL;
    app->ra_Status = NULL;
    app->ra_Time = NULL;
    app->ra_ChkVideo = NULL;
    app->ra_ChkAudio = NULL;
    app->ra_ChkSubs = NULL;
    if (app->ra_ReqObj != NULL) {
        DisposeObject(app->ra_ReqObj);
        app->ra_ReqObj = NULL;
    }
}

/* ------------------------------------------------------------------ */
/* Requesters (requester.class)                                         */
/* ------------------------------------------------------------------ */
LONG
RP_Request(struct RPApp *app, struct Window *ref, CONST_STRPTR title,
    CONST_STRPTR body, CONST_STRPTR gadgets)
{
    struct orRequest msg;
    struct TagItem tags[5];

    if (app->ra_ReqObj == NULL) {
        return 0;
    }
    tags[0].ti_Tag = REQ_Type;
    tags[0].ti_Data = REQTYPE_INFO;
    tags[1].ti_Tag = REQ_TitleText;
    tags[1].ti_Data = (ULONG)title;
    tags[2].ti_Tag = REQ_BodyText;
    tags[2].ti_Data = (ULONG)body;
    tags[3].ti_Tag = REQ_GadgetText;
    tags[3].ti_Data = (ULONG)gadgets;
    tags[4].ti_Tag = TAG_DONE;
    tags[4].ti_Data = 0;
    msg.MethodID = RM_OPENREQ;
    msg.or_Attrs = tags;
    msg.or_Window = ref;
    msg.or_Screen = (ref == NULL) ? app->ra_Screen : NULL;
    return (LONG)DoMethodA(app->ra_ReqObj, (Msg)&msg);
}

void
RP_ErrorReq(struct RPApp *app, CONST_STRPTR body)
{
    RP_Request(app, app->ra_Win, RP_STR(MSG_REQ_ERROR_TITLE), body,
        RP_STR(MSG_REQ_OK));
}

BOOL
RP_AskURL(struct RPApp *app, STRPTR buf, ULONG size)
{
    struct orRequest msg;
    struct TagItem tags[9];
    LONG rc;

    if (app->ra_ReqObj == NULL || buf == NULL || size < 2) {
        return FALSE;
    }
    if (buf[0] == '\0') {
        RP_CopyStr(buf, app->ra_URLBuf, size);
    }
    tags[0].ti_Tag = REQ_Type;
    tags[0].ti_Data = REQTYPE_STRING;
    tags[1].ti_Tag = REQ_TitleText;
    tags[1].ti_Data = (ULONG)RP_STR(MSG_REQ_URL_TITLE);
    tags[2].ti_Tag = REQ_BodyText;
    tags[2].ti_Data = (ULONG)RP_STR(MSG_REQ_URL_BODY);
    tags[3].ti_Tag = REQ_GadgetText;
    tags[3].ti_Data = (ULONG)RP_STR(MSG_REQ_OKCANCEL);
    tags[4].ti_Tag = REQS_Buffer;
    tags[4].ti_Data = (ULONG)buf;
    tags[5].ti_Tag = REQS_MaxChars;
    tags[5].ti_Data = size - 1;
    tags[6].ti_Tag = REQS_ShowDefault;
    tags[6].ti_Data = TRUE;
    tags[7].ti_Tag = REQS_AllowEmpty;
    tags[7].ti_Data = FALSE;
    tags[8].ti_Tag = TAG_DONE;
    tags[8].ti_Data = 0;
    msg.MethodID = RM_OPENREQ;
    msg.or_Attrs = tags;
    msg.or_Window = app->ra_Win;
    msg.or_Screen = (app->ra_Win == NULL) ? app->ra_Screen : NULL;
    rc = (LONG)DoMethodA(app->ra_ReqObj, (Msg)&msg);
    if (rc <= 0 || buf[0] == '\0') {
        return FALSE;
    }
    RP_CopyStr(app->ra_URLBuf, buf, sizeof(app->ra_URLBuf));
    return TRUE;
}

void
RP_About(struct RPApp *app)
{
    UBYTE body[640];

    sprintf((char *)body, (char *)RP_STR(MSG_REQ_ABOUT_BODY),
        app->ra_RexxPortName[0] != '\0' ? (char *)app->ra_RexxPortName : "-");
    RP_Request(app, app->ra_Win, RP_STR(MSG_REQ_ABOUT_TITLE), body,
        RP_STR(MSG_REQ_OK));
}

/* ------------------------------------------------------------------ */
/* ASL file requester                                                   */
/* ------------------------------------------------------------------ */
/*
 * Returns the number of names chosen (0 = cancelled, -1 = no ASL).
 * The first (or only) full path is left in out. For a multi-select
 * request each chosen path is also passed to each().
 */
LONG
RP_FileRequest(struct RPApp *app, struct Window *ref, CONST_STRPTR title,
    CONST_STRPTR pattern, BOOL save, BOOL multi, BOOL drawersOnly,
    STRPTR out, ULONG outSize, LONG (*each)(struct RPApp *, CONST_STRPTR))
{
    struct FileRequester *fr;
    UBYTE path[RP_PATH_LEN];
    UBYTE initFile[108];
    LONG count;
    LONG i;

    if (AslBase == NULL) {
        return -1;
    }
    initFile[0] = '\0';
    if (save && out != NULL) {
        RP_CopyStr(initFile, FilePart(out), sizeof(initFile));
    }
    fr = (struct FileRequester *)AllocAslRequestTags(ASL_FileRequest,
        TAG_DONE);
    if (fr == NULL) {
        return -1;
    }
    count = 0;
    if (AslRequestTags(fr,
            ref != NULL ? ASLFR_Window : ASLFR_Screen,
                ref != NULL ? (ULONG)ref : (ULONG)app->ra_Screen,
            ASLFR_TitleText, (ULONG)title,
            ASLFR_InitialDrawer, (ULONG)app->ra_Prefs.pr_LastDrawer,
            ASLFR_InitialFile, (ULONG)initFile,
            ASLFR_DoSaveMode, (ULONG)save,
            ASLFR_DoMultiSelect, (ULONG)multi,
            ASLFR_DrawersOnly, (ULONG)drawersOnly,
            ASLFR_RejectIcons, TRUE,
            ASLFR_SleepWindow, TRUE,
            pattern != NULL ? ASLFR_DoPatterns : TAG_IGNORE, TRUE,
            pattern != NULL ? ASLFR_InitialPattern : TAG_IGNORE,
                (ULONG)pattern,
            TAG_DONE)) {
        if (fr->fr_Drawer != NULL) {
            RP_CopyStr(app->ra_Prefs.pr_LastDrawer, (STRPTR)fr->fr_Drawer,
                sizeof(app->ra_Prefs.pr_LastDrawer));
        }
        if (multi && fr->fr_NumArgs > 0 && fr->fr_ArgList != NULL) {
            for (i = 0; i < fr->fr_NumArgs; i++) {
                RP_CopyStr(path, fr->fr_Drawer != NULL ?
                    (STRPTR)fr->fr_Drawer : (STRPTR)"", sizeof(path));
                if (!AddPart((STRPTR)path, (STRPTR)fr->fr_ArgList[i].wa_Name,
                        sizeof(path))) {
                    continue;
                }
                if (count == 0 && out != NULL) {
                    RP_CopyStr(out, path, outSize);
                }
                count++;
                if (each != NULL) {
                    each(app, path);
                }
            }
        } else {
            RP_CopyStr(path, fr->fr_Drawer != NULL ?
                (STRPTR)fr->fr_Drawer : (STRPTR)"", sizeof(path));
            if (!drawersOnly) {
                if (fr->fr_File == NULL || fr->fr_File[0] == '\0' ||
                    !AddPart((STRPTR)path, (STRPTR)fr->fr_File,
                        sizeof(path))) {
                    path[0] = '\0';
                }
            }
            if (path[0] != '\0') {
                if (out != NULL) {
                    RP_CopyStr(out, path, outSize);
                }
                count = 1;
                if (each != NULL) {
                    each(app, path);
                }
            }
        }
    }
    FreeAslRequest(fr);
    return count;
}
