/*
 * ff_xvid_fast.h - FastForward fast block helpers for xvidcore
 * (FastForward code, see ff_xvid_fast.c).
 */
#ifndef FF_XVID_FAST_H
#define FF_XVID_FAST_H

void ff_xvid_fast_init(void);
void ff_transfer8x8_copy(uint8_t * const dst, const uint8_t * const src,
    const uint32_t stride);
void ff_transfer_16to8copy(uint8_t * const dst, const int16_t * const src,
    uint32_t stride);
void ff_transfer_16to8add(uint8_t * const dst, const int16_t * const src,
    uint32_t stride);
void ff_interpolate8x8_halfpel_h(uint8_t * const dst,
    const uint8_t * const src, const uint32_t stride,
    const uint32_t rounding);
void ff_interpolate8x8_halfpel_v(uint8_t * const dst,
    const uint8_t * const src, const uint32_t stride,
    const uint32_t rounding);
void ff_interpolate8x8_halfpel_hv(uint8_t * const dst,
    const uint8_t * const src, const uint32_t stride,
    const uint32_t rounding);
void ff_idct(short *const block);

#endif
