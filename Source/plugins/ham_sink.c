/*
 * SPDX-License-Identifier: BSD-2-Clause
 * SPDX-FileCopyrightText: Copyright 2026 amigazen project
 *
 * ham.sink - HAM6/HAM8 display sink for RGB24 frames (e.g. CDXL HAM).
 *
 * Accepts FFVF_RGB24 plus optional fb_Palette metadata, encodes through
 * the engine fh_HamEncodeRgb24 helper, then blits chunky HAM bytes via
 * WritePixelArray8 (RTG) or fh_C2PRender (planar HAM-depth targets).
 */

#include <exec/types.h>
#include <exec/memory.h>
#include <proto/exec.h>
#include <proto/graphics.h>
#include <proto/intuition.h>
#include <proto/utility.h>

#include <graphics/gfx.h>
#include <graphics/rastport.h>

#include <libraries/ffplugin.h>
#include <libraries/fastforward.h>
#include <fastforward/ff_c2p.h>

/*
 * SCOPTIONS sets UTILLIB, so 32-bit frame-size math lowers to
 * utility.library pragma calls reading a global UtilityBase, and
 * Configure() calls GetTagData. The sink owns its own UtilityBase,
 * lazy-opened on the first instance and refcounted across instances.
 */
struct Library *UtilityBase = NULL;
static UWORD HamSinkUtilityRefCount = 0;

struct HamSinkPriv {
    struct Window    *hs_Window;
    struct RastPort  *hs_RPort;
    struct BitMap    *hs_BitMap;
    LONG              hs_DestX;
    LONG              hs_DestY;
    ULONG             hs_DestWidth;
    ULONG             hs_DestHeight;
    struct RastPort   hs_TempRP;
    struct BitMap    *hs_TempBM;
    UWORD             hs_TempWidth;
    UWORD             hs_TempDepth;
    APTR              hs_C2P;
    APTR              hs_HamEnc;
    UBYTE            *hs_Chunky;
    ULONG             hs_ChunkyBytes;
    UBYTE            *hs_Rgb;
    ULONG             hs_RgbBytes;
    UWORD             hs_Width;
    UWORD             hs_Height;
    UBYTE             hs_UseRTG;
    UBYTE             hs_UseC2P;
    UBYTE             hs_HamDepth;
    UBYTE             hs_HaveSize;
    ULONG             hs_SinkCaps;
    ULONG             hs_PreferredFormat;
    struct BitMap    *hs_OffscreenBM;
    UWORD             hs_OffscreenW;
    UWORD             hs_OffscreenH;
    UWORD             hs_OffscreenDepth;
};

const UBYTE version[] = "$VER: ham.sink 0.1 (FastForward)";

static BOOL HamSinkEnsureTempRP(struct HamSinkPriv *priv, UWORD w);
static void HamSinkVisibleSize(struct HamSinkPriv *priv, UWORD srcW,
    UWORD srcH, UWORD *outW, UWORD *outH);
static void HamSinkWriteChunky8(struct HamSinkPriv *priv, UWORD w, UWORD h);

static LONG FF_PLUGIN_ENTRY HamSinkProbe(struct FFHost *host,
    struct FFProbe *probe);
static struct FFInstance *FF_PLUGIN_ENTRY HamSinkOpen(struct FFHost *host);
static LONG FF_PLUGIN_ENTRY HamSinkConfigure(struct FFInstance *inst,
    struct TagItem *tags);
static LONG FF_PLUGIN_ENTRY HamSinkPush(struct FFInstance *inst,
    struct FFBuffer *buf);
static void FF_PLUGIN_ENTRY HamSinkClose(struct FFInstance *inst);

struct FFPlugin HamSinkPlugin = {
    FF_PLUGIN_HEADER("org.amigazen.ham.sink", FFK_SINK,
                     FFC_VIDEO | FFC_REENTRANT, 0, 1),
    "FastForward HAM video sink",
    NULL,
    HamSinkProbe, HamSinkOpen, HamSinkConfigure,
    HamSinkPush, NULL, HamSinkClose,
    NULL, NULL, NULL, NULL
};

