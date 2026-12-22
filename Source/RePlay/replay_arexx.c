/*
 * SPDX-License-Identifier: BSD-2-Clause
 * SPDX-FileCopyrightText: Copyright 2026 amigazen project
 *
 * Copyright (c) 2026, amigazen project
 * All rights reserved.
 */

/*
 * replay_arexx.c - RePlay's ARexx port (arexx.class).
 *
 * The first RePlay owns the port REPLAY; further copies get REPLAY.1,
 * REPLAY.2, ... (arexx.class slot numbers). Commands run in RePlay's
 * own task from AM_HANDLEEVENT, so they may open media directly.
 *
 *   OPEN FILE/A          replace the playlist with FILE (file, drawer,
 *                        playlist or URL) and play it
 *   ADD FILE/A           append to the playlist (plays if idle)
 *   PLAY / PAUSE / STOP / NEXT / PREV / CLEAR / QUIT
 *   SEEK TIME/A/N,RELATIVE/S   seconds; RELATIVE adds to the position
 *   VOLUME LEVEL/N       0..100; RESULT is the volume after the call
 *   MUTE ON/S,OFF/S      neither = toggle; RESULT is 1 when muted
 *   GETPOS / GETDURATION seconds in RESULT
 *   GETSTATE             PLAYING PAUSED STOPPED FINISHED OPENED ERROR NONE
 *   GETTITLE             title of the current item
 *   SHOW                 uniconify and bring the window to the front
 *
 * RC is 0 on success, 5 when there is nothing to act on, 10 on
 * failure.
 */

#include <stdio.h>
#include <string.h>

#include "replay.h"

#include <rexx/storage.h>

#include <clib/alib_protos.h>
#include <proto/exec.h>
#include <proto/dos.h>
#include <proto/intuition.h>
#include <proto/arexx.h>
#include <proto/fastforward.h>

enum {
    RX_OPEN,
    RX_ADD,
    RX_PLAY,
    RX_PAUSE,
    RX_STOP,
    RX_SEEK,
    RX_VOLUME,
    RX_MUTE,
    RX_NEXT,
    RX_PREV,
    RX_CLEAR,
    RX_GETPOS,
    RX_GETDURATION,
    RX_GETSTATE,
    RX_GETTITLE,
    RX_SHOW,
    RX_QUIT
};

#define RX_OK    0
#define RX_WARN  5
#define RX_FAIL  10

static VOID __ASM__ __SAVE_DS__ RP_RexxCmd(
    __REG__(a0, struct ARexxCmd *cmd), __REG__(a1, struct RexxMsg *rm));

static struct ARexxCmd RPRexxCmds[] = {
    { (STRPTR)"OPEN",        RX_OPEN,        NULL, (STRPTR)"FILE/A",              0, NULL, 0, 0, NULL },
    { (STRPTR)"ADD",         RX_ADD,         NULL, (STRPTR)"FILE/A",              0, NULL, 0, 0, NULL },
    { (STRPTR)"PLAY",        RX_PLAY,        NULL, NULL,                          0, NULL, 0, 0, NULL },
    { (STRPTR)"PAUSE",       RX_PAUSE,       NULL, NULL,                          0, NULL, 0, 0, NULL },
    { (STRPTR)"STOP",        RX_STOP,        NULL, NULL,                          0, NULL, 0, 0, NULL },
    { (STRPTR)"SEEK",        RX_SEEK,        NULL, (STRPTR)"TIME/A/N,RELATIVE/S", 0, NULL, 0, 0, NULL },
    { (STRPTR)"VOLUME",      RX_VOLUME,      NULL, (STRPTR)"LEVEL/N",             0, NULL, 0, 0, NULL },
    { (STRPTR)"MUTE",        RX_MUTE,        NULL, (STRPTR)"ON/S,OFF/S",          0, NULL, 0, 0, NULL },
    { (STRPTR)"NEXT",        RX_NEXT,        NULL, NULL,                          0, NULL, 0, 0, NULL },
    { (STRPTR)"PREV",        RX_PREV,        NULL, NULL,                          0, NULL, 0, 0, NULL },
    { (STRPTR)"CLEAR",       RX_CLEAR,       NULL, NULL,                          0, NULL, 0, 0, NULL },
    { (STRPTR)"GETPOS",      RX_GETPOS,      NULL, NULL,                          0, NULL, 0, 0, NULL },
    { (STRPTR)"GETDURATION", RX_GETDURATION, NULL, NULL,                          0, NULL, 0, 0, NULL },
    { (STRPTR)"GETSTATE",    RX_GETSTATE,    NULL, NULL,                          0, NULL, 0, 0, NULL },
    { (STRPTR)"GETTITLE",    RX_GETTITLE,    NULL, NULL,                          0, NULL, 0, 0, NULL },
    { (STRPTR)"SHOW",        RX_SHOW,        NULL, NULL,                          0, NULL, 0, 0, NULL },
    { (STRPTR)"QUIT",        RX_QUIT,        NULL, NULL,                          0, NULL, 0, 0, NULL },
    { NULL,                  0,              NULL, NULL,                          0, NULL, 0, 0, NULL }
};

