# libavc in FastForward: changes from upstream

- **Upstream:** Android libavc (ittiam H.264 decoder), Apache License 2.0, commit `95ad054b52b657257915a2d3ed05d7cb10999853`. Only `common/*.c,*.h`, `decoder/*.c,*.h`, `LICENSE` and `NOTICE` were copied. The SIMD `arch` directories and the encoder were left out.
- **Used by:** `Source/plugins/h264video_codec.c` (`h264video.codec`), through the small front end in `common/ff_avcdec.c`.
- **Full diff:** `FASTFORWARD.patch` in this folder. Regenerate it with `Source/plugins-gpl/mkpatches.sh` after every change to this tree. Applying it to the pristine tree in `FastForward/upstream/libavc/` reproduces this folder exactly.

Every change is a portability fix for SAS/C 6.58 on the 68k (C89, no 64-bit integer type, no variadic macros, no C runtime in LoadSeg plugins, big-endian, small task stacks). Each one is guarded by `__SASC` / `FF_AVC_GLUE` or marked with a "FastForward" comment. Host builds of the same tree define `FF_AVC_GLUE` so they take the same paths.

## New files

| File | Purpose |
|---|---|
| `common/ff_avc_glue.h` | Under `__SASC`: integer typedefs and the `INT`/`UINT` limits, and defines `FF_AVC_GLUE`. `WORD64`/`UWORD64` are 32 bits. libavc uses them only as overflow guards on products of values that fit in 32 bits for the picture sizes FastForward plays. |
| `common/ih264_platform_macros.h` | Generic platform macros: `CLIP_*`, `INLINE`, empty `MEM_ALIGN`/`NOP`/`PLD`/`DATA_SYNC`, portable `CLZ`/`CTZ`, and a big-endian `ITT_BIG_ENDIAN` byte swap. Upstream keeps one of these per architecture under `arch` directories, which were not vendored. |
| `common/ff_avcdec.c`, `common/ff_avcdec.h` | A small C89 front end: create, decode (header mode, then frame mode writing packed I420), flush, reset and destroy, plus a picture tag (`u4_ts_in`/`u4_ts_out`) that maps output pictures back to container timestamps. `ffavc_set_degrade` wraps libavc's own `IH264D_CMD_CTL_DEGRADE` (deblocking off, whole-pixel motion on non-reference pictures), which `h264video.codec` turns on while playback is behind. Allocation goes through caller callbacks, aligned by the wrapper. |
| `common/ff_avcdec_warp.c`, `common/ff_avc_kabi.h` | The Wasm build only (`plugins/wasm/h264video.codec`, see `Docs/WASM_BUILDS.md`): the same `ffavc_*` API implemented over `warp.library`, with libavc and `ff_avcdec.c` running as a WARP Wasm kernel (`Source/wasm/avc/avc_kernel.c`). `ff_avc_kabi.h` is the contract between the two sides. No libavc file changes: the kernel compiles this tree as is, with `FF_AVC_GLUE` and `NDEBUG`. |
| `common/ff_avc_libc.c` | `qsort` (insertion sort) so the plugin does not pull C startup code from `sc.lib`. libavc sorts only short reference lists. |
| `decoder/ff_function_selector.c` | `ih264d_init_function_ptr` / `ih264d_init_arch` selecting the generic C kernels (`ARCH_NA`). Upstream has one of these per architecture. |

## Portability changes

| File | Change | Why |
|---|---|---|
| `common/ih264_typedefs.h` | Includes `"ff_avc_glue.h"` in place of `<stdint.h>`. | SAS/C has no `<stdint.h>`. |
| `decoder/ih264d_defs.h` | `<stdint.h>` changed to `"ih264_typedefs.h"`. | As above |
| `common/ih264_defs.h`, `common/ih264_cabac_tables.h`, `common/ih264_dpb_mgr.h`, `decoder/ih264d.h`, `decoder/ih264d_structs.h`, `decoder/iv.h`, `decoder/ivd.h` | 32 trailing commas after the last enumerator removed. | C89 |
| `common/ih264_debug.h`, `decoder/ih264d_debug.h`, `decoder/ih264d_defs.h` | `DEBUG`, `H264_DEC_DEBUG_PRINT`, `DEBUG_THREADS_PRINTF` and `DEBUG_PERF_PRINTF` defined as `(void)` under the glue. | Variadic macros are C99. These are debug prints, compiled out anyway. |
| `decoder/ih264d_thread_compute_bs.c`, `decoder/ih264d_thread_parse_decode.c` | Two `DEBUG_THREADS_PRINTF` calls that name a field missing from the struct are compiled out under the glue. | With `(void)` they would still be evaluated. |
| `decoder/ih264d_api.c` | `VERSION` copies a fixed string with `strcpy`; `strnlen` maps to `strlen`. | No `snprintf`/`strnlen` in a LoadSeg plugin |
| `decoder/ih264d_deblocking.h` | Prototypes of `ih264d_deblock_mb_mbaff`/`_nonmbaff` and `ih264d_deblock_picture_mbaff`/`_non_mbaff`/`_progressive` lose the top-level `const` on parameters, matching their definitions. | SAS/C treats a top-level parameter qualifier as part of the function type (Error 72, conflict with previous declaration). |
| `common/ithread.c` | Single-task stubs under the glue: sizes return 4, locks return 0, thread create returns -1. The pthread code is kept under `#else`. | No pthreads. The decoder runs single-core (`num_cores` = 1). |
| `decoder/ih264d_process_bslice.c`, `decoder/ih264d_process_pslice.c` | `ih264d_init_ref_idx_lx_b/_p` copy reference entries through a pointer instead of a local `pic_buffer_t`. The list-1 swap goes through a 64-byte buffer in place of a whole-struct temporary. Results are identical. | `pic_buffer_t` embeds the SEI struct (about 20 KB), so these functions needed about 100 KB / 40 KB of stack. Amiga task stacks are 8–32 KB. |

## Not changed

- **Frame skipping.** Upstream rejects `IVD_SKIP_B` in `SETPARAMS`. Its internal skip path, when forced on, swallows the rest of the input buffer (host test). Under `FFBF_HURRY`, `h264video.codec` instead drops packets whose first slice is a non-reference B slice before decoding.

## Verification

- **C89 gate.** Host clang `-std=c89 -m32 -D__SASC` with stub libc headers and `-Werror` on declarations after statements, variadic macros, `long long`, VLAs, C99/C11 extensions and implicit declarations. 0 errors in 54 files.
- **Host, little-endian, through `ff_avcdec`.** Byte-identical to unmodified upstream `avcdec` output on Murphy's (Main, 640×480, 300 frames), He-Man (High/CABAC with B-pyramid, 704×464, 300 frames) and Viva (High, 856×480 from MPEG-TS, 4035 frames).
- **Big-endian.** The same tree, built with zig cc for 32-bit PowerPC (freestanding, `__SASC` path) and run under Unicorn, is byte-identical on Murphy's and He-Man (300/300 frames each).
- **Memory.** Peak heap is about 14 MB at 640×480 and about 16 MB at 704×464. Picture and motion-vector buffers are sized from the stream's level.
- **Stack.** The largest frame after the change above is about 1.4 KB (host, `-O0`).
