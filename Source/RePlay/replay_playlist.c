/*
 * SPDX-License-Identifier: BSD-2-Clause
 * SPDX-FileCopyrightText: Copyright 2026 amigazen project
 *
 * Copyright (c) 2026, amigazen project
 * All rights reserved.
 */

/*
 * replay_playlist.c - the RePlay playlist: model, window, M3U / PLS.
 *
 * The playlist is a MinList of RPEntry. ra_Current indexes the item
 * being played (-1 = none). Choosing the next item is separate from
 * playing it so a run of unplayable files is skipped in a loop, never
 * by recursion, and stops after one pass (ra_FailStreak).
 *
 * Shuffle marks entries as played and picks randomly among the rest;
 * with Repeat All the marks reset once every entry has played.
 *
 * The window (window.class + layout.gadget + listbrowser.gadget) is
 * created on demand and disposed when closed; listbrowser nodes are
 * rebuilt from the model whenever it changes while the window is open.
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
#include <proto/listbrowser.h>
#include <proto/label.h>
#include <proto/fastforward.h>

#define RP_PL_LINE  1024

/* >0 while a drawer or playlist file is being added: refresh once. */
static ULONG RPPLBatch = 0;

static void RP_PLRebuildLabels(struct RPApp *app);
static LONG RP_PLPick(struct RPApp *app, BOOL forward, BOOL user);
static LONG RP_PLSelected(struct RPApp *app);
static void RP_PLMove(struct RPApp *app, LONG index, LONG delta);
static BOOL RP_HasSuffix(CONST_STRPTR s, CONST_STRPTR suffix);
static ULONG RP_Rand(struct RPApp *app);

/* ------------------------------------------------------------------ */
/* Model                                                                */
/* ------------------------------------------------------------------ */
void
RP_PLInit(struct RPApp *app)
{
    NewList((struct List *)&app->ra_Playlist);
    NewList(&app->ra_PLLabels);
    app->ra_Count = 0;
    app->ra_Current = -1;
}

static void
RP_PLFreeEntry(struct RPEntry *e)
{
    if (e != NULL) {
        if (e->pe_Path != NULL) {
            FreeVec(e->pe_Path);
        }
        FreeVec(e);
    }
}

void
RP_PLFree(struct RPApp *app)
{
    struct RPEntry *e;

    RP_PLCloseWindow(app);
    while ((e = (struct RPEntry *)RemHead(
            (struct List *)&app->ra_Playlist)) != NULL) {
        RP_PLFreeEntry(e);
    }
    app->ra_Count = 0;
    app->ra_Current = -1;
    if (ListBrowserBase != NULL) {
        FreeListBrowserList(&app->ra_PLLabels);
    }
    NewList(&app->ra_PLLabels);
}

static void
RP_FormatDur(STRPTR dst, ULONG ms)
{
    if (ms == 0) {
        dst[0] = '\0';
    } else {
        RP_FormatClock(dst, ms / 1000UL);
    }
}

struct RPEntry *
RP_PLGet(struct RPApp *app, LONG index)
{
    struct RPEntry *e;
    LONG i;

    if (index < 0 || index >= app->ra_Count) {
        return NULL;
    }
    i = 0;
    for (e = (struct RPEntry *)app->ra_Playlist.mlh_Head;
         e->pe_Node.mln_Succ != NULL;
         e = (struct RPEntry *)e->pe_Node.mln_Succ) {
        if (i == index) {
            return e;
        }
        i++;
    }
    return NULL;
}

struct RPEntry *
RP_PLAdd(struct RPApp *app, CONST_STRPTR path, CONST_STRPTR title,
    ULONG durMs)
{
    struct RPEntry *e;

    if (path == NULL || path[0] == '\0') {
        return NULL;
    }
    if (app->ra_ClearOnAdd) {
        app->ra_ClearOnAdd = 0;
        RP_PLClear(app);
    }
    e = (struct RPEntry *)AllocVec(sizeof(struct RPEntry), MEMF_CLEAR);
    if (e == NULL) {
        return NULL;
    }
    e->pe_Path = RP_StrDup(path);
    if (e->pe_Path == NULL) {
        FreeVec(e);
        return NULL;
    }
    if (title != NULL) {
        RP_CopyStr(e->pe_Title, title, sizeof(e->pe_Title));
    }
    e->pe_Duration = durMs;
    RP_FormatDur(e->pe_DurText, durMs);
    e->pe_IsURL = (UBYTE)(RP_IsURL(path) ? 1 : 0);
    AddTail((struct List *)&app->ra_Playlist, (struct Node *)e);
    app->ra_Count++;
    RP_PLRefresh(app);
    return e;
}

static BOOL
RP_HasSuffix(CONST_STRPTR s, CONST_STRPTR suffix)
{
    ULONG ls;
    ULONG lx;

    ls = RP_StrLen(s);
    lx = RP_StrLen(suffix);
    if (lx > ls) {
        return FALSE;
    }
    return (BOOL)(Stricmp((STRPTR)(s + ls - lx), (STRPTR)suffix) == 0);
}

static BOOL
RP_IsPlaylistName(CONST_STRPTR s)
{
    return (BOOL)(RP_HasSuffix(s, (CONST_STRPTR)".m3u") ||
        RP_HasSuffix(s, (CONST_STRPTR)".m3u8") ||
        RP_HasSuffix(s, (CONST_STRPTR)".pls"));
}

/*
 * Add a file, a URL, a playlist file (appended) or the files of a
 * drawer (one level, sorted, icons skipped). Returns entries added.
 */
static LONG RP_PLAddPathInner(struct RPApp *app, CONST_STRPTR path);

