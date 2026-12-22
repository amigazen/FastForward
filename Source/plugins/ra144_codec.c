/*
 * SPDX-License-Identifier: BSD-2-Clause
 * SPDX-FileCopyrightText: Copyright 2026 amigazen project
 *
 * ra144_codec.c - RealAudio 14_4 decoder plugin
 *
 * The decoder core is the RAPlay decode144.c implementation, vendored
 * in-tree under plugins/raplay/ (originally from the RAPlay player). This
 * wrapper keeps the FastForward plugin side BSD-2 and intentionally leaves
 * the imported core's provenance under review until we pin down the
 * original RealAudio 1.0 decoder licence.
 *
 * RA 14_4 packets are fixed-size: each 20-byte compressed block decodes to
 * 160 signed 16-bit samples at 8000 Hz mono. rm.demux emits complete
 * chunks of 72 blocks where possible, matching RAPlay's original read loop.
 */

#include <exec/types.h>
#include <exec/memory.h>
#include <proto/exec.h>

#include <libraries/ffplugin.h>

/*
 * SCOPTIONS UTILLIB routes 32-bit multiply/divide in decode144.c through
 * utility.library's UMult32/UDivMod32, so this LoadSeg plugin must provide
 * its own _UtilityBase (the C startup that normally supplies it is absent).
 * Lazy-open it on the first instance and refcount across instances, exactly
 * as PLUGIN_GUIDE.md §2.3 and the demuxers do. init_144() runs 32-bit math,
 * so UtilityBase must be live before it is called in Open().
 */
struct Library *UtilityBase = NULL;
static UWORD RA144UtilityRefCount = 0;

typedef void Real_144;
typedef void Real_288;
typedef void Real_dnet;

static struct FFHost *RA144AllocHost = NULL;
static APTR RA144LastAlloc = NULL;
static ULONG RA144LastAllocSize = 0;

static APTR RA144Alloc(ULONG size);
static void RA144Free(APTR ptr);
static APTR RA144MemSet(APTR dst, LONG value, ULONG len);
static APTR RA144MemCopy(CONST_APTR src, APTR dst, ULONG len);
static APTR RA144MemMove(CONST_APTR src, APTR dst, ULONG len);

/*
 * Skip RAPlay's POSIX-ish common.h and provide the tiny surface decode144.c
 * actually needs. The include path is supplied by smakefile (RAPLAYDIR).
 */
#define COMMON_H
#define malloc(size) RA144Alloc((ULONG)(size))
#define free(ptr) RA144Free((APTR)(ptr))
#define memset(dst, value, len) RA144MemSet((APTR)(dst), (LONG)(value), (ULONG)(len))
#define memcpy(dst, src, len) RA144MemCopy((CONST_APTR)(src), (APTR)(dst), (ULONG)(len))
#define memmove(dst, src, len) RA144MemMove((CONST_APTR)(src), (APTR)(dst), (ULONG)(len))
#include "decode144.c"
#undef memmove
#undef memcpy
#undef memset
#undef free
#undef malloc

#define RA144_BLOCK_BYTES     20UL
#define RA144_BLOCK_SAMPLES   160UL
#define RA144_FOURCC          0x31345F34UL  /* '14_4' */

struct RA144CodecPriv {
    struct FFAudioFormat cp_In;
    Real_144            *cp_Decoder;
    UBYTE                cp_Carry[RA144_BLOCK_BYTES];
    ULONG                cp_CarryLen;
    UBYTE               *cp_Out;
    ULONG                cp_OutLen;
    ULONG                cp_OutCap;
};

static CONST_STRPTR RA144CodecTypes[] = { "14_4", NULL };
const UBYTE version[] = "$VER: ra144.codec 0.1 (FastForward)";

static LONG FF_PLUGIN_ENTRY RA144Probe(struct FFHost *host,
    struct FFProbe *probe);
static struct FFInstance *FF_PLUGIN_ENTRY RA144Open(struct FFHost *host);
static LONG FF_PLUGIN_ENTRY RA144Push(struct FFInstance *inst,
    struct FFBuffer *buf);
static LONG FF_PLUGIN_ENTRY RA144Pull(struct FFInstance *inst,
    struct FFBuffer *buf);
static void FF_PLUGIN_ENTRY RA144Close(struct FFInstance *inst);

struct FFPlugin RA144CodecPlugin = {
    FF_PLUGIN_HEADER("org.amigazen.ra144.codec", FFK_CODEC,
                     FFC_AUDIO | FFC_REENTRANT, 0, 1),
    "RealAudio 14_4 decoder",
    RA144CodecTypes,
    RA144Probe, RA144Open, NULL,
    RA144Push, RA144Pull, RA144Close,
    NULL, NULL, NULL, NULL
};

