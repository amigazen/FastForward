/*
 * planar_sink.c - FastForward video display sink for planar screens
 * (OCS / ECS / AGA).
 *
 * Accepts FFVF_RGB24, FFVF_YUV420P, or FFVF_CHUNKY8 (+ palette metadata)
 * frames. RGB/YUV paths quantise through the engine fh_Quant* helpers;
 * indexed frames remap through fh_PalRemap*. Output goes through the
 * engine C2P helper into an off-screen planar bitmap and is blitted
 * (BitMapScale'd to the requested viewport first when needed).
 * Configure() answers FFT_VideoSinkCaps / FFT_VideoPreferredFormat so codecs
 * can emit FFVF_CHUNKY8 when this sink is on the graph. Drops late frames
 * the chain marked FFBF_RENDER_OPTIONAL, against the graph clock.
 *
 * RTG targets are rtg.sink's: both plugins are "FastForward video sink"
 * and apply the same test (RTG_BITMAP_IS_RTG, rtg_cgx.h), and this one
 * fails Configure with FFERR_NOTSUPPORTED for an RTG bitmap so the
 * engine moves on to rtg.sink.
 *
 * The per-frame pixel work (conversion to pens, fit, C2P) is behind
 * vsink_render.h: vsink_render.c in this build, vsink_render_warp.c (a
 * WARP Wasm kernel) in wasm/planar.sink.
 */

#include <exec/types.h>
#include <exec/memory.h>
#include <proto/exec.h>
#include <proto/graphics.h>
#include <proto/intuition.h>
#include <proto/dos.h>
#include <dos/dos.h>

#include <graphics/gfx.h>
#include <graphics/rastport.h>
#include <graphics/view.h>
#include <graphics/scale.h>
#include <intuition/intuition.h>

#include <proto/utility.h>

#include <libraries/ffplugin.h>
#include <libraries/fastforward.h>
#include <fastforward/ff_c2p.h>
#include <fastforward/ff_video_convert.h>

#include "vsink_priv.h"
#include "vsink_render.h"
#include "rtg_cgx.h"

#define FF_LOG_COMPONENT "planar.sink"
#include <fastforward/ff_log.h>

/*
 * SCOPTIONS for the plugins folder sets UTILLIB, which makes SAS/C
 * lower 32-bit multiply/divide (frame period from FrameRateNum/Den,
 * RGB->indexed quantisation, YUV scanline addressing, ...) to inline
 * pragma calls into utility.library. Those stubs read a global named
 * UtilityBase, so we declare one and lazy-open utility.library on
 * the first instance. Same pattern as audio.sink / mpegaudio.demux /
 * volume.filter.
 */
struct Library *UtilityBase = NULL;
static UWORD VideoSinkUtilityRefCount = 0;
/*
 * Optional, opened and closed with UtilityBase: only for the RTG test
 * in Configure (a cybergraphics bitmap is rtg.sink's even if it claims
 * to be standard planar).
 */
struct Library *CyberGfxBase = NULL;

#define VS_MAX_LATE_RUN 3UL

/* struct VideoSinkPriv is in vsink_priv.h */

const UBYTE version[] = "$VER: planar.sink 0.2 (FastForward)";

static void VideoSinkYuvToRgb(UBYTE y, UBYTE u, UBYTE v,
    UBYTE *r, UBYTE *g, UBYTE *b);
static void VideoSinkReleaseConvert(struct VideoSinkPriv *priv,
    struct FFHost *host);
static BOOL VideoSinkSetupConvert(struct VideoSinkPriv *priv,
    struct FFHost *host);

static LONG FF_PLUGIN_ENTRY VideoSinkProbe(struct FFHost *host,
    struct FFProbe *probe);
static struct FFInstance *FF_PLUGIN_ENTRY VideoSinkOpen(struct FFHost *host);
static LONG FF_PLUGIN_ENTRY VideoSinkConfigure(struct FFInstance *inst,
    struct TagItem *tags);
static LONG FF_PLUGIN_ENTRY VideoSinkPush(struct FFInstance *inst,
    struct FFBuffer *buf);
static void FF_PLUGIN_ENTRY VideoSinkClose(struct FFInstance *inst);

struct FFPlugin VideoSinkPlugin = {
    FF_PLUGIN_HEADER("org.amigazen.planar.sink", FFK_SINK,
                     FFC_VIDEO | FFC_REENTRANT, 0, 1),
    "FastForward video sink",
    NULL,
    VideoSinkProbe, VideoSinkOpen, VideoSinkConfigure,
    VideoSinkPush, NULL, VideoSinkClose,
    NULL, NULL, NULL, NULL
};

