/*
 * SPDX-License-Identifier: BSD-2-Clause
 * SPDX-FileCopyrightText: Copyright 2026 amigazen project
 *
 * rpza.codec - QuickTime RPZA ('rpza') video decoder plugin.
 */

#include <exec/types.h>
#include <exec/memory.h>
#include <proto/exec.h>
#include <proto/utility.h>

#include <libraries/ffplugin.h>
#include <libraries/fastforward.h>
#include <fastforward/ff_string.h>

#include "cyberavi/rpza_dec.h"
#include "cyberavi/qt_color.h"

#define RPZA_FOURCC  0x72707A61UL   /* 'rpza' */

/*
 * SCOPTIONS for the plugins folder sets UTILLIB, so SAS/C lowers the
 * 32-bit frame-size multiplies (width * height) to utility.library
 * pragma calls that read a global UtilityBase; Configure() also calls
 * GetTagData. LoadSeg plugins get no C startup, so the codec owns its
 * own UtilityBase, lazy-opened on the first instance and refcounted.
 */
struct Library *UtilityBase = NULL;
static UWORD RpzaUtilityRefCount = 0;

struct RpzaCodecPriv {
    struct FFVideoFormat  rp_In;
    UBYTE                 rp_HaveFormat;
    UBYTE                 rp_OutputChunky8;
    UBYTE                 rp_Pad[2];
    ULONG                 rp_DecodeCaps;
    UBYTE                *rp_Frame;
    ULONG                 rp_FrameBytes;
    UBYTE                 rp_Palette[256 * 3];
};

static CONST_STRPTR RpzaTypes[] = { "rpza", NULL };

const UBYTE version[] = "$VER: rpza.codec 0.1 (FastForward)";

static LONG FF_PLUGIN_ENTRY RpzaProbe(struct FFHost *host,
    struct FFProbe *probe);
static struct FFInstance *FF_PLUGIN_ENTRY RpzaOpen(struct FFHost *host);
static LONG FF_PLUGIN_ENTRY RpzaConfigure(struct FFInstance *inst,
    struct TagItem *tags);
static LONG FF_PLUGIN_ENTRY RpzaPush(struct FFInstance *inst,
    struct FFBuffer *buf);
static LONG FF_PLUGIN_ENTRY RpzaPull(struct FFInstance *inst,
    struct FFBuffer *buf);
static void FF_PLUGIN_ENTRY RpzaClose(struct FFInstance *inst);

struct FFPlugin RpzaCodecPlugin = {
    FF_PLUGIN_HEADER("org.amigazen.rpza.codec", FFK_CODEC,
                     FFC_VIDEO | FFC_REENTRANT, 0, 1),
    "QuickTime RPZA video decoder",
    RpzaTypes,
    RpzaProbe, RpzaOpen, RpzaConfigure,
    RpzaPush, RpzaPull, RpzaClose,
    NULL, NULL, NULL, NULL
};

static LONG FF_PLUGIN_ENTRY
RpzaProbe(struct FFHost *host, struct FFProbe *probe)
{
    (void)host;
    (void)probe;
    return 0;
}

static struct FFInstance *FF_PLUGIN_ENTRY
RpzaOpen(struct FFHost *host)
{
    struct FFInstance *in;
    struct RpzaCodecPriv *priv;

    if (host == NULL) {
        return NULL;
    }
    if (RpzaUtilityRefCount == 0) {
        UtilityBase = (struct Library *)host->fh_OpenLibrary(
            (CONST_STRPTR)"utility.library", 37);
        if (UtilityBase == NULL) {
            return NULL;
        }
    }
    priv = (struct RpzaCodecPriv *)host->fh_Alloc(
        sizeof(struct RpzaCodecPriv), MEMF_CLEAR | MEMF_ANY);
    if (priv == NULL) {
        if (RpzaUtilityRefCount == 0 && UtilityBase != NULL) {
            host->fh_CloseLibrary((APTR)UtilityBase);
            UtilityBase = NULL;
        }
        return NULL;
    }
    in = (struct FFInstance *)host->fh_Alloc(sizeof(struct FFInstance),
        MEMF_CLEAR | MEMF_ANY);
    if (in == NULL) {
        host->fh_Free(priv, sizeof(struct RpzaCodecPriv));
        if (RpzaUtilityRefCount == 0 && UtilityBase != NULL) {
            host->fh_CloseLibrary((APTR)UtilityBase);
            UtilityBase = NULL;
        }
        return NULL;
    }
    QtBuild332Palette(priv->rp_Palette);
    in->fi_Host = host;
    in->fi_Plugin = &RpzaCodecPlugin;
    in->fi_Private = priv;
    RpzaUtilityRefCount++;
    return in;
}

