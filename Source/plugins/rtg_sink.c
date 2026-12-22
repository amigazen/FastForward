/*
 * SPDX-License-Identifier: BSD-2-Clause
 * SPDX-FileCopyrightText: Copyright 2026 amigazen project
 */

/*
 * rtg_sink.c - FastForward video sink for RTG screens (CyberGraphX,
 * Picasso96).
 *
 * The video role is shared with planar.sink: both are "FastForward
 * video sink", and Configure decides. rtg.sink takes a target whose
 * BitMap is not a standard planar one (GetBitMapAttr BMA_FLAGS without
 * BMF_STANDARD) or that cybergraphics.library calls its own
 * (CYBRMATTR_ISCYBERGFX); planar.sink takes the rest. The one that does
 * not take the target fails Configure with FFERR_NOTSUPPORTED and the
 * engine tries the next one (ff_pipeline.c), so exactly one draws.
 *
 * Accepts FFVF_YUV420P, FFVF_RGB24 and FFVF_CHUNKY8 (+ palette) frames
 * and scales them (nearest neighbour) to FFMT_DestWidth x
 * FFMT_DestHeight at FFMT_DestX / FFMT_DestY, or shows them 1:1 at the
 * window's inner top-left. A Configure with only FFMT_Dest* tags just
 * moves that rectangle.
 *
 *   truecolour screen, cybergraphics  frame -> the screen's own pixel
 *       format (any PIXFMT, 15 to 32 bits) in fast RAM -> a locked
 *       friend bitmap -> BltBitMapRastPort. If the bitmap cannot be
 *       had, ARGB32 -> WritePixelArray(RECTFMT_ARGB).
 *   8-bit screen, cybergraphics       pens (the engine's quantiser and
 *       palette remap for the screen's ColorMap), same friend bitmap.
 *   no cybergraphics                  pens -> WritePixelArray8 (the old
 *       planar.sink RTG path).
 *
 * cybergraphics.library is opened at run time and is optional
 * (Picasso96 provides it through its emulation). The pixel conversion
 * is behind rtg_render.h: rtg_render.c in this build, rtg_render_warp.c
 * (a WARP Wasm kernel) in wasm/rtg.sink. Drops late frames the chain
 * marked FFBF_RENDER_OPTIONAL, against the graph clock, as planar.sink.
 */

#include <exec/types.h>
#include <exec/memory.h>
#include <proto/exec.h>
#include <proto/graphics.h>
#include <proto/dos.h>
#include <dos/dos.h>

#include <graphics/gfx.h>
#include <graphics/rastport.h>
#include <graphics/view.h>
#include <intuition/intuition.h>

#include <proto/utility.h>

#include <libraries/ffplugin.h>
#include <libraries/fastforward.h>
#include <fastforward/ff_video_convert.h>

#include "rtg_priv.h"
#include "rtg_render.h"
#include "rtg_kabi.h"
#include "rtg_cgx.h"

#define FF_LOG_COMPONENT "rtg.sink"
#include <fastforward/ff_log.h>

/*
 * UTILLIB (plugins SCOPTIONS) turns 32-bit multiplies and divides into
 * utility.library calls through UtilityBase: opened by the first
 * instance, closed by the last. cybergraphics.library likewise, but
 * optional.
 */
struct Library *UtilityBase = NULL;
struct Library *CyberGfxBase = NULL;
static UWORD RtgSinkLibUsers = 0;

#define RTG_MAX_LATE_RUN 3UL

const UBYTE version[] = "$VER: rtg.sink 0.1 (FastForward)";

static LONG FF_PLUGIN_ENTRY RtgSinkProbe(struct FFHost *host,
    struct FFProbe *probe);
static struct FFInstance *FF_PLUGIN_ENTRY RtgSinkOpen(struct FFHost *host);
static LONG FF_PLUGIN_ENTRY RtgSinkConfigure(struct FFInstance *inst,
    struct TagItem *tags);
static LONG FF_PLUGIN_ENTRY RtgSinkPush(struct FFInstance *inst,
    struct FFBuffer *buf);
static void FF_PLUGIN_ENTRY RtgSinkClose(struct FFInstance *inst);

/*
 * Same description as planar.sink on purpose: the engine looks the
 * video sink up by it and lets Configure pick between the two.
 */
struct FFPlugin RtgSinkPlugin = {
    FF_PLUGIN_HEADER("org.amigazen.rtg.sink", FFK_SINK,
                     FFC_VIDEO | FFC_REENTRANT, 0, 1),
    "FastForward video sink",
    NULL,
    RtgSinkProbe, RtgSinkOpen, RtgSinkConfigure,
    RtgSinkPush, NULL, RtgSinkClose,
    NULL, NULL, NULL, NULL
};

/* ---- pens (LUT8 output), as planar.sink builds them ------------------ */

