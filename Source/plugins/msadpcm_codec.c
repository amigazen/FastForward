/*
 * SPDX-License-Identifier: BSD-2-Clause
 * SPDX-FileCopyrightText: Copyright 2026 amigazen project
 *
 * msadpcm_codec.c - Microsoft ADPCM (WAVE wFormatTag 0x0002) decoder plugin.
 *
 * Decoder core cyberavi/msadpcm_dec.c is adapted from the CyberAVI/CyberQT
 * player by Thore Boeckelmann, released as free software in 1999 (Aminet
 * dev/misc, CyberAVI_QT_Sr.lha) with the author's wish that derivative works
 * also remain freely available. This wrapper is BSD-2.
 *
 * avi.demux maps WAVE wFormatTag 0x0002 to raw fourcc 0x57410002
 * ('W' 'A' 0x00 0x02), which this plugin advertises with the explicit
 * handled type string "0x57410002". nBlockAlign travels in
 * FFBuffer.fb_CodecSetup.cs_BlockAlign. MS ADPCM blocks are
 * self-contained - each carries its own predictor seed - so no decoder
 * state crosses block boundaries; the wrapper only has to buffer a
 * partial trailing block between packets. Output is interleaved S16BE.
 */

#include <exec/types.h>
#include <exec/memory.h>
#include <proto/exec.h>

#include <libraries/ffplugin.h>
#include <libraries/fastforward.h>

#include "msadpcm_dec.h"

/*
 * The decoder core's 32-bit multiplies are lowered to utility.library
 * (UMult32) under the project UTILLIB SCOPTIONS, so this LoadSeg plugin
 * owns its own UtilityBase: lazy-opened on the first instance, refcounted
 * across instances (PLUGIN_GUIDE.md S4.3).
 */
struct Library *UtilityBase = NULL;
static UWORD MsAdpcmUtilityRefCount = 0;

struct MsAdpcmCodecPriv {
    struct FFAudioFormat cp_In;
    UWORD  cp_Channels;
    UWORD  cp_BlockAlign;
    ULONG  cp_SamplesPerBlock;
    UBYTE  cp_HaveFormat;
    UBYTE  cp_Pad;
    UBYTE *cp_Carry;            /* partial trailing block across packets */
    ULONG  cp_CarryCap;
    ULONG  cp_CarryLen;
    UBYTE *cp_Out;              /* pending S16BE output                  */
    ULONG  cp_OutLen;
    ULONG  cp_OutCap;
};

static CONST_STRPTR MsAdpcmCodecTypes[] = { "0x57410002", NULL };

const UBYTE version[] = "$VER: msadpcm.codec 0.1 (FastForward)";

static LONG FF_PLUGIN_ENTRY MsAdpcmProbe(struct FFHost *host,
    struct FFProbe *probe);
static struct FFInstance *FF_PLUGIN_ENTRY MsAdpcmOpen(struct FFHost *host);
static LONG FF_PLUGIN_ENTRY MsAdpcmPush(struct FFInstance *inst,
    struct FFBuffer *buf);
static LONG FF_PLUGIN_ENTRY MsAdpcmPull(struct FFInstance *inst,
    struct FFBuffer *buf);
static void FF_PLUGIN_ENTRY MsAdpcmClose(struct FFInstance *inst);

struct FFPlugin MsAdpcmCodecPlugin = {
    FF_PLUGIN_HEADER("org.amigazen.msadpcm.codec", FFK_CODEC,
                     FFC_AUDIO | FFC_REENTRANT, 0, 1),
    "Microsoft ADPCM audio decoder",
    MsAdpcmCodecTypes,
    MsAdpcmProbe, MsAdpcmOpen, NULL,
    MsAdpcmPush, MsAdpcmPull, MsAdpcmClose,
    NULL, NULL, NULL, NULL
};

static LONG FF_PLUGIN_ENTRY
MsAdpcmProbe(struct FFHost *host, struct FFProbe *probe)
{
    (void)host;
    (void)probe;
    return 0;
}

