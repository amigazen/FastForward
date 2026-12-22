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
 * ff_c2p.c - hyper-optimised chunky-to-planar helper for AGA/OCS/ECS video.
 *
 * Algorithm choices:
 *
 *   68020+ path: register-pack C2P. Eight chunky pixels are packed into
 *   eight planar bytes with shifts and ORs only. The 32-pixel path packs
 *   four 8-pixel groups and writes one long per plane. This avoids the
 *   bitspread table's data-cache traffic on 030/040/060 systems, where
 *   register work is cheaper than memory lookups.
 *
 *   68000/68010 path: Morten Eriksen / Wanja Pernath bitspread-table C2P
 *   (see c2p/lib_chunky). For each chunky source byte the 8 pixel values
 *   are pre-expanded into 8 plane bits via a 256 x 8 byte lookup table
 *   (the "bitspread table"). Eight consecutive chunky bytes are accumulated
 *   into a pair of 32-bit registers with shift+OR.
 *
 * Engine-side optimisations beyond the inner loop:
 *
 *   * The bitspread table is built ONCE per FastForwardBase and kept in
 *     Fast RAM (fb_C2PTable). Every FFC2PContext shares it.
 *   * At Create time we resolve all plane pointers and pre-compute row
 *     modulo, leading/trailing bit counts, and the insert jump table
 *     so RenderFFC2P spends almost all CPU budget inside the hot loop.
 *   * The 32-pixels-per-iteration path is taken when
 *     the remaining byte-aligned width is >= 32 AND the destination
 *     plane address is long-aligned (68000-safe odd-address check).
 *
 * Future work (see FastForward/TODO.md):
 *   * Hand-written 68020+/68040+/68060 __asm__ inner loops.
 *   * Blitter-assisted plane scatter for very wide frames (640+).
 *   * Interleaved-bitmap support (FFC2PT_Interleaved tag is reserved).
 */

#include <exec/types.h>
#include <exec/memory.h>
#include <exec/execbase.h>
#include <proto/exec.h>
#include <proto/dos.h>
#include <proto/utility.h>
#include <graphics/gfx.h>

#include <libraries/fastforward.h>
#include <fastforward/ff_internal.h>
#include <fastforward/ff_c2p.h>

extern struct ExecBase *SysBase;
extern struct DosLibrary *DOSBase;

#define FFC2P_TABLE_BYTES  (256UL * 8UL)
#define FFC2P_MAX_PLANES   8

/*
 * Private context. The public struct FFC2PContext is an opaque typedef
 * in ff_c2p.h; this is what CreateFFC2PA actually allocates.
 */
struct FFC2PContextImpl {
    struct FastForwardBase *ci_Base;
    struct BitMap         *ci_BitMap;
    UBYTE                  ci_Depth;
    UBYTE                  ci_Flags;
    UBYTE                  ci_Mode;
    UBYTE                  ci_Pad;
    UWORD                  ci_MaxWidth;
    UWORD                  ci_MaxHeight;
    UWORD                  ci_BytesPerRow;
    /*
     * Resolved plane base pointers, indexed 0..ci_Depth-1 (plane 0 = LSB).
     * Cached at create time so the hot path never walks bm->Planes[].
     */
    UBYTE                 *ci_Planes[FFC2P_MAX_PLANES];
    /*
     * Pre-baked insert jump targets for 8-pixel and 32-pixel stores.
     * ci_Insert8[depth-1] points at the plane-N handler for depth planes.
     * ci_Insert32[depth-1] is the long-word variant.
     * Unused entries are NULL.
     */
    void (*ci_Insert8[FFC2P_MAX_PLANES])(struct FFC2PContextImpl *ctx,
        ULONG dstOffset, UBYTE p0, UBYTE p1, UBYTE p2, UBYTE p3,
        UBYTE p4, UBYTE p5, UBYTE p6, UBYTE p7);
    void (*ci_Insert32[FFC2P_MAX_PLANES])(struct FFC2PContextImpl *ctx,
        ULONG dstOffset, ULONG p0, ULONG p1, ULONG p2, ULONG p3,
        ULONG p4, ULONG p5, ULONG p6, ULONG p7);
};

/* ci_Flags bits (private, not exported) */
#define CIF_ASSUME_ALIGNED  0x01

/* ci_Mode values */
#define C2PM_BITSPREAD      0
#define C2PM_REGISTER       1

static ULONG FFC2PSelectMode(VOID);

/* ------------------------------------------------------------------ */
/* Bitspread table                                                      */
/* ------------------------------------------------------------------ */

static VOID
FFC2PBuildTable(UBYTE *table)
{
    ULONG idx;
    ULONG bit;
    UBYTE val;

    /*
     * For each possible chunky byte value (0..255), expand its 8 bits
     * into 8 consecutive table bytes (one per plane, LSB plane first).
     * A set bit in the source byte becomes 0x01 in the corresponding
     * plane column; a clear bit becomes 0x00.
     */
    for (idx = 0; idx < 256UL; idx++) {
        val = (UBYTE)idx;
        for (bit = 0; bit < 8UL; bit++) {
            if ((val & 1U) != 0U) {
                table[(idx * 8UL) + bit] = 1U;
            } else {
                table[(idx * 8UL) + bit] = 0U;
            }
            val = (UBYTE)(val >> 1);
        }
    }
}

static APTR
FFC2PEnsureTable(struct FastForwardBase *base)
{
    APTR table;

    if (base == NULL) {
        return NULL;
    }
    if (base->fb_C2PTable != NULL) {
        return base->fb_C2PTable;
    }

    table = AllocMem(FFC2P_TABLE_BYTES, MEMF_ANY);
    if (table == NULL) {
        return NULL;
    }
    FFC2PBuildTable((UBYTE *)table);
    base->fb_C2PTable = table;
    return table;
}

VOID
FFC2PFreeSharedTable(struct FastForwardBase *base)
{
    if (base == NULL) {
        return;
    }
    if (base->fb_C2PTable != NULL) {
        FreeMem(base->fb_C2PTable, FFC2P_TABLE_BYTES);
        base->fb_C2PTable = NULL;
    }
    base->fb_C2PRefCount = 0;
}

