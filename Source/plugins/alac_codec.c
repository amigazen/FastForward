/*
 * SPDX-License-Identifier: BSD-2-Clause
 * SPDX-FileCopyrightText: Copyright 2026 amigazen project
 *
 * alac_codec.c - Apple Lossless (ALAC) decoder plugin
 *
 * Decoder core alac_dec.c is David Hammerton's MIT-licensed ALAC
 * decoder (0.1.x, as in examples2/alac.i386-aros), with the small
 * FastForward changes listed at its head. It handles 16-bit mono and
 * stereo, which is what nearly all ALAC files are; other depths and
 * channel counts are refused at setup.
 *
 * Input: one ALAC packet per FFBT_PACKET, with the magic cookie in
 * fb_CodecSetup.cs_ExtraData: mov.demux passes the 'alac' atom body
 * (version + ALACSpecificConfig), mkv.demux the A_ALAC CodecPrivate
 * (ALACSpecificConfig); a full 'alac' atom is accepted too.
 *
 * Output: S16BE PCM (the core emits little-endian; swapped here).
 */

#include <exec/types.h>
#include <exec/memory.h>
#include <proto/exec.h>

#include <libraries/ffplugin.h>
#include <fastforward/ff_string.h>
#include "alac_dec.h"

/*
 * 32-bit multiplies in the core are lowered to utility.library under
 * the project UTILLIB SCOPTIONS: lazy-open, refcounted across instances.
 */
struct Library *UtilityBase = NULL;
static UWORD AlacUtilityRefCount = 0;

#define ALAC_COOKIE_LEN  24     /* ALACSpecificConfig                  */
#define ALAC_SLACK       8      /* core reads up to 3 bytes past data  */
#define ALAC_OUT_MAX     (1024UL * 1024UL)

struct AlacCodecPriv {
    alac_file  *cp_Alac;
    UBYTE       cp_Failed;
    UBYTE       cp_Pad;
    UWORD       cp_Channels;
    ULONG       cp_Rate;
    ULONG       cp_FrameLen;     /* max samples per frame              */
    ULONG       cp_BadRun;
    UBYTE      *cp_Src;          /* packet copy + zero slack           */
    ULONG       cp_SrcCap;
    UBYTE      *cp_Frame;        /* one decoded frame (LE)             */
    ULONG       cp_FrameCap;
    UBYTE      *cp_Out;          /* pending S16BE output               */
    ULONG       cp_OutCap;
    ULONG       cp_OutOff;
    ULONG       cp_OutLen;
};

static CONST_STRPTR AlacCodecTypes[] = { "alac", NULL };
const UBYTE version[] = "$VER: alac.codec 0.2 (FastForward)";

static LONG FF_PLUGIN_ENTRY AlacProbe(struct FFHost *host, struct FFProbe *probe);
static struct FFInstance *FF_PLUGIN_ENTRY AlacOpen(struct FFHost *host);
static LONG FF_PLUGIN_ENTRY AlacPush(struct FFInstance *inst, struct FFBuffer *buf);
static LONG FF_PLUGIN_ENTRY AlacPull(struct FFInstance *inst, struct FFBuffer *buf);
static void FF_PLUGIN_ENTRY AlacClose(struct FFInstance *inst);

struct FFPlugin AlacCodecPlugin = {
    FF_PLUGIN_HEADER("org.amigazen.alac.codec", FFK_CODEC,
                     FFC_AUDIO | FFC_REENTRANT, 0, 2),
    "Apple Lossless (ALAC) decoder",
    AlacCodecTypes,
    AlacProbe, AlacOpen, NULL,
    AlacPush, AlacPull, AlacClose,
    NULL, NULL, NULL, NULL
};

#ifdef __SASC
/*
 * alac_dec.c uses memset/memcpy from sc.lib, whose units reference the
 * C-startup hooks. A LoadSeg plugin has no startup and never reaches
 * them, so provide empty stubs (as h264video_codec.c does).
 */
