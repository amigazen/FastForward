/*
 * SPDX-License-Identifier: GPL-2.0
 * a52_codec.c - AC-3 decoder plugin (liba52, GPL)
 *
 * Vendored liba52 0.7.4 lives in a52dec/ (see a52dec/FASTFORWARD_CHANGES.md);
 * a52dec/config.h configures it for SAS/C. Not built by the default
 * plugins target (smake -f smakefile gpl_plugins).
 *
 * Push accumulates the compressed bytes (packets need not be frame
 * aligned), decodes every complete AC-3 frame (6 blocks of 256 samples)
 * downmixed to stereo, and appends S16BE stereo to a PCM backlog that
 * Pull drains. FFBF_DISCONT (a seek) drops both.
 *
 * liba52 0.7.4 decodes in float (MATH=STANDARD: scm.lib software float
 * on machines without an FPU). Samples are produced with level 1 and
 * bias 384, so the float bit pattern is the 16-bit sample plus a constant
 * (the a52dec trick): no float-to-int conversion per sample.
 *
 * liba52's malloc/free and the transcendentals used by a52_imdct_init
 * are redirected by a52dec/config.h to ff_a52_malloc / ff_a52_free
 * (below) and mathieeedoubtrans.library, so no C-startup code is linked.
 */

#include <exec/types.h>
#include <exec/memory.h>
#include <exec/execbase.h>
#include <proto/exec.h>
#ifdef __SASC
#include <proto/mathieeedoubbas.h>
#include <proto/mathieeedoubtrans.h>
#endif

#include <libraries/ffplugin.h>
#include <fastforward/ff_string.h>

#include "a52dec/config.h"
#include "a52dec/inttypes.h"
#include "a52dec/a52.h"

#define A52_HEADER_BYTES   7UL
#define A52_MAX_FRAME      3840UL
#define A52_SRC_SIZE       (4UL * A52_MAX_FRAME)
/* 6 blocks x 256 samples x 2 channels x 2 bytes. */
#define A52_FRAME_PCM      (6UL * 256UL * 2UL * 2UL)
#define A52_PCM_INIT       32768UL
#define A52_PCM_MAX        (256UL * 1024UL)

struct A52CodecPriv {
    struct FFAudioFormat cp_In;
    a52_state_t        *cp_State;
    UBYTE              *cp_Src;         /* compressed bytes not yet decoded */
    ULONG               cp_SrcSize;
    ULONG               cp_SrcUsed;
    UBYTE              *cp_Pcm;         /* S16BE stereo backlog */
    ULONG               cp_PcmSize;
    ULONG               cp_PcmUsed;
    ULONG               cp_Rate;        /* 0 until the first frame */
    ULONG               cp_BadRun;
};

/*
 * UTILLIB (SCOPTIONS) may route 32-bit multiplies/divides through
 * utility.library; the math library bases serve config.h's cos/sin/sqrt
 * (mathieeedoubtrans) and are opened alongside. All three are lazy-opened
 * on the first instance and refcounted together.
 */
struct Library *UtilityBase = NULL;
#ifdef __SASC
struct MathIEEEBase *MathIeeeDoubBasBase = NULL;
struct MathIEEEBase *MathIeeeDoubTransBase = NULL;
#endif
static UWORD A52LibRefCount = 0;

/*
 * Allocator for ff_a52_malloc / ff_a52_free (set before the first
 * a52_init). Only the entry points are kept: they live in the library's
 * code, whereas the host they came from is freed with its movie.
 */
static APTR (FF_ABI *A52AllocFn)(ULONG size, ULONG flags) = NULL;
static void (FF_ABI *A52FreeFn)(APTR ptr, ULONG size) = NULL;

static CONST_STRPTR A52CodecTypes[] = { "ac-3", "a52 ", NULL };
const UBYTE version[] = "$VER: a52.codec 0.2 (GPL FastForward)";

static LONG FF_PLUGIN_ENTRY A52Probe(struct FFHost *host, struct FFProbe *probe);
static struct FFInstance *FF_PLUGIN_ENTRY A52Open(struct FFHost *host);
static LONG FF_PLUGIN_ENTRY A52Push(struct FFInstance *inst, struct FFBuffer *buf);
static LONG FF_PLUGIN_ENTRY A52Pull(struct FFInstance *inst, struct FFBuffer *buf);
static void FF_PLUGIN_ENTRY A52Close(struct FFInstance *inst);