static ULONG
FFC2PSelectMode(VOID)
{
    ULONG flags;

    flags = 0UL;
    if (SysBase != NULL) {
        flags = (ULONG)SysBase->AttnFlags;
    }

#ifdef AFF_68060
    if ((flags & AFF_68060) != 0UL) {
        return C2PM_REGISTER;
    }
#endif
#ifdef AFF_68040
    if ((flags & AFF_68040) != 0UL) {
        return C2PM_REGISTER;
    }
#endif
#ifdef AFF_68030
    if ((flags & AFF_68030) != 0UL) {
        return C2PM_REGISTER;
    }
#endif
#ifdef AFF_68020
    if ((flags & AFF_68020) != 0UL) {
        return C2PM_REGISTER;
    }
#endif

    return C2PM_BITSPREAD;
}

/* ------------------------------------------------------------------ */
/* Plane insert helpers (8 pixels = 1 byte per plane)                   */
/* ------------------------------------------------------------------ */

static VOID
FFC2PIns8P1(struct FFC2PContextImpl *ctx, ULONG off,
    UBYTE p0, UBYTE p1, UBYTE p2, UBYTE p3,
    UBYTE p4, UBYTE p5, UBYTE p6, UBYTE p7)
{
    (void)p1; (void)p2; (void)p3; (void)p4; (void)p5; (void)p6; (void)p7;
    ctx->ci_Planes[0][off] = p0;
}

static VOID
FFC2PIns8P2(struct FFC2PContextImpl *ctx, ULONG off,
    UBYTE p0, UBYTE p1, UBYTE p2, UBYTE p3,
    UBYTE p4, UBYTE p5, UBYTE p6, UBYTE p7)
{
    (void)p2; (void)p3; (void)p4; (void)p5; (void)p6; (void)p7;
    ctx->ci_Planes[0][off] = p0;
    ctx->ci_Planes[1][off] = p1;
}

static VOID
FFC2PIns8P3(struct FFC2PContextImpl *ctx, ULONG off,
    UBYTE p0, UBYTE p1, UBYTE p2, UBYTE p3,
    UBYTE p4, UBYTE p5, UBYTE p6, UBYTE p7)
{
    (void)p3; (void)p4; (void)p5; (void)p6; (void)p7;
    ctx->ci_Planes[0][off] = p0;
    ctx->ci_Planes[1][off] = p1;
    ctx->ci_Planes[2][off] = p2;
}

static VOID
FFC2PIns8P4(struct FFC2PContextImpl *ctx, ULONG off,
    UBYTE p0, UBYTE p1, UBYTE p2, UBYTE p3,
    UBYTE p4, UBYTE p5, UBYTE p6, UBYTE p7)
{
    (void)p4; (void)p5; (void)p6; (void)p7;
    ctx->ci_Planes[0][off] = p0;
    ctx->ci_Planes[1][off] = p1;
    ctx->ci_Planes[2][off] = p2;
    ctx->ci_Planes[3][off] = p3;
}

static VOID
FFC2PIns8P5(struct FFC2PContextImpl *ctx, ULONG off,
    UBYTE p0, UBYTE p1, UBYTE p2, UBYTE p3,
    UBYTE p4, UBYTE p5, UBYTE p6, UBYTE p7)
{
    (void)p5; (void)p6; (void)p7;
    ctx->ci_Planes[0][off] = p0;
    ctx->ci_Planes[1][off] = p1;
    ctx->ci_Planes[2][off] = p2;
    ctx->ci_Planes[3][off] = p3;
    ctx->ci_Planes[4][off] = p4;
}

static VOID
FFC2PIns8P6(struct FFC2PContextImpl *ctx, ULONG off,
    UBYTE p0, UBYTE p1, UBYTE p2, UBYTE p3,
    UBYTE p4, UBYTE p5, UBYTE p6, UBYTE p7)
{
    (void)p6; (void)p7;
    ctx->ci_Planes[0][off] = p0;
    ctx->ci_Planes[1][off] = p1;
    ctx->ci_Planes[2][off] = p2;
    ctx->ci_Planes[3][off] = p3;
    ctx->ci_Planes[4][off] = p4;
    ctx->ci_Planes[5][off] = p5;
}

static VOID
FFC2PIns8P7(struct FFC2PContextImpl *ctx, ULONG off,
    UBYTE p0, UBYTE p1, UBYTE p2, UBYTE p3,
    UBYTE p4, UBYTE p5, UBYTE p6, UBYTE p7)
{
    (void)p7;
    ctx->ci_Planes[0][off] = p0;
    ctx->ci_Planes[1][off] = p1;
    ctx->ci_Planes[2][off] = p2;
    ctx->ci_Planes[3][off] = p3;
    ctx->ci_Planes[4][off] = p4;
    ctx->ci_Planes[5][off] = p5;
    ctx->ci_Planes[6][off] = p6;
}

static VOID
FFC2PIns8P8(struct FFC2PContextImpl *ctx, ULONG off,
    UBYTE p0, UBYTE p1, UBYTE p2, UBYTE p3,
    UBYTE p4, UBYTE p5, UBYTE p6, UBYTE p7)
{
    ctx->ci_Planes[0][off] = p0;
    ctx->ci_Planes[1][off] = p1;
    ctx->ci_Planes[2][off] = p2;
    ctx->ci_Planes[3][off] = p3;
    ctx->ci_Planes[4][off] = p4;
    ctx->ci_Planes[5][off] = p5;
    ctx->ci_Planes[6][off] = p6;
    ctx->ci_Planes[7][off] = p7;
}

/* ------------------------------------------------------------------ */
/* Plane insert helpers (32 pixels = 1 long per plane)                    */
/* ------------------------------------------------------------------ */

