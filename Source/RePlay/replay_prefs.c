/*
 * SPDX-License-Identifier: BSD-2-Clause
 * SPDX-FileCopyrightText: Copyright 2026 amigazen project
 *
 * Copyright (c) 2026, amigazen project
 * All rights reserved.
 */

/*
 * replay_prefs.c - RePlay preferences: file and window.
 *
 * Settings live in ENV:RePlay.prefs (used) and ENVARC:RePlay.prefs
 * (saved), as plain KEY=VALUE lines so they can be edited by hand:
 *
 *   FIT=0..2          PLFM_LETTERBOX / STRETCH / CENTER
 *   ZOOM=0..2         keep window / video 1x / video 2x
 *   REPEAT=0..2       off / one / all
 *   SHUFFLE=0|1  VISUAL=0|1  SUBTITLES=0|1  REMEMBER=0|1  MUTE=0|1
 *   AHIUNIT=0..3      VOLUME=0..65536
 *   WINDOW=left,top,width,height   (inner size)
 *   PLUGINDIR=path    LASTDRAWER=path
 *   RECENT=path       (repeated, most recent first)
 *
 * The Preferences window's Save writes both files, Use only ENV:.
 * Changes made from the menus last for the session. On quit RePlay
 * merges only the session state (recent files, window box, volume,
 * last drawer) into each existing file, so Use / Save semantics hold.
 */

#include <stdio.h>
#include <string.h>

#include "replay.h"

#include <clib/alib_protos.h>
#include <proto/exec.h>
#include <proto/dos.h>
#include <proto/intuition.h>
#include <proto/utility.h>
#include <proto/window.h>
#include <proto/layout.h>
#include <proto/button.h>
#include <proto/checkbox.h>
#include <proto/chooser.h>
#include <proto/string.h>
#include <proto/integer.h>
#include <proto/label.h>

#define RP_PREFS_ENV     "ENV:RePlay.prefs"
#define RP_PREFS_ENVARC  "ENVARC:RePlay.prefs"
#define RP_PREFS_LINE    600

static BOOL RP_PrefsLoadFile(struct RPPrefs *p, CONST_STRPTR name);
static BOOL RP_PrefsWriteFile(struct RPPrefs *p, CONST_STRPTR name);

void
RP_PrefsDefaults(struct RPPrefs *p)
{
    memset(p, 0, sizeof(*p));
    p->pr_FitMode = PLFM_LETTERBOX;
    p->pr_Zoom = RP_ZOOM_1X;
    p->pr_Repeat = RP_REPEAT_OFF;
    p->pr_Shuffle = 0;
    p->pr_Visualiser = 1;
    p->pr_AlbumArt = 1;
    p->pr_Subtitles = 1;
    p->pr_AHIUnit = 0;
    p->pr_RememberPos = 1;
    p->pr_Volume = RP_VOL_MAX;
    p->pr_Mute = 0;
    p->pr_WinLeft = -1;
    p->pr_WinTop = -1;
    p->pr_WinWidth = 0;
    p->pr_WinHeight = 0;
}

static ULONG
RP_Clamp(LONG v, LONG lo, LONG hi, LONG def)
{
    if (v < lo || v > hi) {
        return (ULONG)def;
    }
    return (ULONG)v;
}

