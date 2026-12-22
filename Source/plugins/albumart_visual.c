/*
 * SPDX-License-Identifier: BSD-2-Clause
 * SPDX-FileCopyrightText: Copyright 2026 amigazen project
 *
 * Copyright (c) 2026, amigazen project
 * All rights reserved.
 *
 * Redistribution and use in source and binary forms, with or without
 * modification, are permitted provided that the following conditions
 * are met:
 *
 * 1. Redistributions of source code must retain the above copyright
 *    notice, this list of conditions and the following disclaimer.
 *
 * 2. Redistributions in binary form must reproduce the above copyright
 *    notice, this list of conditions and the following disclaimer in
 *    the documentation and/or other materials provided with the
 *    distribution.
 *
 * THIS SOFTWARE IS PROVIDED BY THE COPYRIGHT HOLDERS AND CONTRIBUTORS
 * "AS IS" AND ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT
 * LIMITED TO, THE IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS
 * FOR A PARTICULAR PURPOSE ARE DISCLAIMED. IN NO EVENT SHALL THE
 * COPYRIGHT HOLDER OR CONTRIBUTORS BE LIABLE FOR ANY DIRECT, INDIRECT,
 * INCIDENTAL, SPECIAL, EXEMPLARY, OR CONSEQUENTIAL DAMAGES (INCLUDING,
 * BUT NOT LIMITED TO, PROCUREMENT OF SUBSTITUTE GOODS OR SERVICES;
 * LOSS OF USE, DATA, OR PROFITS; OR BUSINESS INTERRUPTION) HOWEVER
 * CAUSED AND ON ANY THEORY OF LIABILITY, WHETHER IN CONTRACT, STRICT
 * LIABILITY, OR TORT (INCLUDING NEGLIGENCE OR OTHERWISE) ARISING IN
 * ANY WAY OUT OF THE USE OF THIS SOFTWARE, EVEN IF ADVISED OF THE
 * POSSIBILITY OF SUCH DAMAGE.
 */


/*
 * albumart_visual.c - cover art + oscilloscope visualiser
 *
 * FFK_VISUAL plugin. The engine hands it the file's embedded cover
 * art as FFMT_Picture (struct FFPicture *, owned by the demuxer and
 * valid until the movie closes) and pushes ~25 PCM snapshots a second
 * from its visual Process, exactly as for scope.visual.
 *
 * Layout, inside FFMT_DestX/Y/Width/Height or the window interior:
 *   with art:     [ art ] gap [ oscilloscope ................ ] [L] [R]
 *   without art:  [ oscilloscope ........................... ] [L] [R]
 * The art is scaled to the box height keeping its aspect ratio (at
 * most half the box width, centred vertically when that limits it).
 * Without art (none in the file, no datatypes.library, no datatype for
 * the format, decode failure, no window) the output is scope.visual's.
 *
 * Decoding uses the installed picture datatypes (jpeg/png.datatype):
 * from memory (DTST_MEMORY) on datatypes.library V44+, otherwise
 * through a temporary file in T:. It runs lazily in Push, on the
 * engine's visual Process, never in Configure. The object is created
 * with PDTA_Remap on the window's screen, so on an 8-bit screen it
 * holds remapped pens; it stays alive while the art is shown and is
 * disposed on picture change, detach, screen change and close. The
 * remapped bitmap is scaled with BitMapScale into a friend bitmap of
 * the window's (RTG systems patch BitMapScale) and blitted with
 * BltBitMapRastPort, again about once a second to heal window damage.
 *
 * Locking: target Configures (FFMT_Window / FFMT_RastPort / detach)
 * run under the engine's p_TargetLock, which the visual Process also
 * holds around Push, so they may free and draw. Box-only Configures
 * (FFMT_Dest*) are not locked: they only store the box and bump
 * ap_DestSeq, and the next Push lays out again.
 */