static VOID
FFC2PIns32P1(struct FFC2PContextImpl *ctx, ULONG off,
    ULONG p0, ULONG p1, ULONG p2, ULONG p3,
    ULONG p4, ULONG p5, ULONG p6, ULONG p7)
{
    ULONG *lp;
    (void)p1; (void)p2; (void)p3; (void)p4; (void)p5; (void)p6; (void)p7;
    lp = (ULONG *)(ctx->ci_Planes[0] + off);
    *lp = p0;
}

static VOID
FFC2PIns32P2(struct FFC2PContextImpl *ctx, ULONG off,
    ULONG p0, ULONG p1, ULONG p2, ULONG p3,
    ULONG p4, ULONG p5, ULONG p6, ULONG p7)
{
    ULONG *lp;
    (void)p2; (void)p3; (void)p4; (void)p5; (void)p6; (void)p7;
    lp = (ULONG *)(ctx->ci_Planes[0] + off);
    *lp = p0;
    lp = (ULONG *)(ctx->ci_Planes[1] + off);
    *lp = p1;
}

static VOID
FFC2PIns32P3(struct FFC2PContextImpl *ctx, ULONG off,
    ULONG p0, ULONG p1, ULONG p2, ULONG p3,
    ULONG p4, ULONG p5, ULONG p6, ULONG p7)
{
    ULONG *lp;
    (void)p3; (void)p4; (void)p5; (void)p6; (void)p7;
    lp = (ULONG *)(ctx->ci_Planes[0] + off);
    *lp = p0;
    lp = (ULONG *)(ctx->ci_Planes[1] + off);
    *lp = p1;
    lp = (ULONG *)(ctx->ci_Planes[2] + off);
    *lp = p2;
}

static VOID
FFC2PIns32P4(struct FFC2PContextImpl *ctx, ULONG off,
    ULONG p0, ULONG p1, ULONG p2, ULONG p3,
    ULONG p4, ULONG p5, ULONG p6, ULONG p7)
{
    ULONG *lp;
    (void)p4; (void)p5; (void)p6; (void)p7;
    lp = (ULONG *)(ctx->ci_Planes[0] + off);
    *lp = p0;
    lp = (ULONG *)(ctx->ci_Planes[1] + off);
    *lp = p1;
    lp = (ULONG *)(ctx->ci_Planes[2] + off);
    *lp = p2;
    lp = (ULONG *)(ctx->ci_Planes[3] + off);
    *lp = p3;
}

static VOID
FFC2PIns32P5(struct FFC2PContextImpl *ctx, ULONG off,
    ULONG p0, ULONG p1, ULONG p2, ULONG p3,
    ULONG p4, ULONG p5, ULONG p6, ULONG p7)
{
    ULONG *lp;
    (void)p5; (void)p6; (void)p7;
    lp = (ULONG *)(ctx->ci_Planes[0] + off);
    *lp = p0;
    lp = (ULONG *)(ctx->ci_Planes[1] + off);
    *lp = p1;
    lp = (ULONG *)(ctx->ci_Planes[2] + off);
    *lp = p2;
    lp = (ULONG *)(ctx->ci_Planes[3] + off);
    *lp = p3;
    lp = (ULONG *)(ctx->ci_Planes[4] + off);
    *lp = p4;
}

static VOID
FFC2PIns32P6(struct FFC2PContextImpl *ctx, ULONG off,
    ULONG p0, ULONG p1, ULONG p2, ULONG p3,
    ULONG p4, ULONG p5, ULONG p6, ULONG p7)
{
    ULONG *lp;
    (void)p6; (void)p7;
    lp = (ULONG *)(ctx->ci_Planes[0] + off);
    *lp = p0;
    lp = (ULONG *)(ctx->ci_Planes[1] + off);
    *lp = p1;
    lp = (ULONG *)(ctx->ci_Planes[2] + off);
    *lp = p2;
    lp = (ULONG *)(ctx->ci_Planes[3] + off);
    *lp = p3;
    lp = (ULONG *)(ctx->ci_Planes[4] + off);
    *lp = p4;
    lp = (ULONG *)(ctx->ci_Planes[5] + off);
    *lp = p5;
}

static VOID
FFC2PIns32P7(struct FFC2PContextImpl *ctx, ULONG off,
    ULONG p0, ULONG p1, ULONG p2, ULONG p3,
    ULONG p4, ULONG p5, ULONG p6, ULONG p7)
{
    ULONG *lp;
    (void)p7;
    lp = (ULONG *)(ctx->ci_Planes[0] + off);
    *lp = p0;
    lp = (ULONG *)(ctx->ci_Planes[1] + off);
    *lp = p1;
    lp = (ULONG *)(ctx->ci_Planes[2] + off);
    *lp = p2;
    lp = (ULONG *)(ctx->ci_Planes[3] + off);
    *lp = p3;
    lp = (ULONG *)(ctx->ci_Planes[4] + off);
    *lp = p4;
    lp = (ULONG *)(ctx->ci_Planes[5] + off);
    *lp = p5;
    lp = (ULONG *)(ctx->ci_Planes[6] + off);
    *lp = p6;
}

static VOID
FFC2PIns32P8(struct FFC2PContextImpl *ctx, ULONG off,
    ULONG p0, ULONG p1, ULONG p2, ULONG p3,
    ULONG p4, ULONG p5, ULONG p6, ULONG p7)
{
    ULONG *lp;
    lp = (ULONG *)(ctx->ci_Planes[0] + off);
    *lp = p0;
    lp = (ULONG *)(ctx->ci_Planes[1] + off);
    *lp = p1;
    lp = (ULONG *)(ctx->ci_Planes[2] + off);
    *lp = p2;
    lp = (ULONG *)(ctx->ci_Planes[3] + off);
    *lp = p3;
    lp = (ULONG *)(ctx->ci_Planes[4] + off);
    *lp = p4;
    lp = (ULONG *)(ctx->ci_Planes[5] + off);
    *lp = p5;
    lp = (ULONG *)(ctx->ci_Planes[6] + off);
    *lp = p6;
    lp = (ULONG *)(ctx->ci_Planes[7] + off);
    *lp = p7;
}