static void
RtgSinkYuvToRgb(UBYTE y, UBYTE u, UBYTE v, UBYTE *r, UBYTE *g, UBYTE *b)
{
    LONG rl;
    LONG gl;
    LONG bl;
    LONG cu;
    LONG cv;

    cu = (LONG)u - 128;
    cv = (LONG)v - 128;
    rl = (LONG)y + ((cv * 103206L) >> 16);
    gl = (LONG)y - ((cu * 25295L) >> 16) - ((cv * 53281L) >> 16);
    bl = (LONG)y + ((cu * 129438L) >> 16);
    if (rl < 0) {
        rl = 0;
    } else if (rl > 255) {
        rl = 255;
    }
    if (gl < 0) {
        gl = 0;
    } else if (gl > 255) {
        gl = 255;
    }
    if (bl < 0) {
        bl = 0;
    } else if (bl > 255) {
        bl = 255;
    }
    *r = (UBYTE)rl;
    *g = (UBYTE)gl;
    *b = (UBYTE)bl;
}

/*
 * The YUV -> pen table for rs_Quant, indexed (Y>>2)<<10 | (U>>3)<<5 |
 * (V>>3): built on first use and again when rs_Quant changes.
 */
static BOOL
RtgSinkYuvLut(struct RtgSinkPriv *priv, struct FFHost *host)
{
    ULONG i;
    UBYTE r;
    UBYTE g;
    UBYTE b;

    if (priv->rs_Quant == NULL || host->fh_QuantRgb == NULL) {
        return FALSE;
    }
    if (priv->rs_YuvLut != NULL && priv->rs_YuvLutQuant == priv->rs_Quant) {
        return TRUE;
    }
    if (priv->rs_YuvLut == NULL) {
        priv->rs_YuvLut = (UBYTE *)host->fh_Alloc(RTG_YUVLUT_BYTES,
            MEMF_ANY);
        if (priv->rs_YuvLut == NULL) {
            return FALSE;
        }
    }
    for (i = 0; i < RTG_YUVLUT_BYTES; i++) {
        RtgSinkYuvToRgb(
            (UBYTE)(((i >> 10) << 2) | 2),
            (UBYTE)((((i >> 5) & 31UL) << 3) | 4),
            (UBYTE)(((i & 31UL) << 3) | 4),
            &r, &g, &b);
        host->fh_QuantRgb(host, priv->rs_Quant, r, g, b,
            priv->rs_YuvLut + i);
    }
    priv->rs_YuvLutQuant = priv->rs_Quant;
    priv->rs_LutGen++;
    return TRUE;
}

/*
 * The RGB -> pen table for rs_Quant, indexed (R>>3) | (G>>3)<<5 |
 * (B>>3)<<10. FFQuantFrame looks every pixel up in the quantiser's own
 * 15-bit table, which FFQuantRgb reads too, so one call per cell copies
 * it.
 */
static BOOL
RtgSinkRgbLut(struct RtgSinkPriv *priv, struct FFHost *host)
{
    ULONG i;

    if (priv->rs_Quant == NULL || host->fh_QuantRgb == NULL) {
        return FALSE;
    }
    if (priv->rs_RgbLut != NULL && priv->rs_RgbLutQuant == priv->rs_Quant) {
        return TRUE;
    }
    if (priv->rs_RgbLut == NULL) {
        priv->rs_RgbLut = (UBYTE *)host->fh_Alloc(RTG_RGBLUT_BYTES,
            MEMF_ANY);
        if (priv->rs_RgbLut == NULL) {
            return FALSE;
        }
    }
    for (i = 0; i < RTG_RGBLUT_BYTES; i++) {
        host->fh_QuantRgb(host, priv->rs_Quant,
            (UBYTE)((i & 31UL) << 3),
            (UBYTE)(((i >> 5) & 31UL) << 3),
            (UBYTE)(((i >> 10) & 31UL) << 3), priv->rs_RgbLut + i);
    }
    priv->rs_RgbLutQuant = priv->rs_Quant;
    priv->rs_LutGen++;
    return TRUE;
}

static void
RtgSinkReleaseConvert(struct RtgSinkPriv *priv, struct FFHost *host)
{
    if (priv->rs_YuvLut != NULL) {
        host->fh_Free(priv->rs_YuvLut, RTG_YUVLUT_BYTES);
        priv->rs_YuvLut = NULL;
        priv->rs_YuvLutQuant = NULL;
    }
    if (priv->rs_RgbLut != NULL) {
        host->fh_Free(priv->rs_RgbLut, RTG_RGBLUT_BYTES);
        priv->rs_RgbLut = NULL;
        priv->rs_RgbLutQuant = NULL;
    }
    if (priv->rs_Quant != NULL && host->fh_QuantDispose != NULL) {
        host->fh_QuantDispose(host, priv->rs_Quant);
        priv->rs_Quant = NULL;
    }
    if (priv->rs_PalRemap != NULL && host->fh_PalRemapDispose != NULL) {
        host->fh_PalRemapDispose(host, priv->rs_PalRemap);
        priv->rs_PalRemap = NULL;
    }
}