#include <exec/types.h>
#include <exec/memory.h>
#include <intuition/intuition.h>
#include <intuition/gadgetclass.h>
#include <graphics/gfx.h>
#include <graphics/rastport.h>
#include <graphics/scale.h>
#include <datatypes/datatypes.h>
#include <datatypes/datatypesclass.h>
#include <datatypes/pictureclass.h>
#include <dos/dos.h>
#include <proto/exec.h>
#include <proto/dos.h>
#include <proto/graphics.h>
#include <proto/utility.h>
#include <proto/datatypes.h>

#include <libraries/ffplugin.h>
#include <libraries/fastforward.h>
#include <fastforward/ff_string.h>

#define FF_LOG_COMPONENT "albumart.visual"
#include <fastforward/ff_log.h>

#include "ff_scope_draw.h"

/* V43 / V44 datatypes values, for an include tree older than NDK 3.5. */
#ifndef DTA_SourceAddress
#define DTA_SourceAddress    (DTA_Dummy + 39)
#endif
#ifndef DTA_SourceSize
#define DTA_SourceSize       (DTA_Dummy + 40)
#endif
#ifndef DTST_MEMORY
#define DTST_MEMORY          5
#endif
#ifndef PDTA_DestMode
#define PDTA_DestMode        (DTA_Dummy + 251)
#endif
#ifndef PMODE_V43
#define PMODE_V43            1
#endif
#ifndef PDTA_UseFriendBitMap
#define PDTA_UseFriendBitMap (DTA_Dummy + 255)
#endif

/* Space between the art and the scope. */
#define AART_GAP        6
/* Smallest art worth drawing, pixels. */
#define AART_MIN        8
/* BitScaleArgs factors are UWORD and must stay below 16384. */
#define AART_MAX_DIM    16383
/* Re-blit the art every this many Pushes (~1 s at 25 a second). */
#define AART_REBLIT     25

struct GfxBase *GfxBase = NULL;
struct Library *UtilityBase = NULL;
struct Library *DataTypesBase = NULL;
struct DosLibrary *DOSBase = NULL;
static UWORD AartLibRef = 0;

struct AartPriv {
    struct Window  *ap_Window;
    struct RastPort ap_RP;          /* private copy: own pens / mode */
    UBYTE           ap_HaveRP;
    UBYTE           ap_HaveDest;    /* 0 = top of window interior */
    UWORD           ap_Height;      /* FFMT_VisualHeight */
    WORD            ap_WinW;        /* window size the layout is for */
    WORD            ap_WinH;
    WORD            ap_DestX;
    WORD            ap_DestY;
    WORD            ap_DestW;
    WORD            ap_DestH;
    volatile ULONG  ap_DestSeq;     /* bumped by Configure */
    ULONG           ap_LaidSeq;     /* ap_DestSeq of the last layout */

    /* Picture: ap_PicSeq != ap_PicDone means "decode on next Push". */
    struct FFPicture *ap_Pic;
    volatile ULONG  ap_PicSeq;
    ULONG           ap_PicDone;

    /* Decoded art (kept while shown: it owns the remapped pens). */
    Object         *ap_DTO;
    struct Screen  *ap_DTScreen;
    struct BitMap  *ap_SrcBM;       /* the DT object's, not ours */
    UWORD           ap_SrcW;
    UWORD           ap_SrcH;
    UBYTE           ap_TempPending; /* ap_TempName still to delete */
    UBYTE           ap_ScaleWarned;
    UBYTE           ap_Pad[2];
    UBYTE           ap_TempName[32];

    /* Scaled art on screen; ap_ArtBM == NULL = scope only. */
    struct BitMap  *ap_ArtBM;
    WORD            ap_ArtX;
    WORD            ap_ArtY;
    WORD            ap_ArtW;
    WORD            ap_ArtH;
    ULONG           ap_PushCount;

    struct FFScope  ap_Scope;
};

static CONST_STRPTR AartTypes[] = { "audio/pcm", NULL };

const UBYTE version[] = "$VER: albumart.visual 0.1 (FastForward)";

static struct FFInstance *FF_PLUGIN_ENTRY AartOpen(struct FFHost *host);
static LONG FF_PLUGIN_ENTRY AartConfigure(struct FFInstance *inst,
    struct TagItem *tags);
