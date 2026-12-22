/*
 * SPDX-License-Identifier: BSD-2-Clause
 * SPDX-FileCopyrightText: Copyright 2026 amigazen project
 *
 * Copyright (c) 2026, amigazen project
 * All rights reserved.
 */

/*
 * replay_info.c - the RePlay Media Information window.
 *
 * A two-column listbrowser (field, value): the file, its metadata
 * (FFMETA_* through FFMETA_Key / FFMETA_String), every stream with
 * kind, codec, size / rate / channels and whether it is enabled, and
 * the engine's live statistics (bitrates, frame rate, frames decoded
 * and dropped, A/V drift, clock, pipeline elements). While the window
 * is open the 5 Hz tick refreshes it once a second; the scroll
 * position is kept across refreshes.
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
#include <proto/listbrowser.h>
#include <proto/fastforward.h>

#define RP_INFO_VAL  200

static void RP_InfoAdd(struct RPApp *app, CONST_STRPTR field,
    CONST_STRPTR value);
static void RP_InfoBuild(struct RPApp *app);

static void
RP_InfoAdd(struct RPApp *app, CONST_STRPTR field, CONST_STRPTR value)
{
    struct Node *n;

    n = AllocListBrowserNode(2,
        LBNA_Column, 0,
            LBNCA_CopyText, TRUE,
            LBNCA_Text, (ULONG)(field != NULL ? field : (CONST_STRPTR)""),
        LBNA_Column, 1,
            LBNCA_CopyText, TRUE,
            LBNCA_Text, (ULONG)(value != NULL ? value : (CONST_STRPTR)""),
        TAG_DONE);
    if (n != NULL) {
        AddTail(&app->ra_InfoLabels, n);
        app->ra_InfoRows++;
    }
}

static STRPTR
RP_KindName(ULONG kind)
{
    switch (kind) {
    case FFTK_AUDIO:    return RP_STR(MSG_INFO_KIND_AUDIO);
    case FFTK_VIDEO:    return RP_STR(MSG_INFO_KIND_VIDEO);
    case FFTK_SUBTITLE: return RP_STR(MSG_INFO_KIND_SUB);
    case FFTK_DATA:     return RP_STR(MSG_INFO_KIND_DATA);
    case FFTK_MIDI:     return RP_STR(MSG_INFO_KIND_MIDI);
    default:            break;
    }
    return RP_STR(MSG_INFO_KIND_OTHER);
}

static STRPTR
RP_StateName(ULONG state)
{
    switch (state) {
    case FFMS_PLAYING:  return RP_STR(MSG_ST_PLAYING);
    case FFMS_PAUSED:   return RP_STR(MSG_ST_PAUSED);
    case FFMS_PREROLL:  return RP_STR(MSG_ST_PREROLL);
    case FFMS_FINISHED: return RP_STR(MSG_ST_FINISHED);
    case FFMS_ERROR:    return RP_STR(MSG_ST_ERROR);
    case FFMS_OPENED:   return RP_STR(MSG_ST_OPENED);
    default:            break;
    }
    return RP_STR(MSG_ST_STOPPED);
}

static void
RP_InfoTrack(struct RPApp *app, struct FFTrack *t, ULONG index)
{
    struct TagItem q[8];
    struct FFAudioFormat af;
    struct FFVideoFormat vf;
    ULONG kind;
    ULONG enabled;
    ULONG bitrate;
    STRPTR codec;
    STRPTR lang;
    UBYTE field[32];
    UBYTE num[12];
    UBYTE val[RP_INFO_VAL];
    UBYTE part[64];

    kind = 0;
    enabled = 0;
    bitrate = 0;
    codec = NULL;
    lang = NULL;
    memset(&af, 0, sizeof(af));
    memset(&vf, 0, sizeof(vf));
    q[0].ti_Tag = FFTA_Kind;      q[0].ti_Data = (ULONG)&kind;
    q[1].ti_Tag = FFTA_Enabled;   q[1].ti_Data = (ULONG)&enabled;
    q[2].ti_Tag = FFTA_CodecName; q[2].ti_Data = (ULONG)&codec;
    q[3].ti_Tag = FFTA_Language;  q[3].ti_Data = (ULONG)&lang;
    q[4].ti_Tag = FFTA_BitRate;   q[4].ti_Data = (ULONG)&bitrate;
    q[5].ti_Tag = TAG_DONE;       q[5].ti_Data = 0;
    GetFFTrackAttrsA(t, q);
    q[0].ti_Tag = (kind == FFTK_VIDEO) ? FFTA_VideoFormat : FFTA_AudioFormat;
    q[0].ti_Data = (kind == FFTK_VIDEO) ? (ULONG)&vf : (ULONG)&af;
    q[1].ti_Tag = TAG_DONE;
    q[1].ti_Data = 0;
    if (kind == FFTK_VIDEO || kind == FFTK_AUDIO) {
        GetFFTrackAttrsA(t, q);
    }

    sprintf((char *)num, "%lu", index + 1);
    sprintf((char *)field, (char *)RP_STR(MSG_INFO_STREAM_FMT), (char *)num);
    sprintf((char *)val, "%s", (char *)RP_KindName(kind));
    if (codec != NULL && codec[0] != '\0') {
        sprintf((char *)part, " %.40s", (char *)codec);
        strcat((char *)val, (char *)part);
    }
    if (kind == FFTK_VIDEO && vf.vf_Width != 0) {
        sprintf((char *)part, " %lux%lu", vf.vf_Width, vf.vf_Height);
        strcat((char *)val, (char *)part);
        if (vf.vf_FrameRateNum != 0 && vf.vf_FrameRateDen != 0) {
            ULONG f100;

            f100 = (vf.vf_FrameRateNum * 100UL) / vf.vf_FrameRateDen;
            sprintf((char *)part, " %lu.%02lu fps", f100 / 100UL,
                f100 % 100UL);
            strcat((char *)val, (char *)part);
        }
    } else if (kind == FFTK_AUDIO && af.af_SampleRate != 0) {
        sprintf((char *)part, " %lu Hz %lu ch", af.af_SampleRate,
            (ULONG)af.af_Channels);
        strcat((char *)val, (char *)part);
        if (af.af_Bits != 0) {
            sprintf((char *)part, " %lu-bit", (ULONG)af.af_Bits);
            strcat((char *)val, (char *)part);
        }
    }
    if (bitrate != 0) {
        sprintf((char *)part, " %lu kbit/s", bitrate / 1000UL);
        strcat((char *)val, (char *)part);
    }
    if (lang != NULL && lang[0] != '\0') {
        sprintf((char *)part, " [%.8s]", (char *)lang);
        strcat((char *)val, (char *)part);
    }
    if (!enabled) {
        strcat((char *)val, (char *)RP_STR(MSG_INFO_OFF));
    }
    RP_InfoAdd(app, field, val);
}

static void
RP_InfoElement(struct RPApp *app, CONST_STRPTR role, struct FFElement *e)
{
    struct TagItem q[6];
    STRPTR desc;
    ULONG bufIn;
    ULONG bufOut;
    ULONG bytesIn;
    ULONG bytesOut;
    ULONG bytes;
    UBYTE val[RP_INFO_VAL];

    if (e == NULL) {
        return;
    }
    desc = NULL;
    bufIn = 0;
    bufOut = 0;
    bytesIn = 0;
    bytesOut = 0;
    q[0].ti_Tag = FFE_Description; q[0].ti_Data = (ULONG)&desc;
    q[1].ti_Tag = FFE_BuffersIn;   q[1].ti_Data = (ULONG)&bufIn;
    q[2].ti_Tag = FFE_BuffersOut;  q[2].ti_Data = (ULONG)&bufOut;
    q[3].ti_Tag = FFE_BytesIn;     q[3].ti_Data = (ULONG)&bytesIn;
    q[4].ti_Tag = FFE_BytesOut;    q[4].ti_Data = (ULONG)&bytesOut;
    q[5].ti_Tag = TAG_DONE;        q[5].ti_Data = 0;
    GetFFElementAttrsA(e, q);
    bytes = bytesOut >= bytesIn ? bytesOut : bytesIn;
    sprintf((char *)val, "%s: %.60s  %lu/%lu buf  %lu KB", (char *)role,
        desc != NULL ? (char *)desc : "-", bufIn, bufOut, bytes >> 10);
    RP_InfoAdd(app, RP_STR(MSG_INFO_PIPELINE), val);
}

static void
RP_InfoBuild(struct RPApp *app)
{
    static const ULONG metaKeys[] = {
        FFMETA_Title, FFMETA_Artist, FFMETA_Album, FFMETA_Date,
        FFMETA_Genre, FFMETA_Comment, FFMETA_Copyright
    };
    static const UWORD metaNames[] = {
        MSG_INFO_META_TITLE, MSG_INFO_META_ARTIST, MSG_INFO_META_ALBUM,
        MSG_INFO_META_DATE, MSG_INFO_META_GENRE, MSG_INFO_META_COMMENT,
        MSG_INFO_META_COPYRIGHT
    };
    struct FFMovie *m;
    struct TagItem q[16];
    struct FFTrack *t;
    struct FFElement *src;
    struct FFElement *dmx;
    struct FFElement *cod;
    struct FFElement *asink;
    struct FFElement *vsink;
    STRPTR s;
    STRPTR mime;
    ULONG i;
    ULONG n;
    ULONG seekable;
    LONG fps;
    ULONG vbr;
    ULONG abr;
    ULONG frames;
    ULONG dropped;
    LONG drift;
    ULONG clock;
    UBYTE a[16];
    UBYTE b[16];
    UBYTE val[RP_INFO_VAL];

    if (ListBrowserBase != NULL) {
        FreeListBrowserList(&app->ra_InfoLabels);
    }
    NewList(&app->ra_InfoLabels);
    app->ra_InfoRows = 0;

    m = RP_Movie(app);
    if (m == NULL || !app->ra_HasMovie) {
        RP_InfoAdd(app, RP_STR(MSG_INFO_NOMOVIE), NULL);
        return;
    }
    RP_InfoAdd(app, RP_STR(MSG_INFO_FILE), app->ra_CurIsURL ?
        app->ra_CurPath : (UBYTE *)FilePart(app->ra_CurPath));
    RP_InfoAdd(app, RP_STR(MSG_INFO_LOCATION), app->ra_CurPath);

    for (i = 0; i < sizeof(metaKeys) / sizeof(metaKeys[0]); i++) {
        s = NULL;
        q[0].ti_Tag = FFMETA_Key;
        q[0].ti_Data = metaKeys[i];
        q[1].ti_Tag = FFMETA_String;
        q[1].ti_Data = (ULONG)&s;
        q[2].ti_Tag = TAG_DONE;
        q[2].ti_Data = 0;
        GetFFMovieAttrsA(m, q);
        if (s != NULL && s[0] != '\0') {
            RP_InfoAdd(app, RP_STR(metaNames[i]), s);
        }
    }
    mime = NULL;
    seekable = 0;
    q[0].ti_Tag = FFMT_Mime;
    q[0].ti_Data = (ULONG)&mime;
    q[1].ti_Tag = FFMT_Seekable;
    q[1].ti_Data = (ULONG)&seekable;
    q[2].ti_Tag = TAG_DONE;
    q[2].ti_Data = 0;
    GetFFMovieAttrsA(m, q);
    if (mime != NULL && mime[0] != '\0') {
        RP_InfoAdd(app, RP_STR(MSG_INFO_META_MIME), mime);
    }

    RP_InfoAdd(app, RP_STR(MSG_INFO_STATE), RP_StateName(RP_GetState(app)));
    RP_FormatClock(a, RP_GetPosition(app) / 1000UL);
    RP_FormatClock(b, RP_GetDuration(app) / 1000UL);
    sprintf((char *)val, "%s / %s", (char *)a, (char *)b);
    RP_InfoAdd(app, RP_STR(MSG_INFO_POSITION), val);
    RP_InfoAdd(app, RP_STR(MSG_INFO_SEEKABLE),
        RP_STR(seekable ? MSG_INFO_YES : MSG_INFO_NO));

    n = GetFFTrackCount(m);
    for (i = 0; i < n; i++) {
        t = GetFFTrack(m, i);
        if (t != NULL) {
            RP_InfoTrack(app, t, i);
        }
    }
    RP_InfoAdd(app, RP_STR(MSG_INFO_SUBFILE),
        RP_STR(app->ra_HasSubs ? MSG_INFO_YES : MSG_INFO_NO));

    /* Live statistics */
    fps = 0;
    vbr = 0;
    abr = 0;
    frames = 0;
    dropped = 0;
    drift = 0;
    clock = 0;
    src = NULL;
    dmx = NULL;
    cod = NULL;
    asink = NULL;
    vsink = NULL;
    i = 0;
    q[i].ti_Tag = FFMT_VideoFps;          q[i].ti_Data = (ULONG)&fps;     i++;
    q[i].ti_Tag = FFMT_VideoBitrate;      q[i].ti_Data = (ULONG)&vbr;     i++;
    q[i].ti_Tag = FFMT_AudioBitrate;      q[i].ti_Data = (ULONG)&abr;     i++;
    q[i].ti_Tag = FFMT_VideoFrames;       q[i].ti_Data = (ULONG)&frames;  i++;
    q[i].ti_Tag = FFMT_DroppedFrames;     q[i].ti_Data = (ULONG)&dropped; i++;
    q[i].ti_Tag = FFMT_AVDrift;           q[i].ti_Data = (ULONG)&drift;   i++;
    q[i].ti_Tag = FFMT_ClockKind;         q[i].ti_Data = (ULONG)&clock;   i++;
    q[i].ti_Tag = FFMT_PipelineSource;    q[i].ti_Data = (ULONG)&src;     i++;
    q[i].ti_Tag = FFMT_PipelineDemux;     q[i].ti_Data = (ULONG)&dmx;     i++;
    q[i].ti_Tag = FFMT_PipelineCodec;     q[i].ti_Data = (ULONG)&cod;     i++;
    q[i].ti_Tag = FFMT_PipelineAudioSink; q[i].ti_Data = (ULONG)&asink;   i++;
    q[i].ti_Tag = FFMT_PipelineVideoSink; q[i].ti_Data = (ULONG)&vsink;   i++;
    q[i].ti_Tag = TAG_DONE;               q[i].ti_Data = 0;
    GetFFMovieAttrsA(m, q);

    RP_InfoAdd(app, RP_STR(MSG_INFO_STATS), NULL);
    if (app->ra_HasVideo) {
        sprintf((char *)val, "%lu kbit/s", vbr / 1000UL);
        RP_InfoAdd(app, RP_STR(MSG_INFO_VIDEO_RATE), val);
        sprintf((char *)val, "%ld.%02ld", (LONG)(fps >> 16),
            (LONG)((((ULONG)fps & 0xFFFFUL) * 100UL) >> 16));
        RP_InfoAdd(app, RP_STR(MSG_INFO_FPS), val);
        sprintf((char *)val, "%lu", frames);
        RP_InfoAdd(app, RP_STR(MSG_INFO_FRAMES), val);
        sprintf((char *)val, "%lu", dropped);
        RP_InfoAdd(app, RP_STR(MSG_INFO_DROPPED), val);
        sprintf((char *)val, "%ld ms", drift / 1000L);
        RP_InfoAdd(app, RP_STR(MSG_INFO_DRIFT), val);
    }
    if (app->ra_HasAudio) {
        sprintf((char *)val, "%lu kbit/s", abr / 1000UL);
        RP_InfoAdd(app, RP_STR(MSG_INFO_AUDIO_RATE), val);
    }
    RP_InfoAdd(app, RP_STR(MSG_INFO_CLOCK),
        (STRPTR)(clock == FFCK_AUDIO ? "audio" :
                 clock == FFCK_REALTIME ? "realtime.library" :
                 clock == FFCK_TIMER ? "timer.device" :
                 clock == FFCK_EXTERNAL ? "external" : "-"));
    RP_InfoElement(app, (CONST_STRPTR)"Source", src);
    RP_InfoElement(app, (CONST_STRPTR)"Demux", dmx);
    RP_InfoElement(app, (CONST_STRPTR)"Codec", cod);
    RP_InfoElement(app, (CONST_STRPTR)"Audio", asink);
    RP_InfoElement(app, (CONST_STRPTR)"Video", vsink);
    app->ra_InfoPrevDropped = dropped;
}

