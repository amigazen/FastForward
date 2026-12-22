/*
 * SPDX-License-Identifier: BSD-2-Clause
 * SPDX-FileCopyrightText: Copyright 2026 amigazen project
 *
 * mace_codec.c - QuickTime MACE 3:1 / 6:1 audio decoder plugin.
 *
 * Decoder core cyberavi/mace_dec.c is adapted from Thore Boeckelmann's
 * CyberAVI / CyberQT player (1999 free-software release). mov.demux
 * passes the stsd data_format FourCC ('MAC3' or 'MAC6') through
 * FFBuffer.fb_CodecSetup.cs_CodecFourCC unchanged, so this plugin
 * advertises handled types "MAC3" and "MAC6". MACE is stateful: per-
 * channel predictor state persists across packets within a track and
 * is reset only when the codec instance is opened. Output is interleaved
 * S16BE PCM.
 */

#include <exec/types.h>
#include <exec/memory.h>
#include <proto/exec.h>

#include <libraries/ffplugin.h>
#include <libraries/fastforward.h>

#include "mace_dec.h"

#define MACE_FOURCC_MAC3  0x4D414333UL   /* 'MAC3' */
#define MACE_FOURCC_MAC6  0x4D414336UL   /* 'MAC6' */
#define MACE_MAX_CHANNELS 2

/*
 * UTILLIB routes 32-bit multiplies in the decoder core to utility.library;
 * this plugin lazy-opens utility.library and refcountes it across instances.
 */
struct Library *UtilityBase = NULL;
static UWORD MaceUtilityRefCount = 0;

struct MaceCodecPriv {
    struct FFAudioFormat  cp_In;
    UBYTE                 cp_HaveFormat;
    UBYTE                 cp_IsMac6;       /* 0 = MAC3, 1 = MAC6           */
    UBYTE                 cp_Pad[2];
    struct MaceState      cp_State[MACE_MAX_CHANNELS];
    UBYTE                *cp_Out;
    ULONG                 cp_OutLen;
    ULONG                 cp_OutCap;
};

static CONST_STRPTR MaceCodecTypes[] = { "MAC3", "MAC6", NULL };

const UBYTE version[] = "$VER: mace.codec 0.1 (FastForward)";

static LONG FF_PLUGIN_ENTRY MaceProbe(struct FFHost *host,
    struct FFProbe *probe);
static struct FFInstance *FF_PLUGIN_ENTRY MaceOpen(struct FFHost *host);
static LONG FF_PLUGIN_ENTRY MacePush(struct FFInstance *inst,
    struct FFBuffer *buf);
static LONG FF_PLUGIN_ENTRY MacePull(struct FFInstance *inst,
    struct FFBuffer *buf);
static void FF_PLUGIN_ENTRY MaceClose(struct FFInstance *inst);

struct FFPlugin MaceCodecPlugin = {
    FF_PLUGIN_HEADER("org.amigazen.mace.codec", FFK_CODEC,
                     FFC_AUDIO | FFC_REENTRANT, 0, 1),
    "QuickTime MACE 3:1 / 6:1 audio decoder",
    MaceCodecTypes,
    MaceProbe, MaceOpen, NULL,
    MacePush, MacePull, MaceClose,
    NULL, NULL, NULL, NULL
};

static LONG FF_PLUGIN_ENTRY
MaceProbe(struct FFHost *host, struct FFProbe *probe)
{
    (void)host;
    (void)probe;
    return 0;
}

static struct FFInstance *FF_PLUGIN_ENTRY
MaceOpen(struct FFHost *host)
{
    struct FFInstance *in;
    struct MaceCodecPriv *priv;
    ULONG i;

    if (host == NULL) {
        return NULL;
    }
    if (MaceUtilityRefCount == 0) {
        UtilityBase = (struct Library *)host->fh_OpenLibrary(
            (CONST_STRPTR)"utility.library", 37);
        if (UtilityBase == NULL) {
            return NULL;
        }
    }

    in = (struct FFInstance *)host->fh_Alloc(sizeof(struct FFInstance),
        MEMF_CLEAR | MEMF_ANY);
    if (in == NULL) {
        if (MaceUtilityRefCount == 0 && UtilityBase != NULL) {
            host->fh_CloseLibrary((APTR)UtilityBase);
            UtilityBase = NULL;
        }
        return NULL;
    }

    priv = (struct MaceCodecPriv *)host->fh_Alloc(
        sizeof(struct MaceCodecPriv), MEMF_CLEAR | MEMF_ANY);
    if (priv == NULL) {
        host->fh_Free(in, sizeof(struct FFInstance));
        if (MaceUtilityRefCount == 0 && UtilityBase != NULL) {
            host->fh_CloseLibrary((APTR)UtilityBase);
            UtilityBase = NULL;
        }
        return NULL;
    }

    priv->cp_HaveFormat = 0;
    priv->cp_IsMac6 = 0;
    for (i = 0; i < MACE_MAX_CHANNELS; i++) {
        MaceInit(&priv->cp_State[i]);
    }

    in->fi_Host = host;
    in->fi_Plugin = &MaceCodecPlugin;
    in->fi_Private = priv;
    MaceUtilityRefCount++;
    return in;
}