static BOOL
HamSinkEnsureTempRP(struct HamSinkPriv *priv, UWORD w)
{
    UWORD depth;

    if (priv == NULL || priv->hs_BitMap == NULL || w == 0) {
        return FALSE;
    }
    depth = (UWORD)GetBitMapAttr(priv->hs_BitMap, BMA_DEPTH);
    if (depth == 0) {
        return FALSE;
    }
    if (priv->hs_TempBM != NULL && priv->hs_TempWidth == w &&
        priv->hs_TempDepth == depth) {
        return TRUE;
    }
    if (priv->hs_TempBM != NULL) {
        WaitBlit();   /* the blitter may still be using it */
        FreeBitMap(priv->hs_TempBM);
        priv->hs_TempBM = NULL;
    }
    priv->hs_TempBM = AllocBitMap((ULONG)w, 1UL, (ULONG)depth,
        BMF_CLEAR, priv->hs_BitMap);
    if (priv->hs_TempBM == NULL) {
        return FALSE;
    }
    InitRastPort(&priv->hs_TempRP);
    priv->hs_TempRP.BitMap = priv->hs_TempBM;
    priv->hs_TempWidth = w;
    priv->hs_TempDepth = depth;
    return TRUE;
}

static void
HamSinkVisibleSize(struct HamSinkPriv *priv, UWORD srcW, UWORD srcH,
    UWORD *outW, UWORD *outH)
{
    UWORD w;
    UWORD h;

    w = srcW;
    h = srcH;
    if (priv != NULL) {
        if (priv->hs_DestWidth != 0) {
            w = (UWORD)priv->hs_DestWidth;
        }
        if (priv->hs_DestHeight != 0) {
            h = (UWORD)priv->hs_DestHeight;
        }
    }
    if (outW != NULL) {
        *outW = w;
    }
    if (outH != NULL) {
        *outH = h;
    }
}

static void
HamSinkWriteChunky8(struct HamSinkPriv *priv, UWORD w, UWORD h)
{
    UWORD dstW;
    UWORD dstH;

    if (priv == NULL || priv->hs_RPort == NULL || priv->hs_Chunky == NULL) {
        return;
    }
    HamSinkVisibleSize(priv, w, h, &dstW, &dstH);
    if (HamSinkEnsureTempRP(priv, w)) {
        WritePixelArray8(priv->hs_RPort,
            (ULONG)priv->hs_DestX,
            (ULONG)priv->hs_DestY,
            (ULONG)(priv->hs_DestX + (LONG)w - 1),
            (ULONG)(priv->hs_DestY + (LONG)h - 1),
            priv->hs_Chunky, &priv->hs_TempRP);
    }
}

static LONG FF_PLUGIN_ENTRY
HamSinkProbe(struct FFHost *host, struct FFProbe *probe)
{
    (void)host;
    (void)probe;
    return 40;
}

static struct FFInstance *FF_PLUGIN_ENTRY
HamSinkOpen(struct FFHost *host)
{
    struct FFInstance *in;
    struct HamSinkPriv *priv;

    if (host == NULL) {
        return NULL;
    }
    if (GfxBase == NULL) {
        GfxBase = (struct GfxBase *)host->fh_OpenLibrary(
            (CONST_STRPTR)"graphics.library", 39L);
    }
    if (HamSinkUtilityRefCount == 0) {
        UtilityBase = (struct Library *)host->fh_OpenLibrary(
            (CONST_STRPTR)"utility.library", 37);
        if (UtilityBase == NULL) {
            return NULL;
        }
    }
    priv = (struct HamSinkPriv *)host->fh_Alloc(
        sizeof(struct HamSinkPriv), MEMF_CLEAR | MEMF_ANY);
    if (priv == NULL) {
        if (HamSinkUtilityRefCount == 0 && UtilityBase != NULL) {
            host->fh_CloseLibrary((APTR)UtilityBase);
            UtilityBase = NULL;
        }
        return NULL;
    }
    in = (struct FFInstance *)host->fh_Alloc(sizeof(struct FFInstance),
        MEMF_CLEAR | MEMF_ANY);
    if (in == NULL) {
        host->fh_Free(priv, sizeof(struct HamSinkPriv));
        if (HamSinkUtilityRefCount == 0 && UtilityBase != NULL) {
            host->fh_CloseLibrary((APTR)UtilityBase);
            UtilityBase = NULL;
        }
        return NULL;
    }
    priv->hs_HamDepth = 6;
    in->fi_Host = host;
    in->fi_Plugin = &HamSinkPlugin;
    in->fi_Private = priv;
    HamSinkUtilityRefCount++;
    return in;
}

