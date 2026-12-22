/*
 * SPDX-License-Identifier: BSD-2-Clause
 * SPDX-FileCopyrightText: Copyright 2026 amigazen project
 *
 * flac_codec.c - FLAC audio decoder plugin
 *
 * Input: one complete FLAC frame per FFBT_PACKET (flac.demux, mkv.demux
 * A_FLAC, mov.demux 'fLaC'). STREAMINFO, needed only when a frame header
 * defers its sample rate or size to it, comes from fb_CodecSetup
 * cs_ExtraData (Matroska CodecPrivate / MP4 'dfLa') or, failing that,
 * from the packet's fb_Audio (flac.demux fills it from STREAMINFO).
 *
 * Output: S16BE PCM, mono or stereo (the first two channels of a
 * multichannel stream: FLAC orders them front left, front right).
 * 20/24/32-bit sources are truncated to 16 bits.
 *
 * The decode core is flac_dec.c (FastForward native, 32-bit integer
 * only); libFLAC is not used because SAS/C has no 64-bit integers.
 */

#include <exec/types.h>
#include <exec/memory.h>
#include <proto/exec.h>

#include <libraries/ffplugin.h>
#include <fastforward/ff_string.h>

#include "flac_dec.h"

/*
 * 32-bit multiplies (LPC) are lowered to utility.library under the
 * project UTILLIB SCOPTIONS: lazy-open, refcounted across instances.
 */
struct Library *UtilityBase = NULL;
static UWORD FlacUtilityRefCount = 0;

#define FLAC_OUT_MAX   (1024UL * 1024UL)   /* backlog cap (bytes)       */

struct FlacCodecPriv {
    struct FlacDecState cp_Dec;
    UBYTE  cp_HaveInfo;         /* STREAMINFO defaults taken           */
    UBYTE  cp_Pad[3];
    ULONG  cp_BadRun;
    ULONG  cp_Rate;
    UWORD  cp_OutCh;            /* 1 or 2                              */
    UWORD  cp_Pad2;
    UBYTE *cp_Out;              /* pending S16BE output                */
    ULONG  cp_OutCap;
    ULONG  cp_OutOff;
    ULONG  cp_OutLen;
};

static CONST_STRPTR FlacCodecTypes[] = { "flac", "fLaC", NULL };
const UBYTE version[] = "$VER: flac.codec 0.2 (FastForward)";

static LONG FF_PLUGIN_ENTRY FlacCodecProbe(struct FFHost *host, struct FFProbe *probe);
static struct FFInstance *FF_PLUGIN_ENTRY FlacCodecOpen(struct FFHost *host);
static LONG FF_PLUGIN_ENTRY FlacCodecPush(struct FFInstance *inst, struct FFBuffer *buf);
static LONG FF_PLUGIN_ENTRY FlacCodecPull(struct FFInstance *inst, struct FFBuffer *buf);
static void FF_PLUGIN_ENTRY FlacCodecClose(struct FFInstance *inst);

struct FFPlugin FlacCodecPlugin = {
    FF_PLUGIN_HEADER("org.amigazen.flac.codec", FFK_CODEC,
                     FFC_AUDIO | FFC_REENTRANT, 0, 2),
    "FLAC audio decoder",
    FlacCodecTypes,
    FlacCodecProbe, FlacCodecOpen, NULL,
    FlacCodecPush, FlacCodecPull, FlacCodecClose,
    NULL, NULL, NULL, NULL
};

static LONG FF_PLUGIN_ENTRY
FlacCodecProbe(struct FFHost *host, struct FFProbe *probe)
{
    (void)host;
    (void)probe;
    return 0;
}

static void
FlacUtilityClose(struct FFHost *host)
{
    if (FlacUtilityRefCount == 0 && UtilityBase != NULL) {
        host->fh_CloseLibrary((APTR)UtilityBase);
        UtilityBase = NULL;
    }
}