static LONG FF_PLUGIN_ENTRY
MacePush(struct FFInstance *inst, struct FFBuffer *buf)
{
    struct MaceCodecPriv *priv;
    struct FFHost *host;
    ULONG fourcc;
    UWORD channels;
    ULONG frames;
    ULONG outbytes;
    WORD *samples;
    UBYTE *src;
    ULONG i;

    if (inst == NULL || inst->fi_Private == NULL || buf == NULL) {
        return -1;
    }
    priv = (struct MaceCodecPriv *)inst->fi_Private;
    host = inst->fi_Host;

    if (buf->fb_Type == FFBT_PACKET) {
        CopyMem((APTR)&buf->fb_Audio, (APTR)&priv->cp_In,
            sizeof(struct FFAudioFormat));
        priv->cp_HaveFormat = 1;
        fourcc = buf->fb_CodecSetup.cs_CodecFourCC;
        if (fourcc == 0) {
            fourcc = buf->fb_CodecSetup.cs_CodecTag;
        }
        if (fourcc == MACE_FOURCC_MAC6) {
            priv->cp_IsMac6 = 1;
        } else {
            priv->cp_IsMac6 = 0;
        }
    }

    if (priv->cp_Out != NULL) {
        host->fh_Free(priv->cp_Out, priv->cp_OutCap);
        priv->cp_Out = NULL;
        priv->cp_OutLen = 0;
        priv->cp_OutCap = 0;
    }

    if (buf->fb_Data == NULL || buf->fb_Size == 0) {
        return 0;
    }

    channels = priv->cp_In.af_Channels;
    if (channels == 0) {
        channels = 1;
    }
    if (channels > MACE_MAX_CHANNELS) {
        channels = MACE_MAX_CHANNELS;
    }

    if (priv->cp_IsMac6) {
        frames = MaceFrames6(buf->fb_Size, channels);
    } else {
        frames = MaceFrames3(buf->fb_Size, channels);
    }
    if (frames == 0) {
        return 0;
    }

    outbytes = frames * (ULONG)channels * 2UL;
    samples = (WORD *)host->fh_Alloc(outbytes, MEMF_ANY);
    if (samples == NULL) {
        return -1;
    }

    src = (UBYTE *)buf->fb_Data;
    if (priv->cp_IsMac6) {
        MaceDecode6(priv->cp_State, src, buf->fb_Size, samples, channels);
    } else {
        MaceDecode3(priv->cp_State, src, buf->fb_Size, samples, channels);
    }

    priv->cp_Out = (UBYTE *)host->fh_Alloc(outbytes, MEMF_ANY);
    if (priv->cp_Out == NULL) {
        host->fh_Free(samples, outbytes);
        return -1;
    }
    for (i = 0; i < outbytes / 2UL; i++) {
        UWORD v;

        v = (UWORD)samples[i];
        priv->cp_Out[i * 2 + 0] = (UBYTE)(v >> 8);
        priv->cp_Out[i * 2 + 1] = (UBYTE)(v & 0xFF);
    }
    host->fh_Free(samples, outbytes);
    priv->cp_OutLen = outbytes;
    priv->cp_OutCap = outbytes;
    return 0;
}

static LONG FF_PLUGIN_ENTRY
MacePull(struct FFInstance *inst, struct FFBuffer *buf)
{
    struct MaceCodecPriv *priv;
    ULONG i;

    if (inst == NULL || inst->fi_Private == NULL || buf == NULL) {
        return -1;
    }
    priv = (struct MaceCodecPriv *)inst->fi_Private;
    if (priv->cp_Out == NULL || priv->cp_OutLen == 0) {
        return -1;
    }
    if (priv->cp_OutLen > buf->fb_Size) {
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
    buf->fb_Audio.af_Format = FFAF_S16BE;
    buf->fb_Audio.af_Bits = 16;
    inst->fi_Host->fh_Free(priv->cp_Out, priv->cp_OutCap);
    priv->cp_Out = NULL;
    priv->cp_OutLen = 0;
    priv->cp_OutCap = 0;
    return 0;
}

static void FF_PLUGIN_ENTRY
MaceClose(struct FFInstance *inst)
{
    struct MaceCodecPriv *priv;
    struct FFHost *host;

    if (inst == NULL) {
        return;
    }
    host = inst->fi_Host;
    priv = (struct MaceCodecPriv *)inst->fi_Private;
    if (priv != NULL) {
        if (priv->cp_Out != NULL) {
            host->fh_Free(priv->cp_Out, priv->cp_OutCap);
        }
        host->fh_Free(priv, sizeof(struct MaceCodecPriv));
    }
    host->fh_Free(inst, sizeof(struct FFInstance));

    if (MaceUtilityRefCount > 0) {
        MaceUtilityRefCount--;
        if (MaceUtilityRefCount == 0 && UtilityBase != NULL) {
            host->fh_CloseLibrary((APTR)UtilityBase);
            UtilityBase = NULL;
        }
    }
}
