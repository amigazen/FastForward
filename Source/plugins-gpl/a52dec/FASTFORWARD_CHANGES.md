# liba52 in FastForward: changes from upstream

- **Upstream:** a52dec 0.7.4 (`liba52/` plus the public headers from `include/`), GPL v2. A pristine copy is in `FastForward/upstream/a52dec-0.7.4/`.
- **Used by:** `plugins-gpl/a52_codec.c` (`a52.codec`).
- **Full diff:** `FASTFORWARD.patch` in this folder. Regenerate it with `../mkpatches.sh` after every change to this tree. Applying it to the pristine upstream in `FastForward/upstream/` reproduces this folder exactly.

The liba52 sources (`*.c`, `a52_internal.h`, `bitstream.h`, `tables.h`) are unchanged. All SAS/C 6.58 configuration is in `config.h`, which every liba52 source includes first. The smakefile compiles this folder with `INCLUDEDIR a52dec` first, so `"config.h"` and `<inttypes.h>` resolve here.

## Headers from upstream `include/`

| File | State |
|---|---|
| `a52.h` | Copied unchanged. Public API. |
| `mm_accel.h` | Copied unchanged. `imdct.c` includes it. |
| `inttypes.h` | Copied unchanged. Upstream's fallback typedefs (`int` is 32-bit on SAS/C; the `long long` types are only declared under `ARCH_X86`). |
| `config.h` | **Replaced** with a FastForward file. Upstream's is autoconf output for another host. |

`attributes.h`, `audio_out.h` and `tendra.h` are not vendored: liba52 does not include them.

## `config.h` (FastForward)

- No djbfft, float samples (`LIBA52_DJBFFT` and `LIBA52_DOUBLE` unset). There is no `ATTRIBUTE_ALIGNED_MAX` and no `HAVE_MEMALIGN`, so `parse.c` maps `memalign` to `malloc`.
- Includes `<stddef.h>`, `<stdlib.h>`, `<string.h>` and `<math.h>` before defining any macros, so those prototypes are not affected by the macros.
- Under `__SASC`: `WORDS_BIGENDIAN`, `inline` defined as `__inline`, and `cos`/`sin`/`sqrt` mapped to `IEEEDPCos`/`IEEEDPSin`/`IEEEDPSqrt` (mathieeedoubtrans.library, opened by `a52_codec.c`). Only `a52_imdct_init` uses them. Taking them from sc.lib would pull in C-startup code.
- On host compilers (used for syntax checks): `inline` defined as `__inline__` before C99, and `WORDS_BIGENDIAN` set from `__BYTE_ORDER__`.
- `malloc`/`free` mapped to `ff_a52_malloc`/`ff_a52_free`, which `a52_codec.c` defines. They allocate through the plugin's `FFHost`, with a size header. A LoadSeg plugin has no C runtime.

## Licence file

`COPYING` is copied unchanged from the upstream release, so the licence travels with the vendored code. `mkpatches.sh` includes it in the upstream copy, so it does not appear in `FASTFORWARD.patch`.