static BOOL
RP_PrefsLoadFile(struct RPPrefs *p, CONST_STRPTR name)
{
    BPTR fh;
    STRPTR line;
    STRPTR val;
    ULONG n;
    ULONG recent;

    fh = Open((STRPTR)name, MODE_OLDFILE);
    if (fh == 0) {
        return FALSE;
    }
    line = (STRPTR)AllocVec(RP_PREFS_LINE, MEMF_ANY);
    if (line == NULL) {
        Close(fh);
        return FALSE;
    }
    recent = 0;
    while (FGets(fh, line, RP_PREFS_LINE - 1) != NULL) {
        n = RP_StrLen(line);
        while (n > 0 && (line[n - 1] == '\n' || line[n - 1] == '\r')) {
            line[--n] = '\0';
        }
        if (line[0] == '#' || line[0] == ';' || line[0] == '\0') {
            continue;
        }
        val = line;
        while (*val != '\0' && *val != '=') {
            val++;
        }
        if (*val != '=') {
            continue;
        }
        *val++ = '\0';
        if (Stricmp(line, (STRPTR)"FIT") == 0) {
            p->pr_FitMode = RP_Clamp(RP_StrToLong(val, 0), 0, PLFM_CENTER, 0);
        } else if (Stricmp(line, (STRPTR)"ZOOM") == 0) {
            p->pr_Zoom = RP_Clamp(RP_StrToLong(val, 1), 0, RP_ZOOM_2X, 1);
        } else if (Stricmp(line, (STRPTR)"REPEAT") == 0) {
            p->pr_Repeat = RP_Clamp(RP_StrToLong(val, 0), 0, RP_REPEAT_ALL, 0);
        } else if (Stricmp(line, (STRPTR)"SHUFFLE") == 0) {
            p->pr_Shuffle = RP_StrToLong(val, 0) ? 1 : 0;
        } else if (Stricmp(line, (STRPTR)"VISUAL") == 0) {
            p->pr_Visualiser = RP_StrToLong(val, 1) ? 1 : 0;
        } else if (Stricmp(line, (STRPTR)"ALBUMART") == 0) {
            p->pr_AlbumArt = RP_StrToLong(val, 1) ? 1 : 0;
        } else if (Stricmp(line, (STRPTR)"SUBTITLES") == 0) {
            p->pr_Subtitles = RP_StrToLong(val, 1) ? 1 : 0;
        } else if (Stricmp(line, (STRPTR)"REMEMBER") == 0) {
            p->pr_RememberPos = RP_StrToLong(val, 1) ? 1 : 0;
        } else if (Stricmp(line, (STRPTR)"MUTE") == 0) {
            p->pr_Mute = RP_StrToLong(val, 0) ? 1 : 0;
        } else if (Stricmp(line, (STRPTR)"AHIUNIT") == 0) {
            p->pr_AHIUnit = RP_Clamp(RP_StrToLong(val, 0), 0, 3, 0);
        } else if (Stricmp(line, (STRPTR)"VOLUME") == 0) {
            p->pr_Volume = RP_Clamp(RP_StrToLong(val, (LONG)RP_VOL_MAX), 0,
                (LONG)RP_VOL_MAX, (LONG)RP_VOL_MAX);
        } else if (Stricmp(line, (STRPTR)"WINDOW") == 0) {
            LONG v[4];
            LONG k;
            STRPTR s;

            s = val;
            for (k = 0; k < 4; k++) {
                LONG used;

                v[k] = -1;
                used = StrToLong(s, &v[k]);
                if (used <= 0) {
                    break;
                }
                s += used;
                if (*s == ',') {
                    s++;
                }
            }
            if (k == 4) {
                p->pr_WinLeft = v[0];
                p->pr_WinTop = v[1];
                p->pr_WinWidth = v[2] > 0 ? v[2] : 0;
                p->pr_WinHeight = v[3] > 0 ? v[3] : 0;
            }
        } else if (Stricmp(line, (STRPTR)"PLUGINDIR") == 0) {
            RP_CopyStr(p->pr_PluginDir, val, sizeof(p->pr_PluginDir));
        } else if (Stricmp(line, (STRPTR)"LASTDRAWER") == 0) {
            RP_CopyStr(p->pr_LastDrawer, val, sizeof(p->pr_LastDrawer));
        } else if (Stricmp(line, (STRPTR)"RECENT") == 0) {
            if (recent < RP_RECENT_MAX && val[0] != '\0') {
                RP_CopyStr(p->pr_Recent[recent], val, RP_PATH_LEN);
                recent++;
            }
        }
    }
    FreeVec(line);
    Close(fh);
    return TRUE;
}

