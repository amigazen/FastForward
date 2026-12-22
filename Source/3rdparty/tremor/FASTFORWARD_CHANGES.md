# FastForward changes to Tremor

Upstream: the Tremor (integer Ogg Vorbis decoder) tree shipped with VorbisPlayer (`examples2/VorbisPlayer/src/tremor`, CHANGELOG 1.0.2). A pristine copy is in `FastForward/upstream/tremor-vorbisplayer/`. Used by `vorbis.codec` and `ogg.demux`.

`FASTFORWARD.patch` holds the full diff. Regenerate it with `Source/plugins-gpl/mkpatches.sh` after any edit here. Every change is guarded by `#ifdef __SASC`, so host builds still compile the upstream code.

## New files

| File | Purpose |
|---|---|
| `ff_tremor_alloc.c`, `ff_tremor_alloc.h` | `malloc`/`calloc`/`realloc`/`free` through the plugin's `FFHost` (`ff_TremorHost`). |

## Changes

| File | Change | Why |
|---|---|---|
| `os_types.h` | `_ogg_malloc` and friends map to the `ff_tremor_*` allocators. SAS/C integer typedefs with a 32-bit `ogg_int64_t`, and `_LOW_ACCURACY_` forced. | No C runtime in LoadSeg plugins; SAS/C has no `long long`. |
| `os.h` | `STIN` is `static`. | SAS/C does not know C99 `inline`. |
| `codebook.c` | `vorbis_book_decodevs_add` decodes and accumulates in one pass. | C89: no variable-length arrays. Same bitstream order and results. |
| `floor0.c` | `ilsp[256]` fixed array (m < 256). | C89: no variable-length arrays |
| `mapping0.c` | `pcmbundle`, `zerobundle`, `nonzero` and `floormemo` are fixed `[256]` arrays (channels are an 8-bit field). | C89: no variable-length arrays |
| `res012.c` | `partword[256]` fixed array. | C89: no variable-length arrays |
| `sharedbook.c` | `sortindex` and `codep` are heap-allocated and freed on every exit path (codebook setup, not a hot path). | C89: no variable-length arrays, and the size is unbounded |
| `info.c` | ASCII case folding instead of `toupper()`. `vorbis_comment_query`/`_query_count` compare the tag in place instead of building a variable-length `fulltag[]`. | No `ctype` without sc.lib; C89 |
| `vorbisfile.c` | Dead `errno` assignment and the `FILE *` wrappers (`ov_open`, `ov_test`, stdio callbacks) compiled out. | No stdio or `errno` in plugins; FastForward uses `ov_open_callbacks()`. |