/* Jump tables indexed by depth-1 */
static void (* const s_Insert8Tab[FFC2P_MAX_PLANES])(struct FFC2PContextImpl *,
    ULONG, UBYTE, UBYTE, UBYTE, UBYTE, UBYTE, UBYTE, UBYTE, UBYTE) = {
    FFC2PIns8P1, FFC2PIns8P2, FFC2PIns8P3, FFC2PIns8P4,
    FFC2PIns8P5, FFC2PIns8P6, FFC2PIns8P7, FFC2PIns8P8
};

static void (* const s_Insert32Tab[FFC2P_MAX_PLANES])(struct FFC2PContextImpl *,
    ULONG, ULONG, ULONG, ULONG, ULONG, ULONG, ULONG, ULONG, ULONG) = {
    FFC2PIns32P1, FFC2PIns32P2, FFC2PIns32P3, FFC2PIns32P4,
    FFC2PIns32P5, FFC2PIns32P6, FFC2PIns32P7, FFC2PIns32P8
};

/* ------------------------------------------------------------------ */
/* Bit-accumulation helpers                                             */
/* ------------------------------------------------------------------ */

/*
 * Spread the low and high 32-bit accumulators (built from 8 chunky bytes)
 * into 8 plane-byte outputs. Mirrors the "spread bits to all registers"
 * stanza in c2p.asm convert8bytes.
 */
static VOID
FFC2PSpread8(ULONG lo, ULONG hi,
    UBYTE *p0, UBYTE *p1, UBYTE *p2, UBYTE *p3,
    UBYTE *p4, UBYTE *p5, UBYTE *p6, UBYTE *p7)
{
    *p0 = (UBYTE)(lo & 0xFFUL);
    *p1 = (UBYTE)((lo >> 8) & 0xFFUL);
    *p2 = (UBYTE)((lo >> 16) & 0xFFUL);
    *p3 = (UBYTE)((lo >> 24) & 0xFFUL);
    *p4 = (UBYTE)(hi & 0xFFUL);
    *p5 = (UBYTE)((hi >> 8) & 0xFFUL);
    *p6 = (UBYTE)((hi >> 16) & 0xFFUL);
    *p7 = (UBYTE)((hi >> 24) & 0xFFUL);
}

static ULONG
FFC2PPackPlaneLong(UBYTE b0, UBYTE b1, UBYTE b2, UBYTE b3)
{
    /*
     * 68k is big-endian: the most significant byte of the ULONG is
     * written first. Pack the four 8-pixel columns in display order so
     * a single long store writes b0,b1,b2,b3 to the plane.
     */
    return (((ULONG)b0) << 24)
        | (((ULONG)b1) << 16)
        | (((ULONG)b2) << 8)
        | ((ULONG)b3);
}

#define FFC2P_PACK_PIXEL(idx, shift) \
    b = src[(idx)]; \
    q0 |= (UBYTE)((b & 0x01U) << (shift)); \
    q1 |= (UBYTE)(((b >> 1) & 0x01U) << (shift)); \
    q2 |= (UBYTE)(((b >> 2) & 0x01U) << (shift)); \
    q3 |= (UBYTE)(((b >> 3) & 0x01U) << (shift)); \
    q4 |= (UBYTE)(((b >> 4) & 0x01U) << (shift)); \
    q5 |= (UBYTE)(((b >> 5) & 0x01U) << (shift)); \
    q6 |= (UBYTE)(((b >> 6) & 0x01U) << (shift)); \
    q7 |= (UBYTE)(((b >> 7) & 0x01U) << (shift))

static VOID
FFC2PPackChunky8(UBYTE *src,
    UBYTE *p0, UBYTE *p1, UBYTE *p2, UBYTE *p3,
    UBYTE *p4, UBYTE *p5, UBYTE *p6, UBYTE *p7)
{
    UBYTE b;
    UBYTE q0;
    UBYTE q1;
    UBYTE q2;
    UBYTE q3;
    UBYTE q4;
    UBYTE q5;
    UBYTE q6;
    UBYTE q7;

    q0 = 0U;
    q1 = 0U;
    q2 = 0U;
    q3 = 0U;
    q4 = 0U;
    q5 = 0U;
    q6 = 0U;
    q7 = 0U;

    FFC2P_PACK_PIXEL(0, 7);
    FFC2P_PACK_PIXEL(1, 6);
    FFC2P_PACK_PIXEL(2, 5);
    FFC2P_PACK_PIXEL(3, 4);
    FFC2P_PACK_PIXEL(4, 3);
    FFC2P_PACK_PIXEL(5, 2);
    FFC2P_PACK_PIXEL(6, 1);
    FFC2P_PACK_PIXEL(7, 0);

    *p0 = q0;
    *p1 = q1;
    *p2 = q2;
    *p3 = q3;
    *p4 = q4;
    *p5 = q5;
    *p6 = q6;
    *p7 = q7;
}

#undef FFC2P_PACK_PIXEL

/*
 * Accumulate one chunky byte into the lo/hi pair of 32-bit registers
 * using the bitspread table. Each table entry is 8 bytes (one per
 * plane); we OR the first 4 plane columns into lo and the last 4 into hi.
 */
static VOID
FFC2PAccumByte(UBYTE *table, UBYTE chunky,
    ULONG *lo, ULONG *hi)
{
    UBYTE *entry;
    ULONG spreadLo;
    ULONG spreadHi;

    entry = table + ((ULONG)chunky * 8UL);
    spreadLo = ((ULONG)entry[0])
        | ((ULONG)entry[1] << 8)
        | ((ULONG)entry[2] << 16)
        | ((ULONG)entry[3] << 24);
    spreadHi = ((ULONG)entry[4])
        | ((ULONG)entry[5] << 8)
        | ((ULONG)entry[6] << 16)
        | ((ULONG)entry[7] << 24);
    *lo = (*lo << 1) | spreadLo;
    *hi = (*hi << 1) | spreadHi;
}

/* ------------------------------------------------------------------ */
/* Inner conversion loops                                               */
/* ------------------------------------------------------------------ */