/* Free the bitmaps and C2P context made for the current target. */
static void
HamSinkReleaseDisplay(struct HamSinkPriv *priv, struct FFHost *host)
{
    if (priv->hs_C2P != NULL && host->fh_C2PDispose != NULL) {
        host->fh_C2PDispose(host, priv->hs_C2P);
    }
    priv->hs_C2P = NULL;
    priv->hs_UseC2P = 0;
    priv->hs_UseRTG = 0;
    if (priv->hs_TempBM != NULL || priv->hs_OffscreenBM != NULL) {
        WaitBlit();   /* the blitter may still be using them */
    }
    if (priv->hs_TempBM != NULL) {
        FreeBitMap(priv->hs_TempBM);
        priv->hs_TempBM = NULL;
        priv->hs_TempWidth = 0;
        priv->hs_TempDepth = 0;
    }
    if (priv->hs_OffscreenBM != NULL) {
        FreeBitMap(priv->hs_OffscreenBM);
        priv->hs_OffscreenBM = NULL;
    }
}

static LONG FF_PLUGIN_ENTRY
HamSinkConfigure(struct FFInstance *inst, struct TagItem *tags)
{
    struct HamSinkPriv *priv;
    struct FFHost *host;
    struct TagItem ctags[4];
    struct BitMap *bm;
    ULONG bmDepth;
    ULONG bmFlags;
    BOOL isChunky;

    if (inst == NULL || inst->fi_Private == NULL) {
        return -1;
    }
    priv = (struct HamSinkPriv *)inst->fi_Private;
    host = inst->fi_Host;
    priv->hs_DestX = (LONG)GetTagData(FFMT_DestX, 0UL, tags);
    priv->hs_DestY = (LONG)GetTagData(FFMT_DestY, 0UL, tags);
    priv->hs_DestWidth = GetTagData(FFMT_DestWidth, 0UL, tags);
    priv->hs_DestHeight = GetTagData(FFMT_DestHeight, 0UL, tags);
    /*
     * Only FFMT_Dest* (the host moved its viewport): keep the display
     * path. Rebuilding it here leaked a C2P context and a bitmap per
     * move.
     */
    if (tags != NULL &&
        FindTagItem(FFMT_Window, tags) == NULL &&
        FindTagItem(FFMT_RastPort, tags) == NULL &&
        FindTagItem(FFMT_BitMap, tags) == NULL) {
        return 0;
    }
    priv->hs_Window = (struct Window *)GetTagData(FFMT_Window,
        (ULONG)priv->hs_Window, tags);
    priv->hs_RPort = (struct RastPort *)GetTagData(FFMT_RastPort,
        (ULONG)priv->hs_RPort, tags);
    priv->hs_BitMap = (struct BitMap *)GetTagData(FFMT_BitMap,
        (ULONG)priv->hs_BitMap, tags);
    /* A new target (or none, on detach): free the old screen's bitmaps. */
    HamSinkReleaseDisplay(priv, host);
    if (GetTagData(FFT_Detach, FALSE, tags)) {
        priv->hs_Window = NULL;
        priv->hs_RPort = NULL;
        priv->hs_BitMap = NULL;
        return 0;
    }
    if (priv->hs_RPort == NULL && priv->hs_Window != NULL) {
        priv->hs_RPort = priv->hs_Window->RPort;
    }
    if (priv->hs_BitMap == NULL && priv->hs_RPort != NULL) {
        priv->hs_BitMap = priv->hs_RPort->BitMap;
    }
    priv->hs_UseRTG = 0;
    priv->hs_UseC2P = 0;
    if (priv->hs_HamEnc == NULL && host->fh_HamEncCreate != NULL) {
        priv->hs_HamEnc = host->fh_HamEncCreate(host, NULL);
    }
    bm = priv->hs_BitMap;
    if (bm != NULL) {
        bmDepth = GetBitMapAttr(bm, BMA_DEPTH);
        bmFlags = GetBitMapAttr(bm, BMA_FLAGS);
        isChunky = (BOOL)((bmFlags & BMF_STANDARD) == 0);
        if (bmDepth >= 8 && isChunky) {
            priv->hs_UseRTG = 1;
        } else if (bmDepth >= 3 && host->fh_C2PCreate != NULL) {
            priv->hs_OffscreenW = 640;
            priv->hs_OffscreenH = 480;
            priv->hs_OffscreenDepth = (UWORD)bmDepth;
            priv->hs_OffscreenBM = AllocBitMap(
                (ULONG)priv->hs_OffscreenW,
                (ULONG)priv->hs_OffscreenH,
                (ULONG)priv->hs_OffscreenDepth,
                BMF_INTERLEAVED | BMF_MINPLANES | BMF_CLEAR,
                bm);
            ctags[0].ti_Tag = FFC2PT_BitMap;
            ctags[0].ti_Data = (ULONG)(priv->hs_OffscreenBM != NULL ?
                priv->hs_OffscreenBM : bm);
            ctags[1].ti_Tag = FFC2PT_MaxWidth;
            ctags[1].ti_Data = 640UL;
            ctags[2].ti_Tag = FFC2PT_MaxHeight;
            ctags[2].ti_Data = 480UL;
            ctags[3].ti_Tag = TAG_DONE;
            ctags[3].ti_Data = 0;
            priv->hs_C2P = host->fh_C2PCreate(host, ctags);
            if (priv->hs_C2P != NULL) {
                priv->hs_UseC2P = 1;
            }
        }
        if (bmDepth >= 7) {
            priv->hs_HamDepth = 8;
        } else {
            priv->hs_HamDepth = 6;
        }
    }
    priv->hs_SinkCaps = FFVCF_RGB24 | FFVCF_HAM6 | FFVCF_HAM8;
    priv->hs_PreferredFormat = (priv->hs_HamDepth == 8) ?
        FFVF_HAM8 : FFVF_HAM6;
    if (tags != NULL) {
        ULONG *caps_out;
        ULONG *pref_out;

        caps_out = (ULONG *)GetTagData(FFT_VideoSinkCaps, 0UL, tags);
        if (caps_out != NULL) {
            *caps_out = priv->hs_SinkCaps;
        }
        pref_out = (ULONG *)GetTagData(FFT_VideoPreferredFormat, 0UL, tags);
        if (pref_out != NULL) {
            *pref_out = priv->hs_PreferredFormat;
        }
    }
    return 0;
}