/* The engine's quantise and remap contexts for the screen's ColorMap */
static BOOL
RtgSinkSetupConvert(struct RtgSinkPriv *priv, struct FFHost *host)
{
    struct ColorMap *cmap;
    struct TagItem ctags[2];

    if (priv->rs_Quant != NULL) {
        return TRUE;
    }
    if (priv->rs_Window == NULL || priv->rs_Window->WScreen == NULL) {
        return FALSE;
    }
    cmap = priv->rs_Window->WScreen->ViewPort.ColorMap;
    if (cmap == NULL) {
        return FALSE;
    }
    RtgSinkReleaseConvert(priv, host);
    if (host->fh_QuantCreate != NULL) {
        ctags[0].ti_Tag = FFQUANTT_ColorMap;
        ctags[0].ti_Data = (ULONG)cmap;
        ctags[1].ti_Tag = TAG_DONE;
        ctags[1].ti_Data = 0;
        priv->rs_Quant = host->fh_QuantCreate(host, ctags);
    }
    if (host->fh_PalRemapCreate != NULL) {
        ctags[0].ti_Tag = FFPALREMAPT_ColorMap;
        ctags[0].ti_Data = (ULONG)cmap;
        ctags[1].ti_Tag = TAG_DONE;
        ctags[1].ti_Data = 0;
        priv->rs_PalRemap = host->fh_PalRemapCreate(host, ctags);
    }
    return (BOOL)(priv->rs_Quant != NULL);
}

/*
 * Get what the converter needs for this frame: the pen table (LUT8), or
 * the chunky 8 colours (truecolour) or pens (LUT8). FALSE: nothing can
 * be shown.
 */
static BOOL
RtgSinkPrepare(struct RtgSinkPriv *priv, struct FFHost *host,
    struct FFBuffer *buf, ULONG fmt)
{
    const struct FFVideoPalette *pal;
    const UBYTE *rgb;
    ULONG count;
    ULONG i;

    if (fmt == RTK_FMT_YUV420P) {
        return (BOOL)(priv->rs_Pix != RTK_PIX_LUT8 ||
            RtgSinkYuvLut(priv, host));
    }
    if (fmt == RTK_FMT_RGB24) {
        return (BOOL)(priv->rs_Pix != RTK_PIX_LUT8 ||
            RtgSinkRgbLut(priv, host));
    }
    pal = &buf->fb_Palette;
    if (priv->rs_Pix == RTK_PIX_LUT8) {
        /*
         * As planar.sink: remap through the engine when the frame has a
         * palette, else use the indices as pens. The remap is a
         * 256-entry table lookup, so remapping 0..255 reads the table.
         */
        if (pal->vp_Data != NULL && pal->vp_EntryCount > 0 &&
            priv->rs_PalRemap != NULL && host->fh_PalRemapBuild != NULL &&
            host->fh_PalRemapFrame != NULL &&
            host->fh_PalRemapBuild(host, priv->rs_PalRemap,
                (const UBYTE *)pal->vp_Data, pal->vp_EntryCount,
                NULL) == 0) {
            host->fh_PalRemapFrame(host, priv->rs_PalRemap,
                priv->rs_Ident, 256UL, priv->rs_Map);
        } else {
            for (i = 0; i < 256UL; i++) {
                priv->rs_Map[i] = (UBYTE)i;
            }
        }
        return TRUE;
    }
    /* Truecolour: the palette's colours; without one, a grey ramp */
    if (pal->vp_Data != NULL && pal->vp_EntryCount > 0) {
        rgb = (const UBYTE *)pal->vp_Data;
        count = pal->vp_EntryCount;
        if (count > 256UL) {
            count = 256UL;
        }
        for (i = 0; i < 256UL; i++) {
            if (i < count) {
                priv->rs_Pal[i] = ((ULONG)rgb[0] << 16) |
                    ((ULONG)rgb[1] << 8) | (ULONG)rgb[2];
                rgb += 3;
            } else {
                priv->rs_Pal[i] = 0;
            }
        }
    } else {
        for (i = 0; i < 256UL; i++) {
            priv->rs_Pal[i] = (i << 16) | (i << 8) | i;
        }
    }
    return TRUE;
}

/* ---- presentation --------------------------------------------------- */

/* WritePixelArray8's temporary RastPort: one row, the screen's depth */
static BOOL
RtgSinkEnsureTempRP(struct RtgSinkPriv *priv, UWORD w)
{
    UWORD depth;

    depth = (UWORD)priv->rs_Depth;
    if (depth == 0 || w == 0) {
        return FALSE;
    }
    if (priv->rs_TempBM != NULL && priv->rs_TempWidth >= w &&
        priv->rs_TempDepth == depth) {
        return TRUE;
    }
    if (priv->rs_TempBM != NULL) {
        WaitBlit();
        FreeBitMap(priv->rs_TempBM);
        priv->rs_TempBM = NULL;
        priv->rs_TempWidth = 0;
        priv->rs_TempDepth = 0;
    }
    priv->rs_TempBM = AllocBitMap((ULONG)w, 1UL, (ULONG)depth, BMF_CLEAR,
        priv->rs_BitMap);
    if (priv->rs_TempBM == NULL) {
        return FALSE;
    }
    InitRastPort(&priv->rs_TempRP);
    priv->rs_TempRP.BitMap = priv->rs_TempBM;
    priv->rs_TempWidth = w;
    priv->rs_TempDepth = depth;
    return TRUE;
}