LONG
RP_PLAddPath(struct RPApp *app, CONST_STRPTR path)
{
    LONG n;

    RPPLBatch++;
    n = RP_PLAddPathInner(app, path);
    RPPLBatch--;
    RP_PLRefresh(app);
    return n;
}

static LONG
RP_PLAddPathInner(struct RPApp *app, CONST_STRPTR path)
{
    struct FileInfoBlock *fib;
    BPTR lock;
    LONG before;
    UBYTE full[RP_PATH_LEN];

    if (path == NULL || path[0] == '\0') {
        return 0;
    }
    before = app->ra_Count;
    if (RP_IsURL(path)) {
        RP_PLAdd(app, path, NULL, 0);
        return app->ra_Count - before;
    }
    lock = Lock((STRPTR)path, SHARED_LOCK);
    if (lock == 0) {
        return 0;
    }
    if (!NameFromLock(lock, (STRPTR)full, sizeof(full))) {
        RP_CopyStr(full, path, sizeof(full));
    }
    fib = (struct FileInfoBlock *)AllocDosObject(DOS_FIB, NULL);
    if (fib == NULL || !Examine(lock, fib)) {
        if (fib != NULL) {
            FreeDosObject(DOS_FIB, fib);
        }
        UnLock(lock);
        return 0;
    }
    if (fib->fib_DirEntryType < 0) {
        /* a file */
        UnLock(lock);
        FreeDosObject(DOS_FIB, fib);
        if (RP_IsPlaylistName(full)) {
            RP_PLLoad(app, full);
        } else {
            RP_PLAdd(app, full, NULL, 0);
        }
        return app->ra_Count - before;
    }

    /* A drawer: gather names, sort, add. */
    {
        STRPTR *names;
        ULONG cap;
        ULONG n;
        ULONG i;
        ULONG j;
        UBYTE one[RP_PATH_LEN];

        cap = 64;
        n = 0;
        names = (STRPTR *)AllocVec(cap * sizeof(STRPTR), MEMF_CLEAR);
        while (names != NULL && ExNext(lock, fib)) {
            if (fib->fib_DirEntryType >= 0 ||
                RP_HasSuffix((STRPTR)fib->fib_FileName, (STRPTR)".info")) {
                continue;
            }
            if (n == cap) {
                STRPTR *bigger;

                bigger = (STRPTR *)AllocVec(cap * 2 * sizeof(STRPTR),
                    MEMF_CLEAR);
                if (bigger == NULL) {
                    break;
                }
                CopyMem(names, bigger, cap * sizeof(STRPTR));
                FreeVec(names);
                names = bigger;
                cap *= 2;
            }
            names[n] = RP_StrDup((STRPTR)fib->fib_FileName);
            if (names[n] != NULL) {
                n++;
            }
        }
        UnLock(lock);
        FreeDosObject(DOS_FIB, fib);
        if (names == NULL) {
            return 0;
        }
        /* insertion sort, case-insensitive */
        for (i = 1; i < n; i++) {
            STRPTR k;

            k = names[i];
            j = i;
            while (j > 0 && Stricmp(names[j - 1], k) > 0) {
                names[j] = names[j - 1];
                j--;
            }
            names[j] = k;
        }
        for (i = 0; i < n; i++) {
            RP_CopyStr(one, full, sizeof(one));
            if (AddPart((STRPTR)one, names[i], sizeof(one)) &&
                !RP_IsPlaylistName(one)) {
                RP_PLAdd(app, one, NULL, 0);
            }
            FreeVec(names[i]);
        }
        FreeVec(names);
    }
    return app->ra_Count - before;
}

LONG
RP_PLAddCallback(struct RPApp *app, CONST_STRPTR path)
{
    return RP_PLAddPath(app, path);
}

void
RP_PLRemove(struct RPApp *app, LONG index)
{
    struct RPEntry *e;

    e = RP_PLGet(app, index);
    if (e == NULL) {
        return;
    }
    Remove((struct Node *)e);
    RP_PLFreeEntry(e);
    app->ra_Count--;
    if (index == app->ra_Current) {
        app->ra_Current = -1;           /* the movie keeps playing */
    } else if (index < app->ra_Current) {
        app->ra_Current--;
    }
    RP_PLRefresh(app);
}

void
RP_PLRemoveSelected(struct RPApp *app)
{
    LONG sel;

    sel = RP_PLSelected(app);
    if (sel >= 0) {
        RP_PLRemove(app, sel);
    }
}

void
RP_PLClear(struct RPApp *app)
{
    struct RPEntry *e;

    if (app->ra_PLList != NULL && app->ra_PLWin != NULL) {
        SetGadgetAttrs((struct Gadget *)app->ra_PLList, app->ra_PLWin, NULL,
            LISTBROWSER_Labels, ~0UL, TAG_DONE);
    }
    while ((e = (struct RPEntry *)RemHead(
            (struct List *)&app->ra_Playlist)) != NULL) {
        RP_PLFreeEntry(e);
    }
    app->ra_Count = 0;
    app->ra_Current = -1;
    app->ra_FailStreak = 0;
    RP_PLRefresh(app);
}

/* ------------------------------------------------------------------ */
/* Choosing and playing                                                 */
/* ------------------------------------------------------------------ */
static ULONG
RP_Rand(struct RPApp *app)
{
    /* xorshift32 */
    ULONG x;

    x = app->ra_Random;
    if (x == 0) {
        x = 0x2545F491UL;
    }
    x ^= x << 13;
    x ^= x >> 17;
    x ^= x << 5;
    app->ra_Random = x;
    return x;
}