static APTR
RA144Alloc(ULONG size)
{
    APTR ptr;

    if (RA144AllocHost == NULL || size == 0) {
        return NULL;
    }
    ptr = RA144AllocHost->fh_Alloc(size, MEMF_CLEAR | MEMF_ANY);
    RA144LastAlloc = ptr;
    RA144LastAllocSize = (ptr != NULL) ? size : 0;
    return ptr;
}

static void
RA144Free(APTR ptr)
{
    if (RA144AllocHost != NULL && ptr != NULL && ptr == RA144LastAlloc) {
        RA144AllocHost->fh_Free(ptr, RA144LastAllocSize);
        RA144LastAlloc = NULL;
        RA144LastAllocSize = 0;
    }
}

static APTR
RA144MemSet(APTR dst, LONG value, ULONG len)
{
    UBYTE *p;
    UBYTE v;
    ULONG i;

    p = (UBYTE *)dst;
    v = (UBYTE)value;
    for (i = 0; i < len; i++) {
        p[i] = v;
    }
    return dst;
}

static APTR
RA144MemCopy(CONST_APTR src, APTR dst, ULONG len)
{
    CopyMem((APTR)src, dst, len);
    return dst;
}

static APTR
RA144MemMove(CONST_APTR src, APTR dst, ULONG len)
{
    const UBYTE *s;
    UBYTE *d;
    ULONG i;

    s = (const UBYTE *)src;
    d = (UBYTE *)dst;
    if (d > s && d < s + len) {
        for (i = len; i > 0; i--) {
            d[i - 1] = s[i - 1];
        }
    } else {
        for (i = 0; i < len; i++) {
            d[i] = s[i];
        }
    }
    return dst;
}

static LONG FF_PLUGIN_ENTRY
RA144Probe(struct FFHost *host, struct FFProbe *probe)
{
    (void)host;
    (void)probe;
    return 0;
}

static struct FFInstance *FF_PLUGIN_ENTRY
RA144Open(struct FFHost *host)
{
    struct FFInstance *in;
    struct RA144CodecPriv *priv;

    if (host == NULL) {
        return NULL;
    }
    if (RA144UtilityRefCount == 0) {
        UtilityBase = (struct Library *)host->fh_OpenLibrary(
            (CONST_STRPTR)"utility.library", 37);
        if (UtilityBase == NULL) {
            return NULL;
        }
    }
    in = (struct FFInstance *)host->fh_Alloc(sizeof(struct FFInstance),
        MEMF_CLEAR | MEMF_ANY);
    if (in == NULL) {
        if (RA144UtilityRefCount == 0 && UtilityBase != NULL) {
            host->fh_CloseLibrary((APTR)UtilityBase);
            UtilityBase = NULL;
        }
        return NULL;
    }
    priv = (struct RA144CodecPriv *)host->fh_Alloc(
        sizeof(struct RA144CodecPriv), MEMF_CLEAR | MEMF_ANY);
    if (priv == NULL) {
        host->fh_Free(in, sizeof(struct FFInstance));
        if (RA144UtilityRefCount == 0 && UtilityBase != NULL) {
            host->fh_CloseLibrary((APTR)UtilityBase);
            UtilityBase = NULL;
        }
        return NULL;
    }

    RA144AllocHost = host;
    priv->cp_Decoder = init_144();
    RA144AllocHost = NULL;
    if (priv->cp_Decoder == NULL) {
        host->fh_Free(priv, sizeof(struct RA144CodecPriv));
        host->fh_Free(in, sizeof(struct FFInstance));
        if (RA144UtilityRefCount == 0 && UtilityBase != NULL) {
            host->fh_CloseLibrary((APTR)UtilityBase);
            UtilityBase = NULL;
        }
        return NULL;
    }

    in->fi_Plugin = &RA144CodecPlugin;
    in->fi_Host = host;
    in->fi_Private = priv;
    RA144UtilityRefCount++;
    return in;
}