int _XCEXIT(void)
{
    return 0;
}
void __regargs __chkabort(void) { }
void __regargs _CXBRK(void)     { }
#endif

static ULONG
AlacBE32(const UBYTE *p)
{
    return ((ULONG)p[0] << 24) | ((ULONG)p[1] << 16) |
        ((ULONG)p[2] << 8) | (ULONG)p[3];
}

/* Find the 24-byte ALACSpecificConfig in the codec setup data. */
static const UBYTE *
AlacFindCookie(const UBYTE *p, ULONG len)
{
    if (p == NULL) {
        return NULL;
    }
    if (len >= 12 + ALAC_COOKIE_LEN && AlacBE32(p + 4) == 0x616C6163UL) {
        return p + 12;                  /* size 'alac' version config */
    }
    if (len >= 4 + ALAC_COOKIE_LEN && AlacBE32(p) == 0) {
        return p + 4;                   /* version config             */
    }
    if (len >= ALAC_COOKIE_LEN) {
        return p;                       /* config                     */
    }
    return NULL;
}

static LONG FF_PLUGIN_ENTRY
AlacProbe(struct FFHost *host, struct FFProbe *probe)
{
    (void)host;
    (void)probe;
    return 0;
}

static void
AlacUtilityClose(struct FFHost *host)
{
    if (AlacUtilityRefCount == 0 && UtilityBase != NULL) {
        host->fh_CloseLibrary((APTR)UtilityBase);
        UtilityBase = NULL;
    }
}

static struct FFInstance *FF_PLUGIN_ENTRY
AlacOpen(struct FFHost *host)
{
    struct FFInstance *in;
    struct AlacCodecPriv *priv;

    if (host == NULL) {
        return NULL;
    }
    if (AlacUtilityRefCount == 0) {
        UtilityBase = (struct Library *)host->fh_OpenLibrary(
            (CONST_STRPTR)"utility.library", 37);
        if (UtilityBase == NULL) {
            return NULL;
        }
    }
    in = (struct FFInstance *)host->fh_Alloc(sizeof(struct FFInstance),
        MEMF_CLEAR | MEMF_ANY);
    if (in == NULL) {
        AlacUtilityClose(host);
        return NULL;
    }
    priv = (struct AlacCodecPriv *)host->fh_Alloc(
        sizeof(struct AlacCodecPriv), MEMF_CLEAR | MEMF_ANY);
    if (priv == NULL) {
        host->fh_Free(in, sizeof(struct FFInstance));
        AlacUtilityClose(host);
        return NULL;
    }
    in->fi_Plugin = &AlacCodecPlugin;
    in->fi_Host = host;
    in->fi_Private = priv;
    AlacUtilityRefCount++;
    return in;
}

/* Set the decoder up from the magic cookie; -1 if unusable. */
static LONG
AlacSetup(struct FFHost *host, struct AlacCodecPriv *priv,
    const struct FFBuffer *buf)
{
    const UBYTE *ck;
    ULONG info[12];             /* 24 bytes the core skips + config */
    ULONG frameLen;
    ULONG i;
    UWORD bits;
    UWORD chans;

    ck = AlacFindCookie((const UBYTE *)buf->fb_CodecSetup.cs_ExtraData,
        buf->fb_CodecSetup.cs_ExtraDataLen);
    if (ck == NULL) {
        return -1;
    }
    frameLen = AlacBE32(ck);
    bits = ck[5];
    chans = ck[9];
    if (frameLen == 0 || frameLen > 65536UL || bits != 16 ||
        chans < 1 || chans > 2) {
        return -1;
    }
    priv->cp_Alac = create_alac(16, (int)chans);
    if (priv->cp_Alac == NULL) {
        return -1;
    }
    /*
     * alac_set_info() expects Hammerton's demuxer layout: 24 bytes of
     * atom headers it skips, then the ALACSpecificConfig.
     */
    for (i = 0; i < 6; i++) {
        info[i] = 0;
    }
    FFCopyBytes((APTR)ck, (APTR)((UBYTE *)info + 24), ALAC_COOKIE_LEN);
    alac_set_info(priv->cp_Alac, (char *)info);

    priv->cp_FrameLen = frameLen;
    priv->cp_Channels = chans;
    priv->cp_Rate = AlacBE32(ck + 20);
    if (priv->cp_Rate == 0) {
        priv->cp_Rate = buf->fb_Audio.af_SampleRate;
    }
    priv->cp_FrameCap = frameLen * (ULONG)chans * 2UL;
    priv->cp_Frame = (UBYTE *)host->fh_Alloc(priv->cp_FrameCap, MEMF_ANY);
    if (priv->cp_Frame == NULL) {
        return -1;
    }
    return 0;
}