static LONG FF_PLUGIN_ENTRY
RpzaConfigure(struct FFInstance *inst, struct TagItem *tags)
{
    struct RpzaCodecPriv *priv;
    ULONG caps;
    ULONG pref;

    if (inst == NULL || inst->fi_Private == NULL) {
        return -1;
    }
    priv = (struct RpzaCodecPriv *)inst->fi_Private;
    caps = GetTagData(FFT_DecodeVideoCaps, FFVCF_RGB24, tags);
    pref = GetTagData(FFT_DecodePreferredFormat, FFVF_RGB24, tags);
    priv->rp_DecodeCaps = caps;
    if ((caps & FFVCF_CHUNKY8) != 0 && pref == FFVF_CHUNKY8) {
        priv->rp_OutputChunky8 = 1;
    } else {
        priv->rp_OutputChunky8 = 0;
    }
    return 0;
}

static LONG FF_PLUGIN_ENTRY
RpzaPush(struct FFInstance *inst, struct FFBuffer *buf)
{
    struct RpzaCodecPriv *priv;
    struct FFHost *host;
    ULONG width;
    ULONG height;
    ULONG need;
    LONG rc;

    if (inst == NULL || inst->fi_Private == NULL || buf == NULL) {
        return -1;
    }
    priv = (struct RpzaCodecPriv *)inst->fi_Private;
    host = inst->fi_Host;
    if (buf->fb_Type == FFBT_PACKET) {
        CopyMem((APTR)&buf->fb_Video, (APTR)&priv->rp_In,
            sizeof(struct FFVideoFormat));
        priv->rp_HaveFormat = 1;
    }
    width = priv->rp_In.vf_Width;
    height = priv->rp_In.vf_Height;
    if (width == 0 || height == 0 || buf->fb_Data == NULL ||
        buf->fb_Size == 0) {
        return 0;
    }
    if (priv->rp_OutputChunky8 != 0) {
        need = width * height;
    } else {
        need = width * height * 3UL;
    }
    if (priv->rp_Frame == NULL || priv->rp_FrameBytes != need) {
        if (priv->rp_Frame != NULL) {
            host->fh_Free(priv->rp_Frame, priv->rp_FrameBytes);
        }
        priv->rp_Frame = (UBYTE *)host->fh_Alloc(need, MEMF_ANY);
        if (priv->rp_Frame == NULL) {
            return -1;
        }
        priv->rp_FrameBytes = need;
    }
    if (priv->rp_OutputChunky8 != 0) {
        rc = RpzaDecode332((const UBYTE *)buf->fb_Data, buf->fb_Size,
            priv->rp_Frame, width, height);
    } else {
        rc = RpzaDecodeRgb((const UBYTE *)buf->fb_Data, buf->fb_Size,
            priv->rp_Frame, width, height);
    }
    return rc;
}

static LONG FF_PLUGIN_ENTRY
RpzaPull(struct FFInstance *inst, struct FFBuffer *buf)
{
    struct RpzaCodecPriv *priv;

    if (inst == NULL || inst->fi_Private == NULL || buf == NULL) {
        return -1;
    }
    priv = (struct RpzaCodecPriv *)inst->fi_Private;
    if (priv->rp_Frame == NULL || priv->rp_FrameBytes == 0) {
        return -1;
    }
    if (priv->rp_FrameBytes > buf->fb_Size) {
        return -1;
    }
    FFCopyBytes(priv->rp_Frame, buf->fb_Data, priv->rp_FrameBytes);
    buf->fb_Size = priv->rp_FrameBytes;
    buf->fb_Type = FFBT_VIDEO;
    buf->fb_Flags = 0;
    CopyMem((APTR)&priv->rp_In, (APTR)&buf->fb_Video,
        sizeof(struct FFVideoFormat));
    if (priv->rp_OutputChunky8 != 0) {
        buf->fb_Video.vf_PixelFormat = FFVF_CHUNKY8;
        buf->fb_Video.vf_Stride = priv->rp_In.vf_Width;
        buf->fb_Palette.vp_Data = (APTR)priv->rp_Palette;
        buf->fb_Palette.vp_EntryCount = 256UL;
        buf->fb_Palette.vp_Flags = 0;
    } else {
        buf->fb_Video.vf_PixelFormat = FFVF_RGB24;
        buf->fb_Video.vf_Stride = priv->rp_In.vf_Width * 3UL;
        buf->fb_Palette.vp_Data = NULL;
        buf->fb_Palette.vp_EntryCount = 0;
        buf->fb_Palette.vp_Flags = 0;
    }
    return 0;
}

static void FF_PLUGIN_ENTRY
RpzaClose(struct FFInstance *inst)
{
    struct RpzaCodecPriv *priv;
    struct FFHost *host;

    if (inst == NULL) {
        return;
    }
    host = inst->fi_Host;
    priv = (struct RpzaCodecPriv *)inst->fi_Private;
    if (priv != NULL) {
        if (priv->rp_Frame != NULL) {
            host->fh_Free(priv->rp_Frame, priv->rp_FrameBytes);
        }
        host->fh_Free(priv, sizeof(struct RpzaCodecPriv));
    }
    host->fh_Free(inst, sizeof(struct FFInstance));
    if (RpzaUtilityRefCount > 0) {
        RpzaUtilityRefCount--;
        if (RpzaUtilityRefCount == 0 && UtilityBase != NULL) {
            host->fh_CloseLibrary((APTR)UtilityBase);
            UtilityBase = NULL;
        }
    }
}
