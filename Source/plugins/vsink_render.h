/*
 * SPDX-License-Identifier: BSD-2-Clause
 * SPDX-FileCopyrightText: Copyright 2026 amigazen project
 */

/*
 * vsink_render.h - planar.sink's per-frame pixel work
 *
 * planar_sink.c owns the display set-up (window, screen, off-screen and
 * scaled BitMaps, quantise and remap contexts), timing and the final
 * blit. The pixel work in between - colour conversion to pens, the
 * shrink to the off-screen bitmap and chunky-to-planar - is behind this
 * API, with
 * two implementations linked into two builds of the same plugin:
 *
 *   vsink_render.c       planar.sink        68k code, the engine's C2P
 *   vsink_render_warp.c  wasm/planar.sink   one WARP Wasm kernel pass on
 *                                          the host (warp.library V50)
 *
 * Both produce the same pixels. planar_sink.o is the same object in both
 * builds.
 */

#ifndef VSINK_RENDER_H
#define VSINK_RENDER_H

#include <exec/types.h>
#include <libraries/ffplugin.h>

struct VideoSinkPriv;

/*
 * Called by VideoSinkOpen once priv exists. The native build does
 * nothing; the Wasm build opens warp.library and a kernel context, and
 * returns FALSE (after logging why) when it cannot, so the sink does
 * not open.
 */
BOOL VSinkRenderOpen(struct VideoSinkPriv *priv, struct FFHost *host);

/* Called by VideoSinkClose before priv is freed. */
void VSinkRenderClose(struct VideoSinkPriv *priv, struct FFHost *host);

/*
 * Render buf (an FFBT_VIDEO frame of *pw x *ph pixels, vs_Chunky already
 * sized for it). Planar (vs_UseC2P): converts, shrinks it to fit the
 * off-screen bitmap if needed, and writes the planes; *pw / *ph return
 * the size now in the bitmap, ready for planar_sink.c to scale and blit.
 * Adds the stage times to vs_PrfConv / vs_PrfC2P from *prfMark.
 *
 * Returns 0, or non-zero when the frame must not be shown (an unknown
 * pixel format, or the planar conversion failed): VideoSinkPush then
 * returns without blitting.
 */
LONG VSinkRenderFrame(struct FFInstance *inst, struct VideoSinkPriv *priv,
    struct FFBuffer *buf, UWORD *pw, UWORD *ph, struct FFTime *prfMark);

#endif /* VSINK_RENDER_H */