BOOL
RP_PrefsLoad(struct RPPrefs *p)
{
    if (RP_PrefsLoadFile(p, (CONST_STRPTR)RP_PREFS_ENV)) {
        return TRUE;
    }
    return RP_PrefsLoadFile(p, (CONST_STRPTR)RP_PREFS_ENVARC);
}

static BOOL
RP_PutLine(BPTR fh, CONST_STRPTR key, CONST_STRPTR val)
{
    if (FPuts(fh, (STRPTR)key) != 0 || FPutC(fh, '=') == -1 ||
        FPuts(fh, (STRPTR)val) != 0 || FPutC(fh, '\n') == -1) {
        return FALSE;
    }
    return TRUE;
}

static BOOL
RP_PutNum(BPTR fh, CONST_STRPTR key, LONG v)
{
    UBYTE buf[16];

    sprintf((char *)buf, "%ld", v);
    return RP_PutLine(fh, key, buf);
}

static BOOL
RP_PrefsWriteFile(struct RPPrefs *p, CONST_STRPTR name)
{
    BPTR fh;
    BOOL ok;
    ULONG i;
    UBYTE buf[64];

    fh = Open((STRPTR)name, MODE_NEWFILE);
    if (fh == 0) {
        return FALSE;
    }
    ok = (BOOL)(FPuts(fh, (STRPTR)"# RePlay preferences\n") == 0);
    ok = ok && RP_PutNum(fh, (CONST_STRPTR)"FIT", (LONG)p->pr_FitMode);
    ok = ok && RP_PutNum(fh, (CONST_STRPTR)"ZOOM", (LONG)p->pr_Zoom);
    ok = ok && RP_PutNum(fh, (CONST_STRPTR)"REPEAT", (LONG)p->pr_Repeat);
    ok = ok && RP_PutNum(fh, (CONST_STRPTR)"SHUFFLE", (LONG)p->pr_Shuffle);
    ok = ok && RP_PutNum(fh, (CONST_STRPTR)"VISUAL", (LONG)p->pr_Visualiser);
    ok = ok && RP_PutNum(fh, (CONST_STRPTR)"ALBUMART", (LONG)p->pr_AlbumArt);
    ok = ok && RP_PutNum(fh, (CONST_STRPTR)"SUBTITLES",
        (LONG)p->pr_Subtitles);
    ok = ok && RP_PutNum(fh, (CONST_STRPTR)"REMEMBER",
        (LONG)p->pr_RememberPos);
    ok = ok && RP_PutNum(fh, (CONST_STRPTR)"MUTE", (LONG)p->pr_Mute);
    ok = ok && RP_PutNum(fh, (CONST_STRPTR)"AHIUNIT", (LONG)p->pr_AHIUnit);
    ok = ok && RP_PutNum(fh, (CONST_STRPTR)"VOLUME", (LONG)p->pr_Volume);
    sprintf((char *)buf, "%ld,%ld,%ld,%ld", p->pr_WinLeft, p->pr_WinTop,
        p->pr_WinWidth, p->pr_WinHeight);
    ok = ok && RP_PutLine(fh, (CONST_STRPTR)"WINDOW", buf);
    ok = ok && RP_PutLine(fh, (CONST_STRPTR)"PLUGINDIR", p->pr_PluginDir);
    ok = ok && RP_PutLine(fh, (CONST_STRPTR)"LASTDRAWER", p->pr_LastDrawer);
    for (i = 0; ok && i < RP_RECENT_MAX; i++) {
        if (p->pr_Recent[i][0] != '\0') {
            ok = RP_PutLine(fh, (CONST_STRPTR)"RECENT", p->pr_Recent[i]);
        }
    }
    if (!Close(fh)) {
        ok = FALSE;
    }
    if (!ok) {
        DeleteFile((STRPTR)name);
    }
    return ok;
}

