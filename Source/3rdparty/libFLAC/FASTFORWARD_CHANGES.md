# libFLAC: FastForward changes

Vendored from libFLAC 1.3.4 (Xiph, BSD), pristine copy in
`FastForward/upstream/flac-1.3.4/`. The vendored tree is flattened:
`src/libFLAC/*.c` and `include/FLAC/*.h` sit side by side here; the
private/protected/share headers were never vendored.

## Status

Unmodified (`FASTFORWARD.patch` is empty). Not linked into any plugin:
libFLAC depends on 64-bit integers (`FLAC__uint64`/`FLAC__int64` in the
decoder state, seek code and the wide LPC paths) and C99 `<stdint.h>`,
neither of which SAS/C 6.58 provides, and porting it would mean invasive
edits throughout. `flac.codec` instead uses FastForward's own 32-bit,
fixed-point decoder (`Source/plugins/flac_dec.c`). The tree is kept as a
reference and for a possible future port.

## Changes

None.

## Licence file

`COPYING.Xiph` is copied unchanged from the upstream release, so the licence travels with the vendored code. `mkpatches.sh` includes it in the upstream copy, so it does not appear in `FASTFORWARD.patch`.