static LONG FF_PLUGIN_ENTRY AartPush(struct FFInstance *inst,
    struct FFBuffer *buf);
static void FF_PLUGIN_ENTRY AartClose(struct FFInstance *inst);
static void AartLayout(struct FFInstance *inst, struct AartPriv *priv);

struct FFPlugin AlbumArtVisualPlugin = {
    FF_PLUGIN_HEADER("org.amigazen.albumart.visual", FFK_VISUAL,
                     FFC_AUDIO | FFC_REENTRANT, 0, 1),
    "Album art and oscilloscope",
    AartTypes,
    NULL, AartOpen, AartConfigure,
    AartPush, NULL, AartClose,
    NULL, NULL, NULL, NULL
};

static void
AartCloseLibs(struct FFHost *host)
{
    if (GfxBase != NULL) {
        host->fh_CloseLibrary((APTR)GfxBase);
        GfxBase = NULL;
    }
    if (UtilityBase != NULL) {
        host->fh_CloseLibrary((APTR)UtilityBase);
        UtilityBase = NULL;
    }
    if (DataTypesBase != NULL) {
        host->fh_CloseLibrary((APTR)DataTypesBase);
        DataTypesBase = NULL;
    }
}

static struct FFInstance *FF_PLUGIN_ENTRY
AartOpen(struct FFHost *host)
{
    struct FFInstance *in;
    struct AartPriv *priv;

    if (host == NULL) {
        return NULL;
    }
    if (AartLibRef == 0) {
        /* V39: AllocBitMap / GetBitMapAttr for the scaled art. */
        GfxBase = (struct GfxBase *)host->fh_OpenLibrary(
            (CONST_STRPTR)"graphics.library", 39);
        UtilityBase = (struct Library *)host->fh_OpenLibrary(
            (CONST_STRPTR)"utility.library", 37);
        if (GfxBase == NULL || UtilityBase == NULL) {
            AartCloseLibs(host);
            return NULL;
        }
        /* Optional: without it the plugin is a plain scope. */
        DataTypesBase = (struct Library *)host->fh_OpenLibrary(
            (CONST_STRPTR)"datatypes.library", 39);
        if (DOSBase == NULL) {
            DOSBase = (struct DosLibrary *)host->fh_DOSBase;
        }
    }
    in = (struct FFInstance *)host->fh_Alloc(sizeof(struct FFInstance),
        MEMF_CLEAR | MEMF_ANY);
    priv = (struct AartPriv *)host->fh_Alloc(sizeof(struct AartPriv),
        MEMF_CLEAR | MEMF_ANY);
    if (in == NULL || priv == NULL) {
        if (in != NULL) {
            host->fh_Free(in, sizeof(struct FFInstance));
        }
        if (priv != NULL) {
            host->fh_Free(priv, sizeof(struct AartPriv));
        }
        if (AartLibRef == 0) {
            AartCloseLibs(host);
        }
        return NULL;
    }
    AartLibRef++;
    priv->ap_Height = 64;
    in->fi_Plugin = &AlbumArtVisualPlugin;
    in->fi_Host = host;
    in->fi_Private = priv;
    if (DataTypesBase == NULL) {
        FFPLogDebug(host, "art: no datatypes.library V39+, scope only");
    }
    return in;
}

/* ------------------------------------------------------------------ */
/* Decoded art                                                          */
/* ------------------------------------------------------------------ */

static void
AartFreeScaled(struct AartPriv *priv)
{
    if (priv->ap_ArtBM != NULL) {
        FreeBitMap(priv->ap_ArtBM);
        priv->ap_ArtBM = NULL;
    }
    priv->ap_ArtW = 0;
    priv->ap_ArtH = 0;
}

static void
AartDeleteTemp(struct AartPriv *priv)
{
    if (priv->ap_TempPending && DOSBase != NULL) {
        DeleteFile((STRPTR)priv->ap_TempName);
    }
    priv->ap_TempPending = 0;
}