static struct FFInstance *FF_PLUGIN_ENTRY
MsAdpcmOpen(struct FFHost *host)
{
    struct FFInstance *in;
    struct MsAdpcmCodecPriv *priv;

    if (host == NULL) {
        return NULL;
    }
    if (MsAdpcmUtilityRefCount == 0) {
        UtilityBase = (struct Library *)host->fh_OpenLibrary(
            (CONST_STRPTR)"utility.library", 37);
        if (UtilityBase == NULL) {
            return NULL;
        }
    }
    in = (struct FFInstance *)host->fh_Alloc(sizeof(struct FFInstance),
        MEMF_CLEAR | MEMF_ANY);
    if (in == NULL) {
        if (MsAdpcmUtilityRefCount == 0 && UtilityBase != NULL) {
            host->fh_CloseLibrary((APTR)UtilityBase);
            UtilityBase = NULL;
        }
        return NULL;
    }
    priv = (struct MsAdpcmCodecPriv *)host->fh_Alloc(
        sizeof(struct MsAdpcmCodecPriv), MEMF_CLEAR | MEMF_ANY);
    if (priv == NULL) {
        host->fh_Free(in, sizeof(struct FFInstance));
        if (MsAdpcmUtilityRefCount == 0 && UtilityBase != NULL) {
            host->fh_CloseLibrary((APTR)UtilityBase);
            UtilityBase = NULL;
        }
        return NULL;
    }

    in->fi_Plugin = &MsAdpcmCodecPlugin;
    in->fi_Host = host;
    in->fi_Private = priv;
    MsAdpcmUtilityRefCount++;
    return in;
}

/* Append bytes to the carry buffer, growing it if necessary. */
static LONG
MsAdpcmCarryAppend(struct FFHost *host, struct MsAdpcmCodecPriv *priv,
    const UBYTE *src, ULONG len)
{
    ULONG need;
    ULONG i;

    need = priv->cp_CarryLen + len;
    if (need > priv->cp_CarryCap) {
        UBYTE *grown;

        grown = (UBYTE *)host->fh_Alloc(need, MEMF_ANY);
        if (grown == NULL) {
            return -1;
        }
        for (i = 0; i < priv->cp_CarryLen; i++) {
            grown[i] = priv->cp_Carry[i];
        }
        if (priv->cp_Carry != NULL) {
            host->fh_Free(priv->cp_Carry, priv->cp_CarryCap);
        }
        priv->cp_Carry = grown;
        priv->cp_CarryCap = need;
    }
    for (i = 0; i < len; i++) {
        priv->cp_Carry[priv->cp_CarryLen + i] = src[i];
    }
    priv->cp_CarryLen = need;
    return 0;
}

static LONG FF_PLUGIN_ENTRY
MsAdpcmPush(struct FFInstance *inst, struct FFBuffer *buf)
{
    struct MsAdpcmCodecPriv *priv;
    struct FFHost *host;
    const UBYTE *src;
    UBYTE *comb;
    WORD  *block;
    UBYTE *out;
    ULONG  srcLen;
    ULONG  total;
    ULONG  blocks;
    ULONG  used;
    ULONG  remainder;
    ULONG  frames;
    ULONG  outBytes;
    ULONG  blockWords;
    ULONG  b;
    ULONG  i;

    if (inst == NULL || inst->fi_Private == NULL || buf == NULL) {
        return -1;
    }
    priv = (struct MsAdpcmCodecPriv *)inst->fi_Private;
    host = inst->fi_Host;

    if (buf->fb_Type == FFBT_PACKET) {
        CopyMem((APTR)&buf->fb_Audio, (APTR)&priv->cp_In,
            sizeof(struct FFAudioFormat));
        priv->cp_Channels = buf->fb_Audio.af_Channels;
        if (priv->cp_Channels != 1 && priv->cp_Channels != 2) {
            priv->cp_Channels = 1;
        }
        priv->cp_BlockAlign = (UWORD)buf->fb_CodecSetup.cs_BlockAlign;
        if (priv->cp_BlockAlign == 0) {
            priv->cp_BlockAlign = buf->fb_Audio.af_BlockAlign;
        }
        priv->cp_SamplesPerBlock = MSADPCMSamplesPerBlock(
            priv->cp_BlockAlign, priv->cp_Channels);
        priv->cp_HaveFormat = 1;
    }

    if (priv->cp_Out != NULL) {
        host->fh_Free(priv->cp_Out, priv->cp_OutCap);
        priv->cp_Out = NULL;
        priv->cp_OutLen = 0;
        priv->cp_OutCap = 0;
    }

    if (!priv->cp_HaveFormat || priv->cp_BlockAlign == 0 ||
        priv->cp_SamplesPerBlock < 2) {
        return -1;
    }

    src = (const UBYTE *)buf->fb_Data;
    srcLen = buf->fb_Size;
    if (src == NULL || srcLen == 0) {
        return 0;
    }

    total = priv->cp_CarryLen + srcLen;
    blocks = total / (ULONG)priv->cp_BlockAlign;
    used = blocks * (ULONG)priv->cp_BlockAlign;
    remainder = total - used;

    if (blocks == 0) {
        return MsAdpcmCarryAppend(host, priv, src, srcLen);
    }

    /* Assemble the carried partial block plus the new bytes contiguously. */
    comb = (UBYTE *)host->fh_Alloc(total, MEMF_ANY);
    if (comb == NULL) {
        return -1;
    }
    for (i = 0; i < priv->cp_CarryLen; i++) {
        comb[i] = priv->cp_Carry[i];
    }
    for (i = 0; i < srcLen; i++) {
        comb[priv->cp_CarryLen + i] = src[i];
    }

    frames = blocks * priv->cp_SamplesPerBlock;
    outBytes = frames * (ULONG)priv->cp_Channels * 2UL;
    blockWords = priv->cp_SamplesPerBlock * (ULONG)priv->cp_Channels;

    block = (WORD *)host->fh_Alloc(blockWords * sizeof(WORD), MEMF_ANY);
    if (block == NULL) {
        host->fh_Free(comb, total);
        return -1;
    }
    out = (UBYTE *)host->fh_Alloc(outBytes, MEMF_ANY);
    if (out == NULL) {
        host->fh_Free(block, blockWords * sizeof(WORD));
        host->fh_Free(comb, total);
        return -1;
    }

    for (b = 0; b < blocks; b++) {
        LONG got;
        ULONG w;
        UBYTE *dst;

        got = MSADPCMDecodeBlock(comb + b * (ULONG)priv->cp_BlockAlign,
            (ULONG)priv->cp_BlockAlign, priv->cp_Channels,
            priv->cp_SamplesPerBlock, block);
        if (got < 0) {
            host->fh_Free(out, outBytes);
            host->fh_Free(block, blockWords * sizeof(WORD));
            host->fh_Free(comb, total);
            return -1;
        }
        dst = out + b * blockWords * 2UL;
        for (w = 0; w < blockWords; w++) {
            WORD v;

            v = block[w];
            dst[w * 2 + 0] = (UBYTE)((v >> 8) & 0xFF);
            dst[w * 2 + 1] = (UBYTE)(v & 0xFF);
        }
    }

    priv->cp_CarryLen = 0;
    if (remainder > 0) {
        if (MsAdpcmCarryAppend(host, priv, comb + used, remainder) < 0) {
            host->fh_Free(out, outBytes);
            host->fh_Free(block, blockWords * sizeof(WORD));
            host->fh_Free(comb, total);
            return -1;
        }
    }

    host->fh_Free(block, blockWords * sizeof(WORD));
    host->fh_Free(comb, total);

    priv->cp_Out = out;
    priv->cp_OutLen = outBytes;
    priv->cp_OutCap = outBytes;
    return 0;
}