void
RP_InfoRefresh(struct RPApp *app, BOOL force)
{
    ULONG top;

    (void)force;
    if (app->ra_InfoList == NULL || app->ra_InfoWin == NULL) {
        return;
    }
    top = 0;
    GetAttr(LISTBROWSER_Top, app->ra_InfoList, &top);
    SetGadgetAttrs((struct Gadget *)app->ra_InfoList, app->ra_InfoWin, NULL,
        LISTBROWSER_Labels, ~0UL, TAG_DONE);
    RP_InfoBuild(app);
    if (top >= app->ra_InfoRows) {
        top = 0;
    }
    SetGadgetAttrs((struct Gadget *)app->ra_InfoList, app->ra_InfoWin, NULL,
        LISTBROWSER_Labels, (ULONG)&app->ra_InfoLabels,
        LISTBROWSER_Top, top,
        TAG_DONE);
}

BOOL
RP_InfoOpen(struct RPApp *app)
{
    Object *list;
    Object *root;

    if (app->ra_InfoWinObj != NULL) {
        if (app->ra_InfoWin != NULL) {
            WindowToFront(app->ra_InfoWin);
            ActivateWindow(app->ra_InfoWin);
        }
        RP_InfoRefresh(app, TRUE);
        return TRUE;
    }
    if (app->ra_Iconified) {
        return FALSE;
    }
    app->ra_InfoColumns[0].ci_Width = 30;
    app->ra_InfoColumns[0].ci_Title = RP_STR(MSG_INFO_COL_FIELD);
    app->ra_InfoColumns[0].ci_Flags = CIF_WEIGHTED | CIF_DRAGGABLE;
    app->ra_InfoColumns[1].ci_Width = 70;
    app->ra_InfoColumns[1].ci_Title = RP_STR(MSG_INFO_COL_VALUE);
    app->ra_InfoColumns[1].ci_Flags = CIF_WEIGHTED;
    app->ra_InfoColumns[2].ci_Width = -1;
    app->ra_InfoColumns[2].ci_Title = (STRPTR)~0;
    app->ra_InfoColumns[2].ci_Flags = (ULONG)-1;

    NewList(&app->ra_InfoLabels);
    RP_InfoBuild(app);
    list = NewObject(LISTBROWSER_GetClass(), NULL,
        GA_ID, GID_INFO_LIST,
        GA_ReadOnly, TRUE,
        LISTBROWSER_ColumnInfo, (ULONG)app->ra_InfoColumns,
        LISTBROWSER_ColumnTitles, TRUE,
        LISTBROWSER_Labels, (ULONG)&app->ra_InfoLabels,
        LISTBROWSER_AutoFit, TRUE,
        TAG_DONE);
    if (list == NULL) {
        FreeListBrowserList(&app->ra_InfoLabels);
        NewList(&app->ra_InfoLabels);
        return FALSE;
    }
    root = NewObject(LAYOUT_GetClass(), NULL,
        LAYOUT_Orientation, LAYOUT_ORIENT_VERT,
        LAYOUT_SpaceOuter, TRUE,
        LAYOUT_AddChild, (ULONG)list,
        CHILD_MinWidth, 300,
        CHILD_MinHeight, 160,
        TAG_DONE);
    if (root == NULL) {
        return FALSE;
    }
    app->ra_InfoWinObj = NewObject(WINDOW_GetClass(), NULL,
        WA_Title, (ULONG)RP_STR(MSG_INFO_TITLE),
        WA_PubScreen, (ULONG)app->ra_Screen,
        WA_DragBar, TRUE,
        WA_CloseGadget, TRUE,
        WA_DepthGadget, TRUE,
        WA_SizeGadget, TRUE,
        WA_Activate, FALSE,
        WA_InnerWidth, 420,
        WA_InnerHeight, 300,
        WA_IDCMP, IDCMP_CLOSEWINDOW | IDCMP_VANILLAKEY,
        WINDOW_RefWindow, (ULONG)app->ra_Win,
        WINDOW_Position, WPOS_CENTERWINDOW,
        WINDOW_Layout, (ULONG)root,
        TAG_DONE);
    if (app->ra_InfoWinObj == NULL) {
        DisposeObject(root);
        FreeListBrowserList(&app->ra_InfoLabels);
        NewList(&app->ra_InfoLabels);
        return FALSE;
    }
    app->ra_InfoList = list;
    app->ra_InfoWin = (struct Window *)DoMethod(app->ra_InfoWinObj, WM_OPEN,
        0UL);
    if (app->ra_InfoWin == NULL) {
        RP_InfoClose(app);
        return FALSE;
    }
    return TRUE;
}

