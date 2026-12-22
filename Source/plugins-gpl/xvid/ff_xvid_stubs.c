/* Decoder-only build: tables shared with the encoder, encoder stubs. */
#include "portab.h"
#include "xvid.h"
#include "encoder.h"

/* From motion/estimation_common.c (used by decoder.c chroma MV rounding). */
const uint32_t roundtab_76[16] =
{ 0, 0, 0, 1, 1, 1, 1, 1, 0, 0, 0, 0, 0, 0, 1, 1 };
const uint32_t roundtab_79[4] =
{ 0, 1, 0, 0 };

int enc_create(xvid_enc_create_t *create) { (void)create; return XVID_ERR_FAIL; }
int enc_destroy(Encoder *pEnc) { (void)pEnc; return XVID_ERR_FAIL; }
int enc_encode(Encoder *pEnc, xvid_enc_frame_t *frame, xvid_enc_stats_t *stats)
{ (void)pEnc; (void)frame; (void)stats; return XVID_ERR_FAIL; }