static void
VideoSinkYuvToRgb(UBYTE y, UBYTE u, UBYTE v, UBYTE *r, UBYTE *g, UBYTE *b)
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

UBYTE *
VideoSinkYuvLut(struct VideoSinkPriv *priv, struct FFHost *host)
{
    ULONG i;
    UBYTE r;
    UBYTE g;
    UBYTE b;
    UBYTE *lut;

    if (priv == NULL || host == NULL || priv->vs_Quant == NULL ||
        host->fh_QuantRgb == NULL) {
        return NULL;
    }
    /*
     * Build (once per quant context) a direct YUV -> pen table: the
     * old per-pixel path did the YUV->RGB multiplies, three index
     * multiplies and a host call for every pixel, ~190 ms a 640x480
     * frame. The palette cube is only 6x6x6, so 6/5/5-bit YUV loses
     * nothing visible.
     */
    if (priv->vs_YuvLut == NULL || priv->vs_YuvLutQuant != priv->vs_Quant) {
        if (priv->vs_YuvLut == NULL) {
            priv->vs_YuvLut = (UBYTE *)host->fh_Alloc(
                VIDEO_SINK_YUVLUT_BYTES, MEMF_ANY);
            if (priv->vs_YuvLut == NULL) {
                return NULL;
            }
        }
        lut = priv->vs_YuvLut;
        for (i = 0; i < VIDEO_SINK_YUVLUT_BYTES; i++) {
            VideoSinkYuvToRgb(
                (UBYTE)(((i >> 10) << 2) | 2),
                (UBYTE)((((i >> 5) & 31UL) << 3) | 4),
                (UBYTE)(((i & 31UL) << 3) | 4),
                &r, &g, &b);
            host->fh_QuantRgb(host, priv->vs_Quant, r, g, b, lut + i);
        }
        priv->vs_YuvLutQuant = priv->vs_Quant;
    }
    return priv->vs_YuvLut;
}

static void
VideoSinkReleaseConvert(struct VideoSinkPriv *priv, struct FFHost *host)
{
    if (priv == NULL || host == NULL) {
        return;
    }
    if (priv->vs_YuvLut != NULL) {
        host->fh_Free(priv->vs_YuvLut, VIDEO_SINK_YUVLUT_BYTES);
        priv->vs_YuvLut = NULL;
        priv->vs_YuvLutQuant = NULL;
    }
    if (priv->vs_Quant != NULL && host->fh_QuantDispose != NULL) {
        host->fh_QuantDispose(host, priv->vs_Quant);
        priv->vs_Quant = NULL;
    }
    if (priv->vs_PalRemap != NULL && host->fh_PalRemapDispose != NULL) {
        host->fh_PalRemapDispose(host, priv->vs_PalRemap);
        priv->vs_PalRemap = NULL;
    }
}

static BOOL
VideoSinkSetupConvert(struct VideoSinkPriv *priv, struct FFHost *host)
{
    struct ColorMap *cmap;
    struct TagItem ctags[2];
    APTR oldQuant;
    APTR oldRemap;

    if (priv == NULL || host == NULL) {
        return FALSE;
    }
    if (priv->vs_Window == NULL || priv->vs_Window->WScreen == NULL) {
        return (BOOL)(priv->vs_Quant != NULL && priv->vs_PalRemap != NULL);
    }
    cmap = priv->vs_Window->WScreen->ViewPort.ColorMap;
    if (cmap == NULL) {
        return FALSE;
    }
    /* Reattached to the same screen: the contexts still fit. */
    if (priv->vs_Quant != NULL && priv->vs_PalRemap != NULL &&
        priv->vs_QuantCMap == (APTR)cmap) {
        return TRUE;
    }
    /*
     * Build the new contexts before freeing the old ones, so a new one
     * never reuses an old address: the render code keys its pen tables
     * on the vs_Quant pointer.
     */
    oldQuant = priv->vs_Quant;
    oldRemap = priv->vs_PalRemap;
    priv->vs_Quant = NULL;
    priv->vs_PalRemap = NULL;
    if (priv->vs_YuvLut != NULL) {
        host->fh_Free(priv->vs_YuvLut, VIDEO_SINK_YUVLUT_BYTES);
        priv->vs_YuvLut = NULL;
    }
    priv->vs_YuvLutQuant = NULL;
    if (host->fh_QuantCreate != NULL) {
        ctags[0].ti_Tag = FFQUANTT_ColorMap;
        ctags[0].ti_Data = (ULONG)cmap;
        ctags[1].ti_Tag = TAG_DONE;
        ctags[1].ti_Data = 0;
        priv->vs_Quant = host->fh_QuantCreate(host, ctags);
    }
    if (host->fh_PalRemapCreate != NULL) {
        ctags[0].ti_Tag = FFPALREMAPT_ColorMap;
        ctags[0].ti_Data = (ULONG)cmap;
        ctags[1].ti_Tag = TAG_DONE;
        ctags[1].ti_Data = 0;
        priv->vs_PalRemap = host->fh_PalRemapCreate(host, ctags);
    }
    if (oldQuant != NULL && host->fh_QuantDispose != NULL) {
        host->fh_QuantDispose(host, oldQuant);
    }
    if (oldRemap != NULL && host->fh_PalRemapDispose != NULL) {
        host->fh_PalRemapDispose(host, oldRemap);
    }
    priv->vs_QuantCMap = (APTR)cmap;
    if (priv->vs_Quant == NULL) {
        return FALSE;
    }
    FF_PTRACE((host, "engine quant/remap contexts ready"));
    return TRUE;
}

