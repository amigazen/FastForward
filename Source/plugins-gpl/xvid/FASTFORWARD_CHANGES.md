# xvidcore in FastForward: changes from upstream

- **Upstream:** xvidcore 1.2.2 (`src/`), GPL v2. Only the files the decoder needs were copied, plus every header.
- **Used by:** `plugins-gpl/mpeg4video_codec.c` (`mpeg4video.codec`), which uses the decoder only, through `plugins-gpl/ff_m4vdec.h`. The native build links this tree as 68k code (`ff_m4vdec.c`); the Wasm build compiles it with clang into `plugins-gpl/wasm/m4v.wasm` (`plugins-gpl/wasm/Makefile.host`, see `Docs/WASM_BUILDS.md`).
- **Full diff:** `FASTFORWARD.patch` in this folder. Regenerate it with `../mkpatches.sh` after every change to this tree. Applying it to the pristine upstream in `FastForward/upstream/` reproduces this folder exactly.

Every change is either a portability fix for SAS/C 6.58 on the 68000 (C89, no 64-bit integer type, no C runtime in LoadSeg plugins, big-endian, AmigaDOS paths) or compiles out encoder or debug code. Each is marked in the source with `FF_XVID_GLUE` or a "FastForward" comment.

## Build configuration

| File | Change |
|---|---|
| `portab.h` | Under `__SASC`, defines `FF_XVID_GLUE` and includes `ff_xvid_glue.h` in place of `<inttypes.h>`. New `FF_XVID_GLUE` compiler section: `DPRINTF` and `read_counter` stubs, generic `BSWAP`, and `DECLARE_ALIGNED_MATRIX`. |

## New files

| File | Purpose |
|---|---|
| `ff_xvid_glue.h` | Integer typedefs. On SAS/C `int64_t` is 32 bits: xvid uses it only for VOP time stamps, and their differences wrap consistently. Selects `ARCH_IS_GENERIC`, `ARCH_IS_32BIT` and `ARCH_IS_BIG_ENDIAN`, and maps `malloc`/`free` to the glue. |
| `ff_xvid_glue.c` | Allocation through the plugin's `FFHost` with an `AllocMem` fallback and a size header. |
| `ff_xvid_fast.c`, `ff_xvid_fast.h` | Faster, bit-exact versions of the hottest generic-C helpers: `transfer8x8_copy`, `transfer_16to8copy` and `transfer_16to8add` (longword moves, table clamp, pointer stepping); `interpolate8x8_halfpel_h`/`_v` (4 pixels per longword) and `_hv` (reused pair sums); and `idct` (`idct_int32` with shortcuts for DC-only, row-0-only and rows-0-3-only blocks). |
| `ff_xvid_stubs.c` | Decoder-only build: `roundtab_76`/`roundtab_79` (copied from `motion/estimation_common.c`) and `enc_create`/`enc_encode`/`enc_destroy` stubs that return `XVID_ERR_FAIL`. |

## Portability changes

| File | Change | Why |
|---|---|---|
| all | `#include "…"` paths rewritten relative to this folder: `../portab.h` became `portab.h`, and sibling `image.h` became `image/image.h`. Built with `INCLUDEDIR xvid`. | AmigaDOS uses `/` for the parent directory, and SAS/C resolves quoted includes from the current directory and the `INCLUDEDIR`s. |
| several | `//` comments changed to `/* */`. | C89 |
| `xvid.c` | No `<unistd.h>`; `num_threads = 1`. | No POSIX, single-threaded decoder |
| `motion/motion_smp.h` | `pthread_t` is a plain `long` (encoder structures only). | No pthreads |
| `bitstream/bitstream.c` | `sscanf` on the user-data strings replaced by `ff_scan_int`/`ff_scan_divx`, which give the same results. The encoder's `sprintf` of its own user data is compiled out. | No C runtime. The DivX "packed" B-frame detection depends on this parsing. |
| `image/image.c` | `image_dump_yuvpgm` (stdio debug dump) and `image_psnr`, `sse_to_PSNR`, `image_mad` (encoder statistics using `float`/`log10`) compiled out. | No stdio or floating point in plugins |
| `image/font.c` | `image_printf` draws the format string without `vsprintf`. | Debug overlay only |
| `image/postprocessing.c` | Film-grain noise (`XVID_FILMEFFECT`, `float` and `rand`) left silent; `add_noise` uses a small LCG in place of `rand()`. | No floating point or C runtime; the effect is never requested |
| `image/postprocessing.c` | `FAST_MAX`/`FAST_MIN` are inline functions. | The deblock filter nests them seven deep with three uses per argument (3⁷ growth), which overflowed SAS/C's macro buffer (Error 81). |
| `utils/mbtransquant.c` | The four local function-pointer tables (`dequant[2]`, `quant[2]`, `functions[2]`) are declared without initialisers, then filled by assignment. | C89 requires constant initialisers for automatic aggregates. The quant functions are pointer variables, so SAS/C raised Error 20. |
| `xvid.c` | Under `FF_XVID_GLUE`, `xvid_global` init installs the `ff_xvid_fast.c` helpers in place of the `_c` function pointers. | On the 68k, decode time was dominated by byte-at-a-time block copies and a dense IDCT; most coded blocks are DC-only or have only row 0 (host profile). |
| `xvid.c` | The `ff_xvid_fast.c` include and installation are skipped when `FF_XVID_NO_FAST` is defined (`#if defined(FF_XVID_GLUE) && !defined(FF_XVID_NO_FAST)`). | The Wasm kernel (`plugins-gpl/wasm/m4v`) builds with `FF_XVID_GLUE` but keeps xvid's own C helpers: the fast ones are tuned for the 68k. Output is identical either way. SAS/C never defines it, so the native build is unchanged. |
| all files | Quoted `#include`s are rewritten relative to the xvid root, including spaced forms such as `#include  "..."`. | SAS/C does not resolve `../` relative to the including file. |

## Behaviour changes

| File | Change | Why |
|---|---|---|
| `xvid.h`, `decoder.c` | New `XVID_FF_SKIPB` decode flag. With it set, a B-VOP's macroblock data is skipped to the next start code and the call reports `XVID_FF_TYPE_SKIPPED` without output. `mpeg4video.codec` sets it while the pipeline marks packets `FFBF_HURRY`, and counts the skipped frame's display slot. | Decode QoS: B-VOPs are never referenced, and Xvid/DivX files are typically 60% B-VOPs. Host check on a packed-bitstream DivX AVI (400 chunks): every frame shown with skipping is identical to the normal decode at the same display slot. |
| `bitstream/mbcoding.c` | `get_mv_data` treats codes below 4 as invalid (returns 0) instead of indexing `TMNMVtab2[index - 4]`. | Upstream bug: the unsigned index underflowed and read before the table. That crashed the host harness on a real DivX AVI; on the 68k it read 8 bytes of unrelated memory. |

## Verification

The host harness decodes `P6040064a.mp4` (640×480 ASP, 221 frames) and `rtrace2.mov` (800×600, 99 frames) with the glue in strict C89. The output is byte-identical to the unmodified source, and a decoded frame was checked visually. With the `ff_xvid_fast.c` helpers, `P6040064a.mp4`, `rtrace2.mov` and `FL32.mov` still decode byte-identically, and host decode time falls by about 25%.
