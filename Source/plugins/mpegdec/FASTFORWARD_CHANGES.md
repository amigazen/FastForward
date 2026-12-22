# FastForward changes to MSSG mpeg2dec

Upstream: MPEG Software Simulation Group `mpeg2decode` v1.2 (`mpeg2vidcodec_v12/src/mpeg2dec`), pristine copy in `FastForward/upstream/mssg-mpeg2dec-1.2/`. Used by `mpegvideo.codec` through `mpegvideo_adapter.c` (FastForward code, not vendored).

`FASTFORWARD.patch` holds the full diff; regenerate it with `Source/plugins-gpl/mkpatches.sh` after any edit here.

| File | Change | Why |
|---|---|---|
| `getbits.c` | Memory-bitstream mode (`MpvMemBuf*` globals). `Fill_Buffer()` reads from it, and pads with `SEQUENCE_END_CODE` at the end of the buffer. | The plugin feeds bytes from the demuxer, not a file. Zero padding never formed a start code, so `next_start_code()` spun forever on a truncated picture. |
| `getbits.c` | Under `__SASC`: no `read()` fallback, and the system-stream refill branch is compiled out. | LoadSeg plugins have no hosted C runtime. |
| `idct.c` | Replace `iclp[]` lookups with the arithmetic `ICLP()` clamp. | Damaged input indexed past the clip table. |
| `idct.c` | `Fast_IDCT()` finds the last non-zero row and takes the cheapest exact path: DC only, row 0 only, rows 0-3 only (new `idctcol_half()`), or the full transform. Bit-exact with the original on `Bill-Pie-368x272.MPG`, `test.mpg` and `test.m2v`. | Most coded blocks are sparse, and the IDCT was the top function in the host profile. |
| `getblk.c` | MPEG-1 intra DC is clamped to [-2048, 2047] where it is decoded. | Damaged data lets the DC predictor drift. MPEG-1 AC values were already saturated here, and MPEG-2 blocks go through `Saturate()`, so the earlier 64-coefficient clamp loop in `Fast_IDCT()` was removed. |
| `recon.c` | `prediction_in_bounds()` checks both the source and the destination block of each luma and chroma prediction, and skips the prediction if either is out of bounds. | Bad motion vectors after a seek or on damaged data wrote past the frame buffers and corrupted the heap. |
| `store.c` | `Write_Frame()` hands the planes to `MpvCaptureFrame()`. The PPM/YUV file output is compiled out under `__SASC`. | Frames go to the plugin, not to disk. |
| `global.h`, `mpeg2dec.c` | The `GLOBAL` switch was renamed `MPV_GLOBALS`. It is now defined in `mpegvideo_adapter.c`. | The generic name leaked in and caused multiply-defined symbols at link time. |