/*
 * Convert 8 chunky bytes -> 8 plane bytes at dstOffset, then advance
 * src by 8 and dstOffset by 1.
 */
static VOID
FFC2PConvert8(struct FFC2PContextImpl *ctx, UBYTE *table,
    UBYTE **src, ULONG *dstOffset, UWORD *widthLeft)
{
    ULONG lo;
    ULONG hi;
    UBYTE p0;
    UBYTE p1;
    UBYTE p2;
    UBYTE p3;
    UBYTE p4;
    UBYTE p5;
    UBYTE p6;
    UBYTE p7;
    UBYTE b;
    LONG i;

    lo = 0UL;
    hi = 0UL;
    for (i = 7; i >= 0; i--) {
        b = (*src)[0];
        (*src)++;
        FFC2PAccumByte(table, b, &lo, &hi);
    }
    FFC2PSpread8(lo, hi, &p0, &p1, &p2, &p3, &p4, &p5, &p6, &p7);
    ctx->ci_Insert8[ctx->ci_Depth - 1U](ctx, *dstOffset,
        p0, p1, p2, p3, p4, p5, p6, p7);
    (*dstOffset)++;
    *widthLeft = (UWORD)(*widthLeft - 8U);
}

static VOID
FFC2PConvert32(struct FFC2PContextImpl *ctx, UBYTE *table,
    UBYTE **src, ULONG *dstOffset, UWORD *widthLeft)
{
    UBYTE pb[8][4];
    UBYTE p0;
    UBYTE p1;
    UBYTE p2;
    UBYTE p3;
    UBYTE p4;
    UBYTE p5;
    UBYTE p6;
    UBYTE p7;
    ULONG l0;
    ULONG l1;
    ULONG l2;
    ULONG l3;
    ULONG l4;
    ULONG l5;
    ULONG l6;
    ULONG l7;
    ULONG lo;
    ULONG hi;
    UBYTE b;
    LONG grp;
    LONG i;

    for (grp = 0; grp < 4; grp++) {
        lo = 0UL;
        hi = 0UL;
        for (i = 7; i >= 0; i--) {
            b = (*src)[0];
            (*src)++;
            FFC2PAccumByte(table, b, &lo, &hi);
        }
        FFC2PSpread8(lo, hi, &p0, &p1, &p2, &p3, &p4, &p5, &p6, &p7);
        pb[0][grp] = p0;
        pb[1][grp] = p1;
        pb[2][grp] = p2;
        pb[3][grp] = p3;
        pb[4][grp] = p4;
        pb[5][grp] = p5;
        pb[6][grp] = p6;
        pb[7][grp] = p7;
    }

    l0 = FFC2PPackPlaneLong(pb[0][0], pb[0][1], pb[0][2], pb[0][3]);
    l1 = FFC2PPackPlaneLong(pb[1][0], pb[1][1], pb[1][2], pb[1][3]);
    l2 = FFC2PPackPlaneLong(pb[2][0], pb[2][1], pb[2][2], pb[2][3]);
    l3 = FFC2PPackPlaneLong(pb[3][0], pb[3][1], pb[3][2], pb[3][3]);
    l4 = FFC2PPackPlaneLong(pb[4][0], pb[4][1], pb[4][2], pb[4][3]);
    l5 = FFC2PPackPlaneLong(pb[5][0], pb[5][1], pb[5][2], pb[5][3]);
    l6 = FFC2PPackPlaneLong(pb[6][0], pb[6][1], pb[6][2], pb[6][3]);
    l7 = FFC2PPackPlaneLong(pb[7][0], pb[7][1], pb[7][2], pb[7][3]);

    ctx->ci_Insert32[ctx->ci_Depth - 1U](ctx, *dstOffset,
        l0, l1, l2, l3, l4, l5, l6, l7);
    (*dstOffset) += 4UL;
    *widthLeft = (UWORD)(*widthLeft - 32U);
}

static VOID
FFC2PConvert8Register(struct FFC2PContextImpl *ctx,
    UBYTE **src, ULONG *dstOffset, UWORD *widthLeft)
{
    UBYTE p0;
    UBYTE p1;
    UBYTE p2;
    UBYTE p3;
    UBYTE p4;
    UBYTE p5;
    UBYTE p6;
    UBYTE p7;

    FFC2PPackChunky8(*src, &p0, &p1, &p2, &p3, &p4, &p5, &p6, &p7);
    ctx->ci_Insert8[ctx->ci_Depth - 1U](ctx, *dstOffset,
        p0, p1, p2, p3, p4, p5, p6, p7);
    (*src) += 8;
    (*dstOffset)++;
    *widthLeft = (UWORD)(*widthLeft - 8U);
}

/* Swap the (m << n) field of a with the m field of b. */
#define FFC2P_MERGE(a, b, n, m) \
    do { \
        t = (((a) >> (n)) ^ (b)) & (m); \
        (b) ^= t; \
        (a) ^= t << (n); \
    } while (0)

#define FFC2P_LD32(q) \
    (((ULONG)(q)[0] << 24) | ((ULONG)(q)[1] << 16) | \
     ((ULONG)(q)[2] << 8) | (ULONG)(q)[3])

