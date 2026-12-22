/*
 * SPDX-License-Identifier: BSD-2-Clause
 * SPDX-FileCopyrightText: Copyright 2026 amigazen project
 *
 * qtrle.codec - QuickTime RLE ('rle ') video decoder plugin.
 */

#include <exec/types.h>
#include <exec/memory.h>
#include <proto/exec.h>
#include <proto/utility.h>

#include <libraries/ffplugin.h>
#include <libraries/fastforward.h>
#include <fastforward/ff_string.h>

#include "cyberavi/qtrle_dec.h"
#include "cyberavi/qt_color.h"

/*
 * SCOPTIONS sets UTILLIB, so 32-bit frame-size math lowers to
 * utility.library pragma calls reading a global UtilityBase, and
 * Configure() calls GetTagData. LoadSeg plugins own and refcount their
 * own UtilityBase, lazy-opened on the first instance.
 */
struct Library *UtilityBase = NULL;
static UWORD QtrleUtilityRefCount = 0;

struct QtrleCodecPriv {
    struct FFVideoFormat  qc_In;
    UBYTE                 qc_HaveFormat;
    UBYTE                 qc_OutputChunky8;
    UBYTE                 qc_Depth;
    UBYTE                 qc_Pad;
    UBYTE                *qc_Frame;
    ULONG                 qc_FrameBytes;
    UBYTE                 qc_Palette[256 * 3];
};

static CONST_STRPTR QtrleTypes[] = { "rle ", NULL };

const UBYTE version[] = "$VER: qtrle.codec 0.1 (FastForward)";

static LONG FF_PLUGIN_ENTRY QtrleProbe(struct FFHost *host,
    struct FFProbe *probe);
static struct FFInstance *FF_PLUGIN_ENTRY QtrleOpen(struct FFHost *host);
static LONG FF_PLUGIN_ENTRY QtrleConfigure(struct FFInstance *inst,
    struct TagItem *tags);
static LONG FF_PLUGIN_ENTRY QtrlePush(struct FFInstance *inst,
    struct FFBuffer *buf);
static LONG FF_PLUGIN_ENTRY QtrlePull(struct FFInstance *inst,
    struct FFBuffer *buf);
static void FF_PLUGIN_ENTRY QtrleClose(struct FFInstance *inst);

struct FFPlugin QtrleCodecPlugin = {
    FF_PLUGIN_HEADER("org.amigazen.qtrle.codec", FFK_CODEC,
                     FFC_VIDEO | FFC_REENTRANT, 0, 1),
    "QuickTime RLE video decoder",
    QtrleTypes,
    QtrleProbe, QtrleOpen, QtrleConfigure,
    QtrlePush, QtrlePull, QtrleClose,
    NULL, NULL, NULL, NULL
};

static LONG FF_PLUGIN_ENTRY
QtrleProbe(struct FFHost *host, struct FFProbe *probe)
{
    (void)host;
    (void)probe;
    return 0;
}

static struct FFInstance *FF_PLUGIN_ENTRY
QtrleOpen(struct FFHost *host)
{
    struct FFInstance *in;
    struct QtrleCodecPriv *priv;

    if (host == NULL) {
        return NULL;
    }
    if (QtrleUtilityRefCount == 0) {
        UtilityBase = (struct Library *)host->fh_OpenLibrary(
            (CONST_STRPTR)"utility.library", 37);
        if (UtilityBase == NULL) {
            return NULL;
        }
    }
    priv = (struct QtrleCodecPriv *)host->fh_Alloc(
        sizeof(struct QtrleCodecPriv), MEMF_CLEAR | MEMF_ANY);
    if (priv == NULL) {
        if (QtrleUtilityRefCount == 0 && UtilityBase != NULL) {
            host->fh_CloseLibrary((APTR)UtilityBase);
            UtilityBase = NULL;
        }
        return NULL;
    }
    in = (struct FFInstance *)host->fh_Alloc(sizeof(struct FFInstance),
        MEMF_CLEAR | MEMF_ANY);
    if (in == NULL) {
        host->fh_Free(priv, sizeof(struct QtrleCodecPriv));
        if (QtrleUtilityRefCount == 0 && UtilityBase != NULL) {
            host->fh_CloseLibrary((APTR)UtilityBase);
            UtilityBase = NULL;
        }
        return NULL;
    }
    priv->qc_Depth = 8;
    QtBuild332Palette(priv->qc_Palette);
    in->fi_Host = host;
    in->fi_Plugin = &QtrleCodecPlugin;
    in->fi_Private = priv;
    QtrleUtilityRefCount++;
    return in;
}

static LONG FF_PLUGIN_ENTRY
QtrleConfigure(struct FFInstance *inst, struct TagItem *tags)
{
    struct QtrleCodecPriv *priv;
    ULONG caps;
    ULONG pref;

    if (inst == NULL || inst->fi_Private == NULL) {
        return -1;
    }
    priv = (struct QtrleCodecPriv *)inst->fi_Private;
    caps = GetTagData(FFT_DecodeVideoCaps, FFVCF_RGB24, tags);
    pref = GetTagData(FFT_DecodePreferredFormat, FFVF_RGB24, tags);
    if ((caps & FFVCF_CHUNKY8) != 0 && pref == FFVF_CHUNKY8) {
        priv->qc_OutputChunky8 = 1;
        priv->qc_Depth = 8;
    } else {
        priv->qc_OutputChunky8 = 0;
        priv->qc_Depth = 16;
    }
    return 0;
}