/* Make room for len more output bytes (compacting the backlog first). */
static LONG
AlacOutReserve(struct FFHost *host, struct AlacCodecPriv *priv, ULONG len)
{
    ULONG used;
    ULONG newCap;
    ULONG i;
    UBYTE *nb;

    used = priv->cp_OutLen - priv->cp_OutOff;
    if (priv->cp_OutOff != 0) {
        for (i = 0; i < used; i++) {
            priv->cp_Out[i] = priv->cp_Out[priv->cp_OutOff + i];
        }
        priv->cp_OutOff = 0;
        priv->cp_OutLen = used;
    }
    if (priv->cp_OutCap - used >= len) {
        return 0;
    }
    newCap = (priv->cp_OutCap != 0) ? priv->cp_OutCap : 32768UL;
    while (newCap - used < len) {
        newCap *= 2;
    }
    if (newCap > ALAC_OUT_MAX) {
        return -1;
    }
    nb = (UBYTE *)host->fh_Alloc(newCap, MEMF_ANY);
    if (nb == NULL) {
        return -1;
    }
    if (priv->cp_Out != NULL) {
        if (used != 0) {
            FFCopyBytes(priv->cp_Out, nb, used);
        }
        host->fh_Free(priv->cp_Out, priv->cp_OutCap);
    }
    priv->cp_Out = nb;
    priv->cp_OutCap = newCap;
    return 0;
}

static LONG FF_PLUGIN_ENTRY
AlacPush(struct FFInstance *inst, struct FFBuffer *buf)
{
    struct FFHost *host;
    struct AlacCodecPriv *priv;
    UBYTE *src;
    UBYTE *dst;
    ULONG need;
    ULONG i;
    int outsize;

    if (inst == NULL || inst->fi_Private == NULL || buf == NULL) {
        return -1;
    }
    host = inst->fi_Host;
    priv = (struct AlacCodecPriv *)inst->fi_Private;
    if (buf->fb_Data == NULL || buf->fb_Size == 0 || priv->cp_Failed) {
        return 0;
    }
    if (buf->fb_Flags & FFBF_DISCONT) {
        priv->cp_OutOff = 0;            /* drop pre-seek output */
        priv->cp_OutLen = 0;
    }
    if (priv->cp_Alac == NULL) {
        if (AlacSetup(host, priv, buf) != 0) {
            priv->cp_Failed = 1;
            return -1;
        }
    }
    if (buf->fb_Flags & FFBF_HEADER) {
        return 0;
    }

    /* private copy with zeroed slack: the bit reader reads ahead */
    need = buf->fb_Size + ALAC_SLACK;
    if (need > priv->cp_SrcCap) {
        if (priv->cp_Src != NULL) {
            host->fh_Free(priv->cp_Src, priv->cp_SrcCap);
        }
        priv->cp_SrcCap = need + 1024UL;
        priv->cp_Src = (UBYTE *)host->fh_Alloc(priv->cp_SrcCap,
            MEMF_ANY | MEMF_CLEAR);
        if (priv->cp_Src == NULL) {
            priv->cp_SrcCap = 0;
            return -1;
        }
    }
    FFCopyBytes(buf->fb_Data, priv->cp_Src, buf->fb_Size);
    for (i = 0; i < ALAC_SLACK; i++) {
        priv->cp_Src[buf->fb_Size + i] = 0;
    }

    outsize = 0;
    decode_frame(priv->cp_Alac, priv->cp_Src, priv->cp_Frame, &outsize);
    if (outsize <= 0 || (ULONG)outsize > priv->cp_FrameCap) {
        priv->cp_BadRun++;
        return (priv->cp_BadRun > 64) ? -1 : 0;
    }
    priv->cp_BadRun = 0;
    if (AlacOutReserve(host, priv, (ULONG)outsize) != 0) {
        return 0;                       /* backlog full: drop the frame */
    }
    src = priv->cp_Frame;
    dst = priv->cp_Out + priv->cp_OutLen;
    for (i = 0; i + 1 < (ULONG)outsize; i += 2) {
        dst[i] = src[i + 1];            /* LE -> BE */
        dst[i + 1] = src[i];
    }
    priv->cp_OutLen += (ULONG)outsize & ~1UL;
    return 0;
}

