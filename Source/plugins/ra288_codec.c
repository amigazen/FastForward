/*
 * SPDX-License-Identifier: BSD-2-Clause
 * SPDX-FileCopyrightText: Copyright 2026 amigazen project
 *
 * ra288_codec.c - RealAudio 28_8 decoder plugin
 *
 * The decoder core is RAPlay decode288.c, vendored in-tree under
 * plugins/raplay/ (originally from the RAPlay player). It is a
 * floating-point CELP decoder and therefore belongs on the FPU/math path,
 * just like RAPlay's original 020FPU/040/060 builds. The wrapper is BSD-2;
 * the imported core's original provenance remains under review.
 */

#include <exec/types.h>
#include <exec/memory.h>
#include <proto/exec.h>
#include <proto/mathieeedoubbas.h>
#include <proto/mathieeedoubtrans.h>

#include <libraries/ffplugin.h>

/*
 * SCOPTIONS UTILLIB routes 32-bit multiply/divide in decode288.c through
 * utility.library's UMult32/UDivMod32, so this LoadSeg plugin must provide
 * its own _UtilityBase (the C startup that normally supplies it is absent).
 * Lazy-open it on the first instance and refcount across instances, exactly
 * as PLUGIN_GUIDE.md §2.3 and the demuxers do. init_288() runs 32-bit math,
 * so UtilityBase must be live before it is called in Open().
 */
struct Library *UtilityBase = NULL;

/*
 * decode288.c is the one plugin core that needs runtime transcendentals
 * (exp/log10 in the CELP gain stage). Pulling those from sc.lib drags the
 * C-startup exit handler __XCEXIT into a DATA=FARONLY LoadSeg plugin, which
 * has no startup, and leaves near (a4-relative) references in the segment
 * (slink warning 627). The basic double arithmetic that scm.lib supplies is
 * fine (mpegvideo.codec links the same way), so only exp/log10 are special.
 *
 * Route them through mathieeedoubtrans.library instead - opened via the host
 * like every other library base - so no sc.lib transcendental code is linked.
 * The library bases are lazy-opened on the first instance alongside
 * UtilityBase and refcounted together (they share the same lifetime).
 */
struct MathIEEEBase *MathIeeeDoubBasBase = NULL;
struct MathIEEEBase *MathIeeeDoubTransBase = NULL;
static UWORD RA288UtilityRefCount = 0;

typedef void Real_144;
typedef void Real_288;
typedef void Real_dnet;

static struct FFHost *RA288AllocHost = NULL;

static APTR RA288Alloc(ULONG size);
static void RA288Free(APTR ptr);
static APTR RA288MemSet(APTR dst, LONG value, ULONG len);
static APTR RA288MemCopy(CONST_APTR src, APTR dst, ULONG len);

#define COMMON_H
#define malloc(size) RA288Alloc((ULONG)(size))
#define free(ptr) RA288Free((APTR)(ptr))
#define memset(dst, value, len) RA288MemSet((APTR)(dst), (LONG)(value), (ULONG)(len))
#define memcpy(dst, src, len) RA288MemCopy((CONST_APTR)(src), (APTR)(dst), (ULONG)(len))
#define exp(x) IEEEDPExp((double)(x))
#define log10(x) IEEEDPLog10((double)(x))
#include "decode288.c"
#undef log10
#undef exp
#undef memcpy
#undef memset
#undef free
#undef malloc

#define RA288_BLOCK_BYTES     38UL
#define RA288_BLOCK_SAMPLES   160UL
#define RA288_FOURCC          0x32385F38UL  /* '28_8' */

struct RA288CodecPriv {
    struct FFAudioFormat cp_In;
    Real_288            *cp_Decoder;
    UBYTE                cp_Carry[RA288_BLOCK_BYTES];
    ULONG                cp_CarryLen;
    UBYTE               *cp_Out;
    ULONG                cp_OutLen;
    ULONG                cp_OutCap;
};

static CONST_STRPTR RA288CodecTypes[] = { "28_8", NULL };
const UBYTE version[] = "$VER: ra288.codec 0.1 (FastForward FPU)";

static LONG FF_PLUGIN_ENTRY RA288Probe(struct FFHost *host,
    struct FFProbe *probe);