/* Drop the scaled art and the DT object (and with it its pens). */
static void
AartFreeArt(struct AartPriv *priv)
{
    AartFreeScaled(priv);
    if (priv->ap_DTO != NULL) {
        DisposeDTObject(priv->ap_DTO);
        priv->ap_DTO = NULL;
    }
    AartDeleteTemp(priv);
    priv->ap_DTScreen = NULL;
    priv->ap_SrcBM = NULL;
    priv->ap_SrcW = 0;
    priv->ap_SrcH = 0;
}

/* "T:FFArt.<8 hex digits>": unique per instance. */
static void
AartTempName(struct AartPriv *priv)
{
    static const char hex[] = "0123456789ABCDEF";
    ULONG v;
    UBYTE *p;
    LONG k;

    FFStrCopy((STRPTR)priv->ap_TempName, (CONST_STRPTR)"T:FFArt.");
    p = priv->ap_TempName + FFStrLen((CONST_STRPTR)priv->ap_TempName);
    v = (ULONG)priv;
    for (k = 7; k >= 0; k--) {
        p[k] = (UBYTE)hex[v & 15UL];
        v >>= 4;
    }
    p[8] = '\0';
}

static BOOL
AartWriteTemp(struct FFHost *host, struct AartPriv *priv,
    struct FFPicture *pic)
{
    BPTR fh;
    LONG n;

    if (DOSBase == NULL) {
        return FALSE;
    }
    AartTempName(priv);
    fh = Open((STRPTR)priv->ap_TempName, MODE_NEWFILE);
    if (fh == 0) {
        FFPLogDebug(host, "art: cannot create %s", (ULONG)priv->ap_TempName);
        return FALSE;
    }
    priv->ap_TempPending = 1;
    n = Write(fh, pic->fp_Data, (LONG)pic->fp_Size);
    Close(fh);
    if (n != (LONG)pic->fp_Size) {
        FFPLogDebug(host, "art: writing %s failed",
            (ULONG)priv->ap_TempName);
        AartDeleteTemp(priv);
        return FALSE;
    }
    return TRUE;
}

/*
 * Decode ap_Pic with the picture datatypes, remapped for the window's
 * screen. On success ap_DTO / ap_SrcBM / ap_SrcW / ap_SrcH are set.
 */