static void
RtgSinkFreeBack(struct RtgSinkPriv *priv)
{
    if (priv->rs_Back != NULL) {
        WaitBlit();
        FreeBitMap(priv->rs_Back);
        priv->rs_Back = NULL;
        priv->rs_BackW = 0;
        priv->rs_BackH = 0;
    }
}

/*
 * The off-screen bitmap of the LOCK path: a friend of the screen's
 * bitmap, so the card holds it in the screen's own pixel format and
 * BltBitMapRastPort is a card blit. Checked to really be that format.
 */
static BOOL
RtgSinkEnsureBack(struct RtgSinkPriv *priv, UWORD w, UWORD h)
{
    if (priv->rs_Back != NULL && priv->rs_BackW >= w && priv->rs_BackH >= h) {
        return TRUE;
    }
    RtgSinkFreeBack(priv);
    priv->rs_Back = AllocBitMap((ULONG)w, (ULONG)h, priv->rs_Depth,
        BMF_MINPLANES, priv->rs_BitMap);
    if (priv->rs_Back == NULL) {
        return FALSE;
    }
    if (CyberGfxBase == NULL ||
        GetCyberMapAttr(priv->rs_Back, CYBRMATTR_ISCYBERGFX) == 0 ||
        GetCyberMapAttr(priv->rs_Back, CYBRMATTR_PIXFMT) !=
            priv->rs_ScreenPix) {
        FreeBitMap(priv->rs_Back);
        priv->rs_Back = NULL;
        return FALSE;
    }
    priv->rs_BackW = w;
    priv->rs_BackH = h;
    return TRUE;
}

/*
 * The LOCK path cannot be used: from the next frame on, convert to
 * ARGB32 for WritePixelArray, or keep pens for WritePixelArray8.
 */
static void
RtgSinkDropLock(struct RtgSinkPriv *priv, struct FFHost *host,
    CONST_STRPTR why)
{
    RtgSinkFreeBack(priv);
    if (priv->rs_Pix == RTK_PIX_LUT8) {
        priv->rs_Path = RTG_PATH_WPA8;
    } else {
        priv->rs_Path = RTG_PATH_WPA;
        priv->rs_Pix = RTK_PIX_ARGB32;
    }
    FFPLogDebug(host, "off-screen bitmap path off (%s),"
        " using WritePixelArray", (ULONG)why);
}

/* Bytes from one rs_Out row to the next for the current path */
static ULONG
RtgSinkModulo(struct RtgSinkPriv *priv, UWORD w)
{
    ULONG bpp;

    if (priv->rs_Path == RTG_PATH_WPA8) {
        /* WritePixelArray8 rows are padded to 16 pixels */
        return ((ULONG)w + 15UL) & ~15UL;
    }
    bpp = RTK_PIX_BYTES(priv->rs_Pix);
    return (ULONG)w * bpp;
}

static BOOL
RtgSinkEnsureOut(struct RtgSinkPriv *priv, struct FFHost *host, UWORD w,
    UWORD h)
{
    ULONG modulo;
    ULONG need;

    modulo = RtgSinkModulo(priv, w);
    need = modulo * (ULONG)h;
    if (priv->rs_Out == NULL || priv->rs_OutBytes < need) {
        if (priv->rs_Out != NULL) {
            host->fh_Free(priv->rs_Out, priv->rs_OutBytes);
            priv->rs_Out = NULL;
            priv->rs_OutBytes = 0;
        }
        priv->rs_Out = (UBYTE *)host->fh_Alloc(need, MEMF_CLEAR | MEMF_ANY);
        if (priv->rs_Out == NULL) {
            return FALSE;
        }
        priv->rs_OutBytes = need;
    }
    priv->rs_OutModulo = modulo;
    priv->rs_OutW = w;
    priv->rs_OutH = h;
    return TRUE;
}