LONG
RP_PLRandomIndex(struct RPApp *app)
{
    if (app->ra_Count <= 0) {
        return -1;
    }
    return (LONG)(RP_Rand(app) % (ULONG)app->ra_Count);
}

void
RP_PLResetShuffle(struct RPApp *app)
{
    struct RPEntry *e;
    LONG i;

    i = 0;
    for (e = (struct RPEntry *)app->ra_Playlist.mlh_Head;
         e->pe_Node.mln_Succ != NULL;
         e = (struct RPEntry *)e->pe_Node.mln_Succ) {
        e->pe_Played = (UBYTE)(i == app->ra_Current);
        i++;
    }
}

void
RP_PLMarkCurrentFailed(struct RPApp *app)
{
    struct RPEntry *e;

    e = RP_PLGet(app, app->ra_Current);
    if (e != NULL) {
        e->pe_Failed = 1;
        RP_PLRefresh(app);
    }
}

/* Next / previous index, or -1 at the end (repeat all wraps). */
static LONG
RP_PLPick(struct RPApp *app, BOOL forward, BOOL user)
{
    struct RPEntry *e;
    LONG left;
    LONG k;
    LONG i;
    BOOL wrap;

    if (app->ra_Count <= 0) {
        return -1;
    }
    wrap = (BOOL)(app->ra_Prefs.pr_Repeat == RP_REPEAT_ALL);
    if (app->ra_Prefs.pr_Shuffle && forward) {
        left = 0;
        for (e = (struct RPEntry *)app->ra_Playlist.mlh_Head;
             e->pe_Node.mln_Succ != NULL;
             e = (struct RPEntry *)e->pe_Node.mln_Succ) {
            if (!e->pe_Played) {
                left++;
            }
        }
        if (left == 0) {
            if (!wrap && !user) {
                return -1;
            }
            RP_PLResetShuffle(app);
            left = app->ra_Count - (app->ra_Current >= 0 ? 1 : 0);
            if (left <= 0) {
                return app->ra_Current >= 0 ? app->ra_Current : 0;
            }
        }
        k = (LONG)(RP_Rand(app) % (ULONG)left);
        i = 0;
        for (e = (struct RPEntry *)app->ra_Playlist.mlh_Head;
             e->pe_Node.mln_Succ != NULL;
             e = (struct RPEntry *)e->pe_Node.mln_Succ) {
            if (!e->pe_Played) {
                if (k == 0) {
                    return i;
                }
                k--;
            }
            i++;
        }
        return -1;
    }
    if (forward) {
        i = app->ra_Current + 1;
        if (i >= app->ra_Count) {
            return wrap ? 0 : -1;
        }
        return i;
    }
    i = app->ra_Current - 1;
    if (i < 0) {
        return wrap ? app->ra_Count - 1 : (app->ra_Current < 0 ? 0 : -1);
    }
    return i;
}

/*
 * Play entry index. On failure the next entries are tried, once round
 * the list at most. A single item the user asked for reports the error
 * in a requester; otherwise the reason stays on the status line.
 */
LONG
RP_PLPlayIndex(struct RPApp *app, LONG index, BOOL user)
{
    struct RPEntry *e;
    LONG rc;
    LONG tries;

    rc = FFERR_NOTFOUND;
    tries = 0;
    while (index >= 0 && tries < app->ra_Count && !app->ra_Quit) {
        e = RP_PLGet(app, index);
        if (e == NULL) {
            break;
        }
        app->ra_Current = index;
        e->pe_Played = 1;
        RP_PLRefresh(app);
        rc = RP_OpenMedia(app, e->pe_Path, (BOOL)e->pe_IsURL, 0, TRUE);
        if (rc == 0) {
            e->pe_Failed = 0;
            if (user) {
                app->ra_FailStreak = 0;
            }
            RP_PLRefresh(app);
            return 0;
        }
        e->pe_Failed = 1;
        tries++;
        if (user && app->ra_Count == 1) {
            UBYTE body[RP_PATH_LEN + RP_STATUS_LEN + 32];

            sprintf((char *)body, (char *)RP_STR(MSG_ERR_OPEN_FMT),
                (char *)e->pe_Path, (char *)app->ra_ErrText);
            RP_ErrorReq(app, body);
            break;
        }
        index = RP_PLPick(app, TRUE, FALSE);
    }
    RP_PLRefresh(app);
    return rc;
}

BOOL
RP_PLNext(struct RPApp *app, BOOL userAction)
{
    LONG i;

    i = RP_PLPick(app, TRUE, userAction);
    if (i < 0) {
        if (!userAction) {
            RP_SetStatus(app, RP_STR(MSG_ST_END_OF_LIST));
        }
        return FALSE;
    }
    return (BOOL)(RP_PLPlayIndex(app, i, userAction) == 0);
}

BOOL
RP_PLPrev(struct RPApp *app)
{
    LONG i;

    i = RP_PLPick(app, FALSE, TRUE);
    if (i < 0) {
        return FALSE;
    }
    return (BOOL)(RP_PLPlayIndex(app, i, TRUE) == 0);
}

/* The current item reached its end (or failed while playing). */
void
RP_PLItemEnded(struct RPApp *app)
{
    if (app->ra_Prefs.pr_Repeat == RP_REPEAT_ONE && app->ra_HasMovie &&
        RP_GetState(app) == FFMS_FINISHED) {
        /* PLAYER_Loop normally restarts it; this covers the rest. */
        RP_SeekTo(app, 0);
        DoMethod(app->ra_Player, PLAYERM_Play);
        return;
    }
    if (app->ra_Count <= 0) {
        return;
    }
    RP_PLNext(app, FALSE);
}