static BOOL
AartDecode(struct FFInstance *inst, struct AartPriv *priv)
{
    struct FFHost *host;
    struct FFPicture *pic;
    struct Screen *scr;
    struct TagItem tags[10];
    struct TagItem gtags[3];
    struct gpLayout gpl;
    struct BitMapHeader *bmh;
    struct BitMap *bm;
    CONST_STRPTR name;
    BOOL mem;
    ULONG i;
    UWORD pass;

    host = inst->fi_Host;
    pic = priv->ap_Pic;
    if (pic == NULL || pic->fp_Data == NULL || pic->fp_Size == 0) {
        return FALSE;
    }
    if (DataTypesBase == NULL) {
        FFPLogDebug(host, "art: no datatypes.library, scope only");
        return FALSE;
    }
    if (priv->ap_Window == NULL || priv->ap_Window->WScreen == NULL) {
        FFPLogDebug(host, "art: no window screen to remap for, scope only");
        return FALSE;
    }
    scr = priv->ap_Window->WScreen;
    /*
     * datatypes.library V44+ can load from memory (DTST_MEMORY), but
     * many picture datatypes, jpeg.datatype among them, only read from
     * a file handle and fail there (IoErr 212, object wrong type). So
     * try memory first on V44+ and fall back to a temp file in T:.
     */
    for (pass = (DataTypesBase->lib_Version >= 44) ? 0 : 1; pass < 2;
         pass++) {
        mem = (BOOL)(pass == 0);
        name = NULL;
        if (!mem) {
            if (!AartWriteTemp(host, priv, pic)) {
                return FALSE;
            }
            name = (CONST_STRPTR)priv->ap_TempName;
        }

        i = 0;
        tags[i].ti_Tag = DTA_GroupID;
        tags[i++].ti_Data = GID_PICTURE;
        if (mem) {
            tags[i].ti_Tag = DTA_SourceType;
            tags[i++].ti_Data = DTST_MEMORY;
            tags[i].ti_Tag = DTA_SourceAddress;
            tags[i++].ti_Data = (ULONG)pic->fp_Data;
            tags[i].ti_Tag = DTA_SourceSize;
            tags[i++].ti_Data = pic->fp_Size;
        } else {
            tags[i].ti_Tag = DTA_SourceType;
            tags[i++].ti_Data = DTST_FILE;
        }
        tags[i].ti_Tag = PDTA_Remap;
        tags[i++].ti_Data = TRUE;
        tags[i].ti_Tag = PDTA_Screen;
        tags[i++].ti_Data = (ULONG)scr;
        tags[i].ti_Tag = PDTA_DestMode;      /* V43+: deep bitmaps on RTG */
        tags[i++].ti_Data = PMODE_V43;
        tags[i].ti_Tag = PDTA_UseFriendBitMap; /* V43+: screen format */
        tags[i++].ti_Data = TRUE;
        tags[i].ti_Tag = TAG_DONE;
        tags[i].ti_Data = 0;

        priv->ap_DTO = NewDTObjectA(name, tags);
        if (priv->ap_DTO != NULL) {
            FFPLogDebug(host, "art: loaded via %s", (ULONG)(mem ?
                (STRPTR)"memory" : (STRPTR)"temp file"));
            break;
        }
        FFPLogDebug(host, "art: no picture datatype loaded %s (%lu bytes)"
            " from %s err=%ld", (ULONG)(pic->fp_Mime != NULL ?
            pic->fp_Mime : (STRPTR)"image"), pic->fp_Size,
            (ULONG)(mem ? (STRPTR)"memory" : (STRPTR)"temp file"),
            DOSBase != NULL ? IoErr() : 0L);
        AartDeleteTemp(priv);
    }
    if (priv->ap_DTO == NULL) {
        return FALSE;
    }

    /* Remap / convert to the screen now (we are on a Process). */
    gpl.MethodID = DTM_PROCLAYOUT;
    gpl.gpl_GInfo = NULL;
    gpl.gpl_Initial = 1;
    (void)DoDTMethodA(priv->ap_DTO, NULL, NULL, (Msg)&gpl);

    /* The file is read by now; a datatype keeping it open defers this. */
    if (priv->ap_TempPending &&
        DeleteFile((STRPTR)priv->ap_TempName)) {
        priv->ap_TempPending = 0;
    }

    bm = NULL;
    bmh = NULL;
    gtags[0].ti_Tag = PDTA_DestBitMap;
    gtags[0].ti_Data = (ULONG)&bm;
    gtags[1].ti_Tag = PDTA_BitMapHeader;
    gtags[1].ti_Data = (ULONG)&bmh;
    gtags[2].ti_Tag = TAG_DONE;
    gtags[2].ti_Data = 0;
    (void)GetDTAttrsA(priv->ap_DTO, gtags);
    if (bm == NULL) {
        /* Pre-V43 picture.datatype: PDTA_BitMap after layout. */
        gtags[0].ti_Tag = PDTA_BitMap;
        (void)GetDTAttrsA(priv->ap_DTO, gtags);
    }
    if (bm == NULL || bmh == NULL || bmh->bmh_Width == 0 ||
        bmh->bmh_Height == 0 || bmh->bmh_Width > AART_MAX_DIM ||
        bmh->bmh_Height > AART_MAX_DIM) {
        FFPLogDebug(host, "art: datatype gave no usable bitmap");
        AartFreeArt(priv);
        return FALSE;
    }
    priv->ap_DTScreen = scr;
    priv->ap_SrcBM = bm;
    priv->ap_SrcW = bmh->bmh_Width;
    priv->ap_SrcH = bmh->bmh_Height;
    FFPLogDebug(host, "art: decoded %ldx%ld %s via datatypes (%s)",
        (LONG)priv->ap_SrcW, (LONG)priv->ap_SrcH,
        (ULONG)(pic->fp_Mime != NULL ? pic->fp_Mime : (STRPTR)"image"),
        (ULONG)(mem ? "memory" : "T: file"));
    return TRUE;
}

