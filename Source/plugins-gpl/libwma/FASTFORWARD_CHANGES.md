# Rockbox libwma in FastForward: changes from upstream

- **Upstream:** Rockbox, `lib/rbcodec/codecs/` at commit `55ab13a20dfbaea037e189ba167749f8ba3e91e5` (https://github.com/Rockbox/rockbox). Fixed-point WMA v1/v2 decoder derived from ffmpeg's `wmadec` (LGPL 2.1+ / GPL 2+; the plugin is GPL). Pristine copy: `FastForward/upstream/rockbox-libwma/` (`codecs/libwma`, `codecs/lib`, `codecs/libasf`, `COPYING`).
- **Vendored subset:** `codecs/libwma/` (`wmadeci.c`, `wmafixed.c`, `wmadec.h`, `wmafixed.h`, `wmadata.h`, `types.h`), the shared codec library pieces it uses from `codecs/lib/` (bit reader, VLC builder, FFT, IMDCT, trig tables, multiply helpers, plus the ARM/ColdFire headers they include, which stay compiled out), `codecs/libasf/asf.h` (for `asf_waveformatex_t` only; Rockbox's ASF parser is not used) and `COPYING`. The directory layout is kept, so `<codecs/lib/...>` includes resolve against this folder.
- **Used by:** `Source/plugins-gpl/wma_codec.c` (`wma.codec`), through `ff_wma_api.c`.
- **Full diff:** `FASTFORWARD.patch` in this folder. Regenerate it with `Source/plugins-gpl/mkpatches.sh` after every change to this tree. Applying it to the pristine tree reproduces this folder exactly.

Every change is a portability fix for SAS/C 6.58 on the 68k (C89, no `long long`, no variadic macros, no `<stdint.h>`, big-endian). The ARM and ColdFire assembler paths are left as they are: they are selected by `CPU_ARM` / `CPU_COLDFIRE`, which are never defined here, so the generic C is built. 64-bit code is kept under `#ifndef FF_WMA_NO_INT64` with the replacement in the `#else`/`#ifdef` branch, so a host build without the define is upstream's code. The build defines `ROCKBOX` (as Rockbox's own build does) and `FF_WMA_NO_INT64` (also forced by `platform.h` under `__SASC`).

## New files

| File | Purpose |
|---|---|
| `platform.h`, `codecs.h` | Stand-ins for Rockbox's headers of the same names: byte order (`ROCKBOX_BIG_ENDIAN` on the 68k), empty IRAM/alignment attributes, `LIKELY`/`UNLIKELY`, `swap16`/`swap32`, `DEBUGF` as a non-variadic discard, `inline` -> `__inline` and `__attribute__(x)` -> nothing for SAS/C / C89. Includes `ff_wma64.h` when `FF_WMA_NO_INT64`. |
| `ffinc/stdint.h`, `ffinc/inttypes.h` | `<stdint.h>` for SAS/C. `int64_t`/`uint64_t` are structs, so any 64-bit arithmetic left in the code fails to compile instead of being silently wrong. Only on the SAS/C include path. |
| `ff_wma64.h`, `ff_wma64.c` | `ffw64` (two 32-bit halves) and the operations libwma needs: exact signed/unsigned 32x32->64 products from four 16x16 partial products, `ffw_mulsh` (product >> 15/16/31/32 as `fixmul32`, `fixmul32b`, `MULT32`, `MULT31`, `MULT31_SHIFT15/16`), add/sub, shifts, compare, 64x32 product, 64/64 division. All bit-exact with the `int64_t` code they replace. |
| `ff_wmatab64.h` | `pow_table` and `lsp_pow_e_table` from `wmadata.h` as `{ hi, lo }` pairs (generated from the original constants). |
| `ff_wma_glue.c` | `bs_log2_tab` (from Rockbox's `codeclib.c`, which is Rockbox codec-API glue and not vendored). |
| `ff_wma_api.c`, `ff_wma_api.h` | Narrow C interface (init from WAVEFORMATEX fields, reset, superframe/frame decode, output pointers) so the plugin needs none of libwma's headers or include paths. |

## Changes to upstream files

| File | Change | Why |
|---|---|---|
| `codecs/lib/codeclib_misc.h` | The `union magic` (`int64_t`) is compiled out under `FF_WMA_NO_INT64`; `MULT32`, `MULT31`, `MULT31_SHIFT15/16` then come from `ff_wma64.h` through the existing `INCL_OPTIMIZED_*` hooks. | No 64-bit type |
| `codecs/lib/fft.h`, `codecs/libwma/types.h` | `fixed64` is `ffw64` under `FF_WMA_NO_INT64`. | As above |
| `codecs/lib/mdct.h`, `codecs/libwma/wmafixed.h` | Generic `fixmul32b` / `fixmul32` are `ffw_mulsh(x, y, 31/16)` under `FF_WMA_NO_INT64`; the `fixed64` helper prototypes (`IntTo64`, `fixdiv64`, ...) are replaced by `ff_fixdiv64()`. | As above |
| `codecs/libwma/wmafixed.c` | `IntTo64`, `IntFrom64`, `Fixed32From64`, `Fixed32To64`, `fixdiv64` compiled out; `fixdiv32` divides through `ffw64`; new `ff_fixdiv64()` (same results as `fixdiv64`, including the divide-by-zero value). | As above |
| `codecs/libwma/wmadata.h` | `pow_table` / `lsp_pow_e_table` come from `ff_wmatab64.h` under `FF_WMA_NO_INT64`. | `LL` constants |
| `codecs/libwma/wmadeci.c` | Under `FF_WMA_NO_INT64`: `wma_decode_init` computes `bps`, `byte_offset_bits` and `high_freq` in 32 bits (same values: `bps` = (bit_rate << 16) / (channels * rate) through `ffw64`); `pow_m1_4` on `ffw64`, with the `float` conversions done on the IEEE single bit patterns in integers (round to nearest even; no FPU or float library); the LSP curve sum, `noise_band_gain`, the high-band powers and the `mult`/`mult3` gains in `wma_decode_block` on `ffw64` step for step. Three `mult >> n` expressions in the coefficient loops are named by `FFW_MULT*` macros (the original expression without the define; precomputed values with it). C89: declarations moved to the top of their block (`temp[5]`, `tmp`..`tmpi`, `ix`) and one new block around `tmp1`/`tmp2`. | No 64-bit type; C89 |
| `codecs/lib/mdct.c`, `codecs/lib/fft-ffmpeg.c`, `codecs/lib/ffmpeg_bitstream.c` | Declarations moved above the statements before them (`z`, `revtab_shift`, `T`, `step`, `p_revtab` in `ff_imdct_half`; the `case 12/13` locals; `in_r..out_r2` in `ff_imdct_calc`; `fft8`; `init_vlc_sparse`), one block added in the generic `case 11` path. No change in behaviour. | C89 |
| `codecs/lib/ffmpeg_get_bits.h`, `codecs/lib/ffmpeg_put_bits.h`, `codecs/lib/ffmpeg_bitstream.c` | The variadic `tprintf` / `av_log` / `DEBUGF` defines are skipped under `__SASC`; `ffmpeg_bitstream.c` maps `av_log` to `platform.h`'s `DEBUGF` there. | Variadic macros are C99 |
| `codecs/lib/ffmpeg_bswap.h` | `ByteSwap64` compiled out under `FF_WMA_NO_INT64` (unused). | No 64-bit type |
| `codecs/lib/codeclib.h` | Rockbox's own libc prototypes (`memcpy` ... `qsort`) skipped under `__SASC`. | SAS/C's `<string.h>` declares them, partly as builtins |

## Limits

- libwma keeps its tables and work buffers (about 110 KB) in static storage: one decoder at a time; `wma.codec` refuses a second Open.
- WMA v1 (0x0160) is not covered by the test files below (all v2); the v1 differences are in the band layout set up by `wma_decode_init` and use no other 64-bit code.

## Verification

- **C89 gate:** clang `-std=c89 --target=m68k-unknown-elf -D__SASC -DROCKBOX -DFF_WMA_NO_INT64` with stub libc headers, `-Werror` on declarations after statements, variadic macros, `long long`, VLAs and C99/C11 extensions: 0 errors in 9 files.
- **Host, bit-exact:** the vendored tree built with `FF_WMA_NO_INT64` gives byte-identical 32-bit decoder output to the unmodified upstream tree on 11 WMA v2 files from samples.ffmpeg.org (8-44.1 kHz, mono/stereo, 10-192 kbit/s; exponent VLC and LSP exponents; with and without noise coding).