void
RP_PLSetCurrentInfo(struct RPApp *app, CONST_STRPTR title, ULONG durMs)
{
    struct RPEntry *e;

    e = RP_PLGet(app, app->ra_Current);
    if (e == NULL || !app->ra_HasMovie ||
        Stricmp(e->pe_Path, (STRPTR)app->ra_CurPath) != 0) {
        return;
    }
    if (e->pe_Title[0] == '\0' && title != NULL &&
        Stricmp((STRPTR)title, FilePart(e->pe_Path)) != 0) {
        RP_CopyStr(e->pe_Title, title, sizeof(e->pe_Title));
    }
    if (durMs != 0) {
        e->pe_Duration = durMs;
        RP_FormatDur(e->pe_DurText, durMs);
    }
    RP_PLRefresh(app);
}

/* ------------------------------------------------------------------ */
/* M3U / PLS                                                            */
/* ------------------------------------------------------------------ */
static void
RP_Trim(STRPTR s)
{
    ULONG n;
    ULONG i;

    n = RP_StrLen(s);
    while (n > 0 && (s[n - 1] == '\n' || s[n - 1] == '\r' ||
                     s[n - 1] == ' ' || s[n - 1] == '\t')) {
        s[--n] = '\0';
    }
    i = 0;
    while (s[i] == ' ' || s[i] == '\t') {
        i++;
    }
    if (i > 0) {
        memmove(s, s + i, n - i + 1);
    }
}

/* Relative entries are relative to the playlist's drawer. */
static void
RP_ResolveEntry(CONST_STRPTR listFile, CONST_STRPTR entry, STRPTR out,
    ULONG size)
{
    ULONG i;
    BOOL abs;

    abs = FALSE;
    if (RP_IsURL(entry)) {
        abs = TRUE;
    } else {
        for (i = 0; entry[i] != '\0'; i++) {
            if (entry[i] == ':') {
                abs = TRUE;
                break;
            }
        }
    }
    if (abs) {
        RP_CopyStr(out, entry, size);
        return;
    }
    RP_CopyStr(out, listFile, size);
    *PathPart(out) = '\0';
    if (!AddPart(out, (STRPTR)entry, size)) {
        RP_CopyStr(out, entry, size);
    }
}

LONG
RP_PLLoad(struct RPApp *app, CONST_STRPTR file)
{
    BPTR fh;
    STRPTR line;
    UBYTE title[RP_TITLE_LEN];
    UBYTE path[RP_PATH_LEN];
    ULONG dur;
    LONG before;
    LONG plsIndex;
    BOOL pls;
    struct RPEntry *last;

    line = (STRPTR)AllocVec(RP_PL_LINE, MEMF_ANY);
    if (line == NULL) {
        return -1;
    }
    fh = Open((STRPTR)file, MODE_OLDFILE);
    if (fh == 0) {
        FreeVec(line);
        return -1;
    }
    before = app->ra_Count;
    RPPLBatch++;
    title[0] = '\0';
    dur = 0;
    pls = FALSE;
    plsIndex = -1;
    last = NULL;
    while (FGets(fh, line, RP_PL_LINE - 1) != NULL) {
        RP_Trim(line);
        if (line[0] == '\0') {
            continue;
        }
        if (Stricmp(line, (STRPTR)"[playlist]") == 0) {
            pls = TRUE;
            continue;
        }
        if (pls) {
            /* FileN= / TitleN= / LengthN= */
            STRPTR eq;
            LONG idx;

            eq = line;
            while (*eq != '\0' && *eq != '=') {
                eq++;
            }
            if (*eq != '=') {
                continue;
            }
            *eq++ = '\0';
            if (Strnicmp(line, (STRPTR)"File", 4) == 0) {
                idx = RP_StrToLong(line + 4, -1);
                RP_ResolveEntry(file, eq, path, sizeof(path));
                last = RP_PLAdd(app, path, NULL, 0);
                plsIndex = idx;
            } else if (Strnicmp(line, (STRPTR)"Title", 5) == 0 &&
                       last != NULL &&
                       RP_StrToLong(line + 5, -2) == plsIndex) {
                RP_CopyStr(last->pe_Title, eq, sizeof(last->pe_Title));
            } else if (Strnicmp(line, (STRPTR)"Length", 6) == 0 &&
                       last != NULL &&
                       RP_StrToLong(line + 6, -2) == plsIndex) {
                LONG secs;

                secs = RP_StrToLong(eq, -1);
                if (secs > 0) {
                    last->pe_Duration = (ULONG)secs * 1000UL;
                    RP_FormatDur(last->pe_DurText, last->pe_Duration);
                }
            }
            continue;
        }
        if (line[0] == '#') {
            if (Strnicmp(line, (STRPTR)"#EXTINF:", 8) == 0) {
                STRPTR comma;
                LONG secs;

                comma = line + 8;
                while (*comma != '\0' && *comma != ',') {
                    comma++;
                }
                if (*comma == ',') {
                    *comma++ = '\0';
                    RP_CopyStr(title, comma, sizeof(title));
                }
                secs = RP_StrToLong(line + 8, -1);
                dur = secs > 0 ? (ULONG)secs * 1000UL : 0;
            }
            continue;
        }
        RP_ResolveEntry(file, line, path, sizeof(path));
        RP_PLAdd(app, path, title[0] != '\0' ? title : NULL, dur);
        title[0] = '\0';
        dur = 0;
    }
    Close(fh);
    FreeVec(line);
    RPPLBatch--;
    RP_PLRefresh(app);
    return app->ra_Count - before;
}