void
VideoSinkVisibleSize(struct VideoSinkPriv *priv, UWORD srcW, UWORD srcH,
    UWORD *outW, UWORD *outH)
{
    UWORD w;
    UWORD h;

    /*
     * Resolve the on-screen viewport size. When the host (typically
     * player.gadget) supplied FFMT_DestWidth / FFMT_DestHeight, treat
     * that rectangle as the final output size - the Push path will
     * scale the decoded frame to fit it via BitMapScale. Earlier the
     * function only clipped down to dest, so an upscale request such as a
     * 160x120 CDXL in a 338x245 gadget rectangle was silently rendered
     * at native size in the corner of the gadget. Returning the dest
     * dimensions here drives the scaling path everywhere downstream.
     */
    w = srcW;
    h = srcH;
    if (priv != NULL) {
        if (priv->vs_DestWidth != 0) {
            w = (UWORD)priv->vs_DestWidth;
        }
        if (priv->vs_DestHeight != 0) {
            h = (UWORD)priv->vs_DestHeight;
        }
    }
    if (outW != NULL) {
        *outW = w;
    }
    if (outH != NULL) {
        *outH = h;
    }
}

/*
 * Microseconds since *mark on the media clock (real time while
 * playing), then move the mark to now. 0 without a clock.
 */
ULONG
VideoSinkLap(struct FFInstance *inst, struct FFHost *host,
    struct FFTime *mark)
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

