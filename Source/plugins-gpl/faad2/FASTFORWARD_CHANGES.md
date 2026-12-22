# FAAD2 in FastForward: changes from upstream

- **Upstream:** FAAD2 2.7 (`libfaad/` plus `include/neaacdec.h` and `include/faad.h`), GPL v2.
- **Used by:** `plugins-gpl/aac_codec.c` (`aac.codec`).
- **Full diff:** `FASTFORWARD.patch` in this folder. Regenerate it with `../mkpatches.sh` after every change to this tree. Applying it to the pristine upstream in `FastForward/upstream/` reproduces this folder exactly.

Every change is either a portability fix for SAS/C 6.58 on the 68000 (C89, no 64-bit integer type, no C runtime in LoadSeg plugins, big-endian) or a FastForward feature. Each is marked in the source with `FF_FAAD_GLUE`, `FF_NO_INT64` or a "FastForward" comment.

## Build configuration

| File | Change |
|---|---|
| `common.h` | Under `__SASC`, defines `FF_FAAD_GLUE`, which selects `FIXED_POINT`, `FF_NO_INT64` and `NDEBUG`. Includes `ff_faad_glue.h` in place of the hosted type headers. Maps `faad_memcpy`/`faad_memset` to the libc names when the glue is not used. |
| `common.h` | `DIV_R`/`DIV_C` use `ff_shl_div` under `FF_NO_INT64`. |
| `fixed.h` | New `FF_NO_INT64` branch: `MUL_R/C/F/Q2/SHIFT6/SHIFT23` and `_MulHigh` use `ff_mul_shr` (a 32×32 multiply and shift from 16-bit partial products). |

## New files

| File | Purpose |
|---|---|
| `ff_faad_glue.h` | Integer typedefs (`long` on SAS/C) and allocator prototypes. Redirects `faad_memcpy`/`faad_memset` to the glue and declares the `ff_FaadSkipSbr` switch. |
| `ff_faad_glue.c` | Allocation through the plugin's `FFHost` with an `AllocMem` fallback and a size header. Also `memmove`, `qsort` (insertion sort; SBR tables only), and `memcpy`/`memset` replacements. |
| `ff_int64.c` | `ff_mul_shr` and `ff_shl_div`: 64-bit intermediates without a 64-bit type. |

## Portability changes

| File | Change | Why |
|---|---|---|
| 22 files | `//` comments changed to `/* */`. | C89 |
| `decoder.c`, `syntax.c` | The `fprintf(stderr, …)` diagnostics are compiled out (`#else ;` keeps brace-less `if`s valid). | No stdio in plugins |
| `common.c` | `faad_malloc`/`faad_free` call the glue allocator. | No `malloc` in plugins |
| all `.c` | `memcpy(`/`memset(` renamed to `faad_memcpy(`/`faad_memset(`. | Variable-length `memcpy` became a call to the `sc.lib` helper `__CXAMEMCPY`. A `#define` was lost when a file included `<string.h>` after `common.h`. |
| `bits.h` | `getdword`/`getdword_n` build the big-endian word from bytes. | Upstream relied on `ARCH_IS_BIG_ENDIAN`, which nothing defined for SAS/C, so every word was byte-swapped on 68k. The byte reads also avoid odd-address 32-bit loads (68000 address error). |
| `pns.c`, `sbr_hfadj.c` | `DIV` and `G_target` use `ff_shl_div` under `FF_NO_INT64`. | No 64-bit type |
| `mdct.c` | `REAL_CONST(4.0/N)` computed in integers. | Runtime double maths needed the IEEE helpers (`__CXC55`). |
| `sbr_fbt.c` | `startMin`/`stopMin` rounding and the limiter-table `DIV_R` operand computed in integers. | Runtime double maths |
| `sbr_dct.c`, `sbr_fbt.c`, `sbr_hfgen.c` | Read-only local lookup tables (`bit_rev_tab`, `temp1`, `goalSbTab`) made `static const`. | Stops a per-call copy, which SAS/C emitted as `__CXAMEMCPY`. |

## Feature changes

| File | Change |
|---|---|
| `decoder.c`, `syntax.c` | `ff_FaadSkipSbr`: when set, HE-AAC SBR is ignored and only the half-rate AAC core is decoded. `NeAACDecInit*` report the core rate, and `fill_element` skips the SBR payload as an unknown extension. `aac.codec` sets it when the sink's maximum rate is below 32 kHz (Paula): about 5× less CPU, and the output matches a full decode followed by decimation (correlation 0.9989). |

## Known limits (not changed)

- `ps_dec.c` puts about 16 KB of arrays on the stack (`X_hybrid_left/right`), and SBR up to about 40 KB more. `aac.codec` runs every decode on a private 96 KB stack (`StackSwap`) for this reason.

## Verification

The host harness decodes three AAC files (LC 44.1 kHz, LC 48 kHz, HE-AAC) with the glue, `FIXED_POINT` and `FF_NO_INT64`. The output is byte-identical to the unmodified fixed-point build, and its correlation with an `afconvert` reference is 0.99999999.

## Licence file

`COPYING` is copied unchanged from the upstream release, so the licence travels with the vendored code. `mkpatches.sh` includes it in the upstream copy, so it does not appear in `FASTFORWARD.patch`.