static BOOL
RP_WriteLine(BPTR fh, CONST_STRPTR s)
{
    if (FPuts(fh, (STRPTR)s) != 0) {
        return FALSE;
    }
    return (BOOL)(FPutC(fh, '\n') != -1);
}

LONG
RP_PLSave(struct RPApp *app, CONST_STRPTR file)
{
    struct RPEntry *e;
    BPTR fh;
    BOOL pls;
    BOOL ok;
    LONG n;
    UBYTE buf[RP_PATH_LEN + RP_TITLE_LEN + 32];
    STRPTR title;

    fh = Open((STRPTR)file, MODE_NEWFILE);
    if (fh == 0) {
        return -1;
    }
    pls = RP_HasSuffix(file, (CONST_STRPTR)".pls");
    ok = RP_WriteLine(fh, pls ? (CONST_STRPTR)"[playlist]" :
        (CONST_STRPTR)"#EXTM3U");
    n = 0;
    for (e = (struct RPEntry *)app->ra_Playlist.mlh_Head;
         ok && e->pe_Node.mln_Succ != NULL;
         e = (struct RPEntry *)e->pe_Node.mln_Succ) {
        n++;
        title = e->pe_Title[0] != '\0' ? (STRPTR)e->pe_Title :
            FilePart(e->pe_Path);
        if (pls) {
            sprintf((char *)buf, "File%ld=%s", n, (char *)e->pe_Path);
            ok = RP_WriteLine(fh, buf);
            sprintf((char *)buf, "Title%ld=%s", n, (char *)title);
            ok = ok && RP_WriteLine(fh, buf);
            sprintf((char *)buf, "Length%ld=%ld", n, e->pe_Duration != 0 ?
                (LONG)(e->pe_Duration / 1000UL) : -1L);
            ok = ok && RP_WriteLine(fh, buf);
        } else {
            sprintf((char *)buf, "#EXTINF:%ld,%s", e->pe_Duration != 0 ?
                (LONG)(e->pe_Duration / 1000UL) : -1L, (char *)title);
            ok = RP_WriteLine(fh, buf);
            ok = ok && RP_WriteLine(fh, e->pe_Path);
        }
    }
    if (ok && pls) {
        sprintf((char *)buf, "NumberOfEntries=%ld", n);
        ok = RP_WriteLine(fh, buf);
        ok = ok && RP_WriteLine(fh, (CONST_STRPTR)"Version=2");
    }
    if (!Close(fh)) {
        ok = FALSE;
    }
    return ok ? n : -1;
}

void
RP_PLLoadAsk(struct RPApp *app)
{
    UBYTE file[RP_PATH_LEN];
    UBYTE body[RP_PATH_LEN + 64];
    struct Window *ref;

    ref = app->ra_PLWin != NULL ? app->ra_PLWin : app->ra_Win;
    file[0] = '\0';
    if (RP_FileRequest(app, ref, RP_STR(MSG_ASL_LOADPL),
            RP_STR(MSG_PAT_PLAYLIST), FALSE, FALSE, FALSE, file,
            sizeof(file), NULL) <= 0) {
        return;
    }
    RP_PLClear(app);
    if (RP_PLLoad(app, file) < 0) {
        sprintf((char *)body, (char *)RP_STR(MSG_ERR_PLREAD), (char *)file);
        RP_ErrorReq(app, body);
        return;
    }
    if (app->ra_Count > 0) {
        RP_PLPlayIndex(app, app->ra_Prefs.pr_Shuffle ?
            RP_PLRandomIndex(app) : 0, TRUE);
    }
}

void
RP_PLSaveAsk(struct RPApp *app)
{
    UBYTE file[RP_PATH_LEN];
    UBYTE body[RP_PATH_LEN + 64];
    struct Window *ref;

    ref = app->ra_PLWin != NULL ? app->ra_PLWin : app->ra_Win;
    RP_CopyStr(file, RP_STR(MSG_DEF_PLAYLIST), sizeof(file));
    if (RP_FileRequest(app, ref, RP_STR(MSG_ASL_SAVEPL),
            RP_STR(MSG_PAT_PLAYLIST), TRUE, FALSE, FALSE, file,
            sizeof(file), NULL) <= 0) {
        return;
    }
    if (RP_PLSave(app, file) < 0) {
        sprintf((char *)body, (char *)RP_STR(MSG_ERR_PLWRITE), (char *)file);
        RP_ErrorReq(app, body);
        return;
    }
    RP_SetStatusFmt(app, MSG_ST_PLAYLIST_SAVED, file);
}

/* ------------------------------------------------------------------ */
/* Window                                                               */
/* ------------------------------------------------------------------ */
static void
RP_PLRebuildLabels(struct RPApp *app)
{
    struct RPEntry *e;
    struct Node *n;
    LONG i;
    STRPTR mark;
    STRPTR title;

    if (ListBrowserBase != NULL) {
        FreeListBrowserList(&app->ra_PLLabels);
    }
    NewList(&app->ra_PLLabels);
    i = 0;
    for (e = (struct RPEntry *)app->ra_Playlist.mlh_Head;
         e->pe_Node.mln_Succ != NULL;
         e = (struct RPEntry *)e->pe_Node.mln_Succ) {
        mark = (STRPTR)"";
        if (i == app->ra_Current) {
            mark = RP_STR(MSG_PL_CURRENT);
        } else if (e->pe_Failed) {
            mark = (STRPTR)"!";
        }
        title = e->pe_Title[0] != '\0' ? (STRPTR)e->pe_Title :
            (e->pe_IsURL ? e->pe_Path : FilePart(e->pe_Path));
        n = AllocListBrowserNode(3,
            LBNA_Column, 0,
                LBNCA_CopyText, TRUE,
                LBNCA_Text, (ULONG)mark,
            LBNA_Column, 1,
                LBNCA_CopyText, TRUE,
                LBNCA_Text, (ULONG)title,
            LBNA_Column, 2,
                LBNCA_CopyText, TRUE,
                LBNCA_Text, (ULONG)e->pe_DurText,
                LBNCA_Justification, LCJ_RIGHT,
            TAG_DONE);
        if (n != NULL) {
            AddTail(&app->ra_PLLabels, n);
        }
        i++;
    }
}