static void
RP_RexxNum(struct RPApp *app, struct ARexxCmd *cmd, LONG v)
{
    sprintf((char *)app->ra_RexxResult, "%ld", v);
    cmd->ac_Result = app->ra_RexxResult;
}

static void
RP_RexxStr(struct RPApp *app, struct ARexxCmd *cmd, CONST_STRPTR s)
{
    RP_CopyStr(app->ra_RexxResult, s, sizeof(app->ra_RexxResult));
    cmd->ac_Result = app->ra_RexxResult;
}

static VOID __ASM__ __SAVE_DS__
RP_RexxCmd(__REG__(a0, struct ARexxCmd *cmd), __REG__(a1, struct RexxMsg *rm))
{
    struct RPApp *app;
    ULONG *args;
    ULONG state;
    LONG v;

    (void)rm;
    app = RPA;
    cmd->ac_RC = RX_OK;
    cmd->ac_RC2 = 0;
    cmd->ac_Result = NULL;
    if (app == NULL) {
        cmd->ac_RC = RX_FAIL;
        return;
    }
    args = cmd->ac_ArgList;
    state = RP_GetState(app);

    switch (cmd->ac_ID) {
    case RX_OPEN:
    case RX_ADD:
        if (args == NULL || args[0] == 0) {
            cmd->ac_RC = RX_FAIL;
            break;
        }
        {
            LONG first;
            LONG added;

            if (cmd->ac_ID == RX_OPEN) {
                RP_PLClear(app);
            }
            first = app->ra_Count;
            added = RP_PLAddPath(app, (STRPTR)args[0]);
            if (added <= 0) {
                cmd->ac_RC = RX_FAIL;
                break;
            }
            if (cmd->ac_ID == RX_OPEN || !app->ra_HasMovie) {
                if (RP_PLPlayIndex(app, first, FALSE) != 0) {
                    cmd->ac_RC = RX_FAIL;
                }
            }
        }
        break;
    case RX_PLAY:
        if (state != FFMS_PLAYING) {
            RP_DoCommand(app, RP_CMD_PLAYPAUSE);
        }
        if (RP_GetState(app) == RP_STATE_NONE) {
            cmd->ac_RC = RX_WARN;
        }
        break;
    case RX_PAUSE:
        if (state == FFMS_PLAYING || state == FFMS_PREROLL) {
            RP_DoCommand(app, RP_CMD_PLAYPAUSE);
        } else {
            cmd->ac_RC = RX_WARN;
        }
        break;
    case RX_STOP:
        if (state == RP_STATE_NONE) {
            cmd->ac_RC = RX_WARN;
        } else {
            RP_DoCommand(app, RP_CMD_STOP);
        }
        break;
    case RX_SEEK:
        if (state == RP_STATE_NONE || args == NULL || args[0] == 0) {
            cmd->ac_RC = RX_WARN;
            break;
        }
        v = *(LONG *)args[0];
        if (args[1]) {
            RP_SeekRelative(app, v);
        } else {
            RP_SeekTo(app, v > 0 ? (ULONG)v * 1000UL : 0);
        }
        break;
    case RX_VOLUME:
        if (args != NULL && args[0] != 0) {
            v = *(LONG *)args[0];
            if (v < 0) {
                v = 0;
            }
            if (v > 100) {
                v = 100;
            }
            RP_SetVolume(app, ((ULONG)v * RP_VOL_MAX + 50UL) / 100UL);
        }
        RP_RexxNum(app, cmd,
            (LONG)((RP_GetVolume(app) * 100UL + 0x8000UL) >> 16));
        break;
    case RX_MUTE:
        if (args != NULL && args[0]) {
            RP_SetMute(app, TRUE);
        } else if (args != NULL && args[1]) {
            RP_SetMute(app, FALSE);
        } else {
            RP_SetMute(app, (BOOL)!RP_GetMute(app));
        }
        RP_RexxNum(app, cmd, RP_GetMute(app) ? 1 : 0);
        break;
    case RX_NEXT:
        if (!RP_PLNext(app, TRUE)) {
            cmd->ac_RC = RX_WARN;
        }
        break;
    case RX_PREV:
        RP_DoCommand(app, RP_CMD_PREV);
        break;
    case RX_CLEAR:
        RP_PLClear(app);
        break;
    case RX_GETPOS:
        RP_RexxNum(app, cmd, (LONG)(RP_GetPosition(app) / 1000UL));
        break;
    case RX_GETDURATION:
        RP_RexxNum(app, cmd, (LONG)(RP_GetDuration(app) / 1000UL));
        break;
    case RX_GETSTATE:
        switch (state) {
        case FFMS_PLAYING:
        case FFMS_PREROLL:
            RP_RexxStr(app, cmd, RP_STR(MSG_RX_PLAYING));
            break;
        case FFMS_PAUSED:
            RP_RexxStr(app, cmd, RP_STR(MSG_RX_PAUSED));
            break;
        case FFMS_FINISHED:
            RP_RexxStr(app, cmd, RP_STR(MSG_RX_FINISHED));
            break;
        case FFMS_OPENED:
            RP_RexxStr(app, cmd, RP_STR(MSG_RX_OPENED));
            break;
        case FFMS_ERROR:
            RP_RexxStr(app, cmd, RP_STR(MSG_RX_ERROR));
            break;
        case RP_STATE_NONE:
            RP_RexxStr(app, cmd, RP_STR(MSG_RX_NONE));
            break;
        default:
            RP_RexxStr(app, cmd, RP_STR(MSG_RX_STOPPED));
            break;
        }
        break;
    case RX_GETTITLE:
        if (!app->ra_HasMovie) {
            cmd->ac_RC = RX_WARN;
        }
        RP_RexxStr(app, cmd, app->ra_HasMovie ? app->ra_CurTitle :
            (UBYTE *)"");
        break;
    case RX_SHOW:
        if (app->ra_Iconified) {
            RP_Uniconify(app);
        }
        if (app->ra_Win != NULL) {
            WindowToFront(app->ra_Win);
            ActivateWindow(app->ra_Win);
        }
        break;
    case RX_QUIT:
        app->ra_Quit = 1;
        break;
    default:
        cmd->ac_RC = RX_FAIL;
        break;
    }
}