void
RP_InfoClose(struct RPApp *app)
{
    if (app->ra_InfoWinObj != NULL) {
        if (app->ra_InfoList != NULL) {
            SetAttrs(app->ra_InfoList, LISTBROWSER_Labels, ~0UL, TAG_DONE);
        }
        DisposeObject(app->ra_InfoWinObj);
        app->ra_InfoWinObj = NULL;
    }
    app->ra_InfoWin = NULL;
    app->ra_InfoList = NULL;
    if (ListBrowserBase != NULL) {
        FreeListBrowserList(&app->ra_InfoLabels);
    }
    NewList(&app->ra_InfoLabels);
}

ULONG
RP_InfoSigMask(struct RPApp *app)
{
    ULONG sig;

    sig = 0;
    if (app->ra_InfoWinObj != NULL) {
        GetAttr(WINDOW_SigMask, app->ra_InfoWinObj, &sig);
    }
    return sig;
}

void
RP_InfoHandleInput(struct RPApp *app)
{
    Object *wo;
    ULONG result;
    UWORD code;

    wo = app->ra_InfoWinObj;
    while (wo != NULL && wo == app->ra_InfoWinObj) {
        code = 0;
        result = DoMethod(wo, WM_HANDLEINPUT, (ULONG)&code);
        if (result == WMHI_LASTMSG) {
            break;
        }
        switch (result & WMHI_CLASSMASK) {
        case WMHI_CLOSEWINDOW:
            RP_InfoClose(app);
            return;
        case WMHI_VANILLAKEY:
            if ((result & WMHI_KEYMASK) == 27 ||
                (result & WMHI_KEYMASK) == 'i' ||
                (result & WMHI_KEYMASK) == 'I') {
                RP_InfoClose(app);
                return;
            }
            break;
        default:
            break;
        }
    }
}