void
RP_PLRefresh(struct RPApp *app)
{
    if (RPPLBatch != 0 || app->ra_PLList == NULL || app->ra_PLWin == NULL) {
        return;                         /* rebuilt when the window opens */
    }
    SetGadgetAttrs((struct Gadget *)app->ra_PLList, app->ra_PLWin, NULL,
        LISTBROWSER_Labels, ~0UL, TAG_DONE);
    RP_PLRebuildLabels(app);
    SetGadgetAttrs((struct Gadget *)app->ra_PLList, app->ra_PLWin, NULL,
        LISTBROWSER_Labels, (ULONG)&app->ra_PLLabels,
        app->ra_Current >= 0 ? LISTBROWSER_MakeVisible : TAG_IGNORE,
            (ULONG)app->ra_Current,
        TAG_DONE);
}

static LONG
RP_PLSelected(struct RPApp *app)
{
    ULONG sel;

    if (app->ra_PLList == NULL) {
        return -1;
    }
    sel = (ULONG)-1;
    GetAttr(LISTBROWSER_Selected, app->ra_PLList, &sel);
    if ((LONG)sel < 0 || (LONG)sel >= app->ra_Count) {
        return -1;
    }
    return (LONG)sel;
}

static void
RP_PLMove(struct RPApp *app, LONG index, LONG delta)
{
    struct RPEntry *e;
    struct RPEntry *other;
    LONG to;

    to = index + delta;
    e = RP_PLGet(app, index);
    other = RP_PLGet(app, to);
    if (e == NULL || other == NULL) {
        return;
    }
    Remove((struct Node *)e);
    if (delta < 0) {
        /* insert before other */
        Insert((struct List *)&app->ra_Playlist, (struct Node *)e,
            (struct Node *)other->pe_Node.mln_Pred);
    } else {
        Insert((struct List *)&app->ra_Playlist, (struct Node *)e,
            (struct Node *)other);
    }
    if (app->ra_Current == index) {
        app->ra_Current = to;
    } else if (app->ra_Current == to) {
        app->ra_Current = index;
    }
    RP_PLRefresh(app);
    if (app->ra_PLList != NULL && app->ra_PLWin != NULL) {
        SetGadgetAttrs((struct Gadget *)app->ra_PLList, app->ra_PLWin, NULL,
            LISTBROWSER_Selected, (ULONG)to,
            LISTBROWSER_MakeVisible, (ULONG)to,
            TAG_DONE);
    }
}

void
RP_PLSyncControls(struct RPApp *app)
{
    if (app->ra_PLWin == NULL) {
        return;
    }
    if (app->ra_PLRepeat != NULL) {
        RP_SetGad(app->ra_PLRepeat, app->ra_PLWin,
            CHOOSER_Active, app->ra_Prefs.pr_Repeat, TAG_DONE);
    }
    if (app->ra_PLShuffle != NULL) {
        RP_SetGad(app->ra_PLShuffle, app->ra_PLWin,
            GA_Selected, (ULONG)(app->ra_Prefs.pr_Shuffle != 0), TAG_DONE);
    }
}

static Object *
RP_PLButton(ULONG id, ULONG msg)
{
    return NewObject(BUTTON_GetClass(), NULL,
        GA_ID, id,
        GA_RelVerify, TRUE,
        GA_Text, (ULONG)RP_STR(msg),
        TAG_DONE);
}