static LONG FF_PLUGIN_ENTRY
QtrlePush(struct FFInstance *inst, struct FFBuffer *buf)
{
    struct QtrleCodecPriv *priv;
    struct FFHost *host;
    ULONG width;
    ULONG height;
    ULONG need;
    LONG rc;

    if (inst == NULL || inst->fi_Private == NULL || buf == NULL) {
        return -1;
    }
    priv = (struct QtrleCodecPriv *)inst->fi_Private;
    host = inst->fi_Host;
    if (buf->fb_Type == FFBT_PACKET) {
        CopyMem((APTR)&buf->fb_Video, (APTR)&priv->qc_In,
            sizeof(struct FFVideoFormat));
        priv->qc_HaveFormat = 1;
        if (buf->fb_CodecSetup.cs_BlockAlign != 0) {
            priv->qc_Depth = (UBYTE)buf->fb_CodecSetup.cs_BlockAlign;
        }
    }
    width = priv->qc_In.vf_Width;
    height = priv->qc_In.vf_Height;
    if (width == 0 || height == 0 || buf->fb_Data == NULL ||
        buf->fb_Size == 0) {
        return 0;
    }
    if (priv->qc_OutputChunky8 != 0) {
        need = width * height;
    } else {
        need = width * height * 3UL;
    }
    if (priv->qc_Frame == NULL || priv->qc_FrameBytes != need) {
        if (priv->qc_Frame != NULL) {
            host->fh_Free(priv->qc_Frame, priv->qc_FrameBytes);
        }
        priv->qc_Frame = (UBYTE *)host->fh_Alloc(need, MEMF_ANY);
        if (priv->qc_Frame == NULL) {
            return -1;
        }
        priv->qc_FrameBytes = need;
    }
    if (priv->qc_Depth > 8) {
        /* 16/24/32-bit direct colour, to RGB332 chunky or RGB24. */
        rc = QtrleDecodeDirect((const UBYTE *)buf->fb_Data, buf->fb_Size,
            priv->qc_Frame, width, height, (ULONG)priv->qc_Depth,
            (priv->qc_OutputChunky8 != 0) ? 1UL : 3UL);
    } else if (priv->qc_OutputChunky8 != 0) {
        if (priv->qc_Depth <= 1) {
            rc = QtrleDecode1((const UBYTE *)buf->fb_Data, buf->fb_Size,
                priv->qc_Frame, width, height);
        } else if (priv->qc_Depth <= 4) {
            rc = QtrleDecode4((const UBYTE *)buf->fb_Data, buf->fb_Size,
                priv->qc_Frame, width, height);
        } else {
            rc = QtrleDecode8((const UBYTE *)buf->fb_Data, buf->fb_Size,
                priv->qc_Frame, width, height);
        }
    } else {
        rc = QtrleDecode16Rgb((const UBYTE *)buf->fb_Data, buf->fb_Size,
            priv->qc_Frame, width, height);
    }
    return rc;
}

static LONG FF_PLUGIN_ENTRY
QtrlePull(struct FFInstance *inst, struct FFBuffer *buf)
{
    struct QtrleCodecPriv *priv;

    if (inst == NULL || inst->fi_Private == NULL || buf == NULL) {
        return -1;
    }
    priv = (struct QtrleCodecPriv *)inst->fi_Private;
    if (priv->qc_Frame == NULL || priv->qc_FrameBytes == 0) {
        return -1;
    }
    if (priv->qc_FrameBytes > buf->fb_Size) {
        return -1;
    }
    FFCopyBytes(priv->qc_Frame, buf->fb_Data, priv->qc_FrameBytes);
    buf->fb_Size = priv->qc_FrameBytes;
    buf->fb_Type = FFBT_VIDEO;
    buf->fb_Flags = 0;
    CopyMem((APTR)&priv->qc_In, (APTR)&buf->fb_Video,
        sizeof(struct FFVideoFormat));
    if (priv->qc_OutputChunky8 != 0) {
        buf->fb_Video.vf_PixelFormat = FFVF_CHUNKY8;
        buf->fb_Video.vf_Stride = priv->qc_In.vf_Width;
        buf->fb_Palette.vp_Data = (APTR)priv->qc_Palette;
        buf->fb_Palette.vp_EntryCount = 256UL;
        buf->fb_Palette.vp_Flags = 0;
    } else {
        buf->fb_Video.vf_PixelFormat = FFVF_RGB24;
        buf->fb_Video.vf_Stride = priv->qc_In.vf_Width * 3UL;
        buf->fb_Palette.vp_Data = NULL;
        buf->fb_Palette.vp_EntryCount = 0;
        buf->fb_Palette.vp_Flags = 0;
    }
    return 0;
}

static void FF_PLUGIN_ENTRY
QtrleClose(struct FFInstance *inst)
{
    struct QtrleCodecPriv *priv;
    struct FFHost *host;

    if (inst == NULL) {
        return;
    }
    host = inst->fi_Host;
    priv = (struct QtrleCodecPriv *)inst->fi_Private;
    if (priv != NULL) {
        if (priv->qc_Frame != NULL) {
            host->fh_Free(priv->qc_Frame, priv->qc_FrameBytes);
        }
        host->fh_Free(priv, sizeof(struct QtrleCodecPriv));
    }
    host->fh_Free(inst, sizeof(struct FFInstance));
    if (QtrleUtilityRefCount > 0) {
        QtrleUtilityRefCount--;
        if (QtrleUtilityRefCount == 0 && UtilityBase != NULL) {
            host->fh_CloseLibrary((APTR)UtilityBase);
            UtilityBase = NULL;
        }
    }
}