BOOL
RP_PrefsSave(struct RPPrefs *p, BOOL envarc)
{
    BOOL ok;

    ok = RP_PrefsWriteFile(p, (CONST_STRPTR)RP_PREFS_ENV);
    if (envarc) {
        ok = (BOOL)(RP_PrefsWriteFile(p, (CONST_STRPTR)RP_PREFS_ENVARC) &&
            ok);
    }
    return ok;
}

/* Merge only the session state into ENV: and ENVARC:. */
BOOL
RP_PrefsSaveSession(struct RPApp *app)
{
    struct RPPrefs *tmp;
    struct RPPrefs *cur;
    CONST_STRPTR names[2];
    ULONG k;
    BOOL ok;

    tmp = (struct RPPrefs *)AllocVec(sizeof(struct RPPrefs), MEMF_ANY);
    if (tmp == NULL) {
        return FALSE;
    }
    cur = &app->ra_Prefs;
    names[0] = (CONST_STRPTR)RP_PREFS_ENV;
    names[1] = (CONST_STRPTR)RP_PREFS_ENVARC;
    ok = TRUE;
    for (k = 0; k < 2; k++) {
        RP_PrefsDefaults(tmp);
        RP_PrefsLoadFile(tmp, names[k]);
        CopyMem(cur->pr_Recent, tmp->pr_Recent, sizeof(tmp->pr_Recent));
        CopyMem(cur->pr_LastDrawer, tmp->pr_LastDrawer,
            sizeof(tmp->pr_LastDrawer));
        tmp->pr_Volume = cur->pr_Volume;
        if (tmp->pr_RememberPos) {
            tmp->pr_WinLeft = cur->pr_WinLeft;
            tmp->pr_WinTop = cur->pr_WinTop;
            tmp->pr_WinWidth = cur->pr_WinWidth;
            tmp->pr_WinHeight = cur->pr_WinHeight;
        }
        if (!RP_PrefsWriteFile(tmp, names[k])) {
            ok = FALSE;
        }
    }
    FreeVec(tmp);
    return ok;
}

/* ------------------------------------------------------------------ */
/* Window                                                               */
/* ------------------------------------------------------------------ */
static Object *
RP_PrLabel(ULONG msg)
{
    return NewObject(LABEL_GetClass(), NULL,
        LABEL_Text, (ULONG)RP_STR(msg),
        TAG_DONE);
}

static Object *
RP_PrCheck(ULONG id, ULONG msg, ULONG on)
{
    return NewObject(CHECKBOX_GetClass(), NULL,
        GA_ID, id,
        GA_RelVerify, TRUE,
        GA_Text, (ULONG)RP_STR(msg),
        GA_Selected, (ULONG)(on != 0),
        TAG_DONE);
}

static Object *
RP_PrChooser(ULONG id, STRPTR *labels, ULONG active)
{
    return NewObject(CHOOSER_GetClass(), NULL,
        GA_ID, id,
        GA_RelVerify, TRUE,
        CHOOSER_PopUp, TRUE,
        CHOOSER_LabelArray, (ULONG)labels,
        CHOOSER_Active, active,
        TAG_DONE);
}

static Object *
RP_PrButton(ULONG id, ULONG msg)
{
    return NewObject(BUTTON_GetClass(), NULL,
        GA_ID, id,
        GA_RelVerify, TRUE,
        GA_Text, (ULONG)RP_STR(msg),
        TAG_DONE);
}

