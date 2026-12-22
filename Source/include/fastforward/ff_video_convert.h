/*
 * SPDX-License-Identifier: BSD-2-Clause
 * SPDX-FileCopyrightText: Copyright 2026 amigazen project
 *
 * fastforward/ff_video_convert.h - shared RGB quantise and palette remap.
 *
 * planar.sink previously owned a private 6x6x6 colour cube and 32 KiB
 * inverse LUT for per-pixel RGB24 -> Workbench pen conversion. Palette
 * codecs that emit FFVF_CHUNKY8 need a one-time palette -> pen remap
 * instead. Both paths live in the engine so every sink and codec shares
 * the same tuned tables and ObtainBestPen reservation logic.
 */

#ifndef FASTFORWARD_FF_VIDEO_CONVERT_H
#define FASTFORWARD_FF_VIDEO_CONVERT_H

#ifndef EXEC_TYPES_H
#include <exec/types.h>
#endif

#ifndef UTILITY_TAGITEM_H
#include <utility/tagitem.h>
#endif

struct FFQuantContext;
struct FFPalRemapContext;

#ifndef FF_TAGBASE
#define FF_TAGBASE  (TAG_USER + 0xFF0000)
#endif

#define FFQUANTT_ColorMap    (FF_TAGBASE + 0x610) /* (struct ColorMap *) */
#define FFPALREMAPT_ColorMap (FF_TAGBASE + 0x611) /* (struct ColorMap *) */

#define FFQUANT_CUBE_ENTRIES 216
#define FFQUANT_LUT_BYTES    32768UL

APTR FFQuantCreate(struct TagItem *tags);
void FFQuantDispose(APTR ctx);
void FFQuantRgb(APTR ctx, UBYTE r, UBYTE g, UBYTE b, UBYTE *out_pen);
void FFQuantFrame(APTR ctx, const UBYTE *rgb24, UWORD w, UWORD h,
    UBYTE *chunky_out);

APTR FFPalRemapCreate(struct TagItem *tags);
void FFPalRemapDispose(APTR ctx);
LONG FFPalRemapBuild(APTR ctx, const UBYTE *rgb888, ULONG count,
    APTR colormap);
void FFPalRemapFrame(APTR ctx, const UBYTE *chunky_in, ULONG pixels,
    UBYTE *chunky_out);

#endif /* FASTFORWARD_FF_VIDEO_CONVERT_H */
