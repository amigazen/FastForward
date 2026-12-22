/*
 * SPDX-License-Identifier: BSD-2-Clause
 * SPDX-FileCopyrightText: Copyright 2026 amigazen project
 */

/*
 * rtg_cgx.h - the part of cybergraphics.library (V41 API) rtg.sink uses
 *
 * The NDK has no cybergraphics headers and the CyberGraphX SDK is not
 * part of FastForward's build, so the few definitions rtg.sink needs are
 * here, with the values and library offsets of the CyberGraphX 41
 * includes (cybergraphx/cybergraphics.h, pragmas/cybergraphics_pragmas.h).
 * Picasso96 provides the same library through its cybergraphics
 * emulation. rtg.sink opens it at run time and works without it.
 *
 * The calls go through the global CyberGfxBase.
 */

#ifndef RTG_CGX_H
#define RTG_CGX_H

#include <exec/types.h>
#include <utility/tagitem.h>
#include <graphics/gfx.h>
#include <graphics/rastport.h>

#define RTG_CGX_NAME        "cybergraphics.library"
#define RTG_CGX_VERSION     40UL

/* GetCyberMapAttr() */
#define CYBRMATTR_XMOD        (0x80000001UL)
#define CYBRMATTR_BPPIX       (0x80000002UL)
#define CYBRMATTR_PIXFMT      (0x80000004UL)
#define CYBRMATTR_WIDTH       (0x80000005UL)
#define CYBRMATTR_HEIGHT      (0x80000006UL)
#define CYBRMATTR_DEPTH       (0x80000007UL)
#define CYBRMATTR_ISCYBERGFX  (0x80000008UL)
#define CYBRMATTR_ISLINEARMEM (0x80000009UL)

/* Pixel formats: the same numbers as RTK_PIX_* in rtg_kabi.h */
#define PIXFMT_LUT8     (0UL)
#define PIXFMT_RGB15    (1UL)
#define PIXFMT_BGR15    (2UL)
#define PIXFMT_RGB15PC  (3UL)
#define PIXFMT_BGR15PC  (4UL)
#define PIXFMT_RGB16    (5UL)
#define PIXFMT_BGR16    (6UL)
#define PIXFMT_RGB16PC  (7UL)
#define PIXFMT_BGR16PC  (8UL)
#define PIXFMT_RGB24    (9UL)
#define PIXFMT_BGR24    (10UL)
#define PIXFMT_ARGB32   (11UL)
#define PIXFMT_BGRA32   (12UL)
#define PIXFMT_RGBA32   (13UL)

/* Source rectangle formats for WritePixelArray() */
#define RECTFMT_RGB     (0UL)
#define RECTFMT_RGBA    (1UL)
#define RECTFMT_ARGB    (2UL)
#define RECTFMT_LUT8    (3UL)
#define RECTFMT_GREY8   (4UL)

/* LockBitMapTagList() */
#define LBMI_WIDTH       (0x84001001UL)
#define LBMI_HEIGHT      (0x84001002UL)
#define LBMI_DEPTH       (0x84001003UL)
#define LBMI_PIXFMT      (0x84001004UL)
#define LBMI_BYTESPERPIX (0x84001005UL)
#define LBMI_BYTESPERROW (0x84001006UL)
#define LBMI_BASEADDRESS (0x84001007UL)

extern struct Library *CyberGfxBase;

ULONG GetCyberMapAttr(struct BitMap *bm, ULONG attr);
ULONG WritePixelArray(APTR src, UWORD srcx, UWORD srcy, UWORD srcmod,
    struct RastPort *rp, UWORD destx, UWORD desty, UWORD width,
    UWORD height, UBYTE srcformat);
APTR LockBitMapTagList(APTR bm, struct TagItem *tags);
void UnLockBitMap(APTR handle);

/*
 * The rule that splits the video role between planar.sink and rtg.sink
 * (both use this macro, so exactly one takes a target): a BitMap is RTG
 * if it is not a standard planar one, or if cybergraphics.library says
 * it is its own. Needs graphics.library V39 (GetBitMapAttr) and, for
 * the second test, CyberGfxBase (NULL: that test is skipped).
 */
#define RTG_BITMAP_IS_RTG(bm) \
    ((GetBitMapAttr((bm), BMA_FLAGS) & BMF_STANDARD) == 0 || \
     (CyberGfxBase != NULL && \
      GetCyberMapAttr((bm), CYBRMATTR_ISCYBERGFX) != 0))

#ifdef __SASC
#pragma libcall CyberGfxBase GetCyberMapAttr 60 0802
#pragma libcall CyberGfxBase WritePixelArray 7e 76543921080A
#pragma libcall CyberGfxBase LockBitMapTagList a8 9802
#pragma libcall CyberGfxBase UnLockBitMap ae 801
#endif

#endif /* RTG_CGX_H */