BOOL
RP_PrefsOpenWindow(struct RPApp *app)
{
    struct RPPrefs *p;
    Object *g[14];
    Object *dirRow;
    Object *playGroup;
    Object *sysGroup;
    Object *buttons;
    Object *root;
    ULONG i;

    if (app->ra_PrefsWinObj != NULL) {
        if (app->ra_PrefsWin != NULL) {
            WindowToFront(app->ra_PrefsWin);
            ActivateWindow(app->ra_PrefsWin);
        }
        return TRUE;
    }
    if (app->ra_Iconified) {
        return FALSE;
    }
    p = &app->ra_Prefs;
    app->ra_FitLabels[0] = RP_STR(MSG_MI_FIT_LETTERBOX);
    app->ra_FitLabels[1] = RP_STR(MSG_MI_FIT_STRETCH);
    app->ra_FitLabels[2] = RP_STR(MSG_MI_FIT_CENTER);
    app->ra_FitLabels[3] = NULL;
    app->ra_ZoomLabels[0] = RP_STR(MSG_ZOOM_FIT);
    app->ra_ZoomLabels[1] = RP_STR(MSG_ZOOM_1X);
    app->ra_ZoomLabels[2] = RP_STR(MSG_ZOOM_2X);
    app->ra_ZoomLabels[3] = NULL;
    app->ra_PrRepeatLabels[0] = RP_STR(MSG_MI_REPEAT_OFF);
    app->ra_PrRepeatLabels[1] = RP_STR(MSG_MI_REPEAT_ONE);
    app->ra_PrRepeatLabels[2] = RP_STR(MSG_MI_REPEAT_ALL);
    app->ra_PrRepeatLabels[3] = NULL;

    g[0] = RP_PrChooser(GID_PR_FIT, app->ra_FitLabels, p->pr_FitMode);
    g[1] = RP_PrChooser(GID_PR_ZOOM, app->ra_ZoomLabels, p->pr_Zoom);
    g[2] = RP_PrChooser(GID_PR_REPEAT, app->ra_PrRepeatLabels, p->pr_Repeat);
    g[3] = RP_PrCheck(GID_PR_SHUFFLE, MSG_PR_SHUFFLE, p->pr_Shuffle);
    g[4] = RP_PrCheck(GID_PR_VISUAL, MSG_PR_VISUAL, p->pr_Visualiser);
    g[5] = RP_PrCheck(GID_PR_SUBS, MSG_PR_SUBS, p->pr_Subtitles);
    g[6] = NewObject(INTEGER_GetClass(), NULL,
        GA_ID, GID_PR_AHI,
        GA_RelVerify, TRUE,
        INTEGER_Number, p->pr_AHIUnit,
        INTEGER_Minimum, 0,
        INTEGER_Maximum, 3,
        INTEGER_MaxChars, 2,
        INTEGER_Arrows, TRUE,
        TAG_DONE);
    g[7] = NewObject(STRING_GetClass(), NULL,
        GA_ID, GID_PR_PLUGDIR,
        GA_RelVerify, TRUE,
        STRINGA_MaxChars, sizeof(p->pr_PluginDir) - 1,
        STRINGA_TextVal, (ULONG)p->pr_PluginDir,
        TAG_DONE);
    g[8] = RP_PrButton(GID_PR_PLUGDIR_GET, MSG_PR_GETDIR);
    g[9] = RP_PrCheck(GID_PR_REMEMBER, MSG_PR_REMEMBER, p->pr_RememberPos);
    g[10] = RP_PrButton(GID_PR_SAVE, MSG_PR_SAVE);
    g[11] = RP_PrButton(GID_PR_USE, MSG_PR_USE);
    g[12] = RP_PrButton(GID_PR_CANCEL, MSG_PR_CANCEL);
    /* Album art instead of the plain scope; only with the visualiser. */
    g[13] = RP_PrCheck(GID_PR_ALBUMART, MSG_PR_ALBUMART, p->pr_AlbumArt);
    if (g[13] != NULL && !p->pr_Visualiser) {
        RP_SetGad(g[13], NULL, GA_Disabled, TRUE, TAG_DONE);
    }
    for (i = 0; i < 14; i++) {
        if (g[i] == NULL) {
            ULONG k;

            for (k = 0; k < 14; k++) {
                if (g[k] != NULL) {
                    DisposeObject(g[k]);
                }
            }
            return FALSE;
        }
    }

    dirRow = NewObject(LAYOUT_GetClass(), NULL,
        LAYOUT_Orientation, LAYOUT_ORIENT_HORIZ,
        LAYOUT_SpaceOuter, FALSE,
        LAYOUT_InnerSpacing, 0,
        LAYOUT_AddChild, (ULONG)g[7],
        LAYOUT_AddChild, (ULONG)g[8],
        CHILD_WeightedWidth, 0,
        TAG_DONE);
    playGroup = NewObject(LAYOUT_GetClass(), NULL,
        LAYOUT_Orientation, LAYOUT_ORIENT_VERT,
        LAYOUT_BevelStyle, BVS_GROUP,
        LAYOUT_Label, (ULONG)RP_STR(MSG_PR_GROUP_PLAY),
        LAYOUT_SpaceOuter, TRUE,
        LAYOUT_AddChild, (ULONG)g[0],
        CHILD_Label, (ULONG)RP_PrLabel(MSG_PR_FIT),
        LAYOUT_AddChild, (ULONG)g[1],
        CHILD_Label, (ULONG)RP_PrLabel(MSG_PR_ZOOM),
        LAYOUT_AddChild, (ULONG)g[2],
        CHILD_Label, (ULONG)RP_PrLabel(MSG_PR_REPEAT),
        LAYOUT_AddChild, (ULONG)g[3],
        LAYOUT_AddChild, (ULONG)g[4],
        LAYOUT_AddChild, (ULONG)g[13],
        LAYOUT_AddChild, (ULONG)g[5],
        TAG_DONE);
    sysGroup = NewObject(LAYOUT_GetClass(), NULL,
        LAYOUT_Orientation, LAYOUT_ORIENT_VERT,
        LAYOUT_BevelStyle, BVS_GROUP,
        LAYOUT_Label, (ULONG)RP_STR(MSG_PR_GROUP_SYSTEM),
        LAYOUT_SpaceOuter, TRUE,
        LAYOUT_AddChild, (ULONG)g[6],
        CHILD_Label, (ULONG)RP_PrLabel(MSG_PR_AHI),
        dirRow != NULL ? LAYOUT_AddChild : TAG_IGNORE, (ULONG)dirRow,
        CHILD_Label, (ULONG)RP_PrLabel(MSG_PR_PLUGDIR),
        LAYOUT_AddChild, (ULONG)g[9],
        TAG_DONE);
    buttons = NewObject(LAYOUT_GetClass(), NULL,
        LAYOUT_Orientation, LAYOUT_ORIENT_HORIZ,
        LAYOUT_EvenSize, TRUE,
        LAYOUT_AddChild, (ULONG)g[10],
        LAYOUT_AddChild, (ULONG)g[11],
        LAYOUT_AddChild, (ULONG)g[12],
        TAG_DONE);
    if (dirRow == NULL || playGroup == NULL || sysGroup == NULL ||
        buttons == NULL) {
        /* Partially built: dispose what we know is not owned elsewhere. */
        if (playGroup != NULL) {
            DisposeObject(playGroup);
        }
        if (sysGroup != NULL) {
            DisposeObject(sysGroup);
        }
        if (buttons != NULL) {
            DisposeObject(buttons);
        }
        return FALSE;
    }
    root = NewObject(LAYOUT_GetClass(), NULL,
        LAYOUT_Orientation, LAYOUT_ORIENT_VERT,
        LAYOUT_SpaceOuter, TRUE,
        LAYOUT_AddChild, (ULONG)playGroup,
        LAYOUT_AddChild, (ULONG)sysGroup,
        LAYOUT_AddChild, (ULONG)buttons,
        CHILD_WeightedHeight, 0,
        TAG_DONE);
    if (root == NULL) {
        return FALSE;
    }
    app->ra_PrefsWinObj = NewObject(WINDOW_GetClass(), NULL,
        WA_Title, (ULONG)RP_STR(MSG_PR_TITLE),
        WA_PubScreen, (ULONG)app->ra_Screen,
        WA_DragBar, TRUE,
        WA_CloseGadget, TRUE,
        WA_DepthGadget, TRUE,
        WA_SizeGadget, TRUE,
        WA_Activate, TRUE,
        WA_IDCMP, IDCMP_GADGETUP | IDCMP_CLOSEWINDOW | IDCMP_VANILLAKEY,
        WINDOW_RefWindow, (ULONG)app->ra_Win,
        WINDOW_Position, WPOS_CENTERWINDOW,
        WINDOW_LockHeight, TRUE,
        WINDOW_Layout, (ULONG)root,
        TAG_DONE);
    if (app->ra_PrefsWinObj == NULL) {
        DisposeObject(root);
        return FALSE;
    }
    app->ra_PrFit = g[0];
    app->ra_PrZoom = g[1];
    app->ra_PrRepeat = g[2];
    app->ra_PrShuffle = g[3];
    app->ra_PrVisual = g[4];
    app->ra_PrAlbumArt = g[13];
    app->ra_PrSubs = g[5];
    app->ra_PrAHI = g[6];
    app->ra_PrPlugDir = g[7];
    app->ra_PrRemember = g[9];
    app->ra_PrefsWin = (struct Window *)DoMethod(app->ra_PrefsWinObj,
        WM_OPEN, 0UL);
    if (app->ra_PrefsWin == NULL) {
        RP_PrefsCloseWindow(app);
        return FALSE;
    }
    return TRUE;
}

