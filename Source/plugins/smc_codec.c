/*
 * SPDX-License-Identifier: BSD-2-Clause
 * SPDX-FileCopyrightText: Copyright 2026 amigazen project
 *
 * smc.codec - QuickTime SMC ('smc ') video decoder plugin.
 */

#include <exec/types.h>
#include <exec/memory.h>
#include <proto/exec.h>
#include <proto/utility.h>

#include <libraries/ffplugin.h>
#include <libraries/fastforward.h>
#include <fastforward/ff_string.h>

#include "cyberavi/smc_dec.h"
#include "cyberavi/qt_color.h"

/*
 * SCOPTIONS sets UTILLIB, so 32-bit frame-size math lowers to
 * utility.library pragma calls reading a global UtilityBase, and
 * Configure() calls GetTagData. LoadSeg plugins own and refcount their
 * own UtilityBase, lazy-opened on the first instance.
 */
struct Library *UtilityBase = NULL;
static UWORD SmcUtilityRefCount = 0;

struct SmcCodecPriv {
    struct FFVideoFormat  sc_In;
    UBYTE                 sc_HaveFormat;
    UBYTE                 sc_OutputChunky8;
    UBYTE                 sc_Pad[2];
    struct SmcState       sc_State;
    UBYTE                *sc_Frame;
    ULONG                 sc_FrameBytes;
    UBYTE                 sc_Palette[256 * 3];
};

static CONST_STRPTR SmcTypes[] = { "smc ", NULL };

const UBYTE version[] = "$VER: smc.codec 0.1 (FastForward)";

static LONG FF_PLUGIN_ENTRY SmcProbe(struct FFHost *host,
    struct FFProbe *probe);
static struct FFInstance *FF_PLUGIN_ENTRY SmcOpen(struct FFHost *host);
static LONG FF_PLUGIN_ENTRY SmcConfigure(struct FFInstance *inst,
    struct TagItem *tags);
static LONG FF_PLUGIN_ENTRY SmcPush(struct FFInstance *inst,
    struct FFBuffer *buf);
static LONG FF_PLUGIN_ENTRY SmcPull(struct FFInstance *inst,
    struct FFBuffer *buf);
static void FF_PLUGIN_ENTRY SmcClose(struct FFInstance *inst);

struct FFPlugin SmcCodecPlugin = {
    FF_PLUGIN_HEADER("org.amigazen.smc.codec", FFK_CODEC,
                     FFC_VIDEO | FFC_REENTRANT, 0, 1),
    "QuickTime SMC video decoder",
    SmcTypes,
    SmcProbe, SmcOpen, SmcConfigure,
    SmcPush, SmcPull, SmcClose,
    NULL, NULL, NULL, NULL
};

static LONG FF_PLUGIN_ENTRY
SmcProbe(struct FFHost *host, struct FFProbe *probe)
{
    (void)host;
    (void)probe;
    return 0;
}

static struct FFInstance *FF_PLUGIN_ENTRY
SmcOpen(struct FFHost *host)
{
    struct FFInstance *in;
    struct SmcCodecPriv *priv;

    if (host == NULL) {
        return NULL;
    }
    if (SmcUtilityRefCount == 0) {
        UtilityBase = (struct Library *)host->fh_OpenLibrary(
            (CONST_STRPTR)"utility.library", 37);
        if (UtilityBase == NULL) {
            return NULL;
        }
    }
    priv = (struct SmcCodecPriv *)host->fh_Alloc(
        sizeof(struct SmcCodecPriv), MEMF_CLEAR | MEMF_ANY);
    if (priv == NULL) {
        if (SmcUtilityRefCount == 0 && UtilityBase != NULL) {
            host->fh_CloseLibrary((APTR)UtilityBase);
            UtilityBase = NULL;
        }
        return NULL;
    }
    in = (struct FFInstance *)host->fh_Alloc(sizeof(struct FFInstance),
        MEMF_CLEAR | MEMF_ANY);
    if (in == NULL) {
        host->fh_Free(priv, sizeof(struct SmcCodecPriv));
        if (SmcUtilityRefCount == 0 && UtilityBase != NULL) {
            host->fh_CloseLibrary((APTR)UtilityBase);
            UtilityBase = NULL;
        }
        return NULL;
    }
    SmcInit(&priv->sc_State);
    QtBuild332Palette(priv->sc_Palette);
    in->fi_Host = host;
    in->fi_Plugin = &SmcCodecPlugin;
    in->fi_Private = priv;
    SmcUtilityRefCount++;
    return in;
}

static LONG FF_PLUGIN_ENTRY
SmcConfigure(struct FFInstance *inst, struct TagItem *tags)
{
    struct SmcCodecPriv *priv;
    ULONG caps;
    ULONG pref;

    if (inst == NULL || inst->fi_Private == NULL) {
        return -1;
    }
    priv = (struct SmcCodecPriv *)inst->fi_Private;
    caps = GetTagData(FFT_DecodeVideoCaps, FFVCF_RGB24, tags);
    pref = GetTagData(FFT_DecodePreferredFormat, FFVF_RGB24, tags);
    if ((caps & FFVCF_CHUNKY8) != 0 && pref == FFVF_CHUNKY8) {
        priv->sc_OutputChunky8 = 1;
    } else {
        priv->sc_OutputChunky8 = 0;
    }
    return 0;
}

