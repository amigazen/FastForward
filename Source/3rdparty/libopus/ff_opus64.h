/*
 * ff_opus64.h - FastForward: 32-bit replacements for the few 64-bit
 * integer operations the libopus SILK decoder uses (silk_SMULL with
 * silk_RSHIFT_ROUND64, and silk_SMMUL). SAS/C 6.58 has no 64-bit
 * integer type. Results are bit-exact with the 64-bit originals.
 * Not part of upstream libopus; see FASTFORWARD_CHANGES.md.
 */
#ifndef FF_OPUS64_H
#define FF_OPUS64_H

#include "opus_types.h"

/* (opus_int32)((a * b) >> 32), the top word of the 64-bit product. */
opus_int32 ff_silk_smmul(opus_int32 a, opus_int32 b);

/*
 * silk_RSHIFT_ROUND64(silk_SMULL(a, b), shift) for 1 <= shift <= 63.
 * Returns the low 32 bits of the result. When fits is not NULL it is
 * set to 1 if the result lies in the opus_int32 range, else 0.
 */
opus_int32 ff_silk_smull_rshift_round(opus_int32 a, opus_int32 b,
    int shift, int *fits);

#endif /* FF_OPUS64_H */