static VOID
FFC2PConvert32Register(struct FFC2PContextImpl *ctx,
    UBYTE **src, ULONG *dstOffset, UWORD *widthLeft)
{
    /*
     * 32 pixels -> 8 plane longwords by a 5-pass merge (bit-matrix
     * transpose): each FFC2P_MERGE swaps one register-index bit with
     * one bit-position bit, ~60 ALU ops for 256 bits, instead of
     * packing every pixel bit individually. Verified on the host
     * against the per-bit packer. Output: plane0=d7 plane1=d5
     * plane2=d3 plane3=d1 plane4=d6 plane5=d4 plane6=d2 plane7=d0.
     */
    ULONG d0;
    ULONG d1;
    ULONG d2;
    ULONG d3;
    ULONG d4;
    ULONG d5;
    ULONG d6;
    ULONG d7;
    ULONG t;
    UBYTE *p;

    p = *src;
    if (((ULONG)p & 1UL) == 0UL) {
        d0 = ((ULONG *)p)[0];
        d1 = ((ULONG *)p)[1];
        d2 = ((ULONG *)p)[2];
        d3 = ((ULONG *)p)[3];
        d4 = ((ULONG *)p)[4];
        d5 = ((ULONG *)p)[5];
        d6 = ((ULONG *)p)[6];
        d7 = ((ULONG *)p)[7];
    } else {
        d0 = FFC2P_LD32(p);
        d1 = FFC2P_LD32(p + 4);
        d2 = FFC2P_LD32(p + 8);
        d3 = FFC2P_LD32(p + 12);
        d4 = FFC2P_LD32(p + 16);
        d5 = FFC2P_LD32(p + 20);
        d6 = FFC2P_LD32(p + 24);
        d7 = FFC2P_LD32(p + 28);
    }

    FFC2P_MERGE(d7, d3, 16, 0x0000FFFFUL);
    FFC2P_MERGE(d6, d2, 16, 0x0000FFFFUL);
    FFC2P_MERGE(d5, d1, 16, 0x0000FFFFUL);
    FFC2P_MERGE(d4, d0, 16, 0x0000FFFFUL);

    FFC2P_MERGE(d7, d5, 8, 0x00FF00FFUL);
    FFC2P_MERGE(d6, d4, 8, 0x00FF00FFUL);
    FFC2P_MERGE(d3, d1, 8, 0x00FF00FFUL);
    FFC2P_MERGE(d2, d0, 8, 0x00FF00FFUL);

    FFC2P_MERGE(d7, d6, 4, 0x0F0F0F0FUL);
    FFC2P_MERGE(d5, d4, 4, 0x0F0F0F0FUL);
    FFC2P_MERGE(d3, d2, 4, 0x0F0F0F0FUL);
    FFC2P_MERGE(d1, d0, 4, 0x0F0F0F0FUL);

    FFC2P_MERGE(d7, d3, 2, 0x33333333UL);
    FFC2P_MERGE(d6, d2, 2, 0x33333333UL);
    FFC2P_MERGE(d5, d1, 2, 0x33333333UL);
    FFC2P_MERGE(d4, d0, 2, 0x33333333UL);

    FFC2P_MERGE(d7, d5, 1, 0x55555555UL);
    FFC2P_MERGE(d6, d4, 1, 0x55555555UL);
    FFC2P_MERGE(d3, d1, 1, 0x55555555UL);
    FFC2P_MERGE(d2, d0, 1, 0x55555555UL);

    (*src) += 32;
    ctx->ci_Insert32[ctx->ci_Depth - 1U](ctx, *dstOffset,
        d7, d5, d3, d1, d6, d4, d2, d0);
    (*dstOffset) += 4UL;
    *widthLeft = (UWORD)(*widthLeft - 32U);
}

static VOID
FFC2PInsertLeading(struct FFC2PContextImpl *ctx, UBYTE *table,
    UBYTE **src, ULONG *dstOffset,
    UWORD leadingBits, UBYTE andMask)
{
    ULONG lo;
    ULONG hi;
    UBYTE p0;
    UBYTE p1;
    UBYTE p2;
    UBYTE p3;
    UBYTE p4;
    UBYTE p5;
    UBYTE p6;
    UBYTE p7;
    UBYTE existing;
    UBYTE b;
    LONG i;
    UBYTE d;

    lo = 0UL;
    hi = 0UL;
    for (i = (LONG)leadingBits - 1; i >= 0; i--) {
        b = (*src)[0];
        (*src)++;
        FFC2PAccumByte(table, b, &lo, &hi);
    }
    FFC2PSpread8(lo, hi, &p0, &p1, &p2, &p3, &p4, &p5, &p6, &p7);

    d = ctx->ci_Depth;
    if (d >= 1U) {
        existing = ctx->ci_Planes[0][*dstOffset];
        ctx->ci_Planes[0][*dstOffset] = (UBYTE)((existing & andMask) | p0);
    }
    if (d >= 2U) {
        existing = ctx->ci_Planes[1][*dstOffset];
        ctx->ci_Planes[1][*dstOffset] = (UBYTE)((existing & andMask) | p1);
    }
    if (d >= 3U) {
        existing = ctx->ci_Planes[2][*dstOffset];
        ctx->ci_Planes[2][*dstOffset] = (UBYTE)((existing & andMask) | p2);
    }
    if (d >= 4U) {
        existing = ctx->ci_Planes[3][*dstOffset];
        ctx->ci_Planes[3][*dstOffset] = (UBYTE)((existing & andMask) | p3);
    }
    if (d >= 5U) {
        existing = ctx->ci_Planes[4][*dstOffset];
        ctx->ci_Planes[4][*dstOffset] = (UBYTE)((existing & andMask) | p4);
    }
    if (d >= 6U) {
        existing = ctx->ci_Planes[5][*dstOffset];
        ctx->ci_Planes[5][*dstOffset] = (UBYTE)((existing & andMask) | p5);
    }
    if (d >= 7U) {
        existing = ctx->ci_Planes[6][*dstOffset];
        ctx->ci_Planes[6][*dstOffset] = (UBYTE)((existing & andMask) | p6);
    }
    if (d >= 8U) {
        existing = ctx->ci_Planes[7][*dstOffset];
        ctx->ci_Planes[7][*dstOffset] = (UBYTE)((existing & andMask) | p7);
    }
    (*dstOffset)++;
}

