/*
 * ff_opus_glue.h - FastForward: contract between the vendored libopus
 * decoder and opus.codec (not part of upstream libopus; see
 * FASTFORWARD_CHANGES.md).
 *
 * The plugin supplies the allocator (a LoadSeg plugin has no malloc)
 * and owns libopus' NONTHREADSAFE_PSEUDOSTACK scratch block: it
 * allocates FF_OPUS_SCRATCH_SIZE bytes into scratch_ptr/global_stack
 * before the first decode, serialises every libopus call, and frees
 * the block when its last instance closes.
 */
#ifndef FF_OPUS_GLUE_H
#define FF_OPUS_GLUE_H

/*
 * Measured decoder peak is about 9 KB, plus 4 * frame_size bytes for
 * a multistream (surround) packet of up to 120 ms. Upstream sizes the
 * pseudostack for the encoder (120000).
 */
#define FF_OPUS_SCRATCH_SIZE 48000

void *ff_opus_alloc(unsigned long size);
void ff_opus_free(void *ptr);

/* Defined in celt.c (stack_alloc.h, NONTHREADSAFE_PSEUDOSTACK). */
extern char *global_stack;
extern char *scratch_ptr;

#endif /* FF_OPUS_GLUE_H */
