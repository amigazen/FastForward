/*
 * ih264_platform_macros.h - FastForward platform header for libavc.
 *
 * Upstream ships one of these per architecture (common/arm, armv8, x86,
 * riscv); FastForward builds the generic C decoder only, for the 68k
 * under SAS/C and for host test harnesses, so this is the single copy
 * on the include path. It follows common/riscv/ih264_platform_macros.h
 * without GCC built-ins, attributes or inline assembly:
 *
 *  - CLZ / CTZ are portable loops (31 for a zero word, as upstream);
 *  - alignment attributes are empty: the generic C code has no SIMD
 *    loads, and the 68020+ handles unaligned longwords;
 *  - ITT_BIG_ENDIAN is unused by the decoder (the bitstream reader
 *    assembles words with shifts) and defined for completeness.
 *
 * Written for FastForward; distributed under the Apache License 2.0,
 * like libavc.
 */

#ifndef _IH264_PLATFORM_MACROS_H_
#define _IH264_PLATFORM_MACROS_H_

#include "ih264_typedefs.h"

#define CLIP_U8(x) CLIP3(0, UINT8_MAX, (x))
#define CLIP_S8(x) CLIP3(INT8_MIN, INT8_MAX, (x))

#define CLIP_U10(x) CLIP3(0, 1023, (x))
#define CLIP_S10(x) CLIP3(-512, 511, (x))

#define CLIP_U11(x) CLIP3(0, 2047, (x))
#define CLIP_S11(x) CLIP3(-1024, 1023, (x))

#define CLIP_U12(x) CLIP3(0, 4095, (x))
#define CLIP_S12(x) CLIP3(-2048, 2047, (x))

#define CLIP_U16(x) CLIP3(0, UINT16_MAX, (x))
#define CLIP_S16(x) CLIP3(INT16_MIN, INT16_MAX, (x))

#define CLIP_U32(x) CLIP3(0, UINT32_MAX, (x))
#define CLIP_S32(x) CLIP3(INT32_MIN, INT32_MAX, (x))

#define SHL(x,y) (((y) < 32) ? ((x) << (y)) : 0)
#define SHR(x,y) (((y) < 32) ? ((x) >> (y)) : 0)

#define SHR_NEG(val,shift)  ((shift>0)?(val>>shift):(val<<(-shift)))
#define SHL_NEG(val,shift)  ((shift<0)?(val>>(-shift)):(val<<shift))

#define ITT_BIG_ENDIAN(x)   ((((x) & 0xFF000000UL) >> 24) | \
                             (((x) & 0x00FF0000UL) >> 8) | \
                             (((x) & 0x0000FF00UL) << 8) | \
                             (((x) & 0x000000FFUL) << 24))

#define NOP(nop_cnt)
#define PLD(a)
#define DATA_SYNC()

#ifdef __SASC
#define INLINE __inline
#else
#define INLINE __inline
#endif

#define MEM_ALIGN8
#define MEM_ALIGN16
#define MEM_ALIGN32

/*
 * Count leading zeros. A binary search: at most five tests, no table.
 * In normal use 0 is never passed; it returns 31, as upstream does, so
 * that callers using the result as a shift stay defined.
 */
static INLINE UWORD32 CLZ(UWORD32 u4_word)
{
    UWORD32 n;

    if(u4_word == 0)
        return 31;
    n = 0;
    if((u4_word & 0xFFFF0000UL) == 0) { n += 16; u4_word <<= 16; }
    if((u4_word & 0xFF000000UL) == 0) { n += 8;  u4_word <<= 8; }
    if((u4_word & 0xF0000000UL) == 0) { n += 4;  u4_word <<= 4; }
    if((u4_word & 0xC0000000UL) == 0) { n += 2;  u4_word <<= 2; }
    if((u4_word & 0x80000000UL) == 0) { n += 1; }
    return n;
}

/* Count trailing zeros; 31 for 0, as upstream. */
static INLINE UWORD32 CTZ(UWORD32 u4_word)
{
    UWORD32 n;

    if(u4_word == 0)
        return 31;
    n = 0;
    if((u4_word & 0x0000FFFFUL) == 0) { n += 16; u4_word >>= 16; }
    if((u4_word & 0x000000FFUL) == 0) { n += 8;  u4_word >>= 8; }
    if((u4_word & 0x0000000FUL) == 0) { n += 4;  u4_word >>= 4; }
    if((u4_word & 0x00000003UL) == 0) { n += 2;  u4_word >>= 2; }
    if((u4_word & 0x00000001UL) == 0) { n += 1; }
    return n;
}

#endif /* _IH264_PLATFORM_MACROS_H_ */