static VOID
FFC2PInsertTrailing(struct FFC2PContextImpl *ctx, UBYTE *table,
    UBYTE **src, ULONG *dstOffset,
    UWORD trailingBits, UBYTE andMask, ULONG noRmw)
{
    ULONG lo;
    ULONG hi;
    UBYTE p0;
    UBYTE p1;
    UBYTE p2;
    UBYTE p3;
    UBYTE p4;
    UBYTE p5;
    UBYTE p6;
    UBYTE p7;
    UBYTE existing;
    UBYTE b;
    LONG i;
    UBYTE d;
    ULONG shift;

    lo = 0UL;
    hi = 0UL;
    for (i = (LONG)trailingBits - 1; i >= 0; i--) {
        b = (*src)[0];
        (*src)++;
        FFC2PAccumByte(table, b, &lo, &hi);
    }

    shift = 8UL - (ULONG)trailingBits;
    lo = lo << shift;
    hi = hi << shift;

    FFC2PSpread8(lo, hi, &p0, &p1, &p2, &p3, &p4, &p5, &p6, &p7);

    d = ctx->ci_Depth;
    if (d >= 1U) {
        if (noRmw != 0UL) {
            ctx->ci_Planes[0][*dstOffset] = p0;
        } else {
            existing = ctx->ci_Planes[0][*dstOffset];
            ctx->ci_Planes[0][*dstOffset] = (UBYTE)((existing & andMask) | p0);
        }
    }
    if (d >= 2U) {
        if (noRmw != 0UL) {
            ctx->ci_Planes[1][*dstOffset] = p1;
        } else {
            existing = ctx->ci_Planes[1][*dstOffset];
            ctx->ci_Planes[1][*dstOffset] = (UBYTE)((existing & andMask) | p1);
        }
    }
    if (d >= 3U) {
        if (noRmw != 0UL) {
            ctx->ci_Planes[2][*dstOffset] = p2;
        } else {
            existing = ctx->ci_Planes[2][*dstOffset];
            ctx->ci_Planes[2][*dstOffset] = (UBYTE)((existing & andMask) | p2);
        }
    }
    if (d >= 4U) {
        if (noRmw != 0UL) {
            ctx->ci_Planes[3][*dstOffset] = p3;
        } else {
            existing = ctx->ci_Planes[3][*dstOffset];
            ctx->ci_Planes[3][*dstOffset] = (UBYTE)((existing & andMask) | p3);
        }
    }
    if (d >= 5U) {
        if (noRmw != 0UL) {
            ctx->ci_Planes[4][*dstOffset] = p4;
        } else {
            existing = ctx->ci_Planes[4][*dstOffset];
            ctx->ci_Planes[4][*dstOffset] = (UBYTE)((existing & andMask) | p4);
        }
    }
    if (d >= 6U) {
        if (noRmw != 0UL) {
            ctx->ci_Planes[5][*dstOffset] = p5;
        } else {
            existing = ctx->ci_Planes[5][*dstOffset];
            ctx->ci_Planes[5][*dstOffset] = (UBYTE)((existing & andMask) | p5);
        }
    }
    if (d >= 7U) {
        if (noRmw != 0UL) {
            ctx->ci_Planes[6][*dstOffset] = p6;
        } else {
            existing = ctx->ci_Planes[6][*dstOffset];
            ctx->ci_Planes[6][*dstOffset] = (UBYTE)((existing & andMask) | p6);
        }
    }
    if (d >= 8U) {
        if (noRmw != 0UL) {
            ctx->ci_Planes[7][*dstOffset] = p7;
        } else {
            existing = ctx->ci_Planes[7][*dstOffset];
            ctx->ci_Planes[7][*dstOffset] = (UBYTE)((existing & andMask) | p7);
        }
    }
    (*dstOffset)++;
}

/* ------------------------------------------------------------------ */
/* One scanline                                                         */
/* ------------------------------------------------------------------ */

static VOID
FFC2PConvertRow(struct FFC2PContextImpl *ctx, UBYTE *table,
    UBYTE *src, ULONG rowByteOff,
    UWORD startX, UWORD width,
    ULONG reqFlags)
{
    UWORD leadingBits;
    UWORD trailingBits;
    UWORD byteWidth;
    UWORD widthLeft;
    UBYTE andLead;
    UBYTE andTrail;
    ULONG dstOffset;
    UBYTE *chunkyPtr;
    ULONG planeAddr;
    ULONG noLeadRmw;
    ULONG noTrailRmw;

    leadingBits = (UWORD)(startX & 7U);
    byteWidth = (UWORD)(width - leadingBits);
    trailingBits = (UWORD)(byteWidth & 7U);
    byteWidth = (UWORD)(byteWidth - trailingBits);

    andLead = (UBYTE)(0xFFU << (8U - leadingBits));
    andTrail = (UBYTE)(0xFFU >> trailingBits);

    noLeadRmw = reqFlags & FFC2PF_NO_LEADING_RMW;
    noTrailRmw = reqFlags & FFC2PF_NO_TRAILING_RMW;

    dstOffset = rowByteOff + (ULONG)(startX >> 3);
    chunkyPtr = src;
    widthLeft = byteWidth;

    if (leadingBits != 0U) {
        if (noLeadRmw != 0UL) {
            andLead = 0U;
        }
        FFC2PInsertLeading(ctx, table, &chunkyPtr, &dstOffset,
            leadingBits, andLead);
    }

    while (widthLeft >= 32U) {
        planeAddr = (ULONG)ctx->ci_Planes[0] + dstOffset;
        if ((planeAddr & 3UL) == 0UL) {
            if (ctx->ci_Mode == C2PM_REGISTER) {
                FFC2PConvert32Register(ctx, &chunkyPtr, &dstOffset,
                    &widthLeft);
            } else {
                FFC2PConvert32(ctx, table, &chunkyPtr, &dstOffset,
                    &widthLeft);
            }
        } else {
            if (ctx->ci_Mode == C2PM_REGISTER) {
                FFC2PConvert8Register(ctx, &chunkyPtr, &dstOffset,
                    &widthLeft);
            } else {
                FFC2PConvert8(ctx, table, &chunkyPtr, &dstOffset,
                    &widthLeft);
            }
        }
    }
    while (widthLeft >= 8U) {
        if (ctx->ci_Mode == C2PM_REGISTER) {
            FFC2PConvert8Register(ctx, &chunkyPtr, &dstOffset, &widthLeft);
        } else {
            FFC2PConvert8(ctx, table, &chunkyPtr, &dstOffset, &widthLeft);
        }
    }

    if (trailingBits != 0U) {
        FFC2PInsertTrailing(ctx, table, &chunkyPtr, &dstOffset,
            trailingBits, andTrail, noTrailRmw);
    }
}