void
RP_PrefsCloseWindow(struct RPApp *app)
{
    if (app->ra_PrefsWinObj != NULL) {
        DisposeObject(app->ra_PrefsWinObj);
        app->ra_PrefsWinObj = NULL;
    }
    app->ra_PrefsWin = NULL;
    app->ra_PrFit = NULL;
    app->ra_PrZoom = NULL;
    app->ra_PrRepeat = NULL;
    app->ra_PrShuffle = NULL;
    app->ra_PrVisual = NULL;
    app->ra_PrAlbumArt = NULL;
    app->ra_PrSubs = NULL;
    app->ra_PrAHI = NULL;
    app->ra_PrPlugDir = NULL;
    app->ra_PrRemember = NULL;
}

ULONG
RP_PrefsSigMask(struct RPApp *app)
{
    ULONG sig;

    sig = 0;
    if (app->ra_PrefsWinObj != NULL) {
        GetAttr(WINDOW_SigMask, app->ra_PrefsWinObj, &sig);
    }
    return sig;
}

static ULONG
RP_GetVal(Object *o, ULONG tag)
{
    ULONG v;

    v = 0;
    if (o != NULL) {
        GetAttr(tag, o, &v);
    }
    return v;
}

/* Copy the window's settings into ra_Prefs and apply them. */
static void
RP_PrefsTake(struct RPApp *app)
{
    struct RPPrefs *p;
    STRPTR s;
    ULONG fit;
    ULONG vis;
    ULONG art;

    p = &app->ra_Prefs;
    fit = RP_GetVal(app->ra_PrFit, CHOOSER_Active);
    p->pr_Zoom = RP_GetVal(app->ra_PrZoom, CHOOSER_Active);
    p->pr_Repeat = RP_GetVal(app->ra_PrRepeat, CHOOSER_Active);
    p->pr_Shuffle = RP_GetVal(app->ra_PrShuffle, GA_Selected) ? 1 : 0;
    vis = RP_GetVal(app->ra_PrVisual, GA_Selected) ? 1 : 0;
    art = RP_GetVal(app->ra_PrAlbumArt, GA_Selected) ? 1 : 0;
    p->pr_Subtitles = RP_GetVal(app->ra_PrSubs, GA_Selected) ? 1 : 0;
    p->pr_AHIUnit = RP_GetVal(app->ra_PrAHI, INTEGER_Number) & 3UL;
    p->pr_RememberPos = RP_GetVal(app->ra_PrRemember, GA_Selected) ? 1 : 0;
    s = (STRPTR)RP_GetVal(app->ra_PrPlugDir, STRINGA_TextVal);
    RP_CopyStr(p->pr_PluginDir, s != NULL ? s : (STRPTR)"",
        sizeof(p->pr_PluginDir));

    if (fit != p->pr_FitMode) {
        RP_DoCommand(app, fit == PLFM_STRETCH ? RP_CMD_FIT_STRETCH :
            (fit == PLFM_CENTER ? RP_CMD_FIT_CENTER : RP_CMD_FIT_LETTERBOX));
    }
    RP_ApplyRepeat(app);
    RP_PLResetShuffle(app);
    if (vis != p->pr_Visualiser) {
        p->pr_AlbumArt = art;
        RP_DoCommand(app, RP_CMD_VISUAL);   /* toggles and reopens */
    } else if (art != p->pr_AlbumArt) {
        p->pr_AlbumArt = art;
        /* The visualiser is chosen when the movie opens. */
        if (p->pr_Visualiser && app->ra_HasMovie && !app->ra_HasVideo) {
            RP_ReopenCurrent(app);
        }
    }
    RP_SyncMenus(app);
    RP_PLSyncControls(app);
}