static LONG FF_PLUGIN_ENTRY
HamSinkPush(struct FFInstance *inst, struct FFBuffer *buf)
{
    struct HamSinkPriv *priv;
    struct FFHost *host;
    UWORD w;
    UWORD h;
    ULONG pixels;
    const UBYTE *palette;
    ULONG pal_count;

    if (inst == NULL || inst->fi_Private == NULL || buf == NULL) {
        return -1;
    }
    priv = (struct HamSinkPriv *)inst->fi_Private;
    host = inst->fi_Host;
    if ((buf->fb_Flags & FFBF_EOF) != 0) {
        return 0;
    }
    if (buf->fb_Type != FFBT_VIDEO) {
        return 0;
    }
    if (buf->fb_Video.vf_PixelFormat != FFVF_RGB24) {
        return 0;
    }
    w = (UWORD)buf->fb_Video.vf_Width;
    h = (UWORD)buf->fb_Video.vf_Height;
    if (w == 0 || h == 0) {
        return 0;
    }
    pixels = (ULONG)w * (ULONG)h;
    if (!priv->hs_HaveSize || priv->hs_Width != w || priv->hs_Height != h) {
        ULONG rgb_need;
        ULONG chunky_need;

        rgb_need = pixels * 3UL;
        chunky_need = pixels;
        if (priv->hs_Rgb != NULL) {
            host->fh_Free(priv->hs_Rgb, priv->hs_RgbBytes);
        }
        if (priv->hs_Chunky != NULL) {
            host->fh_Free(priv->hs_Chunky, priv->hs_ChunkyBytes);
        }
        priv->hs_Rgb = (UBYTE *)host->fh_Alloc(rgb_need, MEMF_ANY);
        priv->hs_Chunky = (UBYTE *)host->fh_Alloc(chunky_need, MEMF_ANY);
        if (priv->hs_Rgb == NULL || priv->hs_Chunky == NULL) {
            return -1;
        }
        priv->hs_RgbBytes = rgb_need;
        priv->hs_ChunkyBytes = chunky_need;
        priv->hs_Width = w;
        priv->hs_Height = h;
        priv->hs_HaveSize = 1;
    }
    if (buf->fb_Size > priv->hs_RgbBytes) {
        return -1;
    }
    CopyMem(buf->fb_Data, priv->hs_Rgb, buf->fb_Size);
    palette = NULL;
    pal_count = 0;
    if (buf->fb_Palette.vp_Data != NULL &&
        buf->fb_Palette.vp_EntryCount > 0) {
        palette = (const UBYTE *)buf->fb_Palette.vp_Data;
        pal_count = buf->fb_Palette.vp_EntryCount;
    }
    if (host->fh_HamEncodeRgb24 == NULL || priv->hs_HamEnc == NULL) {
        return -1;
    }
    if (host->fh_HamEncodeRgb24(host, priv->hs_HamEnc, priv->hs_Rgb, w, h,
            palette, pal_count, priv->hs_HamDepth,
            priv->hs_Chunky) != 0) {
        return -1;
    }
    if (priv->hs_UseRTG) {
        HamSinkWriteChunky8(priv, w, h);
    }
    if (priv->hs_UseC2P && priv->hs_C2P != NULL &&
        host->fh_C2PRender != NULL) {
        struct FFC2PRequest req;
        struct BitMap *srcBM;

        req.cr_Chunky = priv->hs_Chunky;
        req.cr_StartX = 0;
        req.cr_StartY = 0;
        req.cr_Width = w;
        req.cr_Height = h;
        req.cr_SrcModulo = 0;
        req.cr_Pad = 0;
        req.cr_Flags = FFC2PF_NO_TRAILING_RMW | FFC2PF_NO_LEADING_RMW;
        host->fh_C2PRender(host, priv->hs_C2P, &req);
        srcBM = priv->hs_OffscreenBM != NULL ?
            priv->hs_OffscreenBM : priv->hs_BitMap;
        if (priv->hs_RPort != NULL && srcBM != NULL) {
            BltBitMapRastPort(srcBM, 0, 0, priv->hs_RPort,
                priv->hs_DestX, priv->hs_DestY, (LONG)w, (LONG)h, 0xC0);
        }
    }
    if (host->fh_NotifyVideoPresented != NULL) {
        host->fh_NotifyVideoPresented(host, inst->fi_Element,
            &buf->fb_Timestamp);
    }
    return 0;
}

