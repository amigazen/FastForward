/* Copied unchanged from WARP (github/WARP/include/clib/warp_protos.h, amigazen project)
 * for FastForward's wasm/ plugin builds. Update by copying again. */
#ifndef CLIB_WARP_PROTOS_H
#define CLIB_WARP_PROTOS_H
/*
**  $VER: warp_protos.h 50.1 (21.12.2026)
**
**  C prototypes for warp.library V50.
**
**  Copyright (C) 2026 amigazen project
*/

#ifndef EXEC_TYPES_H
#include <exec/types.h>
#endif
#ifndef UTILITY_TAGITEM_H
#include <utility/tagitem.h>
#endif
#ifndef LIBRARIES_WARP_H
#include <libraries/warp.h>
#endif

struct WasmModule *OpenWasmModule(APTR data, ULONG length);
VOID CloseWasmModule(struct WasmModule *module);
struct WasmContext *CreateWasmContext(struct WasmModule *module, struct TagItem *taglist);
struct WasmContext *CreateWasmContextTags(struct WasmModule *module, Tag tag1, ...);
VOID DeleteWasmContext(struct WasmContext *context);
ULONG GetWasmFunc(struct WasmModule *module, STRPTR name);
LONG RunWasm(struct WasmArgs *WAStruct);
LONG WaitForWasm(struct WasmArgs *WAStruct);
ULONG GetWasmInfo(ULONG attr);
STRPTR WasmErrorString(LONG error);

#endif /* CLIB_WARP_PROTOS_H */