static struct FFInstance *FF_PLUGIN_ENTRY
FlacCodecOpen(struct FFHost *host)
{
    struct FFInstance *in;
    struct FlacCodecPriv *priv;

    if (host == NULL) {
        return NULL;
    }
    if (FlacUtilityRefCount == 0) {
        UtilityBase = (struct Library *)host->fh_OpenLibrary(
            (CONST_STRPTR)"utility.library", 37);
        if (UtilityBase == NULL) {
            return NULL;
        }
    }
    in = (struct FFInstance *)host->fh_Alloc(sizeof(struct FFInstance),
        MEMF_CLEAR | MEMF_ANY);
    if (in == NULL) {
        FlacUtilityClose(host);
        return NULL;
    }
    priv = (struct FlacCodecPriv *)host->fh_Alloc(
        sizeof(struct FlacCodecPriv), MEMF_CLEAR | MEMF_ANY);
    if (priv == NULL) {
        host->fh_Free(in, sizeof(struct FFInstance));
        FlacUtilityClose(host);
        return NULL;
    }
    in->fi_Plugin = &FlacCodecPlugin;
    in->fi_Host = host;
    in->fi_Private = priv;
    FlacUtilityRefCount++;
    return in;
}

static void
FlacFreePlanes(struct FFHost *host, struct FlacCodecPriv *priv)
{
    int ch;

    for (ch = 0; ch < FLACDEC_MAXCH; ch++) {
        if (priv->cp_Dec.fd_Ch[ch] != NULL) {
            host->fh_Free(priv->cp_Dec.fd_Ch[ch],
                priv->cp_Dec.fd_Cap * sizeof(FLACDEC_S32));
            priv->cp_Dec.fd_Ch[ch] = NULL;
        }
    }
}

/* Grow the sample planes after FLACDEC_NEEDBUF. */
static LONG
FlacGrowPlanes(struct FFHost *host, struct FlacCodecPriv *priv)
{
    struct FlacDecState *st;
    unsigned int ch;

    st = &priv->cp_Dec;
    if (st->fd_Need > 65536UL || st->fd_NeedCh > FLACDEC_MAXCH) {
        return -1;
    }
    if (st->fd_Need > st->fd_Cap) {
        FlacFreePlanes(host, priv);
        st->fd_Cap = st->fd_Need;
    }
    for (ch = 0; ch < st->fd_NeedCh; ch++) {
        if (st->fd_Ch[ch] == NULL) {
            st->fd_Ch[ch] = (FLACDEC_S32 *)host->fh_Alloc(
                st->fd_Cap * sizeof(FLACDEC_S32), MEMF_ANY);
            if (st->fd_Ch[ch] == NULL) {
                return -1;
            }
        }
    }
    return 0;
}