static LONG FF_PLUGIN_ENTRY
AlacPull(struct FFInstance *inst, struct FFBuffer *buf)
{
    struct AlacCodecPriv *priv;
    ULONG frame;
    ULONG cap;
    ULONG n;

    if (inst == NULL || inst->fi_Private == NULL || buf == NULL) {
        return -1;
    }
    priv = (struct AlacCodecPriv *)inst->fi_Private;
    frame = (ULONG)((priv->cp_Channels != 0) ? priv->cp_Channels : 2) * 2UL;
    cap = (buf->fb_Data != NULL) ? buf->fb_Size : 0;
    cap -= cap % frame;
    n = priv->cp_OutLen - priv->cp_OutOff;
    if (n > cap) {
        n = cap;
    }
    if (n > 0) {
        FFCopyBytes(priv->cp_Out + priv->cp_OutOff, buf->fb_Data, n);
        priv->cp_OutOff += n;
        if (priv->cp_OutOff == priv->cp_OutLen) {
            priv->cp_OutOff = 0;
            priv->cp_OutLen = 0;
        }
    }
    buf->fb_Size = n;
    buf->fb_Type = FFBT_PCM;
    buf->fb_Flags = 0;
    buf->fb_Audio.af_SampleRate = priv->cp_Rate;
    buf->fb_Audio.af_Channels = (priv->cp_Channels != 0) ?
        priv->cp_Channels : 2;
    buf->fb_Audio.af_Format = FFAF_S16BE;
    buf->fb_Audio.af_Bits = 16;
    buf->fb_Audio.af_BlockAlign = 0;
    return 0;
}

static void FF_PLUGIN_ENTRY
AlacClose(struct FFInstance *inst)
{
    struct FFHost *host;
    struct AlacCodecPriv *priv;

    if (inst == NULL) {
        return;
    }
    host = inst->fi_Host;
    priv = (struct AlacCodecPriv *)inst->fi_Private;
    if (priv != NULL) {
        if (priv->cp_Alac != NULL) {
            destroy_alac(priv->cp_Alac);
        }
        if (priv->cp_Src != NULL) {
            host->fh_Free(priv->cp_Src, priv->cp_SrcCap);
        }
        if (priv->cp_Frame != NULL) {
            host->fh_Free(priv->cp_Frame, priv->cp_FrameCap);
        }
        if (priv->cp_Out != NULL) {
            host->fh_Free(priv->cp_Out, priv->cp_OutCap);
        }
        host->fh_Free(priv, sizeof(struct AlacCodecPriv));
    }
    host->fh_Free(inst, sizeof(struct FFInstance));
    if (AlacUtilityRefCount > 0) {
        AlacUtilityRefCount--;
    }
    AlacUtilityClose(host);
}
