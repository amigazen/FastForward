# FastForward changes to minimp3

Upstream: [lieff/minimp3](https://github.com/lieff/minimp3), CC0 1.0
(public domain dedication, see `LICENSE`). Used only by the Wasm build of
`mpegaudio.codec`: the kernel `Source/wasm/mpa/mpa_kernel.c` compiles it
for wasm32 (`Source/wasm/Makefile.host`, target `mpa`). The native
`mpegaudio.codec` still decodes through `mpega.library` and does not use
minimp3.

Vendored from commit `8e80fbdd10970cdb93afc9d0f7ce6631537ee787`
(2026-12-20, "Strip trailing ID3v1/APEv2 tags on EOF in
mp3dec_iterate_cb"), fetched on 2026-12-22 from:

| File | URL | SHA-256 |
|---|---|---|
| `minimp3.h` | https://raw.githubusercontent.com/lieff/minimp3/8e80fbdd10970cdb93afc9d0f7ce6631537ee787/minimp3.h | `4cad6217a2aacbe0a0b3daef92832dc8b3c9157fead653b22d8e725708fb49a1` |
| `LICENSE` | https://raw.githubusercontent.com/lieff/minimp3/8e80fbdd10970cdb93afc9d0f7ce6631537ee787/LICENSE | `6a1ee543e5282cd9061881edf462e6fdab181f328da71fc2c9a6950a80e94d01` |

Only the decoder header is vendored (not `minimp3_ex.h`, the tests or
the players).

## Changes

None. Both files are byte-for-byte upstream. The kernel configures
minimp3 from outside: `MINIMP3_IMPLEMENTATION` and `MINIMP3_NO_SIMD`
(wasm32 has no SSE or NEON), 16-bit output, layers I, II and III. Any
future edit to a file here must be listed in this table, as for the other
vendored trees.

| File | Change | Why |
|---|---|---|