BOOL
RP_RexxInit(struct RPApp *app)
{
    struct MsgPort *port;
    STRPTR name;
    ULONG i;

    app->ra_RexxPortName[0] = '\0';
    if (ARexxBase == NULL) {
        return FALSE;
    }
    for (i = 0; RPRexxCmds[i].ac_Name != NULL; i++) {
        RPRexxCmds[i].ac_Func = (VOID (*)())RP_RexxCmd;
    }
    Forbid();
    port = FindPort((STRPTR)"REPLAY");
    Permit();
    app->ra_RexxObj = NULL;
    if (port == NULL) {
        app->ra_RexxObj = NewObject(AREXX_GetClass(), NULL,
            AREXX_HostName, (ULONG)"REPLAY",
            AREXX_NoSlot, TRUE,
            AREXX_Commands, (ULONG)RPRexxCmds,
            TAG_DONE);
    }
    if (app->ra_RexxObj == NULL) {
        /* REPLAY.1, REPLAY.2, ... */
        app->ra_RexxObj = NewObject(AREXX_GetClass(), NULL,
            AREXX_HostName, (ULONG)"REPLAY",
            AREXX_NoSlot, FALSE,
            AREXX_Commands, (ULONG)RPRexxCmds,
            TAG_DONE);
    }
    if (app->ra_RexxObj == NULL) {
        return FALSE;
    }
    name = NULL;
    GetAttr(AREXX_HostName, app->ra_RexxObj, (ULONG *)&name);
    RP_CopyStr(app->ra_RexxPortName, name != NULL ? name : (STRPTR)"REPLAY",
        sizeof(app->ra_RexxPortName));
    return TRUE;
}

void
RP_RexxExit(struct RPApp *app)
{
    if (app->ra_RexxObj != NULL) {
        DisposeObject(app->ra_RexxObj);
        app->ra_RexxObj = NULL;
    }
}

ULONG
RP_RexxSigMask(struct RPApp *app)
{
    ULONG sig;

    sig = 0;
    if (app->ra_RexxObj != NULL) {
        GetAttr(AREXX_SigMask, app->ra_RexxObj, &sig);
    }
    return sig;
}

void
RP_RexxHandle(struct RPApp *app)
{
    if (app->ra_RexxObj != NULL) {
        DoMethod(app->ra_RexxObj, AM_HANDLEEVENT);
    }
}