/* ------------------------------------------------------------------ */
/* Public API                                                           */
/* ------------------------------------------------------------------ */

struct FFC2PContext *
FFC2PCreate(struct FastForwardBase *base, struct TagItem *tags)
{
    struct FFC2PContextImpl *ctx;
    struct BitMap *bm;
    ULONG depth;
    ULONG maxW;
    ULONG maxH;
    ULONG assumeAligned;
    ULONG pl;
    APTR table;

    if (base == NULL || tags == NULL) {
        return NULL;
    }

    bm = (struct BitMap *)GetTagData(FFC2PT_BitMap, 0UL, tags);
    if (bm == NULL) {
        FFLogWarn(base, "c2p", "create failed: no FFC2PT_BitMap");
        return NULL;
    }

    table = FFC2PEnsureTable(base);
    if (table == NULL) {
        FFLogError(base, "c2p", "create failed: no memory for table");
        return NULL;
    }

    depth = GetTagData(FFC2PT_Depth, (ULONG)bm->Depth, tags);
    if (depth < 1UL || depth > (ULONG)FFC2P_MAX_PLANES) {
        FFLogWarn(base, "c2p", "create failed: depth=%lu unsupported",
            depth);
        return NULL;
    }

    maxW = GetTagData(FFC2PT_MaxWidth, (ULONG)bm->BytesPerRow * 8UL, tags);
    maxH = GetTagData(FFC2PT_MaxHeight, (ULONG)bm->Rows, tags);
    assumeAligned = GetTagData(FFC2PT_AssumeAligned, 0UL, tags);

    ctx = (struct FFC2PContextImpl *)AllocMem(
        sizeof(struct FFC2PContextImpl), MEMF_ANY | MEMF_CLEAR);
    if (ctx == NULL) {
        FFLogError(base, "c2p", "create failed: no memory for context");
        return NULL;
    }

    ctx->ci_Base = base;
    ctx->ci_BitMap = bm;
    ctx->ci_Depth = (UBYTE)depth;
    ctx->ci_Mode = (UBYTE)FFC2PSelectMode();
    ctx->ci_MaxWidth = (UWORD)maxW;
    ctx->ci_MaxHeight = (UWORD)maxH;
    ctx->ci_BytesPerRow = bm->BytesPerRow;

    if (assumeAligned != 0UL) {
        ctx->ci_Flags |= CIF_ASSUME_ALIGNED;
    }

    for (pl = 0; pl < depth; pl++) {
        if (bm->Planes[pl] != NULL) {
            ctx->ci_Planes[pl] = (UBYTE *)bm->Planes[pl];
        }
    }

    ctx->ci_Insert8[depth - 1U] = s_Insert8Tab[depth - 1U];
    ctx->ci_Insert32[depth - 1U] = s_Insert32Tab[depth - 1U];

    base->fb_C2PRefCount++;
    FFLogDebug(base, "c2p", "create ctx=%lx depth=%lu max=%lux%lu"
        " bpr=%lu mode=%lu aligned=%lu", (ULONG)ctx, depth, maxW, maxH,
        (ULONG)ctx->ci_BytesPerRow, (ULONG)ctx->ci_Mode,
        (ULONG)(assumeAligned != 0UL));

    return (struct FFC2PContext *)ctx;
}

LONG
FFC2PRender(struct FFC2PContext *ctxPub, struct FFC2PRequest *req)
{
    struct FFC2PContextImpl *ctx;
    UBYTE *table;
    UBYTE *src;
    ULONG rowByteOff;
    UWORD y;
    UWORD srcStride;
    ULONG reqFlags;

    if (ctxPub == NULL || req == NULL) {
        return FFC2P_BAD_REQUEST;
    }
    if (req->cr_Chunky == NULL) {
        return FFC2P_BAD_REQUEST;
    }
    if (req->cr_Width == 0U || req->cr_Height == 0U) {
        return FFC2P_BAD_REQUEST;
    }

    ctx = (struct FFC2PContextImpl *)ctxPub;

    if (req->cr_StartX + req->cr_Width > ctx->ci_MaxWidth
        || req->cr_StartY + req->cr_Height > ctx->ci_MaxHeight) {
        return FFC2P_OUT_OF_RANGE;
    }

    if (ctx->ci_Base == NULL || ctx->ci_Base->fb_C2PTable == NULL) {
        return FFC2P_BAD_REQUEST;
    }

    table = (UBYTE *)ctx->ci_Base->fb_C2PTable;
    reqFlags = req->cr_Flags;

    if ((ctx->ci_Flags & CIF_ASSUME_ALIGNED) != 0U) {
        reqFlags |= FFC2PF_NO_LEADING_RMW;
        reqFlags |= FFC2PF_NO_TRAILING_RMW;
    }

    srcStride = req->cr_Width;
    if (req->cr_SrcModulo != 0U) {
        srcStride = req->cr_SrcModulo;
    }

    src = (UBYTE *)req->cr_Chunky;
    rowByteOff = (ULONG)req->cr_StartY * (ULONG)ctx->ci_BytesPerRow;

    for (y = 0; y < req->cr_Height; y++) {
        FFC2PConvertRow(ctx, table, src, rowByteOff,
            req->cr_StartX, req->cr_Width, reqFlags);
        src += (ULONG)srcStride;
        rowByteOff += (ULONG)ctx->ci_BytesPerRow;
    }

    return FFC2P_OK;
}

VOID
FFC2PDispose(struct FastForwardBase *base, struct FFC2PContext *ctxPub)
{
    struct FFC2PContextImpl *ctx;

    if (ctxPub == NULL) {
        return;
    }

    ctx = (struct FFC2PContextImpl *)ctxPub;
    if (base != NULL && base->fb_C2PRefCount > 0UL) {
        base->fb_C2PRefCount--;
    }
    FreeMem(ctx, sizeof(struct FFC2PContextImpl));
}