static struct FFInstance *FF_PLUGIN_ENTRY RA288Open(struct FFHost *host);
static LONG FF_PLUGIN_ENTRY RA288Push(struct FFInstance *inst,
    struct FFBuffer *buf);
static LONG FF_PLUGIN_ENTRY RA288Pull(struct FFInstance *inst,
    struct FFBuffer *buf);
static void FF_PLUGIN_ENTRY RA288Close(struct FFInstance *inst);

struct FFPlugin RA288CodecPlugin = {
    FF_PLUGIN_HEADER("org.amigazen.ra288.codec", FFK_CODEC,
                     FFC_AUDIO | FFC_REENTRANT, 0, 1),
    "RealAudio 28_8 decoder (FPU)",
    RA288CodecTypes,
    RA288Probe, RA288Open, NULL,
    RA288Push, RA288Pull, RA288Close,
    NULL, NULL, NULL, NULL
};

static APTR
RA288Alloc(ULONG size)
{
    if (RA288AllocHost == NULL || size == 0) {
        return NULL;
    }
    return RA288AllocHost->fh_Alloc(size, MEMF_CLEAR | MEMF_ANY);
}

static void
RA288Free(APTR ptr)
{
    (void)ptr;
}

static APTR
RA288MemSet(APTR dst, LONG value, ULONG len)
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
RA288MemCopy(CONST_APTR src, APTR dst, ULONG len)
{
    CopyMem((APTR)src, dst, len);
    return dst;
}

#ifdef __SASC
/*
 * sc.lib's runtime/float helpers reference the C-startup hooks _XCEXIT
 * (program exit) and __chkabort / _CXBRK (Ctrl-C poll). A DATA=FARONLY
 * LoadSeg plugin has no startup (c.o) to define them and never reaches them
 * on the decode path, so provide empty stubs to satisfy slink - the same
 * trick FastForward's own LibInit.c and the datatype classheaders use. This
 * also silences slink warning 625 ("wrong math library"). The slink
 * DEFINE=@__dummy redirect is not usable here: __dummy is not defined in an
 * sc.lib/scm.lib-only link, so the alias never resolves and slink prompts.
 */
int _XCEXIT(void)
{
    return 0;
}
void __regargs __chkabort(void) { }
void __regargs _CXBRK(void)     { }
#endif

static LONG FF_PLUGIN_ENTRY
RA288Probe(struct FFHost *host, struct FFProbe *probe)
{
    (void)host;
    (void)probe;
    return 0;
}

/*
 * Close the shared library bases, but only once the last instance has gone
 * (refcount back to zero). Safe to call on any Open failure path.
 */
static void
RA288CloseLibsIfUnused(struct FFHost *host)
{
    if (RA288UtilityRefCount != 0) {
        return;
    }
    if (MathIeeeDoubTransBase != NULL) {
        host->fh_CloseLibrary((APTR)MathIeeeDoubTransBase);
        MathIeeeDoubTransBase = NULL;
    }
    if (MathIeeeDoubBasBase != NULL) {
        host->fh_CloseLibrary((APTR)MathIeeeDoubBasBase);
        MathIeeeDoubBasBase = NULL;
    }
    if (UtilityBase != NULL) {
        host->fh_CloseLibrary((APTR)UtilityBase);
        UtilityBase = NULL;
    }
}

static struct FFInstance *FF_PLUGIN_ENTRY
RA288Open(struct FFHost *host)
{
    struct FFInstance *in;
    struct RA288CodecPriv *priv;

    if (host == NULL) {
        return NULL;
    }
    if (RA288UtilityRefCount == 0) {
        UtilityBase = (struct Library *)host->fh_OpenLibrary(
            (CONST_STRPTR)"utility.library", 37);
        MathIeeeDoubBasBase = (struct MathIEEEBase *)host->fh_OpenLibrary(
            (CONST_STRPTR)"mathieeedoubbas.library", 37);
        MathIeeeDoubTransBase = (struct MathIEEEBase *)host->fh_OpenLibrary(
            (CONST_STRPTR)"mathieeedoubtrans.library", 37);
        if (UtilityBase == NULL || MathIeeeDoubBasBase == NULL ||
            MathIeeeDoubTransBase == NULL) {
            RA288CloseLibsIfUnused(host);
            return NULL;
        }
    }
    in = (struct FFInstance *)host->fh_Alloc(sizeof(struct FFInstance),
        MEMF_CLEAR | MEMF_ANY);
    if (in == NULL) {
        RA288CloseLibsIfUnused(host);
        return NULL;
    }
    priv = (struct RA288CodecPriv *)host->fh_Alloc(
        sizeof(struct RA288CodecPriv), MEMF_CLEAR | MEMF_ANY);
    if (priv == NULL) {
        host->fh_Free(in, sizeof(struct FFInstance));
        RA288CloseLibsIfUnused(host);
        return NULL;
    }

    RA288AllocHost = host;
    priv->cp_Decoder = init_288();
    RA288AllocHost = NULL;
    if (priv->cp_Decoder == NULL) {
        host->fh_Free(priv, sizeof(struct RA288CodecPriv));
        host->fh_Free(in, sizeof(struct FFInstance));
        RA288CloseLibsIfUnused(host);
        return NULL;
    }

    in->fi_Plugin = &RA288CodecPlugin;
    in->fi_Host = host;
    in->fi_Private = priv;
    RA288UtilityRefCount++;
    return in;
}

