/*
 * SPDX-License-Identifier: BSD-2-Clause
 * SPDX-FileCopyrightText: Copyright 2026 amigazen project
 *
 * Copyright (c) 2026, amigazen project
 * All rights reserved.
 *
 * Redistribution and use in source and binary forms, with or without
 * modification, are permitted provided that the following conditions
 * are met:
 *
 * 1. Redistributions of source code must retain the above copyright
 *    notice, this list of conditions and the following disclaimer.
 *
 * 2. Redistributions in binary form must reproduce the above copyright
 *    notice, this list of conditions and the following disclaimer in
 *    the documentation and/or other materials provided with the
 *    distribution.
 *
 * THIS SOFTWARE IS PROVIDED BY THE COPYRIGHT HOLDERS AND CONTRIBUTORS
 * "AS IS" AND ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT
 * LIMITED TO, THE IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS
 * FOR A PARTICULAR PURPOSE ARE DISCLAIMED. IN NO EVENT SHALL THE
 * COPYRIGHT HOLDER OR CONTRIBUTORS BE LIABLE FOR ANY DIRECT, INDIRECT,
 * INCIDENTAL, SPECIAL, EXEMPLARY, OR CONSEQUENTIAL DAMAGES (INCLUDING,
 * BUT NOT LIMITED TO, PROCUREMENT OF SUBSTITUTE GOODS OR SERVICES;
 * LOSS OF USE, DATA, OR PROFITS; OR BUSINESS INTERRUPTION) HOWEVER
 * CAUSED AND ON ANY THEORY OF LIABILITY, WHETHER IN CONTRACT, STRICT
 * LIABILITY, OR TORT (INCLUDING NEGLIGENCE OR OTHERWISE) ARISING IN
 * ANY WAY OUT OF THE USE OF THIS SOFTWARE, EVEN IF ADVISED OF THE
 * POSSIBILITY OF SUCH DAMAGE.
 */

/*
 * fastforward/ff_c2p.h - hyper-optimised chunky-to-planar helper.
 *
 * Video sinks for AGA / OCS / ECS bitmaps need to translate 8-bit
 * chunky frames decoded in Fast RAM into planar Chip-RAM bitmaps that
 * the copper / blitter / Paula can consume without further CPU help.
 * That conversion is on the per-frame hot path of every video plugin
 * we will ship for native chipset displays, so the engine ships its
 * own helper rather than letting every plugin reinvent it.
 *
 * Algorithmic lineage. The portable fallback is the bitspread-table
 * approach popularised by Morten Eriksen's 1994 ChunkyToPlanarAsm (see
 * MarkdownDT/c2p/lib_chunky/lib-src/c2p.asm and the matching write-up
 * in MarkdownDT/c2p/Chunky_lib/). On 68020 and later the engine selects
 * a register-pack path that avoids the lookup table on the full-byte
 * hot path, because those CPUs are better at shifts / ORs than they are
 * at repeated table reads. Partial leading/trailing bytes still reuse
 * the table path because the RMW edge cost is tiny compared with the
 * full-frame body.
 *
 * Key engine-side wins beyond the inner loop:
 *
 *   * CPU selection happens once in FFC2PCreate. 68020+ gets the
 *     register-pack backend; 68000/68010 keeps the bitspread backend.
 *   * The bitspread table is built ONCE per FastForwardBase, kept in
 *     Fast RAM, and shared across every video sink instance. The
 *     register backend still keeps it available for partial-byte edges.
 *   * The plane pointer cache is computed at FFC2PCreate time. The
 *     hot path indexes into 8 pre-resolved PLANEPTRs instead of
 *     walking bm->Planes[] per row.
 *   * Destination strides, modulos, and the leading / trailing
 *     non-byte-aligned mask bytes are pre-baked. The hot path is a
 *     tight loop over chunky bytes and plane bytes with no setup
 *     overhead per call.
 *   * Source row stride (FFC2PR_SrcModulo) lets plugins decode into a
 *     larger Fast-RAM buffer than the rectangle they C2P from, which
 *     means a single decoder buffer can feed several rectangles into
 *     a window-clipped video sink without allocating per-rectangle.
 *
 * The engine does NOT manage double-buffer flipping itself: that is
 * a compositor concern best done with a copperlist (cheap) or
 * AllocSpriteData / SetRGB32 / etc. The C2P helper just produces
 * correct planar data inside the bitmap the caller hands it; the
 * caller swaps front / back planes via plane-pointer rewrites in a
 * copperlist when it wants a clean tear-free flip.
 *
 * RTG note. RTG video cards (Picasso96, CyberGraphX) have a real
 * chunky framebuffer, so they do not need this helper at all - they
 * use the existing FFBM_VRAM hint (see <libraries/ffplugin.h>) and
 * the future Source/library/ff_buffer.c VRAM allocator, then memcpy
 * straight into the card. C2P is only the AGA/OCS/ECS path.
 */

#ifndef FASTFORWARD_FF_C2P_H
#define FASTFORWARD_FF_C2P_H

#ifndef EXEC_TYPES_H
#include <exec/types.h>
#endif

#ifndef GRAPHICS_GFX_H
#include <graphics/gfx.h>
#endif