BOOL
RP_PLOpenWindow(struct RPApp *app)
{
    Object *list;
    Object *b[8];
    Object *rep;
    Object *shuf;
    Object *row1;
    Object *row2;
    Object *root;
    ULONG i;

    if (app->ra_PLWinObj != NULL) {
        if (app->ra_PLWin != NULL) {
            WindowToFront(app->ra_PLWin);
            ActivateWindow(app->ra_PLWin);
        }
        return TRUE;
    }
    if (app->ra_Iconified) {
        return FALSE;
    }

    app->ra_PLColumns[0].ci_Width = 4;
    app->ra_PLColumns[0].ci_Title = (STRPTR)"";
    app->ra_PLColumns[0].ci_Flags = CIF_FIXED;
    app->ra_PLColumns[1].ci_Width = 80;
    app->ra_PLColumns[1].ci_Title = RP_STR(MSG_PL_COL_TITLE);
    app->ra_PLColumns[1].ci_Flags = CIF_WEIGHTED;
    app->ra_PLColumns[2].ci_Width = 16;
    app->ra_PLColumns[2].ci_Title = RP_STR(MSG_PL_COL_TIME);
    app->ra_PLColumns[2].ci_Flags = CIF_WEIGHTED | CIF_RIGHT;
    app->ra_PLColumns[3].ci_Width = -1;
    app->ra_PLColumns[3].ci_Title = (STRPTR)~0;
    app->ra_PLColumns[3].ci_Flags = (ULONG)-1;
    app->ra_RepeatLabels[0] = RP_STR(MSG_MI_REPEAT_OFF);
    app->ra_RepeatLabels[1] = RP_STR(MSG_MI_REPEAT_ONE);
    app->ra_RepeatLabels[2] = RP_STR(MSG_MI_REPEAT_ALL);
    app->ra_RepeatLabels[3] = NULL;

    RP_PLRebuildLabels(app);
    list = NewObject(LISTBROWSER_GetClass(), NULL,
        GA_ID, GID_PL_LIST,
        GA_RelVerify, TRUE,
        LISTBROWSER_ColumnInfo, (ULONG)app->ra_PLColumns,
        LISTBROWSER_ColumnTitles, TRUE,
        LISTBROWSER_Labels, (ULONG)&app->ra_PLLabels,
        LISTBROWSER_ShowSelected, TRUE,
        LISTBROWSER_AutoFit, TRUE,
        LISTBROWSER_Selected, (ULONG)app->ra_Current,
        TAG_DONE);
    b[0] = RP_PLButton(GID_PL_PLAY, MSG_PL_PLAY);
    b[1] = RP_PLButton(GID_PL_ADD, MSG_PL_ADD);
    b[2] = RP_PLButton(GID_PL_REMOVE, MSG_PL_REMOVE);
    b[3] = RP_PLButton(GID_PL_CLEAR, MSG_PL_CLEAR);
    b[4] = RP_PLButton(GID_PL_UP, MSG_PL_UP);
    b[5] = RP_PLButton(GID_PL_DOWN, MSG_PL_DOWN);
    b[6] = RP_PLButton(GID_PL_LOAD, MSG_PL_LOAD);
    b[7] = RP_PLButton(GID_PL_SAVE, MSG_PL_SAVE);
    rep = NewObject(CHOOSER_GetClass(), NULL,
        GA_ID, GID_PL_REPEAT,
        GA_RelVerify, TRUE,
        CHOOSER_PopUp, TRUE,
        CHOOSER_LabelArray, (ULONG)app->ra_RepeatLabels,
        CHOOSER_Active, app->ra_Prefs.pr_Repeat,
        TAG_DONE);
    shuf = NewObject(CHECKBOX_GetClass(), NULL,
        GA_ID, GID_PL_SHUFFLE,
        GA_RelVerify, TRUE,
        GA_Text, (ULONG)RP_STR(MSG_PL_SHUFFLE),
        GA_Selected, (ULONG)(app->ra_Prefs.pr_Shuffle != 0),
        TAG_DONE);
    if (list == NULL || rep == NULL || shuf == NULL) {
        goto fail_children;
    }
    for (i = 0; i < 8; i++) {
        if (b[i] == NULL) {
            goto fail_children;
        }
    }
    row1 = NewObject(LAYOUT_GetClass(), NULL,
        LAYOUT_Orientation, LAYOUT_ORIENT_HORIZ,
        LAYOUT_EvenSize, TRUE,
        LAYOUT_AddChild, (ULONG)b[0],
        LAYOUT_AddChild, (ULONG)b[1],
        LAYOUT_AddChild, (ULONG)b[2],
        LAYOUT_AddChild, (ULONG)b[3],
        LAYOUT_AddChild, (ULONG)b[4],
        LAYOUT_AddChild, (ULONG)b[5],
        TAG_DONE);
    if (row1 == NULL) {
        DisposeObject(list);
        DisposeObject(rep);
        DisposeObject(shuf);
        DisposeObject(b[6]);
        DisposeObject(b[7]);
        return FALSE;
    }
    row2 = NewObject(LAYOUT_GetClass(), NULL,
        LAYOUT_Orientation, LAYOUT_ORIENT_HORIZ,
        LAYOUT_AddChild, (ULONG)b[6],
        CHILD_WeightedWidth, 0,
        LAYOUT_AddChild, (ULONG)b[7],
        CHILD_WeightedWidth, 0,
        LAYOUT_AddChild, (ULONG)rep,
        CHILD_Label, (ULONG)NewObject(LABEL_GetClass(), NULL,
            LABEL_Text, (ULONG)RP_STR(MSG_PL_REPEAT), TAG_DONE),
        LAYOUT_AddChild, (ULONG)shuf,
        CHILD_WeightedWidth, 0,
        TAG_DONE);
    if (row2 == NULL) {
        DisposeObject(list);
        DisposeObject(row1);
        return FALSE;
    }
    root = NewObject(LAYOUT_GetClass(), NULL,
        LAYOUT_Orientation, LAYOUT_ORIENT_VERT,
        LAYOUT_SpaceOuter, TRUE,
        LAYOUT_AddChild, (ULONG)list,
        CHILD_MinWidth, 260,
        CHILD_MinHeight, 120,
        LAYOUT_AddChild, (ULONG)row1,
        CHILD_WeightedHeight, 0,
        LAYOUT_AddChild, (ULONG)row2,
        CHILD_WeightedHeight, 0,
        TAG_DONE);
    if (root == NULL) {
        return FALSE;
    }
    app->ra_PLWinObj = NewObject(WINDOW_GetClass(), NULL,
        WA_Title, (ULONG)RP_STR(MSG_PL_TITLE),
        WA_PubScreen, (ULONG)app->ra_Screen,
        WA_DragBar, TRUE,
        WA_CloseGadget, TRUE,
        WA_DepthGadget, TRUE,
        WA_SizeGadget, TRUE,
        WA_Activate, TRUE,
        WA_InnerWidth, 360,
        WA_InnerHeight, 240,
        WA_IDCMP, IDCMP_GADGETUP | IDCMP_CLOSEWINDOW | IDCMP_RAWKEY |
            IDCMP_VANILLAKEY,
        WINDOW_RefWindow, (ULONG)app->ra_Win,
        WINDOW_Position, WPOS_CENTERWINDOW,
        WINDOW_Layout, (ULONG)root,
        TAG_DONE);
    if (app->ra_PLWinObj == NULL) {
        DisposeObject(root);
        return FALSE;
    }
    app->ra_PLList = list;
    app->ra_PLRepeat = rep;
    app->ra_PLShuffle = shuf;
    app->ra_PLWin = (struct Window *)DoMethod(app->ra_PLWinObj, WM_OPEN, 0UL);
    if (app->ra_PLWin == NULL) {
        RP_PLCloseWindow(app);
        return FALSE;
    }
    if (app->ra_Current >= 0) {
        SetGadgetAttrs((struct Gadget *)list, app->ra_PLWin, NULL,
            LISTBROWSER_MakeVisible, (ULONG)app->ra_Current, TAG_DONE);
    }
    return TRUE;

fail_children:
    if (list != NULL) {
        DisposeObject(list);
    }
    if (rep != NULL) {
        DisposeObject(rep);
    }
    if (shuf != NULL) {
        DisposeObject(shuf);
    }
    for (i = 0; i < 8; i++) {
        if (b[i] != NULL) {
            DisposeObject(b[i]);
        }
    }
    return FALSE;
}