/* Scale the decoded art to w x h into a friend of the window bitmap. */
static struct BitMap *
AartScale(struct AartPriv *priv, WORD w, WORD h)
{
    struct BitScaleArgs bsa;
    struct BitMap *dst;
    struct BitMap *fr;
    ULONG depth;

    depth = GetBitMapAttr(priv->ap_SrcBM, BMA_DEPTH);
    fr = priv->ap_RP.BitMap;
    if (fr != NULL && GetBitMapAttr(fr, BMA_DEPTH) != depth) {
        fr = NULL;
    }
    dst = AllocBitMap((ULONG)w, (ULONG)h, depth, BMF_CLEAR, fr);
    if (dst == NULL) {
        return NULL;
    }
    FFFillBytes((APTR)&bsa, sizeof(bsa), 0);
    bsa.bsa_SrcX = 0;
    bsa.bsa_SrcY = 0;
    bsa.bsa_SrcWidth = priv->ap_SrcW;
    bsa.bsa_SrcHeight = priv->ap_SrcH;
    bsa.bsa_XSrcFactor = priv->ap_SrcW;
    bsa.bsa_YSrcFactor = priv->ap_SrcH;
    bsa.bsa_DestX = 0;
    bsa.bsa_DestY = 0;
    bsa.bsa_XDestFactor = (UWORD)w;
    bsa.bsa_YDestFactor = (UWORD)h;
    bsa.bsa_SrcBitMap = priv->ap_SrcBM;
    bsa.bsa_DestBitMap = dst;
    BitMapScale(&bsa);
    return dst;
}

static void
AartBlit(struct AartPriv *priv)
{
    if (priv->ap_ArtBM != NULL) {
        BltBitMapRastPort(priv->ap_ArtBM, 0, 0, &priv->ap_RP,
            priv->ap_ArtX, priv->ap_ArtY, priv->ap_ArtW, priv->ap_ArtH,
            0xC0);
    }
}

/* ------------------------------------------------------------------ */
/* Layout                                                               */
/* ------------------------------------------------------------------ */

/*
 * Place art and scope from the current box and window size, clear the
 * box to pen 0 and draw the art. Needs the target (ap_HaveRP).
 */
static void
AartLayout(struct FFInstance *inst, struct AartPriv *priv)
{
    struct Window *w;
    WORD bx;
    WORD by;
    LONG bw;
    LONG bh;
    LONG aw;
    LONG ah;
    BOOL centre;

    w = priv->ap_Window;
    priv->ap_LaidSeq = priv->ap_DestSeq;
    if (w != NULL) {
        priv->ap_WinW = w->Width;
        priv->ap_WinH = w->Height;
    }
    centre = FALSE;
    if (priv->ap_HaveDest) {
        bx = priv->ap_DestX;
        by = priv->ap_DestY;
        bw = (LONG)priv->ap_DestW;
        bh = (LONG)priv->ap_DestH;
        centre = TRUE;
    } else if (w != NULL) {
        bx = (WORD)(w->BorderLeft + 6);
        by = (WORD)(w->BorderTop + 4);
        bw = (LONG)w->Width - (LONG)w->BorderLeft -
            (LONG)w->BorderRight - 12L;
        bh = (LONG)priv->ap_Height;
    } else {
        bx = 0;
        by = 0;
        bw = 320L;
        bh = (LONG)priv->ap_Height;
    }
    if (bh < 16L) {
        bh = 16L;
    }

    AartFreeScaled(priv);
    aw = 0;
    ah = 0;
    if (priv->ap_SrcBM != NULL && bw > 0) {
        /* Box height, aspect kept, at most half the box width. */
        ah = bh;
        aw = ((LONG)priv->ap_SrcW * ah) / (LONG)priv->ap_SrcH;
        if (aw > bw / 2L) {
            aw = bw / 2L;
            ah = ((LONG)priv->ap_SrcH * aw) / (LONG)priv->ap_SrcW;
        }
        if (aw < AART_MIN || ah < AART_MIN) {
            aw = 0;
        }
    }
    if (aw > 0) {
        priv->ap_ArtBM = AartScale(priv, (WORD)aw, (WORD)ah);
        if (priv->ap_ArtBM == NULL) {
            if (!priv->ap_ScaleWarned) {
                priv->ap_ScaleWarned = 1;
                FFPLogWarn(inst->fi_Host, "art: no memory for %ldx%ld"
                    " scaled art", aw, ah);
            }
            aw = 0;
        } else {
            FFPLogDebug(inst->fi_Host, "art: %ldx%ld scaled to %ldx%ld",
                (LONG)priv->ap_SrcW, (LONG)priv->ap_SrcH, aw, ah);
        }
    }
    if (aw > 0) {
        priv->ap_ArtX = bx;
        priv->ap_ArtY = (WORD)(by + (bh - ah) / 2L);
        priv->ap_ArtW = (WORD)aw;
        priv->ap_ArtH = (WORD)ah;
        /* Art column + gap; the scope box clears the rest. */
        SetDrMd(&priv->ap_RP, JAM1);
        SetAPen(&priv->ap_RP, SCOPE_PEN_BG);
        RectFill(&priv->ap_RP, bx, by, bx + (WORD)aw + AART_GAP - 1,
            by + (WORD)bh - 1);
        AartBlit(priv);
        FFScopeSetBox(&priv->ap_Scope, &priv->ap_RP,
            (WORD)(bx + (WORD)aw + AART_GAP), by,
            bw - aw - (LONG)AART_GAP, bh, centre);
    } else {
        FFScopeSetBox(&priv->ap_Scope, &priv->ap_RP, bx, by, bw, bh,
            centre);
    }
    priv->ap_PushCount = 0;
}