struct FFPlugin A52CodecPlugin = {
    FF_PLUGIN_HEADER("org.amigazen.a52.codec", FFK_CODEC,
                     FFC_AUDIO | FFC_REENTRANT, 0, 1),
    "AC-3 decoder (liba52, GPL)",
    A52CodecTypes,
    A52Probe, A52Open, NULL,
    A52Push, A52Pull, A52Close,
    NULL, NULL, NULL, NULL
};

/*
 * liba52 allocator. Each block carries an 8-byte header (total size in
 * the first longword) so free needs no size, and the payload keeps the
 * host allocator's 8-byte alignment.
 */
void *
ff_a52_malloc(size_t size)
{
    ULONG total;
    ULONG *p;

    if (size == 0 || A52AllocFn == NULL) {
        return NULL;
    }
    total = (ULONG)size + 8UL;
    p = (ULONG *)A52AllocFn(total, MEMF_ANY);
    if (p == NULL) {
        return NULL;
    }
    p[0] = total;
    return (void *)(p + 2);
}

void
ff_a52_free(void *ptr)
{
    ULONG *p;

    if (ptr == NULL || A52FreeFn == NULL) {
        return;
    }
    p = ((ULONG *)ptr) - 2;
    A52FreeFn((APTR)p, p[0]);
}

/* C-startup hook stubs: see a52_stubs.c. */

static LONG FF_PLUGIN_ENTRY A52Probe(struct FFHost *host, struct FFProbe *probe)
{
    (void)host;
    (void)probe;
    return 0;
}

static void
A52CloseLibsIfUnused(struct FFHost *host)
{
    if (A52LibRefCount != 0) {
        return;
    }
#ifdef __SASC
    if (MathIeeeDoubTransBase != NULL) {
        host->fh_CloseLibrary((APTR)MathIeeeDoubTransBase);
        MathIeeeDoubTransBase = NULL;
    }
    if (MathIeeeDoubBasBase != NULL) {
        host->fh_CloseLibrary((APTR)MathIeeeDoubBasBase);
        MathIeeeDoubBasBase = NULL;
    }
#endif
    if (UtilityBase != NULL) {
        host->fh_CloseLibrary((APTR)UtilityBase);
        UtilityBase = NULL;
    }
    A52AllocFn = NULL;
    A52FreeFn = NULL;
}

static LONG
A52OpenLibs(struct FFHost *host)
{
    if (A52LibRefCount != 0) {
        return 0;
    }
    UtilityBase = (struct Library *)host->fh_OpenLibrary(
        (CONST_STRPTR)"utility.library", 37);
#ifdef __SASC
    MathIeeeDoubBasBase = (struct MathIEEEBase *)host->fh_OpenLibrary(
        (CONST_STRPTR)"mathieeedoubbas.library", 37);
    MathIeeeDoubTransBase = (struct MathIEEEBase *)host->fh_OpenLibrary(
        (CONST_STRPTR)"mathieeedoubtrans.library", 37);
    if (MathIeeeDoubBasBase == NULL || MathIeeeDoubTransBase == NULL) {
        A52CloseLibsIfUnused(host);
        return -1;
    }
#endif
    if (UtilityBase == NULL) {
        A52CloseLibsIfUnused(host);
        return -1;
    }
    A52AllocFn = host->fh_Alloc;
    A52FreeFn = host->fh_Free;
    return 0;
}

static struct FFInstance *FF_PLUGIN_ENTRY
A52Open(struct FFHost *host)
{
    struct FFInstance *in;
    struct A52CodecPriv *priv;

    if (host == NULL) {
        return NULL;
    }
    /* Built with CPU=68020 (see smakefile). */
    if (((*(struct ExecBase **)4L)->AttnFlags & AFF_68020) == 0) {
        return NULL;
    }
    if (A52OpenLibs(host) != 0) {
        return NULL;
    }
    in = (struct FFInstance *)host->fh_Alloc(sizeof(struct FFInstance),
        MEMF_CLEAR | MEMF_ANY);
    if (in == NULL) {
        A52CloseLibsIfUnused(host);
        return NULL;
    }
    priv = (struct A52CodecPriv *)host->fh_Alloc(sizeof(struct A52CodecPriv),
        MEMF_CLEAR | MEMF_ANY);
    if (priv == NULL) {
        host->fh_Free(in, sizeof(struct FFInstance));
        A52CloseLibsIfUnused(host);
        return NULL;
    }
    priv->cp_Src = (UBYTE *)host->fh_Alloc(A52_SRC_SIZE, MEMF_ANY);
    if (priv->cp_Src == NULL) {
        host->fh_Free(priv, sizeof(struct A52CodecPriv));
        host->fh_Free(in, sizeof(struct FFInstance));
        A52CloseLibsIfUnused(host);
        return NULL;
    }
    priv->cp_SrcSize = A52_SRC_SIZE;
    priv->cp_State = a52_init(0);
    if (priv->cp_State == NULL) {
        host->fh_Free(priv->cp_Src, priv->cp_SrcSize);
        host->fh_Free(priv, sizeof(struct A52CodecPriv));
        host->fh_Free(in, sizeof(struct FFInstance));
        A52CloseLibsIfUnused(host);
        return NULL;
    }
    a52_dynrng(priv->cp_State, NULL, NULL);
    in->fi_Plugin = &A52CodecPlugin;
    in->fi_Host = host;
    in->fi_Private = priv;
    A52LibRefCount++;
    return in;
}