/* rs_Out (rs_OutW x rs_OutH) to the window at rs_DestX / rs_DestY */
static void
RtgSinkPresent(struct RtgSinkPriv *priv, struct FFHost *host)
{
    struct TagItem ltags[4];
    APTR lock;
    UBYTE *base;
    ULONG bpr;
    ULONG rowbytes;
    ULONG y;
    UBYTE *src;
    UWORD w;
    UWORD h;

    w = priv->rs_OutW;
    h = priv->rs_OutH;
    if (priv->rs_RPort == NULL || w == 0 || h == 0) {
        return;
    }
    if (priv->rs_Path == RTG_PATH_LOCK) {
        if (!RtgSinkEnsureBack(priv, w, h)) {
            RtgSinkDropLock(priv, host, (CONST_STRPTR)"no friend bitmap");
            return;
        }
        base = NULL;
        bpr = 0;
        ltags[0].ti_Tag = LBMI_BASEADDRESS;
        ltags[0].ti_Data = (ULONG)&base;
        ltags[1].ti_Tag = LBMI_BYTESPERROW;
        ltags[1].ti_Data = (ULONG)&bpr;
        ltags[2].ti_Tag = TAG_DONE;
        ltags[2].ti_Data = 0;
        rowbytes = priv->rs_OutModulo;
        lock = LockBitMapTagList((APTR)priv->rs_Back, ltags);
        if (lock == NULL || base == NULL || bpr < rowbytes) {
            if (lock != NULL) {
                UnLockBitMap(lock);
            }
            RtgSinkDropLock(priv, host, (CONST_STRPTR)"lock failed");
            return;
        }
        if (bpr == rowbytes) {
            CopyMem((APTR)priv->rs_Out, (APTR)base, rowbytes * (ULONG)h);
        } else {
            src = priv->rs_Out;
            for (y = 0; y < (ULONG)h; y++) {
                CopyMem((APTR)src, (APTR)base, rowbytes);
                src += rowbytes;
                base += bpr;
            }
        }
        UnLockBitMap(lock);
        BltBitMapRastPort(priv->rs_Back, 0, 0, priv->rs_RPort,
            priv->rs_DestX, priv->rs_DestY, (LONG)w, (LONG)h, 0xC0);
    } else if (priv->rs_Path == RTG_PATH_WPA) {
        WritePixelArray((APTR)priv->rs_Out, 0, 0,
            (UWORD)priv->rs_OutModulo, priv->rs_RPort,
            (UWORD)priv->rs_DestX, (UWORD)priv->rs_DestY, w, h,
            (UBYTE)RECTFMT_ARGB);
    } else if (priv->rs_Path == RTG_PATH_WPA8) {
        if (RtgSinkEnsureTempRP(priv, w)) {
            WritePixelArray8(priv->rs_RPort,
                (ULONG)priv->rs_DestX, (ULONG)priv->rs_DestY,
                (ULONG)(priv->rs_DestX + (LONG)w - 1),
                (ULONG)(priv->rs_DestY + (LONG)h - 1),
                priv->rs_Out, &priv->rs_TempRP);
        }
    }
}

/* Microseconds since *mark on the media clock; moves the mark to now */
static ULONG
RtgSinkLap(struct FFInstance *inst, struct FFHost *host, struct FFTime *mark)
{
    struct FFTime now;
    struct FFTime d;

    if (inst->fi_Clock == NULL || host->fh_GetTime == NULL) {
        return 0;
    }
    host->fh_GetTime(inst->fi_Clock, &now);
    FFTIME_SUB(&d, &now, mark);
    FFTIME_COPY(mark, &now);
    if (d.ft_Hi != 0) {
        return 0;
    }
    return d.ft_Lo;
}

/* ---- plugin entry points --------------------------------------------- */

static LONG FF_PLUGIN_ENTRY
RtgSinkProbe(struct FFHost *host, struct FFProbe *probe)
{
    /*
     * The probe sees no target, so it scores as planar.sink does; the
     * choice between the two is made in Configure.
     */
    (void)host;
    (void)probe;
    return 50;
}

static void
RtgSinkCloseLibs(struct FFHost *host)
{
    if (RtgSinkLibUsers != 0) {
        return;
    }
    if (CyberGfxBase != NULL) {
        host->fh_CloseLibrary((APTR)CyberGfxBase);
        CyberGfxBase = NULL;
    }
    if (UtilityBase != NULL) {
        host->fh_CloseLibrary((APTR)UtilityBase);
        UtilityBase = NULL;
    }
}

static struct FFInstance *FF_PLUGIN_ENTRY
RtgSinkOpen(struct FFHost *host)
{
    struct FFInstance *in;
    struct RtgSinkPriv *priv;
    ULONG i;

    if (host == NULL) {
        return NULL;
    }
    if (GfxBase == NULL) {
        GfxBase = (struct GfxBase *)host->fh_OpenLibrary(
            (CONST_STRPTR)"graphics.library", 39L);
        if (GfxBase == NULL) {
            return NULL;
        }
    }
    if (RtgSinkLibUsers == 0) {
        UtilityBase = (struct Library *)host->fh_OpenLibrary(
            (CONST_STRPTR)"utility.library", 37L);
        if (UtilityBase == NULL) {
            FFPLogError(host, "Open: utility.library failed");
            return NULL;
        }
        /* Optional: without it, pens and WritePixelArray8 */
        CyberGfxBase = (struct Library *)host->fh_OpenLibrary(
            (CONST_STRPTR)RTG_CGX_NAME, RTG_CGX_VERSION);
    }
    priv = (struct RtgSinkPriv *)host->fh_Alloc(sizeof(struct RtgSinkPriv),
        MEMF_CLEAR | MEMF_ANY);
    in = (struct FFInstance *)host->fh_Alloc(sizeof(struct FFInstance),
        MEMF_CLEAR | MEMF_ANY);
    if (priv == NULL || in == NULL) {
        if (priv != NULL) {
            host->fh_Free(priv, sizeof(struct RtgSinkPriv));
        }
        if (in != NULL) {
            host->fh_Free(in, sizeof(struct FFInstance));
        }
        RtgSinkCloseLibs(host);
        return NULL;
    }
    for (i = 0; i < 256UL; i++) {
        priv->rs_Ident[i] = (UBYTE)i;
    }
    in->fi_Host = host;
    in->fi_Plugin = &RtgSinkPlugin;
    in->fi_Private = priv;
    if (!RtgRenderOpen(priv, host)) {
        /* the Wasm build without warp.library: logged, do not open */
        host->fh_Free(in, sizeof(struct FFInstance));
        host->fh_Free(priv, sizeof(struct RtgSinkPriv));
        RtgSinkCloseLibs(host);
        return NULL;
    }
    RtgSinkLibUsers++;
    FF_PTRACE((host, "Open inst=%lx priv=%lx cgx=%lx",
        (ULONG)in, (ULONG)priv, (ULONG)CyberGfxBase));
    return in;
}