void
RP_PLCloseWindow(struct RPApp *app)
{
    if (app->ra_PLWinObj == NULL) {
        return;
    }
    if (app->ra_PLList != NULL) {
        /* Our list outlives the gadget. */
        SetAttrs(app->ra_PLList, LISTBROWSER_Labels, ~0UL, TAG_DONE);
    }
    DisposeObject(app->ra_PLWinObj);
    app->ra_PLWinObj = NULL;
    app->ra_PLWin = NULL;
    app->ra_PLList = NULL;
    app->ra_PLRepeat = NULL;
    app->ra_PLShuffle = NULL;
}

ULONG
RP_PLSigMask(struct RPApp *app)
{
    ULONG sig;

    sig = 0;
    if (app->ra_PLWinObj != NULL) {
        GetAttr(WINDOW_SigMask, app->ra_PLWinObj, &sig);
    }
    return sig;
}

void
RP_PLHandleInput(struct RPApp *app)
{
    Object *wo;
    ULONG result;
    ULONG v;
    UWORD code;
    LONG sel;

    wo = app->ra_PLWinObj;
    while (wo != NULL && wo == app->ra_PLWinObj && !app->ra_Quit) {
        code = 0;
        result = DoMethod(wo, WM_HANDLEINPUT, (ULONG)&code);
        if (result == WMHI_LASTMSG) {
            break;
        }
        switch (result & WMHI_CLASSMASK) {
        case WMHI_CLOSEWINDOW:
            RP_PLCloseWindow(app);
            return;
        case WMHI_GADGETUP:
            switch (result & WMHI_GADGETMASK) {
            case GID_PL_LIST:
                v = 0;
                GetAttr(LISTBROWSER_RelEvent, app->ra_PLList, &v);
                if (v == LBRE_DOUBLECLICK) {
                    sel = RP_PLSelected(app);
                    if (sel >= 0) {
                        RP_PLPlayIndex(app, sel, TRUE);
                    }
                }
                break;
            case GID_PL_PLAY:
                sel = RP_PLSelected(app);
                if (sel >= 0) {
                    RP_PLPlayIndex(app, sel, TRUE);
                }
                break;
            case GID_PL_ADD:
                RP_DoCommand(app, RP_CMD_PL_ADD);
                break;
            case GID_PL_REMOVE:
                RP_PLRemoveSelected(app);
                break;
            case GID_PL_CLEAR:
                RP_PLClear(app);
                break;
            case GID_PL_UP:
                sel = RP_PLSelected(app);
                if (sel > 0) {
                    RP_PLMove(app, sel, -1);
                }
                break;
            case GID_PL_DOWN:
                sel = RP_PLSelected(app);
                if (sel >= 0 && sel + 1 < app->ra_Count) {
                    RP_PLMove(app, sel, 1);
                }
                break;
            case GID_PL_LOAD:
                RP_PLLoadAsk(app);
                break;
            case GID_PL_SAVE:
                RP_PLSaveAsk(app);
                break;
            case GID_PL_REPEAT:
                if (code <= RP_REPEAT_ALL) {
                    RP_DoCommand(app, RP_CMD_REPEAT_OFF + code);
                }
                break;
            case GID_PL_SHUFFLE:
                v = 0;
                GetAttr(GA_Selected, app->ra_PLShuffle, &v);
                if ((v != 0) != (app->ra_Prefs.pr_Shuffle != 0)) {
                    RP_DoCommand(app, RP_CMD_SHUFFLE);
                }
                break;
            default:
                break;
            }
            break;
        case WMHI_RAWKEY:
            if ((result & WMHI_KEYMASK) == 0x46) {          /* Del */
                RP_PLRemoveSelected(app);
            }
            break;
        case WMHI_VANILLAKEY:
            v = result & WMHI_KEYMASK;
            if (v == 13) {
                sel = RP_PLSelected(app);
                if (sel >= 0) {
                    RP_PLPlayIndex(app, sel, TRUE);
                }
            } else if (v == 27) {
                RP_PLCloseWindow(app);
                return;
            } else if (v == 127 || v == 8) {
                RP_PLRemoveSelected(app);
            } else if (v == ' ') {
                RP_DoCommand(app, RP_CMD_PLAYPAUSE);
            }
            break;
        default:
            break;
        }
    }
}