/* Make room for len more backlog bytes. */
static LONG
A52PcmReserve(struct FFHost *host, struct A52CodecPriv *priv, ULONG len)
{
    ULONG newSize;
    UBYTE *nb;

    if (priv->cp_PcmSize - priv->cp_PcmUsed >= len) {
        return 0;
    }
    newSize = (priv->cp_PcmSize != 0) ? priv->cp_PcmSize : A52_PCM_INIT;
    while (newSize - priv->cp_PcmUsed < len) {
        newSize *= 2;
        if (newSize > A52_PCM_MAX) {
            return -1;
        }
    }
    nb = (UBYTE *)host->fh_Alloc(newSize, MEMF_ANY);
    if (nb == NULL) {
        return -1;
    }
    if (priv->cp_Pcm != NULL) {
        FFCopyBytes(priv->cp_Pcm, nb, priv->cp_PcmUsed);
        host->fh_Free(priv->cp_Pcm, priv->cp_PcmSize);
    }
    priv->cp_Pcm = nb;
    priv->cp_PcmSize = newSize;
    return 0;
}

/*
 * One output sample from a level-1, bias-384 float: its IEEE single bit
 * pattern is 0x43c00000 + the 16-bit sample while in range.
 */
static WORD
A52Sample(sample_t f)
{
    union {
        sample_t f;
        LONG     i;
    } u;

    u.f = f;
    if (u.i > 0x43c07fffL) {
        return 32767;
    }
    if (u.i < 0x43bf8000L) {
        return -32768;
    }
    return (WORD)(u.i - 0x43c00000L);
}

/* Decode one complete frame at buf; append its PCM to the backlog. */
static LONG
A52DecodeFrame(struct FFHost *host, struct A52CodecPriv *priv, UBYTE *buf)
{
    sample_t *s;
    sample_t level;
    UBYTE *out;
    int flags;
    int mode;
    int blk;
    int i;
    WORD l;
    WORD r;

    flags = A52_STEREO | A52_ADJUST_LEVEL;
    level = 1;
    if (a52_frame(priv->cp_State, (uint8_t *)buf, &flags, &level, (sample_t)384) != 0) {
        return -1;
    }
    if (A52PcmReserve(host, priv, A52_FRAME_PCM) != 0) {
        return 0;                       /* backlog full: frame dropped */
    }
    mode = flags & A52_CHANNEL_MASK;
    s = a52_samples(priv->cp_State);
    out = priv->cp_Pcm + priv->cp_PcmUsed;
    for (blk = 0; blk < 6; blk++) {
        if (a52_block(priv->cp_State) != 0) {
            return -1;
        }
        for (i = 0; i < 256; i++) {
            l = A52Sample(s[i]);
            if (mode == A52_MONO || mode == A52_CHANNEL1 ||
                mode == A52_CHANNEL2) {
                r = l;
            } else {
                r = A52Sample(s[256 + i]);
            }
            out[0] = (UBYTE)((UWORD)l >> 8);
            out[1] = (UBYTE)l;
            out[2] = (UBYTE)((UWORD)r >> 8);
            out[3] = (UBYTE)r;
            out += 4;
        }
        priv->cp_PcmUsed += 256UL * 4UL;
    }
    return 0;
}

