# libopus in FastForward: changes from upstream

- **Upstream:** libopus 1.3.1 (Xiph.Org, BSD 3-clause), pristine copy in `FastForward/upstream/opus-1.3.1/`. The earlier partial copy in this folder was already 1.3.1 (byte-identical files).
- **Subset:** decoder only. The 65 upstream `.c` files reachable from `opus_decoder_*`, `opus_multistream_decoder_*` and `opus_packet_get_nb_samples` (CELT and SILK decoders, the SILK resampler, the shared tables), and the headers they include, flattened into this one folder from `celt/`, `silk/`, `silk/fixed/`, `src/` and `include/`, plus `COPYING`. No encoder, analysis/MLP, float, x86, ARM or MIPS files. A few encoder-side functions remain because they share a file with decoder code (`entenc.c`, the encode halves of `bands.c`/`quant_bands.c`).
- **Used by:** `Source/plugins/opus_codec.c` (`opus.codec`).
- **Full diff:** `FASTFORWARD.patch` in this folder. Regenerate it with `Source/plugins-gpl/mkpatches.sh` after every change to this tree. Applying it to a flattened copy of the pristine tree reproduces this folder exactly.

Every change is for SAS/C 6.58 on the 68k: C89, no 64-bit integer type, no `malloc` in a LoadSeg plugin. The FastForward paths are selected by `FF_OPUS_GLUE`, which `config.h` defines under `__SASC`. Host test builds define it on the command line so they take the same code. Without `FF_OPUS_GLUE` the tree builds exactly as upstream.

## New files

| File | Purpose |
|---|---|
| `config.h` | Build configuration (compile with `HAVE_CONFIG_H`): `OPUS_BUILD`, `FIXED_POINT`, `DISABLE_FLOAT_API`, `NONTHREADSAFE_PSEUDOSTACK` (scratch memory from one global block: no VLAs, no `alloca`). Under `FF_OPUS_GLUE`: `GLOBAL_STACK_SIZE` and `opus_alloc`/`opus_alloc_scratch`/`opus_free` mapped to the plugin's allocator through the `OVERRIDE_OPUS_*` hooks in `os_support.h`. |
| `ff_opus_glue.h` | The contract with `opus.codec`: `ff_opus_alloc`/`ff_opus_free` prototypes, `FF_OPUS_SCRATCH_SIZE` (48000 bytes; upstream's 120000 is sized for the encoder, the measured decoder peak is about 9 KB plus 4 × frame size for a 120 ms multistream packet), and the `global_stack`/`scratch_ptr` pseudostack pointers, which the plugin allocates, serialises and frees. |
| `ff_opus64.c`, `ff_opus64.h` | `ff_silk_smmul` (top word of a 32×32 product) and `ff_silk_smull_rshift_round` (`silk_RSHIFT_ROUND64(silk_SMULL(a, b), shift)` with an "it fits in 32 bits" flag), built from four 16×16 partial products. Bit-exact with the 64-bit originals: checked against `long long` on 20 million random operands plus all edge cases. |

## Portability changes

| File | Change | Why |
|---|---|---|
| `opus_types.h` | `opus_int64` / `opus_uint64` (`long long`) are not defined under `FF_OPUS_GLUE`. | SAS/C has no 64-bit type. Any remaining use now fails to compile instead of miscompiling. |
| `opus_defines.h` | `OPUS_INLINE` is `__inline` under `__SASC`. | Upstream falls back to nothing for unknown C89 compilers, which loses inlining of the SILK/CELT helpers. |
| `arch.h` | `OPUS_FAST_INT64` is 0 under `FF_OPUS_GLUE` (also on 64-bit hosts). `opus_val64` (encoder only) is not defined. | Selects upstream's own 32-bit variants of `MULT16_32_Q15`, `MULT32_32_Q31`, `silk_SMULWB`, `silk_SMLAWB`, `silk_SMULWW` etc., which upstream already uses on every 32-bit CPU. Host builds take the same path so they match the Amiga bit for bit. |
| `SigProc_FIX.h` | Under `FF_OPUS_GLUE`: `SILK_FIX_CONST` builds 2^Q from two 32-bit shifts (same value); `silk_SMMUL` calls `ff_silk_smmul`; the encoder-only `silk_inner_prod16_aligned_64_c` prototype and `silk_min_64`/`silk_max_64` are left out. | `(opus_int64)1 << Q` and `opus_int64` parameters. |
| `Inlines.h` | `silk_CLZ64` (encoder only) left out under `FF_OPUS_GLUE`. | 64-bit parameter |
| `NLSF2A.c` | `silk_NLSF2A_find_poly` uses `ff_silk_smull_rshift_round` under `FF_OPUS_GLUE`. | `silk_SMULL` is a 64-bit product. |
| `LPC_inv_pred_gain.c` | `MUL32_FRAC_Q` and the `tmp64` overflow test use `ff_silk_smull_rshift_round` (with its fits flag) under `FF_OPUS_GLUE`. | As above. Same results, including the "unstable filter" early returns. |
| `CNG.c`, `PLC.c`, `decode_core.c` | Under `FF_OPUS_GLUE`, the gain-scaling statement in each synthesis loop is split into a temporary (`ff_t`) plus a shorter statement. | SAS/C 6.58 stops with Error 81 "macro expansion too long" on the nested `silk_ADD_SAT16`/`silk_SAT16`/`silk_RSHIFT_ROUND`/`silk_SMULWW` expansions (9–10 KB on one line). Same arithmetic and results. |

## Verification

- **C89 gate.** Host clang `-std=c89 --target=m68k-unknown-elf -D__SASC -DHAVE_CONFIG_H` with stub libc headers and `-Werror` on declarations after statements, variadic macros, `long long`, VLAs, C99/C11 extensions and implicit declarations: 0 errors in 66 files. Declarations and definitions agree, top-level `const` included (clang AST comparison).
- **No hidden 64-bit or float code.** A 32-bit soft-float build of the tree (armv7, `__SASC` path) references no 64-bit or floating-point helper routines.
- **Bit-exact.** Host build of this tree against unmodified upstream 1.3.1 built for a 32-bit integer CPU (`OPUS_FAST_INT64` 0): byte-identical PCM and matching final range on CELT (2.5, 10, 20 and 120 ms; 48–256 kbit/s), SILK (10–20 kbit/s, 60 and 120 ms, in-band FEC), hybrid (20 and 40 ms) and 5.1 multistream streams, decoded at 48, 24, 16, 12 and 8 kHz, mono and stereo. Against the 64-bit host build the difference is at most 2 LSB (96–102 dB SNR), which is upstream's own 32-bit vs 64-bit difference.
- **Stack.** Largest frame `quant_all_bands` about 2 KB (host, `-O0`); the large work arrays are in the pseudostack.