static LONG FF_PLUGIN_ENTRY
MsAdpcmPull(struct FFInstance *inst, struct FFBuffer *buf)
{
    struct MsAdpcmCodecPriv *priv;
    ULONG i;

    if (inst == NULL || inst->fi_Private == NULL || buf == NULL) {
        return -1;
    }
    priv = (struct MsAdpcmCodecPriv *)inst->fi_Private;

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
    buf->fb_Audio.af_Format = FFAF_S16BE;
    buf->fb_Audio.af_Bits = 16;
    buf->fb_Audio.af_BlockAlign = 0;
    if (buf->fb_Audio.af_Channels == 0) {
        buf->fb_Audio.af_Channels = priv->cp_Channels;
    }
    buf->fb_Audio.af_Pad = 0;

    inst->fi_Host->fh_Free(priv->cp_Out, priv->cp_OutCap);
    priv->cp_Out = NULL;
    priv->cp_OutLen = 0;
    priv->cp_OutCap = 0;
    return 0;
}

static void FF_PLUGIN_ENTRY
MsAdpcmClose(struct FFInstance *inst)
{
    struct FFHost *host;
    struct MsAdpcmCodecPriv *priv;

    if (inst == NULL) {
        return;
    }
    host = inst->fi_Host;
    priv = (struct MsAdpcmCodecPriv *)inst->fi_Private;

    if (priv != NULL) {
        if (priv->cp_Out != NULL) {
            host->fh_Free(priv->cp_Out, priv->cp_OutCap);
        }
        if (priv->cp_Carry != NULL) {
            host->fh_Free(priv->cp_Carry, priv->cp_CarryCap);
        }
        host->fh_Free(priv, sizeof(struct MsAdpcmCodecPriv));
    }
    host->fh_Free(inst, sizeof(struct FFInstance));

    if (MsAdpcmUtilityRefCount > 0) {
        MsAdpcmUtilityRefCount--;
        if (MsAdpcmUtilityRefCount == 0 && UtilityBase != NULL) {
            host->fh_CloseLibrary((APTR)UtilityBase);
            UtilityBase = NULL;
        }
    }
}