/* Free what a previous target set up (a full Configure retargets) */
static void
RtgSinkReleaseTarget(struct RtgSinkPriv *priv, struct FFHost *host)
{
    RtgSinkFreeBack(priv);
    if (priv->rs_TempBM != NULL) {
        WaitBlit();
        FreeBitMap(priv->rs_TempBM);
        priv->rs_TempBM = NULL;
        priv->rs_TempWidth = 0;
        priv->rs_TempDepth = 0;
    }
    RtgSinkReleaseConvert(priv, host);
    priv->rs_Path = RTG_PATH_NONE;
}

static LONG FF_PLUGIN_ENTRY
RtgSinkConfigure(struct FFInstance *inst, struct TagItem *tags)
{
    struct RtgSinkPriv *priv;
    struct FFHost *host;
    struct BitMap *bm;
    ULONG pixfmt;
    ULONG *caps_out;
    ULONG *pref_out;
    BOOL targetOnly;

    if (inst == NULL || inst->fi_Private == NULL) {
        return FFERR_NOTOPEN;
    }
    priv = (struct RtgSinkPriv *)inst->fi_Private;
    host = inst->fi_Host;

    /*
     * Only FFMT_Dest* (FFMovieSetAttrsA moving player.gadget's
     * viewport): keep the display path, just move the rectangle.
     */
    targetOnly = FALSE;
    if (tags != NULL &&
        FindTagItem(FFMT_Window, tags) == NULL &&
        FindTagItem(FFMT_RastPort, tags) == NULL &&
        FindTagItem(FFMT_BitMap, tags) == NULL &&
        (FindTagItem(FFMT_DestX, tags) != NULL ||
         FindTagItem(FFMT_DestY, tags) != NULL ||
         FindTagItem(FFMT_DestWidth, tags) != NULL ||
         FindTagItem(FFMT_DestHeight, tags) != NULL)) {
        targetOnly = TRUE;
    }
    if (!targetOnly) {
        priv->rs_Window = (struct Window *)GetTagData(FFMT_Window,
            (ULONG)priv->rs_Window, tags);
        priv->rs_RPort = (struct RastPort *)GetTagData(FFMT_RastPort,
            (ULONG)priv->rs_RPort, tags);
        priv->rs_BitMap = (struct BitMap *)GetTagData(FFMT_BitMap,
            (ULONG)priv->rs_BitMap, tags);
    }
    priv->rs_DestX = 0;
    priv->rs_DestY = 0;
    if (priv->rs_Window != NULL) {
        priv->rs_DestX = (LONG)priv->rs_Window->BorderLeft;
        priv->rs_DestY = (LONG)priv->rs_Window->BorderTop;
    }
    priv->rs_DestX = (LONG)GetTagData(FFMT_DestX, (ULONG)priv->rs_DestX,
        tags);
    priv->rs_DestY = (LONG)GetTagData(FFMT_DestY, (ULONG)priv->rs_DestY,
        tags);
    priv->rs_DestWidth = GetTagData(FFMT_DestWidth, 0UL, tags);
    priv->rs_DestHeight = GetTagData(FFMT_DestHeight, 0UL, tags);
    if (targetOnly) {
        return 0;
    }

    if (priv->rs_RPort == NULL && priv->rs_Window != NULL) {
        priv->rs_RPort = priv->rs_Window->RPort;
    }
    if (priv->rs_BitMap == NULL && priv->rs_RPort != NULL) {
        priv->rs_BitMap = priv->rs_RPort->BitMap;
    }
    RtgSinkReleaseTarget(priv, host);
    if (GetTagData(FFT_Detach, FALSE, tags)) {
        /*
         * Iconify: the window is closing and the engine sends no frames
         * until a Configure with the new window, which sets up again.
         */
        priv->rs_Window = NULL;
        priv->rs_RPort = NULL;
        priv->rs_BitMap = NULL;
        FFPLogDebug(host, "Configure: detached");
        return 0;
    }
    bm = priv->rs_BitMap;
    if (bm == NULL || priv->rs_RPort == NULL) {
        FFPLogDebug(host, "Configure: no target bitmap,"
            " declining");
        return FFERR_NOTSUPPORTED;
    }
    if (!RTG_BITMAP_IS_RTG(bm)) {
        FFPLogDebug(host, "Configure: standard planar bitmap,"
            " declining (planar.sink's)");
        return FFERR_NOTSUPPORTED;
    }
    priv->rs_Depth = GetBitMapAttr(bm, BMA_DEPTH);
    priv->rs_ScreenPix = 0;
    if (CyberGfxBase != NULL &&
        GetCyberMapAttr(bm, CYBRMATTR_ISCYBERGFX) != 0) {
        pixfmt = GetCyberMapAttr(bm, CYBRMATTR_PIXFMT);
        if (pixfmt < (ULONG)RTK_PIX_COUNT) {
            /* the screen's own format, through a friend bitmap */
            priv->rs_Path = RTG_PATH_LOCK;
            priv->rs_Pix = pixfmt;
            priv->rs_ScreenPix = pixfmt;
        } else {
            /* a format we do not know: let cybergraphics convert */
            priv->rs_Path = RTG_PATH_WPA;
            priv->rs_Pix = RTK_PIX_ARGB32;
        }
    } else {
        priv->rs_Path = RTG_PATH_WPA8;
        priv->rs_Pix = RTK_PIX_LUT8;
    }
    if (priv->rs_Pix == RTK_PIX_LUT8 && !RtgSinkSetupConvert(priv, host)) {
        FFPLogDebug(host, "Configure: no pens for the"
            " screen's ColorMap, declining");
        priv->rs_Path = RTG_PATH_NONE;
        return FFERR_NOTSUPPORTED;
    }

    /*
     * Truecolour takes the codecs' own YUV (or RGB24 / palette) as it
     * is; on 8-bit screens palette codecs can skip their RGB expand.
     */
    priv->rs_SinkCaps = FFVCF_RGB24 | FFVCF_YUV420P | FFVCF_CHUNKY8;
    priv->rs_PreferredFormat = (priv->rs_Pix == RTK_PIX_LUT8) ?
        FFVF_CHUNKY8 : FFVF_YUV420P;
    caps_out = (ULONG *)GetTagData(FFT_VideoSinkCaps, 0UL, tags);
    if (caps_out != NULL) {
        *caps_out = priv->rs_SinkCaps;
    }
    pref_out = (ULONG *)GetTagData(FFT_VideoPreferredFormat, 0UL, tags);
    if (pref_out != NULL) {
        *pref_out = priv->rs_PreferredFormat;
    }
    FFPLogDebug(host, "Configure path=%ld pix=%ld depth=%ld"
        " cgx=%lx", (ULONG)priv->rs_Path, priv->rs_Pix, priv->rs_Depth,
        (ULONG)CyberGfxBase);
    return 0;
}