/* ------------------------------------------------------------------ */
/* Configure / Push / Close                                             */
/* ------------------------------------------------------------------ */

static LONG FF_PLUGIN_ENTRY
AartConfigure(struct FFInstance *inst, struct TagItem *tags)
{
    struct AartPriv *priv;
    struct TagItem *ti;
    struct Window *w;
    struct RastPort *rp;
    struct FFPicture *pic;

    if (inst == NULL || inst->fi_Private == NULL) {
        return -1;
    }
    priv = (struct AartPriv *)inst->fi_Private;
    if (tags == NULL) {
        return 0;
    }
    /* Present = this is the picture (NULL: none); absent = unchanged. */
    ti = FindTagItem(FFMT_Picture, tags);
    if (ti != NULL) {
        pic = (struct FFPicture *)ti->ti_Data;
        if (pic != NULL && (pic->fp_Data == NULL || pic->fp_Size == 0)) {
            pic = NULL;
        }
        if (pic != priv->ap_Pic) {
            priv->ap_Pic = pic;
            priv->ap_PicSeq++;
            FFPLogDebug(inst->fi_Host, "art: picture %s (%lu bytes)",
                (ULONG)(pic == NULL ? (STRPTR)"none" : (pic->fp_Mime != NULL ?
                pic->fp_Mime : (STRPTR)"unknown type")),
                pic != NULL ? pic->fp_Size : 0UL);
        }
    }
    if (FindTagItem(FFMT_DestWidth, tags) != NULL &&
        FindTagItem(FFMT_DestHeight, tags) != NULL) {
        priv->ap_DestX = (WORD)GetTagData(FFMT_DestX, 0UL, tags);
        priv->ap_DestY = (WORD)GetTagData(FFMT_DestY, 0UL, tags);
        priv->ap_DestW = (WORD)GetTagData(FFMT_DestWidth, 0UL, tags);
        priv->ap_DestH = (WORD)GetTagData(FFMT_DestHeight, 0UL, tags);
        priv->ap_HaveDest = (UBYTE)(priv->ap_DestW > 0 &&
            priv->ap_DestH > 0);
        priv->ap_DestSeq++;
    }
    if (FindTagItem(FFMT_Window, tags) == NULL &&
        FindTagItem(FFMT_RastPort, tags) == NULL) {
        /* Box-only retarget (not locked): the next Push lays out. */
        return 0;
    }
    /* Target change: under p_TargetLock, so Push is not running. */
    if (GetTagData(FFT_Detach, FALSE, tags)) {
        /*
         * The window is closing (iconify). Drop the art too: its pens
         * belong to a screen that may close before we are reattached.
         * The picture stays valid, so reattaching decodes it again.
         */
        AartFreeArt(priv);
        priv->ap_PicSeq++;
        priv->ap_HaveRP = 0;
        priv->ap_Window = NULL;
        priv->ap_Scope.sc_Drawn = 0;
        return 0;
    }
    w = (struct Window *)GetTagData(FFMT_Window, 0UL, tags);
    rp = (struct RastPort *)GetTagData(FFMT_RastPort, 0UL, tags);
    if (rp == NULL && w != NULL) {
        rp = w->RPort;
    }
    if (rp == NULL) {
        return -1;
    }
    if (priv->ap_DTO != NULL &&
        (w == NULL || w->WScreen != priv->ap_DTScreen)) {
        /* Remapped for another screen: decode again on the next Push. */
        AartFreeArt(priv);
        priv->ap_PicSeq++;
    }
    priv->ap_Window = w;
    /* Own copy so pen / draw-mode changes never disturb the app. */
    CopyMem((APTR)rp, (APTR)&priv->ap_RP, sizeof(struct RastPort));
    priv->ap_HaveRP = 1;
    priv->ap_Height = (UWORD)GetTagData(FFMT_VisualHeight, 64UL, tags);
    if (priv->ap_Height < 16) {
        priv->ap_Height = 16;
    }
    /* Like scope.visual: lay out (and clear) now; no decoding here. */
    AartLayout(inst, priv);
    return 0;
}