#ifndef UTILITY_TAGITEM_H
#include <utility/tagitem.h>
#endif

/* ------------------------------------------------------------------ */
/* Opaque context - allocated by FFC2PCreate, freed by FFC2PDispose.   */
/*                                                                      */
/* The implementation in Source/library/ff_c2p.c casts this to its     */
/* private struct FFC2PContextImpl. The publicly visible fields stay  */
/* additive; field names use the cc_ prefix in the impl so apps that   */
/* inspect the struct (debuggers, profilers) get an honest view.       */
/* ------------------------------------------------------------------ */
struct FFC2PContext;

/* ------------------------------------------------------------------ */
/* Per-call request describing one chunky -> planar rectangle blit.    */
/*                                                                      */
/* Designed so the same request shape covers full-frame video updates  */
/* AND partial-rectangle dirty-region work without forcing the caller  */
/* to allocate a temporary copy of just the dirty bytes.                */
/* ------------------------------------------------------------------ */
struct FFC2PRequest {
    APTR    cr_Chunky;          /* source chunky bytes (Fast RAM)        */
    UWORD   cr_StartX;          /* destination X (pixels) in BitMap      */
    UWORD   cr_StartY;          /* destination Y (pixels) in BitMap      */
    UWORD   cr_Width;           /* rectangle width (pixels)              */
    UWORD   cr_Height;          /* rectangle height (pixels)             */
    UWORD   cr_SrcModulo;       /* source row stride in bytes, 0=Width   */
    UWORD   cr_Pad;             /* future use, set to 0 by caller        */
    ULONG   cr_Flags;           /* FFC2PF_*                              */
};

/* Per-call flags (cr_Flags) */
#define FFC2PF_NONE            0x00000000UL
#define FFC2PF_NO_TRAILING_RMW 0x00000001UL  /*
                                              * Trailing-bits handler
                                              * normally read-modify-
                                              * writes the last
                                              * partial plane byte so
                                              * existing pixels under
                                              * the right edge of the
                                              * rectangle survive the
                                              * blit. Set this flag
                                              * when the caller knows
                                              * the rectangle is byte-
                                              * aligned on the right
                                              * (the common case for a
                                              * full-frame video sink)
                                              * and the engine will
                                              * skip the RMW.
                                              */
#define FFC2PF_NO_LEADING_RMW  0x00000002UL  /* same for the left edge */
#define FFC2PF_REENTRANT       0x00000004UL  /*
                                              * Caller promises this
                                              * context will only ever
                                              * be touched by the
                                              * calling task, so the
                                              * engine can skip the
                                              * Forbid() it would
                                              * otherwise wrap around
                                              * mutating the cached
                                              * plane-pointer array.
                                              */

/* ------------------------------------------------------------------ */
/* CreateFFC2P tags                                                     */
/*                                                                      */
/* Tag base reuses FF_TAGBASE so it fits into the same engine-wide tag */
/* namespace as the rest of the public API. The 0x600 slice was unused */
/* before this header landed (0x500 is FFMETA_*, 0x550 reserved for    */
/* event payload tags in <libraries/fastforward.h>).                    */
/*                                                                      */
/* FF_TAGBASE itself is defined in <libraries/fastforward.h>; we do    */
/* not redefine it here so callers must include that header first.     */
/* The reproduction below is the same numeric value, kept only as a    */
/* fallback for stand-alone use of this header in a tooling context.   */
/* ------------------------------------------------------------------ */
#ifndef FF_TAGBASE
#define FF_TAGBASE  (TAG_USER + 0xFF0000)
#endif

#define FFC2PT_BitMap        (FF_TAGBASE + 0x600) /* (struct BitMap *) - dest */
#define FFC2PT_MaxWidth      (FF_TAGBASE + 0x601) /* (UWORD) widest blit       */
#define FFC2PT_MaxHeight     (FF_TAGBASE + 0x602) /* (UWORD) tallest blit      */
#define FFC2PT_Depth         (FF_TAGBASE + 0x603) /* (ULONG) defaults to bm    */
#define FFC2PT_Interleaved   (FF_TAGBASE + 0x604) /* (BOOL) bm is interleaved  */
#define FFC2PT_AssumeAligned (FF_TAGBASE + 0x605) /*
                                                   * (BOOL) caller promises
                                                   * every cr_StartX and
                                                   * cr_Width passed to
                                                   * RenderFFC2P will be a
                                                   * multiple of 8. Lets the
                                                   * engine pick the
                                                   * leading/trailing-free
                                                   * fast path at create
                                                   * time and avoid the
                                                   * per-call check.
                                                   */

/* ------------------------------------------------------------------ */
/* Return codes from RenderFFC2P                                        */
/* ------------------------------------------------------------------ */
#define FFC2P_OK              0
#define FFC2P_BAD_REQUEST    -1   /* NULL pointer, zero size, etc.       */
#define FFC2P_OUT_OF_RANGE   -2   /* request rectangle escapes BitMap    */
#define FFC2P_NOT_IMPLEMENTED -3  /* path not supported (future feature) */

#endif /* FASTFORWARD_FF_C2P_H */