static LONG FF_PLUGIN_ENTRY
RtgSinkPush(struct FFInstance *inst, struct FFBuffer *buf)
{
    struct RtgSinkPriv *priv;
    struct FFHost *host;
    struct FFTime now;
    struct FFTime deadline;
    struct FFTime prfMark;
    ULONG fmt;
    ULONG need;
    ULONG framelen;
    UWORD w;
    UWORD h;
    UWORD outW;
    UWORD outH;
    LONG rc;
    UBYTE path;

    if (inst == NULL || inst->fi_Private == NULL || buf == NULL) {
        return -1;
    }
    priv = (struct RtgSinkPriv *)inst->fi_Private;
    host = inst->fi_Host;
    if ((buf->fb_Flags & FFBF_EOF) != 0 || buf->fb_Type != FFBT_VIDEO ||
        priv->rs_Path == RTG_PATH_NONE) {
        return 0;
    }
    w = (UWORD)buf->fb_Video.vf_Width;
    h = (UWORD)buf->fb_Video.vf_Height;
    if (w == 0 || h == 0 || (ULONG)w > RTK_MAXDIM || (ULONG)h > RTK_MAXDIM) {
        return 0;
    }
    need = (ULONG)w * (ULONG)h;
    if (buf->fb_Video.vf_PixelFormat == FFVF_YUV420P) {
        fmt = RTK_FMT_YUV420P;
        /* the furthest chroma byte the conversion reads, plus one */
        need = need + (need >> 2) + (((ULONG)h - 1UL) >> 1) *
            ((ULONG)w >> 1) + (((ULONG)w - 1UL) >> 1) + 1UL;
    } else if (buf->fb_Video.vf_PixelFormat == FFVF_RGB24) {
        fmt = RTK_FMT_RGB24;
        need = need * 3UL;
    } else if (buf->fb_Video.vf_PixelFormat == FFVF_CHUNKY8) {
        fmt = RTK_FMT_CHUNKY8;
    } else {
        return 0;
    }
    /* Read what the frame holds, never past the buffer the producer gave */
    framelen = need;
    if (buf->fb_Size != 0 && buf->fb_Size < need) {
        framelen = buf->fb_Size;
    }

    if (!priv->rs_HaveSize || priv->rs_Width != w || priv->rs_Height != h) {
        priv->rs_Width = w;
        priv->rs_Height = h;
        priv->rs_HaveSize = 1;
        /* Frame period from the track's rational rate; 15 fps if none */
        if (buf->fb_Video.vf_FrameRateNum > 0 &&
            buf->fb_Video.vf_FrameRateDen > 0) {
            priv->rs_FramePeriod = (1000000UL *
                buf->fb_Video.vf_FrameRateDen) /
                buf->fb_Video.vf_FrameRateNum;
        } else {
            priv->rs_FramePeriod = 66666UL;
        }
    }
    FFTIME_SET_ZERO(&now);
    if (inst->fi_Clock != NULL && host->fh_GetTime != NULL) {
        host->fh_GetTime(inst->fi_Clock, &now);
    }
    FFTIME_COPY(&deadline, &buf->fb_Timestamp);
    FFTIME_ADD_USEC(&deadline, priv->rs_FramePeriod);
    /*
     * Late-drop only frames the chain marked optional, never more than
     * RTG_MAX_LATE_RUN in a row (planar.sink's rule).
     */
    if ((buf->fb_Flags & FFBF_RENDER_OPTIONAL) != 0 &&
        !FFTIME_IS_NONE(&buf->fb_Timestamp) && priv->rs_FramePeriod > 0 &&
        FFTIME_CMP(&now, &deadline) > 0 &&
        priv->rs_LateRun < RTG_MAX_LATE_RUN) {
        priv->rs_LateRun++;
        if (host->fh_BumpDropped != NULL) {
            host->fh_BumpDropped(host, 1);
        }
        return 0;
    }
    priv->rs_LateRun = 0;
    FFTIME_COPY(&prfMark, &now);

    /* The output rectangle: the requested one, else the frame's size */
    outW = w;
    outH = h;
    if (priv->rs_DestWidth != 0) {
        outW = (UWORD)priv->rs_DestWidth;
    }
    if (priv->rs_DestHeight != 0) {
        outH = (UWORD)priv->rs_DestHeight;
    }
    if (outW == 0 || outH == 0 || (ULONG)outW > RTK_MAXDIM ||
        (ULONG)outH > RTK_MAXDIM) {
        return 0;
    }
    if (!RtgSinkPrepare(priv, host, buf, fmt) ||
        !RtgSinkEnsureOut(priv, host, outW, outH)) {
        return 0;
    }
    rc = RtgRenderFrame(priv, host, buf, fmt, framelen);
    priv->rs_PrfConv += RtgSinkLap(inst, host, &prfMark);
    if (rc != RTK_OK) {
        if (!priv->rs_Warned) {
            priv->rs_Warned = 1;
            FFPLogWarn(host, "conversion failed rc=%ld",
                (ULONG)rc);
        }
        return 0;
    }
    path = priv->rs_Path;
    RtgSinkPresent(priv, host);
    if (priv->rs_Path != path &&
        RtgSinkEnsureOut(priv, host, outW, outH) &&
        RtgRenderFrame(priv, host, buf, fmt, framelen) == RTK_OK) {
        /* the off-screen bitmap path just failed: show this frame anyway */
        RtgSinkPresent(priv, host);
    }
    priv->rs_PrfBlit += RtgSinkLap(inst, host, &prfMark);
    if (++priv->rs_PrfN >= 50) {
        FFPLogDebug(host, "profile frames=%lu per-frame"
            " conv=%lums write=%lums", priv->rs_PrfN,
            priv->rs_PrfConv / priv->rs_PrfN / 1000UL,
            priv->rs_PrfBlit / priv->rs_PrfN / 1000UL);
        priv->rs_PrfN = 0;
        priv->rs_PrfConv = 0;
        priv->rs_PrfBlit = 0;
    }
    if (host->fh_NotifyVideoPresented != NULL) {
        host->fh_NotifyVideoPresented(host, inst->fi_Element,
            &buf->fb_Timestamp);
    }
    return 0;
}

static void FF_PLUGIN_ENTRY
RtgSinkClose(struct FFInstance *inst)
{
    struct RtgSinkPriv *priv;
    struct FFHost *host;

    if (inst == NULL || inst->fi_Private == NULL) {
        return;
    }
    host = inst->fi_Host;
    priv = (struct RtgSinkPriv *)inst->fi_Private;
    RtgSinkReleaseTarget(priv, host);
    if (priv->rs_Out != NULL) {
        host->fh_Free(priv->rs_Out, priv->rs_OutBytes);
        priv->rs_Out = NULL;
    }
    RtgRenderClose(priv, host);
    host->fh_Free(priv, sizeof(struct RtgSinkPriv));
    host->fh_Free(inst, sizeof(struct FFInstance));
    if (RtgSinkLibUsers > 0) {
        RtgSinkLibUsers--;
        RtgSinkCloseLibs(host);
    }
}

struct GfxBase *GfxBase = NULL;