static LONG FF_PLUGIN_ENTRY
AartPush(struct FFInstance *inst, struct FFBuffer *buf)
{
    struct AartPriv *priv;
    ULONG frames;
    ULONG seq;

    if (inst == NULL || inst->fi_Private == NULL || buf == NULL ||
        buf->fb_Data == NULL) {
        return 0;
    }
    priv = (struct AartPriv *)inst->fi_Private;
    if (!priv->ap_HaveRP || buf->fb_Audio.af_Channels != 2) {
        return 0;
    }
    seq = priv->ap_PicSeq;
    if (seq != priv->ap_PicDone) {
        /* New picture or new screen: decode here, on our Process. */
        priv->ap_PicDone = seq;
        AartFreeArt(priv);
        if (priv->ap_Pic != NULL) {
            (void)AartDecode(inst, priv);
        }
        AartLayout(inst, priv);
    } else if (priv->ap_DestSeq != priv->ap_LaidSeq ||
        (priv->ap_Window != NULL &&
         (priv->ap_Window->Width != priv->ap_WinW ||
          priv->ap_Window->Height != priv->ap_WinH))) {
        AartLayout(inst, priv);
    } else if (priv->ap_ArtBM != NULL &&
        ++priv->ap_PushCount >= AART_REBLIT) {
        /* Cheap: heals damage from windows dragged across the art. */
        priv->ap_PushCount = 0;
        AartBlit(priv);
    }
    frames = buf->fb_Size / 4UL;
    if (frames < 2) {
        return 0;
    }
    FFScopeDraw(&priv->ap_Scope, &priv->ap_RP, (const WORD *)buf->fb_Data,
        frames);
    return 0;
}

static void FF_PLUGIN_ENTRY
AartClose(struct FFInstance *inst)
{
    struct FFHost *host;

    if (inst == NULL) {
        return;
    }
    host = inst->fi_Host;
    if (inst->fi_Private != NULL) {
        AartFreeArt((struct AartPriv *)inst->fi_Private);
        host->fh_Free(inst->fi_Private, sizeof(struct AartPriv));
    }
    host->fh_Free(inst, sizeof(struct FFInstance));
    if (AartLibRef > 0) {
        AartLibRef--;
        if (AartLibRef == 0) {
            AartCloseLibs(host);
        }
    }
}