static LONG FF_PLUGIN_ENTRY
RA144Push(struct FFInstance *inst, struct FFBuffer *buf)
{
    struct RA144CodecPriv *priv;
    struct FFHost *host;
    const UBYTE *src;
    UBYTE *work;
    UBYTE *out;
    ULONG srcLen;
    ULONG total;
    ULONG usable;
    ULONG remain;
    ULONG blocks;
    ULONG outLen;
    ULONG i;

    if (inst == NULL || inst->fi_Private == NULL || buf == NULL) {
        return -1;
    }
    priv = (struct RA144CodecPriv *)inst->fi_Private;
    host = inst->fi_Host;

    if (buf->fb_Type == FFBT_PACKET) {
        CopyMem((APTR)&buf->fb_Audio, (APTR)&priv->cp_In,
            sizeof(struct FFAudioFormat));
    }
    if (priv->cp_Out != NULL) {
        host->fh_Free(priv->cp_Out, priv->cp_OutCap);
        priv->cp_Out = NULL;
        priv->cp_OutLen = 0;
        priv->cp_OutCap = 0;
    }

    src = (const UBYTE *)buf->fb_Data;
    srcLen = buf->fb_Size;
    if (src == NULL || srcLen == 0) {
        return 0;
    }

    total = priv->cp_CarryLen + srcLen;
    usable = (total / RA144_BLOCK_BYTES) * RA144_BLOCK_BYTES;
    remain = total - usable;
    if (usable == 0) {
        for (i = 0; i < srcLen; i++) {
            priv->cp_Carry[priv->cp_CarryLen + i] = src[i];
        }
        priv->cp_CarryLen = total;
        return 0;
    }

    work = (UBYTE *)host->fh_Alloc(total, MEMF_ANY);
    if (work == NULL) {
        return -1;
    }
    for (i = 0; i < priv->cp_CarryLen; i++) {
        work[i] = priv->cp_Carry[i];
    }
    for (i = 0; i < srcLen; i++) {
        work[priv->cp_CarryLen + i] = src[i];
    }

    blocks = usable / RA144_BLOCK_BYTES;
    outLen = blocks * RA144_BLOCK_SAMPLES * 2UL;
    out = (UBYTE *)host->fh_Alloc(outLen, MEMF_ANY);
    if (out == NULL) {
        host->fh_Free(work, total);
        return -1;
    }

    for (i = 0; i < blocks; i++) {
        decode_144(priv->cp_Decoder, work + (i * RA144_BLOCK_BYTES),
            (short *)(out + (i * RA144_BLOCK_SAMPLES * 2UL)));
    }
    for (i = 0; i < remain; i++) {
        priv->cp_Carry[i] = work[usable + i];
    }
    priv->cp_CarryLen = remain;

    host->fh_Free(work, total);
    priv->cp_Out = out;
    priv->cp_OutLen = outLen;
    priv->cp_OutCap = outLen;
    return 0;
}

static LONG FF_PLUGIN_ENTRY
RA144Pull(struct FFInstance *inst, struct FFBuffer *buf)
{
    struct RA144CodecPriv *priv;
    ULONG i;

    if (inst == NULL || inst->fi_Private == NULL || buf == NULL) {
        return -1;
    }
    priv = (struct RA144CodecPriv *)inst->fi_Private;
    if (priv->cp_Out == NULL || priv->cp_OutLen == 0) {
        buf->fb_Size = 0;
        return 0;
    }
    if (buf->fb_Data == NULL || buf->fb_Size < priv->cp_OutLen) {
        buf->fb_Flags |= FFBF_ERROR;
        buf->fb_Size = 0;
        return -1;
    }

    for (i = 0; i < priv->cp_OutLen; i++) {
        ((UBYTE *)buf->fb_Data)[i] = priv->cp_Out[i];
    }
    buf->fb_Size = priv->cp_OutLen;
    buf->fb_Type = FFBT_PCM;
    buf->fb_Flags = 0;
    CopyMem((APTR)&priv->cp_In, (APTR)&buf->fb_Audio,
        sizeof(struct FFAudioFormat));
    buf->fb_Audio.af_SampleRate = 8000;
    buf->fb_Audio.af_Channels = 1;
    buf->fb_Audio.af_Format = FFAF_S16BE;
    buf->fb_Audio.af_Bits = 16;
    buf->fb_Audio.af_Pad = 0;

    inst->fi_Host->fh_Free(priv->cp_Out, priv->cp_OutCap);
    priv->cp_Out = NULL;
    priv->cp_OutLen = 0;
    priv->cp_OutCap = 0;
    return 0;
}

static void FF_PLUGIN_ENTRY
RA144Close(struct FFInstance *inst)
{
    struct FFHost *host;
    struct RA144CodecPriv *priv;

    if (inst == NULL) {
        return;
    }
    host = inst->fi_Host;
    priv = (struct RA144CodecPriv *)inst->fi_Private;
    if (priv != NULL) {
        if (priv->cp_Out != NULL) {
            host->fh_Free(priv->cp_Out, priv->cp_OutCap);
        }
        if (priv->cp_Decoder != NULL) {
            host->fh_Free(priv->cp_Decoder, sizeof(Real_internal));
        }
        host->fh_Free(priv, sizeof(struct RA144CodecPriv));
    }
    host->fh_Free(inst, sizeof(struct FFInstance));
    if (RA144UtilityRefCount > 0) {
        RA144UtilityRefCount--;
        if (RA144UtilityRefCount == 0 && UtilityBase != NULL) {
            host->fh_CloseLibrary((APTR)UtilityBase);
            UtilityBase = NULL;
        }
    }
    (void)RA144_FOURCC;
}
