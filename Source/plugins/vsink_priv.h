/*
 * SPDX-License-Identifier: BSD-2-Clause
 * SPDX-FileCopyrightText: Copyright 2026 amigazen project
 */

/*
 * vsink_priv.h - planar.sink's instance state, shared by planar_sink.c and
 * the two implementations of its per-frame pixel work (vsink_render.h):
 * vsink_render.c (native, the planar.sink build) and vsink_render_warp.c
 * (WARP Wasm kernel, the wasm/planar.sink build).
 */

#ifndef VSINK_PRIV_H
#define VSINK_PRIV_H

#include <exec/types.h>
#include <graphics/gfx.h>
#include <graphics/rastport.h>
#include <intuition/intuition.h>

#include <libraries/ffplugin.h>
#include <libraries/fastforward.h>

struct VideoSinkPriv {
    struct Window    *vs_Window;
    struct RastPort  *vs_RPort;
    struct BitMap    *vs_BitMap;
    LONG              vs_DestX;
    LONG              vs_DestY;
    ULONG             vs_DestWidth;
    ULONG             vs_DestHeight;
    APTR              vs_C2P;
    UBYTE            *vs_Chunky;
    ULONG             vs_ChunkyBytes;
    UWORD             vs_Width;
    UWORD             vs_Height;
    UBYTE             vs_UseC2P;
    UBYTE             vs_HaveSize;
    UBYTE             vs_Pad[2];
    ULONG             vs_FramePeriod;
    ULONG                vs_LateRun;      /* consecutive late drops */
    /* Per-stage render profile (us, summed over vs_PrfN frames). */
    ULONG             vs_PrfN;
    ULONG             vs_PrfConv;
    ULONG             vs_PrfC2P;
    ULONG             vs_PrfScale;
    ULONG             vs_PrfBlit;
    /*
     * Off-screen render target for the C2P path. Without this, the
     * C2P helper writes pixels straight into vs_BitMap, which on the
     * default play.c host is window->RPort->BitMap, i.e. the SCREEN'S
     * bitmap. C2P starts at (0,0) in that bitmap, so we were
     * splattering the top-left of the desktop with raw planar Cinepak
     * output, and the subsequent BltBitMapRastPort(0,0 -> 0,0) just
     * reblitted that same corrupted screen-corner back into the
     * window. The user reported both "corruption inside the window"
     * (the blit's clipped portion) and "corruption outside the
     * window" (the C2P punching straight through the layer system).
     *
     * vs_OffscreenBM is a friend-of-screen interleaved planar BitMap
     * we own; C2P targets it and BltBitMapRastPort blits from it to
     * vs_RPort at the window's BorderLeft / BorderTop. The blit is
     * layer-aware via vs_RPort, so other windows that overlap the
     * player keep their pixels. The bitmap is sized for the
     * 640 x 480 worst case at Configure time and reused across
     * resolution changes (the C2P helper itself caps both axes).
     */
    struct BitMap    *vs_OffscreenBM;
    UWORD             vs_OffscreenW;
    UWORD             vs_OffscreenH;
    UWORD             vs_OffscreenDepth;
    /*
     * Scaled scratch BitMap for the BitMapScale() stretch step. The
     * C2P path writes the decoded frame into vs_OffscreenBM at native
     * (vs_Width, vs_Height); when the host requests a different
     * destination rectangle via FFMT_Dest{Width,Height}, BitMapScale()
     * stretches the offscreen into this scratch (which is sized to
     * the dest rectangle), then BltBitMapRastPort copies it to the
     * window RastPort. Overlapping source and destination BitMaps
     * are not supported by BitMapScale (graphics.library V36 doc),
     * which is why this is a separate scratch and not an in-place
     * stretch on vs_OffscreenBM. Allocated lazily on first scaled
     * frame, grown when the requested dest exceeds the current
     * scratch size, freed in Close.
     */
    struct BitMap    *vs_ScaledBM;
    UWORD             vs_ScaledW;
    UWORD             vs_ScaledH;
    UWORD             vs_ScaledDepth;
    /*
     * Engine-owned quantise / palette-remap contexts created at
     * Configure time from the target screen ColorMap. RGB24 and YUV
     * frames use vs_Quant; FFVF_CHUNKY8 frames with fb_Palette use
     * vs_PalRemap so palette codecs avoid an RGB24 expand step.
     */
    APTR              vs_Quant;
    APTR              vs_PalRemap;
    APTR              vs_QuantCMap;    /* ColorMap they were built from */
    /*
     * YUV -> pen lookup for FFVF_YUV420P on palette screens, indexed
     * (Y>>2)<<10 | (U>>3)<<5 | (V>>3) (64 KB). Built from vs_Quant on
     * the first frame; vs_YuvLutQuant records which quant context it
     * was built from so a rebuilt context invalidates it.
     */
    UBYTE            *vs_YuvLut;
    APTR              vs_YuvLutQuant;
    ULONG             vs_SinkCaps;
    ULONG             vs_PreferredFormat;
    /* The render implementation's own state (vsink_render.h); may be NULL */
    APTR              vs_Render;
};

#define VIDEO_SINK_YUVLUT_BYTES 65536UL

/* planar_sink.c helpers the render implementations share */
void VideoSinkVisibleSize(struct VideoSinkPriv *priv, UWORD srcW,
    UWORD srcH, UWORD *outW, UWORD *outH);
ULONG VideoSinkLap(struct FFInstance *inst, struct FFHost *host,
    struct FFTime *mark);
/*
 * The YUV -> pen table for vs_Quant, built on first use and again when
 * vs_Quant changes. NULL without a quant context or memory.
 */
UBYTE *VideoSinkYuvLut(struct VideoSinkPriv *priv, struct FFHost *host);

#endif /* VSINK_PRIV_H */