/* Decode every complete frame in the source buffer; keep the remainder. */
static LONG
A52DecodeSource(struct FFHost *host, struct A52CodecPriv *priv)
{
    ULONG pos;
    ULONG len;
    ULONG i;
    int flags;
    int rate;
    int bitrate;

    pos = 0;
    while (priv->cp_SrcUsed - pos >= A52_HEADER_BYTES) {
        len = (ULONG)a52_syncinfo((uint8_t *)priv->cp_Src + pos, &flags,
            &rate, &bitrate);
        if (len == 0) {
            pos++;                      /* resync: scan for the next 0B77 */
            continue;
        }
        if (priv->cp_SrcUsed - pos < len) {
            break;                      /* wait for the rest of the frame */
        }
        if (A52DecodeFrame(host, priv, priv->cp_Src + pos) != 0) {
            /* A damaged frame is skipped; only a long run is fatal. */
            priv->cp_BadRun++;
        } else {
            priv->cp_BadRun = 0;
            priv->cp_Rate = (ULONG)rate;
            priv->cp_In.af_SampleRate = (ULONG)rate;
            priv->cp_In.af_Channels = 2;
        }
        pos += len;
    }
    if (pos > 0) {
        for (i = pos; i < priv->cp_SrcUsed; i++) {
            priv->cp_Src[i - pos] = priv->cp_Src[i];
        }
        priv->cp_SrcUsed -= pos;
    }
    return (priv->cp_BadRun > 64) ? -1 : 0;
}

static LONG FF_PLUGIN_ENTRY
A52Push(struct FFInstance *inst, struct FFBuffer *buf)
{
    struct A52CodecPriv *priv;
    const UBYTE *data;
    ULONG left;
    ULONG n;

    if (inst == NULL || inst->fi_Private == NULL || buf == NULL) {
        return -1;
    }
    priv = (struct A52CodecPriv *)inst->fi_Private;
    if ((buf->fb_Flags & FFBF_DISCONT) != 0) {
        /* Seek: buffered bytes and PCM belong to the old position. */
        priv->cp_SrcUsed = 0;
        priv->cp_PcmUsed = 0;
    }
    if (buf->fb_Data == NULL || buf->fb_Size == 0) {
        return 0;
    }
    data = (const UBYTE *)buf->fb_Data;
    left = buf->fb_Size;
    while (left > 0) {
        n = priv->cp_SrcSize - priv->cp_SrcUsed;
        if (n > left) {
            n = left;
        }
        FFCopyBytes(data, priv->cp_Src + priv->cp_SrcUsed, n);
        priv->cp_SrcUsed += n;
        data += n;
        left -= n;
        if (A52DecodeSource(inst->fi_Host, priv) != 0) {
            return -1;
        }
        if (priv->cp_SrcUsed == priv->cp_SrcSize) {
            /* Cannot happen with valid frames (max 3840 bytes); drop
             * the junk rather than stall. */
            priv->cp_SrcUsed = 0;
        }
    }
    return 0;
}

static LONG FF_PLUGIN_ENTRY
A52Pull(struct FFInstance *inst, struct FFBuffer *buf)
{
    struct A52CodecPriv *priv;
    ULONG cap;
    ULONG n;
    ULONG i;

    if (inst == NULL || inst->fi_Private == NULL || buf == NULL) {
        return -1;
    }
    priv = (struct A52CodecPriv *)inst->fi_Private;
    cap = (buf->fb_Data != NULL) ? (buf->fb_Size & ~3UL) : 0;
    n = priv->cp_PcmUsed;
    if (n > cap) {
        n = cap;
    }
    if (n > 0) {
        FFCopyBytes(priv->cp_Pcm, buf->fb_Data, n);
        for (i = n; i < priv->cp_PcmUsed; i++) {
            priv->cp_Pcm[i - n] = priv->cp_Pcm[i];
        }
        priv->cp_PcmUsed -= n;
    }
    buf->fb_Size = n;
    buf->fb_Type = FFBT_PCM;
    buf->fb_Flags = 0;
    buf->fb_Audio.af_SampleRate = (priv->cp_Rate != 0) ? priv->cp_Rate : 48000UL;
    buf->fb_Audio.af_Channels = 2;
    buf->fb_Audio.af_Format = FFAF_S16BE;
    buf->fb_Audio.af_Bits = 16;
    return 0;
}

static void FF_PLUGIN_ENTRY
A52Close(struct FFInstance *inst)
{
    struct FFHost *host;
    struct A52CodecPriv *priv;

    if (inst == NULL) {
        return;
    }
    host = inst->fi_Host;
    priv = (struct A52CodecPriv *)inst->fi_Private;
    if (priv != NULL) {
        if (priv->cp_State != NULL) {
            a52_free(priv->cp_State);
        }
        if (priv->cp_Src != NULL) {
            host->fh_Free(priv->cp_Src, priv->cp_SrcSize);
        }
        if (priv->cp_Pcm != NULL) {
            host->fh_Free(priv->cp_Pcm, priv->cp_PcmSize);
        }
        host->fh_Free(priv, sizeof(struct A52CodecPriv));
    }
    host->fh_Free(inst, sizeof(struct FFInstance));
    if (A52LibRefCount > 0) {
        A52LibRefCount--;
        A52CloseLibsIfUnused(host);
    }
}