/* Make room for len more output bytes (compacting the backlog first). */
static LONG
FlacOutReserve(struct FFHost *host, struct FlacCodecPriv *priv, ULONG len)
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
    if (newCap > FLAC_OUT_MAX) {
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
FlacCodecPush(struct FFInstance *inst, struct FFBuffer *buf)
{
    struct FlacCodecPriv *priv;
    struct FlacDecState *st;
    const unsigned char *si;
    const FLACDEC_S32 *l;
    const FLACDEC_S32 *r;
    UBYTE *dst;
    ULONG n;
    ULONG i;
    LONG v;
    int shift;
    int rc;

    if (inst == NULL || inst->fi_Private == NULL || buf == NULL) {
        return -1;
    }
    priv = (struct FlacCodecPriv *)inst->fi_Private;
    st = &priv->cp_Dec;
    if (buf->fb_Data == NULL || buf->fb_Size == 0) {
        return 0;
    }
    if (buf->fb_Flags & FFBF_DISCONT) {
        priv->cp_OutOff = 0;            /* drop pre-seek output */
        priv->cp_OutLen = 0;
    }
    if (priv->cp_HaveInfo == 0) {
        si = FlacDecFindStreamInfo(
            (const unsigned char *)buf->fb_CodecSetup.cs_ExtraData,
            buf->fb_CodecSetup.cs_ExtraDataLen);
        if (si != NULL) {
            FlacDecStreamInfo(st, si);
        }
        if (st->fd_DefRate == 0) {
            st->fd_DefRate = buf->fb_Audio.af_SampleRate;
        }
        if (st->fd_DefBits == 0) {
            st->fd_DefBits = buf->fb_Audio.af_Bits;
        }
        priv->cp_HaveInfo = 1;
    }
    if (buf->fb_Flags & FFBF_HEADER) {
        return 0;
    }

    rc = FlacDecodeFrame(st, (const unsigned char *)buf->fb_Data,
        buf->fb_Size);
    if (rc == FLACDEC_NEEDBUF) {
        if (FlacGrowPlanes(inst->fi_Host, priv) != 0) {
            return -1;
        }
        rc = FlacDecodeFrame(st, (const unsigned char *)buf->fb_Data,
            buf->fb_Size);
    }
    if (rc != FLACDEC_OK) {
        /* a damaged frame is skipped; only a long run is fatal */
        priv->cp_BadRun++;
        return (priv->cp_BadRun > 64) ? -1 : 0;
    }
    priv->cp_BadRun = 0;
    if (st->fd_Rate != 0) {
        priv->cp_Rate = st->fd_Rate;
    }
    priv->cp_OutCh = (UWORD)((st->fd_Channels >= 2) ? 2 : 1);

    n = st->fd_Samples;
    if (FlacOutReserve(inst->fi_Host, priv,
            n * (ULONG)priv->cp_OutCh * 2UL) != 0) {
        return 0;                       /* backlog full: drop the frame */
    }
    dst = priv->cp_Out + priv->cp_OutLen;
    shift = (int)st->fd_Bits - 16;
    l = st->fd_Ch[0];
    r = (priv->cp_OutCh == 2) ? st->fd_Ch[1] : NULL;
    for (i = 0; i < n; i++) {
        v = l[i];
        v = (shift >= 0) ? (v >> shift) : (v << -shift);
        dst[0] = (UBYTE)((v >> 8) & 0xFF);
        dst[1] = (UBYTE)(v & 0xFF);
        dst += 2;
        if (r != NULL) {
            v = r[i];
            v = (shift >= 0) ? (v >> shift) : (v << -shift);
            dst[0] = (UBYTE)((v >> 8) & 0xFF);
            dst[1] = (UBYTE)(v & 0xFF);
            dst += 2;
        }
    }
    priv->cp_OutLen = (ULONG)(dst - priv->cp_Out);
    return 0;
}

static LONG FF_PLUGIN_ENTRY
FlacCodecPull(struct FFInstance *inst, struct FFBuffer *buf)
{
    struct FlacCodecPriv *priv;
    ULONG frame;
    ULONG cap;
    ULONG n;

    if (inst == NULL || inst->fi_Private == NULL || buf == NULL) {
        return -1;
    }
    priv = (struct FlacCodecPriv *)inst->fi_Private;
    frame = (ULONG)((priv->cp_OutCh != 0) ? priv->cp_OutCh : 2) * 2UL;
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
    buf->fb_Audio.af_Channels = (priv->cp_OutCh != 0) ? priv->cp_OutCh : 2;
    buf->fb_Audio.af_Format = FFAF_S16BE;
    buf->fb_Audio.af_Bits = 16;
    buf->fb_Audio.af_BlockAlign = 0;
    return 0;
}

static void FF_PLUGIN_ENTRY
FlacCodecClose(struct FFInstance *inst)
{
    struct FFHost *host;
    struct FlacCodecPriv *priv;

    if (inst == NULL) {
        return;
    }
    host = inst->fi_Host;
    priv = (struct FlacCodecPriv *)inst->fi_Private;
    if (priv != NULL) {
        FlacFreePlanes(host, priv);
        if (priv->cp_Out != NULL) {
            host->fh_Free(priv->cp_Out, priv->cp_OutCap);
        }
        host->fh_Free(priv, sizeof(struct FlacCodecPriv));
    }
    host->fh_Free(inst, sizeof(struct FFInstance));
    if (FlacUtilityRefCount > 0) {
        FlacUtilityRefCount--;
    }
    FlacUtilityClose(host);
}