static LONG FF_PLUGIN_ENTRY
RA288Push(struct FFInstance *inst, struct FFBuffer *buf)
{
    struct RA288CodecPriv *priv;
    struct FFHost *host;
    const UBYTE *src;
    UBYTE *work;
    UBYTE *deint;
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
    priv = (struct RA288CodecPriv *)inst->fi_Private;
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
    usable = (total / RA288_BLOCK_BYTES) * RA288_BLOCK_BYTES;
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

    deint = (UBYTE *)host->fh_Alloc(usable + 8UL, MEMF_CLEAR | MEMF_ANY);
    if (deint == NULL) {
        host->fh_Free(work, total);
        return -1;
    }
    deinterleave(work, deint, usable);

    blocks = usable / RA288_BLOCK_BYTES;
    outLen = blocks * RA288_BLOCK_SAMPLES * 2UL;
    out = (UBYTE *)host->fh_Alloc(outLen, MEMF_ANY);
    if (out == NULL) {
        host->fh_Free(deint, usable + 8UL);
        host->fh_Free(work, total);
        return -1;
    }

    for (i = 0; i < blocks; i++) {
        decode_288(priv->cp_Decoder, deint + (i * RA288_BLOCK_BYTES),
            (short *)(out + (i * RA288_BLOCK_SAMPLES * 2UL)));
    }
    for (i = 0; i < remain; i++) {
        priv->cp_Carry[i] = work[usable + i];
    }
    priv->cp_CarryLen = remain;

    host->fh_Free(deint, usable + 8UL);
    host->fh_Free(work, total);
    priv->cp_Out = out;
    priv->cp_OutLen = outLen;
    priv->cp_OutCap = outLen;
    return 0;
}

static LONG FF_PLUGIN_ENTRY
RA288Pull(struct FFInstance *inst, struct FFBuffer *buf)
{
    struct RA288CodecPriv *priv;
    ULONG i;

    if (inst == NULL || inst->fi_Private == NULL || buf == NULL) {
        return -1;
    }
    priv = (struct RA288CodecPriv *)inst->fi_Private;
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
    if (buf->fb_Audio.af_SampleRate == 0) {
        buf->fb_Audio.af_SampleRate = 8000;
    }
    if (buf->fb_Audio.af_Channels == 0) {
        buf->fb_Audio.af_Channels = 1;
    }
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
RA288Close(struct FFInstance *inst)
{
    struct FFHost *host;
    struct RA288CodecPriv *priv;

    if (inst == NULL) {
        return;
    }
    host = inst->fi_Host;
    priv = (struct RA288CodecPriv *)inst->fi_Private;
    if (priv != NULL) {
        if (priv->cp_Out != NULL) {
            host->fh_Free(priv->cp_Out, priv->cp_OutCap);
        }
        if (priv->cp_Decoder != NULL) {
            host->fh_Free(priv->cp_Decoder, sizeof(Real_internal));
        }
        host->fh_Free(priv, sizeof(struct RA288CodecPriv));
    }
    host->fh_Free(inst, sizeof(struct FFInstance));
    if (RA288UtilityRefCount > 0) {
        RA288UtilityRefCount--;
        RA288CloseLibsIfUnused(host);
    }
    (void)RA288_FOURCC;
}