/* Close the libraries VideoSinkOpen opened, once no instance is left */
static void
VideoSinkCloseLibs(struct FFHost *host)
{
    if (VideoSinkUtilityRefCount != 0) {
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

static LONG FF_PLUGIN_ENTRY
VideoSinkProbe(struct FFHost *host, struct FFProbe *probe)
{
    (void)host;
    (void)probe;
    return 50;
}

static struct FFInstance *FF_PLUGIN_ENTRY
VideoSinkOpen(struct FFHost *host)
{
    struct FFInstance *in;
    struct VideoSinkPriv *priv;

    if (host == NULL) {
        return NULL;
    }
    if (GfxBase == NULL) {
        GfxBase = (struct GfxBase *)host->fh_OpenLibrary(
            "graphics.library", 39L);
    }

    /*
     * Lazy-open utility.library on the first instance. UTILLIB
     * pragmas read UtilityBase before any inline math runs, so it
     * must be live before VideoSinkConfigure's frame-period
     * computation hits its first divide.
     */
    if (VideoSinkUtilityRefCount == 0) {
        UtilityBase = (struct Library *)host->fh_OpenLibrary(
            (CONST_STRPTR)"utility.library", 37);
        if (UtilityBase == NULL) {
            FFPLogError(host, "Open: utility.library failed");
            return NULL;
        }
        CyberGfxBase = (struct Library *)host->fh_OpenLibrary(
            (CONST_STRPTR)RTG_CGX_NAME, RTG_CGX_VERSION);
    }

    priv = (struct VideoSinkPriv *)host->fh_Alloc(
        sizeof(struct VideoSinkPriv), MEMF_CLEAR | MEMF_ANY);
    if (priv == NULL) {
        VideoSinkCloseLibs(host);
        return NULL;
    }
    in = (struct FFInstance *)host->fh_Alloc(sizeof(struct FFInstance),
        MEMF_CLEAR | MEMF_ANY);
    if (in == NULL) {
        host->fh_Free(priv, sizeof(struct VideoSinkPriv));
        VideoSinkCloseLibs(host);
        return NULL;
    }
    in->fi_Host = host;
    in->fi_Plugin = &VideoSinkPlugin;
    in->fi_Private = priv;
    if (!VSinkRenderOpen(priv, host)) {
        /* the Wasm build without warp.library: logged, do not open */
        host->fh_Free(in, sizeof(struct FFInstance));
        host->fh_Free(priv, sizeof(struct VideoSinkPriv));
        VideoSinkCloseLibs(host);
        return NULL;
    }
    VideoSinkUtilityRefCount++;
    FF_PTRACE((host, "Open inst=%lx priv=%lx gfx=%lx cgx=%lx",
        (ULONG)in, (ULONG)priv, (ULONG)GfxBase, (ULONG)CyberGfxBase));
    return in;
}

/*
 * Free what belongs to the current target's screen: the C2P context and
 * the friend bitmaps. A full Configure (first open, or reattach after
 * iconify) builds them again; detach (FFT_Detach) only frees them.
 */
static void
VideoSinkReleaseDisplay(struct VideoSinkPriv *priv, struct FFHost *host)
{
    /* C2P first: it was created on vs_OffscreenBM (see Close). */
    if (priv->vs_C2P != NULL && host->fh_C2PDispose != NULL) {
        host->fh_C2PDispose(host, priv->vs_C2P);
    }
    priv->vs_C2P = NULL;
    priv->vs_UseC2P = 0;
    if (priv->vs_OffscreenBM != NULL || priv->vs_ScaledBM != NULL) {
        WaitBlit();   /* the blitter may still be using them */
    }
    if (priv->vs_OffscreenBM != NULL) {
        FreeBitMap(priv->vs_OffscreenBM);
        priv->vs_OffscreenBM = NULL;
    }
    if (priv->vs_ScaledBM != NULL) {
        FreeBitMap(priv->vs_ScaledBM);
        priv->vs_ScaledBM = NULL;
        priv->vs_ScaledW = 0;
        priv->vs_ScaledH = 0;
        priv->vs_ScaledDepth = 0;
    }
}

static LONG FF_PLUGIN_ENTRY
VideoSinkConfigure(struct FFInstance *inst, struct TagItem *tags)
{
    struct VideoSinkPriv *priv;
    struct FFHost *host;
    struct TagItem ctags[4];
    struct BitMap *bm;
    ULONG bmDepth;
    BOOL targetOnly;

    if (inst == NULL || inst->fi_Private == NULL) {
        return -1;
    }
    priv = (struct VideoSinkPriv *)inst->fi_Private;
    host = inst->fi_Host;

    /*
     * FFMovieSetAttrsA() may retarget an already-open player.gadget
     * viewport by sending only FFMT_Dest*. In that case do not rebuild
     * the expensive display path; just update the coordinates used by
     * the next Push. Initial graph construction still sends Window /
     * RastPort / BitMap and falls through to the normal setup below.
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
        priv->vs_Window = (struct Window *)GetTagData(FFMT_Window,
            (ULONG)priv->vs_Window, tags);
        priv->vs_RPort = (struct RastPort *)GetTagData(FFMT_RastPort,
            (ULONG)priv->vs_RPort, tags);
        priv->vs_BitMap = (struct BitMap *)GetTagData(FFMT_BitMap,
            (ULONG)priv->vs_BitMap, tags);
    }
    priv->vs_DestX = 0;
    priv->vs_DestY = 0;
    if (priv->vs_Window != NULL) {
        priv->vs_DestX = (LONG)priv->vs_Window->BorderLeft;
        priv->vs_DestY = (LONG)priv->vs_Window->BorderTop;
    }
    priv->vs_DestX = (LONG)GetTagData(FFMT_DestX,
        (ULONG)priv->vs_DestX, tags);
    priv->vs_DestY = (LONG)GetTagData(FFMT_DestY,
        (ULONG)priv->vs_DestY, tags);
    priv->vs_DestWidth = GetTagData(FFMT_DestWidth, 0UL, tags);
    priv->vs_DestHeight = GetTagData(FFMT_DestHeight, 0UL, tags);
    if (targetOnly) {
        FF_PTRACE((host, "Configure retarget x=%ld y=%ld w=%lu h=%lu",
            priv->vs_DestX, priv->vs_DestY, priv->vs_DestWidth,
            priv->vs_DestHeight));
        return 0;
    }
    /* A new target (or none): drop the old screen's resources first. */
    VideoSinkReleaseDisplay(priv, host);
    if (GetTagData(FFT_Detach, FALSE, tags)) {
        /* Iconify: the window is closing; the engine sends no frames. */
        priv->vs_Window = NULL;
        priv->vs_RPort = NULL;
        priv->vs_BitMap = NULL;
        FFPLogDebug(host, "Configure: detached");
        return 0;
    }
    FF_PTRACE((host, "Configure win=%lx rport=%lx bm=%lx",
        (ULONG)priv->vs_Window, (ULONG)priv->vs_RPort,
        (ULONG)priv->vs_BitMap));
    if (priv->vs_RPort == NULL && priv->vs_Window != NULL) {
        priv->vs_RPort = priv->vs_Window->RPort;
    }
    if (priv->vs_BitMap == NULL && priv->vs_RPort != NULL) {
        priv->vs_BitMap = priv->vs_RPort->BitMap;
    }
    priv->vs_UseC2P = 0;
    bm = priv->vs_BitMap;
    /*
     * RTG bitmaps (not standard planar, or cybergraphics' own) are
     * rtg.sink's: decline, and the engine tries the next video sink.
     * The same test as rtg.sink's, so exactly one of the two takes a
     * target. Anything else at least 3 planes deep goes through the
     * engine's C2P helper.
     */
    if (bm != NULL) {
        if (RTG_BITMAP_IS_RTG(bm)) {
            FFPLogDebug(host, "Configure: RTG bitmap,"
                " declining (rtg.sink's)");
            return FFERR_NOTSUPPORTED;
        }
        bmDepth = GetBitMapAttr(bm, BMA_DEPTH);
        FF_PTRACE((host, "Configure bmDepth=%ld", bmDepth));
        if (bmDepth >= 3 && host->fh_C2PCreate != NULL) {
            /*
             * Allocate the off-screen render target BEFORE creating
             * the C2P context, then point C2P at the off-screen bm
             * instead of the screen-shared bm we got from play.c.
             * AllocBitMap with a friend bitmap matches the screen's
             * plane layout so BltBitMapRastPort can pick its blitter
             * fast path; BMF_INTERLEAVED is required for any single-
             * pass blit on AGA, BMF_MINPLANES skips allocating the
             * empty planes above bmDepth, and BMF_CLEAR avoids a
             * one-frame ghost of the previous contents the first
             * time we composite.
             */
            priv->vs_OffscreenW = 640;
            priv->vs_OffscreenH = 480;
            priv->vs_OffscreenDepth = (UWORD)bmDepth;
            priv->vs_OffscreenBM = AllocBitMap(
                (ULONG)priv->vs_OffscreenW,
                (ULONG)priv->vs_OffscreenH,
                (ULONG)priv->vs_OffscreenDepth,
                BMF_INTERLEAVED | BMF_MINPLANES | BMF_CLEAR,
                bm);
            if (priv->vs_OffscreenBM == NULL) {
                /*
                 * Could not allocate the off-screen bitmap (almost
                 * always tight chip memory for an AGA 8-plane 640x480
                 * = 150 KiB chip frame). Fall back to writing straight
                 * to the screen bitmap - the user will see the
                 * top-left-of-screen corruption again, but at least
                 * the player will not return -1 and tear down the
                 * pipeline. Future: try smaller MaxHeight first.
                 */
                FFPLogWarn(host, "Configure: offscreen bitmap %ldx%ldx%ld"
                    " alloc failed, drawing to the screen bitmap",
                    (ULONG)priv->vs_OffscreenW, (ULONG)priv->vs_OffscreenH,
                    (ULONG)priv->vs_OffscreenDepth);
            }
            ctags[0].ti_Tag = FFC2PT_BitMap;
            ctags[0].ti_Data = (ULONG)(priv->vs_OffscreenBM != NULL ?
                priv->vs_OffscreenBM : bm);
            ctags[1].ti_Tag = FFC2PT_MaxWidth;
            ctags[1].ti_Data = 640UL;
            ctags[2].ti_Tag = FFC2PT_MaxHeight;
            ctags[2].ti_Data = 480UL;
            ctags[3].ti_Tag = TAG_DONE;
            ctags[3].ti_Data = 0;
            priv->vs_C2P = host->fh_C2PCreate(host, ctags);
            if (priv->vs_C2P != NULL) {
                priv->vs_UseC2P = 1;
                if (!VideoSinkSetupConvert(priv, host)) {
                    FFPLogWarn(host, "Configure: convert setup failed,"
                        " no C2P");
                    priv->vs_UseC2P = 0;
                }
            }
        } else {
            FFPLogWarn(host, "Configure: no display path for depth=%ld",
                bmDepth);
        }
    } else {
        FFPLogDebug(host, "Configure: no BitMap");
    }
    /*
     * Advertise sink capabilities to the engine / upstream codecs.
     * Planar targets benefit from receiving FFVF_CHUNKY8 + palette
     * instead of an RGB24 expand in the codec.
     */
    priv->vs_SinkCaps = FFVCF_RGB24 | FFVCF_YUV420P | FFVCF_CHUNKY8;
    priv->vs_PreferredFormat = FFVF_CHUNKY8;
    if (tags != NULL) {
        ULONG *caps_out;
        ULONG *pref_out;

        caps_out = (ULONG *)GetTagData(FFT_VideoSinkCaps, 0UL, tags);
        if (caps_out != NULL) {
            *caps_out = priv->vs_SinkCaps;
        }
        pref_out = (ULONG *)GetTagData(FFT_VideoPreferredFormat, 0UL, tags);
        if (pref_out != NULL) {
            *pref_out = priv->vs_PreferredFormat;
        }
    }
    FFPLogDebug(host, "Configure win=%lx depth=%ld c2p=%ld offscreen=%lx"
        " caps=%lx", (ULONG)priv->vs_Window,
        (ULONG)priv->vs_OffscreenDepth, (ULONG)priv->vs_UseC2P,
        (ULONG)priv->vs_OffscreenBM, priv->vs_SinkCaps);
    return 0;
}

static LONG FF_PLUGIN_ENTRY
VideoSinkPush(struct FFInstance *inst, struct FFBuffer *buf)
{
    struct VideoSinkPriv *priv;
    struct FFHost *host;
    struct FFTime now;
    struct FFTime deadline;
    struct FFTime prfMark;
    UWORD w;
    UWORD h;

    if (inst == NULL || inst->fi_Private == NULL || buf == NULL) {
        return -1;
    }
    priv = (struct VideoSinkPriv *)inst->fi_Private;
    host = inst->fi_Host;
    if ((buf->fb_Flags & FFBF_EOF) != 0) {
        return 0;
    }
    if (buf->fb_Type != FFBT_VIDEO) {
        return 0;
    }
    w = (UWORD)buf->fb_Video.vf_Width;
    h = (UWORD)buf->fb_Video.vf_Height;
    if (w == 0 || h == 0) {
        return 0;
    }
    if (!priv->vs_HaveSize || priv->vs_Width != w || priv->vs_Height != h) {
        ULONG need;

        need = (ULONG)w * (ULONG)h;
        if (priv->vs_Chunky != NULL) {
            host->fh_Free(priv->vs_Chunky, priv->vs_ChunkyBytes);
        }
        priv->vs_Chunky = (UBYTE *)host->fh_Alloc(need, MEMF_ANY);
        if (priv->vs_Chunky == NULL) {
            return -1;
        }
        priv->vs_ChunkyBytes = need;
        priv->vs_Width = w;
        priv->vs_Height = h;
        priv->vs_HaveSize = 1;
        /*
         * Frame period in microseconds from the per-track rational
         * frame rate. Demux fills vf_FrameRateNum / vf_FrameRateDen
         * with the QuickTime stts entry's interpretation (Num =
         * timescale, Den = sample delta), so period_us = 1e6 * Den
         * / Num. Falls back to a sane 15 fps if either field is
         * missing - some old MOV clips omit a usable stts.
         */
        if (buf->fb_Video.vf_FrameRateNum > 0 &&
            buf->fb_Video.vf_FrameRateDen > 0) {
            priv->vs_FramePeriod = (1000000UL *
                buf->fb_Video.vf_FrameRateDen) /
                buf->fb_Video.vf_FrameRateNum;
        } else {
            priv->vs_FramePeriod = 66666UL;
        }
    }
    FFTIME_SET_ZERO(&now);
    if (inst->fi_Clock != NULL && host->fh_GetTime != NULL) {
        host->fh_GetTime(inst->fi_Clock, &now);
    }
    FFTIME_COPY(&deadline, &buf->fb_Timestamp);
    FFTIME_ADD_USEC(&deadline, priv->vs_FramePeriod);
    /*
     * Late-drop only frames the chain marked optional (it does so when
     * it is far behind and has no keyframes to skip to) and that carry
     * a real timestamp. Dropping every late frame here threw away work
     * the decoder had already done: with decode the bottleneck, only
     * one frame in four reached the screen.
     */
    if ((buf->fb_Flags & FFBF_RENDER_OPTIONAL) != 0 &&
        !FFTIME_IS_NONE(&buf->fb_Timestamp) && priv->vs_FramePeriod > 0 &&
        FFTIME_CMP(&now, &deadline) > 0 &&
        priv->vs_LateRun < VS_MAX_LATE_RUN) {
        /*
         * Drop a late frame, but never more than VS_MAX_LATE_RUN in a
         * row: when the decoder cannot keep up at all (large MPEG on a
         * slow CPU) every frame is late, and dropping them all left the
         * window blank. Showing every Nth frame degrades gracefully.
         */
        priv->vs_LateRun++;
        if (host->fh_BumpDropped != NULL) {
            host->fh_BumpDropped(host, 1);
        }
        return 0;
    }
    priv->vs_LateRun = 0;
    FFTIME_COPY(&prfMark, &now);
    /*
     * Convert, fit and C2P: see vsink_render.h. w / h come back as the
     * size in the off-screen bitmap. Non-zero: nothing to show (unknown
     * format, C2P failed), so do not blit the stale bitmap.
     */
    if (VSinkRenderFrame(inst, priv, buf, &w, &h, &prfMark) != 0) {
        return 0;
    }
    if (priv->vs_UseC2P && priv->vs_C2P != NULL && host->fh_C2PRender != NULL) {
        struct BitMap *srcBM;
        struct BitMap *blitBM;
        UWORD dstW;
        UWORD dstH;
        UWORD srcBlitW;
        UWORD srcBlitH;

        /*
         * Source = our off-screen bitmap when we managed to allocate
         * one in Configure, else the host bitmap that C2P just wrote
         * into (legacy fallback path). DestX/DestY map (0,0) of the
         * decoded frame onto either the caller's viewport or, when no
         * viewport tags were supplied, the window's inner top-left like
         * play.c. BltBitMapRastPort honours the destination RastPort's
         * layer cliprects, so any other window covering the player only
         * sees its own pixels and never the video underneath. Skip the
         * blit entirely on NULL RPort (CLI / no-window paths use the
         * engine direct).
         */
        srcBM = priv->vs_OffscreenBM != NULL ?
            priv->vs_OffscreenBM : priv->vs_BitMap;
        VideoSinkVisibleSize(priv, w, h, &dstW, &dstH);
        blitBM = srcBM;
        srcBlitW = w;
        srcBlitH = h;
        /*
         * Scale to the requested viewport when the host asked for a
         * dest rectangle different from the decoded frame size. This
         * is the path that lets player.gadget keep video filling the
         * gadget rect as the parent window resizes - the gadget pushes
         * the new FFMT_Dest{Width,Height} through SetFFMovieAttrsA on
         * every OM_SET geometry change and the engine then scales each
         * subsequent frame to match.
         *
         * BitMapScale (graphics.library V36) handles planar bitmaps
         * with the blitter where possible. Overlapping source and
         * destination BitMaps are not supported, so the scaled output
         * goes into vs_ScaledBM, a separate friend-of-screen bitmap
         * we own. The scratch is grown in place when the requested
         * dest exceeds its current allocation, then reused across
         * frames - same lifetime contract as vs_OffscreenBM.
         */
        /*
         * Only scale when we own the source BitMap (vs_OffscreenBM).
         * In the legacy fallback path srcBM is vs_BitMap (the window
         * BitMap C2P wrote into directly), and reading pixels back
         * from a layered destination through BitMapScale would copy
         * whatever happens to currently be on screen at (0,0) - i.e.
         * the title bar - rather than the decoded frame. The legacy
         * path keeps the original 1:1 blit semantics in that case.
         */
        if (priv->vs_OffscreenBM != NULL && srcBM == priv->vs_OffscreenBM &&
            (dstW != w || dstH != h) &&
            w != 0 && h != 0 && dstW != 0 && dstH != 0) {
            UBYTE needReplace;

            needReplace = (UBYTE)(priv->vs_ScaledBM == NULL ||
                priv->vs_ScaledW < dstW ||
                priv->vs_ScaledH < dstH ||
                priv->vs_ScaledDepth != priv->vs_OffscreenDepth);
            if (needReplace) {
                if (priv->vs_ScaledBM != NULL) {
                    WaitBlit();   /* the blitter may still be using it */
                    FreeBitMap(priv->vs_ScaledBM);
                    priv->vs_ScaledBM = NULL;
                }
                priv->vs_ScaledW = dstW;
                priv->vs_ScaledH = dstH;
                priv->vs_ScaledDepth = priv->vs_OffscreenDepth;
                priv->vs_ScaledBM = AllocBitMap(
                    (ULONG)priv->vs_ScaledW,
                    (ULONG)priv->vs_ScaledH,
                    (ULONG)priv->vs_ScaledDepth,
                    BMF_INTERLEAVED | BMF_MINPLANES | BMF_CLEAR,
                    srcBM);
            }
            if (priv->vs_ScaledBM != NULL) {
                struct BitScaleArgs bsa;

                /*
                 * BitScaleArgs has bsa_Flags and several reserved
                 * fields (bsa_XDDA, bsa_YDDA, bsa_Reserved1/2) that
                 * graphics.library requires to be zero. Initialise
                 * every member explicitly rather than pulling in
                 * <string.h>/memset() (libc dependencies are tricky
                 * in a LoadSeg plugin running outside the application
                 * Process). Local struct on the stack is also fine
                 * to clear with a one-liner loop, but BitScaleArgs
                 * has named fields and an explicit init keeps the
                 * intent obvious.
                 */
                bsa.bsa_SrcX = 0;
                bsa.bsa_SrcY = 0;
                bsa.bsa_SrcWidth = w;
                bsa.bsa_SrcHeight = h;
                bsa.bsa_XSrcFactor = w;
                bsa.bsa_YSrcFactor = h;
                bsa.bsa_DestX = 0;
                bsa.bsa_DestY = 0;
                bsa.bsa_DestWidth = 0;
                bsa.bsa_DestHeight = 0;
                bsa.bsa_XDestFactor = dstW;
                bsa.bsa_YDestFactor = dstH;
                bsa.bsa_SrcBitMap = srcBM;
                bsa.bsa_DestBitMap = priv->vs_ScaledBM;
                bsa.bsa_Flags = 0;
                bsa.bsa_XDDA = 0;
                bsa.bsa_YDDA = 0;
                bsa.bsa_Reserved1 = 0;
                bsa.bsa_Reserved2 = 0;
                BitMapScale(&bsa);
                priv->vs_PrfScale += VideoSinkLap(inst, host, &prfMark);
                blitBM = priv->vs_ScaledBM;
                srcBlitW = dstW;
                srcBlitH = dstH;
            }
        }
        if (priv->vs_RPort != NULL && blitBM != NULL &&
            dstW != 0 && dstH != 0) {
            BltBitMapRastPort(blitBM, 0, 0, priv->vs_RPort,
                priv->vs_DestX, priv->vs_DestY,
                (LONG)srcBlitW, (LONG)srcBlitH, 0xC0);
            priv->vs_PrfBlit += VideoSinkLap(inst, host, &prfMark);
        }
    }
    if (++priv->vs_PrfN >= 50) {
        FFPLogDebug(host, "vsprof frames=%lu per-frame"
            " conv=%lums c2p=%lums scale=%lums blit=%lums",
            priv->vs_PrfN, priv->vs_PrfConv / priv->vs_PrfN / 1000UL,
            priv->vs_PrfC2P / priv->vs_PrfN / 1000UL,
            priv->vs_PrfScale / priv->vs_PrfN / 1000UL,
            priv->vs_PrfBlit / priv->vs_PrfN / 1000UL);
        priv->vs_PrfN = 0;
        priv->vs_PrfConv = 0;
        priv->vs_PrfC2P = 0;
        priv->vs_PrfScale = 0;
        priv->vs_PrfBlit = 0;
    }
    if (host->fh_NotifyVideoPresented != NULL) {
        host->fh_NotifyVideoPresented(host, inst->fi_Element,
            &buf->fb_Timestamp);
    }
    return 0;
}

static void FF_PLUGIN_ENTRY
VideoSinkClose(struct FFInstance *inst)
{
    struct VideoSinkPriv *priv;
    struct FFHost *host;

    if (inst == NULL || inst->fi_Private == NULL) {
        return;
    }
    host = inst->fi_Host;
    priv = (struct VideoSinkPriv *)inst->fi_Private;
    if (priv->vs_Chunky != NULL) {
        host->fh_Free(priv->vs_Chunky, priv->vs_ChunkyBytes);
        priv->vs_Chunky = NULL;
        priv->vs_ChunkyBytes = 0;
    }
    /*
     * Dispose the C2P context BEFORE freeing the off-screen bitmap.
     * The C2P helper caches per-plane pointers derived from this
     * BitMap when it was created (see ff_c2p.c Create); freeing the
     * BitMap first would leave the dispose path walking through
     * already-freed plane addresses if it ever decides to dereference
     * them again (current impl does not, but treat dispose order as
     * stable engine contract).
     */
    VideoSinkReleaseDisplay(priv, host);
    VSinkRenderClose(priv, host);
    VideoSinkReleaseConvert(priv, host);
    host->fh_Free(priv, sizeof(struct VideoSinkPriv));
    host->fh_Free(inst, sizeof(struct FFInstance));

    /* Pair the lazy-open in VideoSinkOpen. */
    if (host != NULL && VideoSinkUtilityRefCount > 0) {
        VideoSinkUtilityRefCount--;
        VideoSinkCloseLibs(host);
    }
}

struct GfxBase *GfxBase = NULL;
struct IntuitionBase *IntuitionBase = NULL;