static void FF_PLUGIN_ENTRY
HamSinkClose(struct FFInstance *inst)
{
    struct HamSinkPriv *priv;
    struct FFHost *host;

    if (inst == NULL || inst->fi_Private == NULL) {
        return;
    }
    host = inst->fi_Host;
    priv = (struct HamSinkPriv *)inst->fi_Private;
    if (priv->hs_TempBM != NULL) {
        WaitBlit();   /* the blitter may still be using it */
        FreeBitMap(priv->hs_TempBM);
    }
    if (priv->hs_Chunky != NULL) {
        host->fh_Free(priv->hs_Chunky, priv->hs_ChunkyBytes);
    }
    if (priv->hs_Rgb != NULL) {
        host->fh_Free(priv->hs_Rgb, priv->hs_RgbBytes);
    }
    if (priv->hs_C2P != NULL && host->fh_C2PDispose != NULL) {
        host->fh_C2PDispose(host, priv->hs_C2P);
    }
    if (priv->hs_HamEnc != NULL && host->fh_HamEncDispose != NULL) {
        host->fh_HamEncDispose(host, priv->hs_HamEnc);
    }
    if (priv->hs_OffscreenBM != NULL) {
        WaitBlit();   /* the blitter may still be using it */
        FreeBitMap(priv->hs_OffscreenBM);
    }
    host->fh_Free(priv, sizeof(struct HamSinkPriv));
    host->fh_Free(inst, sizeof(struct FFInstance));
    if (HamSinkUtilityRefCount > 0) {
        HamSinkUtilityRefCount--;
        if (HamSinkUtilityRefCount == 0 && UtilityBase != NULL) {
            host->fh_CloseLibrary((APTR)UtilityBase);
            UtilityBase = NULL;
        }
    }
}

struct GfxBase *GfxBase = NULL;
struct IntuitionBase *IntuitionBase = NULL;