static LONG FF_PLUGIN_ENTRY
SmcPush(struct FFInstance *inst, struct FFBuffer *buf)
{
    struct SmcCodecPriv *priv;
    struct FFHost *host;
    ULONG width;
    ULONG height;
    ULONG need;
    LONG rc;
    ULONG x;
    ULONG y;
    UBYTE *dst;
    const UBYTE *src;

    if (inst == NULL || inst->fi_Private == NULL || buf == NULL) {
        return -1;
    }
    priv = (struct SmcCodecPriv *)inst->fi_Private;
    host = inst->fi_Host;
    if (buf->fb_Type == FFBT_PACKET) {
        CopyMem((APTR)&buf->fb_Video, (APTR)&priv->sc_In,
            sizeof(struct FFVideoFormat));
        priv->sc_HaveFormat = 1;
    }
    width = priv->sc_In.vf_Width;
    height = priv->sc_In.vf_Height;
    if (width == 0 || height == 0 || buf->fb_Data == NULL ||
        buf->fb_Size == 0) {
        return 0;
    }
    need = width * height;
    if (priv->sc_Frame == NULL || priv->sc_FrameBytes != need) {
        if (priv->sc_Frame != NULL) {
            host->fh_Free(priv->sc_Frame, priv->sc_FrameBytes);
        }
        priv->sc_Frame = (UBYTE *)host->fh_Alloc(need, MEMF_ANY);
        if (priv->sc_Frame == NULL) {
            return -1;
        }
        priv->sc_FrameBytes = need;
    }
    rc = SmcDecode((const UBYTE *)buf->fb_Data, buf->fb_Size,
        priv->sc_Frame, width, height, &priv->sc_State);
    if (rc != 0) {
        return rc;
    }
    if (priv->sc_OutputChunky8 == 0) {
        ULONG rgb_need;
        UBYTE *rgb;
        UBYTE *chunky;

        rgb_need = width * height * 3UL;
        chunky = priv->sc_Frame;
        rgb = (UBYTE *)host->fh_Alloc(rgb_need, MEMF_ANY);
        if (rgb == NULL) {
            return -1;
        }
        src = chunky;
        dst = rgb;
        for (y = 0; y < height; y++) {
            for (x = 0; x < width; x++) {
                UBYTE idx;
                UBYTE *pal;

                idx = src[x];
                pal = priv->sc_Palette + (ULONG)idx * 3UL;
                dst[x * 3 + 0] = pal[0];
                dst[x * 3 + 1] = pal[1];
                dst[x * 3 + 2] = pal[2];
            }
            src += width;
            dst += width * 3UL;
        }
        host->fh_Free(chunky, priv->sc_FrameBytes);
        priv->sc_Frame = rgb;
        priv->sc_FrameBytes = rgb_need;
    }
    return 0;
}

static LONG FF_PLUGIN_ENTRY
SmcPull(struct FFInstance *inst, struct FFBuffer *buf)
{
    struct SmcCodecPriv *priv;

    if (inst == NULL || inst->fi_Private == NULL || buf == NULL) {
        return -1;
    }
    priv = (struct SmcCodecPriv *)inst->fi_Private;
    if (priv->sc_Frame == NULL || priv->sc_FrameBytes == 0) {
        return -1;
    }
    if (priv->sc_FrameBytes > buf->fb_Size) {
        return -1;
    }
    FFCopyBytes(priv->sc_Frame, buf->fb_Data, priv->sc_FrameBytes);
    buf->fb_Size = priv->sc_FrameBytes;
    buf->fb_Type = FFBT_VIDEO;
    buf->fb_Flags = 0;
    CopyMem((APTR)&priv->sc_In, (APTR)&buf->fb_Video,
        sizeof(struct FFVideoFormat));
    if (priv->sc_OutputChunky8 != 0) {
        buf->fb_Video.vf_PixelFormat = FFVF_CHUNKY8;
        buf->fb_Video.vf_Stride = priv->sc_In.vf_Width;
        buf->fb_Palette.vp_Data = (APTR)priv->sc_Palette;
        buf->fb_Palette.vp_EntryCount = 256UL;
        buf->fb_Palette.vp_Flags = 0;
    } else {
        buf->fb_Video.vf_PixelFormat = FFVF_RGB24;
        buf->fb_Video.vf_Stride = priv->sc_In.vf_Width * 3UL;
        buf->fb_Palette.vp_Data = NULL;
        buf->fb_Palette.vp_EntryCount = 0;
        buf->fb_Palette.vp_Flags = 0;
    }
    return 0;
}

static void FF_PLUGIN_ENTRY
SmcClose(struct FFInstance *inst)
{
    struct SmcCodecPriv *priv;
    struct FFHost *host;

    if (inst == NULL) {
        return;
    }
    host = inst->fi_Host;
    priv = (struct SmcCodecPriv *)inst->fi_Private;
    if (priv != NULL) {
        if (priv->sc_Frame != NULL) {
            host->fh_Free(priv->sc_Frame, priv->sc_FrameBytes);
        }
        host->fh_Free(priv, sizeof(struct SmcCodecPriv));
    }
    host->fh_Free(inst, sizeof(struct FFInstance));
    if (SmcUtilityRefCount > 0) {
        SmcUtilityRefCount--;
        if (SmcUtilityRefCount == 0 && UtilityBase != NULL) {
            host->fh_CloseLibrary((APTR)UtilityBase);
            UtilityBase = NULL;
        }
    }
}
