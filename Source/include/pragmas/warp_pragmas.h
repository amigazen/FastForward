/* Copied unchanged from WARP (github/WARP/include/pragmas/warp_pragmas.h, amigazen project)
 * for FastForward's wasm/ plugin builds. Update by copying again. */
#ifndef PRAGMAS_WARP_PRAGMAS_H
#define PRAGMAS_WARP_PRAGMAS_H
/*
**  $VER: warp_pragmas.h 50.1 (21.12.2026)
**
**  SAS/C library call pragmas for warp.library V50.
**
**  Copyright (C) 2026 amigazen project
*/

#ifndef CLIB_WARP_PROTOS_H
#include <clib/warp_protos.h>
#endif

#pragma libcall WarpBase OpenWasmModule 1e 0802
#pragma libcall WarpBase CloseWasmModule 24 801
#pragma libcall WarpBase CreateWasmContext 2a 9802
#pragma libcall WarpBase DeleteWasmContext 30 801
#pragma libcall WarpBase GetWasmFunc 36 9802
#pragma libcall WarpBase RunWasm 3c 801
#pragma libcall WarpBase WaitForWasm 42 801
#pragma libcall WarpBase GetWasmInfo 48 001
#pragma libcall WarpBase WasmErrorString 4e 001
#pragma tagcall WarpBase CreateWasmContextTags 2a 9802

#endif /* PRAGMAS_WARP_PRAGMAS_H */
