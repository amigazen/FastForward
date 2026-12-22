/*
 * SPDX-License-Identifier: BSD-2-Clause
 * SPDX-FileCopyrightText: Copyright 2026 amigazen project
 */

/*
 * rtg_render.h - rtg.sink's per-frame pixel conversion
 *
 * rtg_sink.c owns the display set-up (target, pixel format, off-screen
 * bitmap, pens and tables), timing and the final write to the window.
 * The conversion in between - sample the frame to the output size and
 * convert it to rs_Pix in rs_Out - is behind this API, with two
 * implementations linked into two builds of the same plugin:
 *
 *   rtg_render.c       rtg.sink        rtg_conv.c in 68k code
 *   rtg_render_warp.c  wasm/rtg.sink   rtg_conv.c as a WARP Wasm kernel
 *                                      (warp.library V50)
 *
 * Both produce the same bytes. rtg_sink.o is the same object in both
 * builds.
 */

#ifndef RTG_RENDER_H
#define RTG_RENDER_H

#include <exec/types.h>
#include <libraries/ffplugin.h>

struct RtgSinkPriv;

/*
 * Called by RtgSinkOpen once priv exists. The native build sets up its
 * scratch; the Wasm build opens warp.library and a kernel context, and
 * returns FALSE (after logging why) when it cannot, so the sink does
 * not open.
 */
BOOL RtgRenderOpen(struct RtgSinkPriv *priv, struct FFHost *host);

/* Called by RtgSinkClose before priv is freed. */
void RtgRenderClose(struct RtgSinkPriv *priv, struct FFHost *host);

/*
 * Convert buf's frame (RTK_FMT_* fmt, framelen bytes readable) into
 * rs_Out: rs_OutW x rs_OutH pixels of rs_Pix, rows rs_OutModulo apart.
 * rs_Pal / rs_Map / the pen tables are ready for the format. Returns
 * RTK_OK, or an RTK_ERR_* / -100 code when nothing was converted.
 */
LONG RtgRenderFrame(struct RtgSinkPriv *priv, struct FFHost *host,
    struct FFBuffer *buf, ULONG fmt, ULONG framelen);

#endif /* RTG_RENDER_H */