void
RP_PrefsHandleInput(struct RPApp *app)
{
    Object *wo;
    ULONG result;
    UWORD code;
    BOOL take;
    BOOL save;
    BOOL close;
    UBYTE dir[256];

    wo = app->ra_PrefsWinObj;
    take = FALSE;
    save = FALSE;
    close = FALSE;
    while (wo != NULL && wo == app->ra_PrefsWinObj && !close) {
        code = 0;
        result = DoMethod(wo, WM_HANDLEINPUT, (ULONG)&code);
        if (result == WMHI_LASTMSG) {
            break;
        }
        switch (result & WMHI_CLASSMASK) {
        case WMHI_CLOSEWINDOW:
            close = TRUE;
            break;
        case WMHI_VANILLAKEY:
            if ((result & WMHI_KEYMASK) == 27) {
                close = TRUE;
            }
            break;
        case WMHI_GADGETUP:
            switch (result & WMHI_GADGETMASK) {
            case GID_PR_SAVE:
                take = TRUE;
                save = TRUE;
                close = TRUE;
                break;
            case GID_PR_USE:
                take = TRUE;
                close = TRUE;
                break;
            case GID_PR_CANCEL:
                close = TRUE;
                break;
            case GID_PR_VISUAL:
                /* Album art only means something with a visualiser. */
                RP_SetGad(app->ra_PrAlbumArt, app->ra_PrefsWin,
                    GA_Disabled, (ULONG)(RP_GetVal(app->ra_PrVisual,
                    GA_Selected) == 0), TAG_DONE);
                break;
            case GID_PR_PLUGDIR_GET:
                {
                    STRPTR cur;

                    cur = (STRPTR)RP_GetVal(app->ra_PrPlugDir,
                        STRINGA_TextVal);
                    RP_CopyStr(dir, cur != NULL ? cur : (STRPTR)"",
                        sizeof(dir));
                    if (RP_FileRequest(app, app->ra_PrefsWin,
                            RP_STR(MSG_ASL_PLUGDIR), NULL, FALSE, FALSE,
                            TRUE, dir, sizeof(dir), NULL) > 0 &&
                        app->ra_PrPlugDir != NULL) {
                        RP_SetGad(app->ra_PrPlugDir, app->ra_PrefsWin,
                            STRINGA_TextVal, (ULONG)dir, TAG_DONE);
                    }
                }
                break;
            default:
                break;
            }
            break;
        default:
            break;
        }
    }
    if (take) {
        RP_PrefsTake(app);
        if (!RP_PrefsSave(&app->ra_Prefs, save)) {
            RP_ErrorReq(app, RP_STR(MSG_ERR_PREFSWRITE));
        }
    }
    if (close) {
        RP_PrefsCloseWindow(app);
    }
}
