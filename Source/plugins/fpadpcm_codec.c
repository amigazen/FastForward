/*
 * SPDX-License-Identifier: BSD-2-Clause
 * SPDX-FileCopyrightText: Copyright 2026 amigazen project
 *
 * fpadpcm_codec.c - FP_ADPCM (FlowerPower / MT_ADPCM) audio decoder
 *
 * Decoder core fpadpcm_dec.c is Public Domain (Tobias Seiler /
 * "MastaTabs", after Christian "FlowerPower" Buchner; Aminet
 * util/pack/MT_ADPCM). This plugin wrapper is BSD-2.
 *
 * FP_ADPCM is a 2/3/4-bit Amiga sample-compression format that decodes
 * to mono signed-8-bit PCM. fpadpcm.demux strips the 10-byte file
 * header, tags each packet with the sample rate / channel count and
 * carries the compressed sample width (2, 3 or 4) in the spare
 * FFAudioFormat.af_Pad field, then forwards the raw ADPCM payload with
 * fourcc 'FPAD'. This codec promotes the decoded 8-bit samples to
 * S16BE so they feed pcm.codec-equivalent sinks (audio.sink / ahi.sink)
 * directly.
 *
 * The decoder keeps its predictor state (joinCode) between Push calls,
 * and buffers the trailing 1-2 bytes of any packet that is not a whole
 * multiple of the 3-byte FP_ADPCM group so the demuxer can hand over
 * arbitrarily sized chunks.
 */

#include <exec/types.h>
#include <exec/memory.h>
#include <proto/exec.h>

#include <libraries/ffplugin.h>

#include "fpadpcm_dec.h"

/*
 * The plugin SCOPTIONS sets UTILLIB, so 32-bit integer multiply and
 * divide in this codec and in fpadpcm_dec.c are emitted as calls into
 * utility.library (UMult32 / UDivMod32). The library is opened lazily
 * on the first Open() and released by the last Close(), mirroring the
 * ima4.codec / mpegaudio plugins. UtilityBase is a plain (non-static)
 * global so the SAS/C math stubs and the linked decoder object resolve
 * the same base.
 */
struct Library *UtilityBase = NULL;
static ULONG FpAdpcmUtilityRefCount = 0;

struct FpAdpcmCodecPriv {
    struct FFAudioFormat cp_In;
    UBYTE             cp_Bits;       /* compressed sample width 2/3/4   */
    UBYTE             cp_HaveFormat;
    UBYTE             cp_CarryLen;   /* 0-2 leftover input bytes        */
    UBYTE             cp_Pad;
    UBYTE             cp_Carry[3];
    ULONG             cp_JoinCode;   /* predictor state across packets  */
    UBYTE            *cp_Out;        /* pending S16BE output            */
    ULONG             cp_OutLen;
    ULONG             cp_OutCap;
};

static CONST_STRPTR FpAdpcmCodecTypes[] = { "FPAD", NULL };

const UBYTE version[] = "$VER: fpadpcm.codec 0.1 (FastForward)";

static LONG FF_PLUGIN_ENTRY FpAdpcmProbe(struct FFHost *host,
    struct FFProbe *probe);
static struct FFInstance *FF_PLUGIN_ENTRY FpAdpcmOpen(struct FFHost *host);
static LONG FF_PLUGIN_ENTRY FpAdpcmPush(struct FFInstance *inst,
    struct FFBuffer *buf);
static LONG FF_PLUGIN_ENTRY FpAdpcmPull(struct FFInstance *inst,
    struct FFBuffer *buf);
static void FF_PLUGIN_ENTRY FpAdpcmClose(struct FFInstance *inst);

struct FFPlugin FpAdpcmCodecPlugin = {
    FF_PLUGIN_HEADER("org.amigazen.fpadpcm.codec", FFK_CODEC,
                     FFC_AUDIO | FFC_REENTRANT, 0, 1),
    "FP_ADPCM 2/3/4-bit audio decoder",
    FpAdpcmCodecTypes,
    FpAdpcmProbe, FpAdpcmOpen, NULL,
    FpAdpcmPush, FpAdpcmPull, FpAdpcmClose,
    NULL, NULL, NULL, NULL
};

static LONG FF_PLUGIN_ENTRY
FpAdpcmProbe(struct FFHost *host, struct FFProbe *probe)
{
    (void)host;
    (void)probe;
    return 0;
}

static struct FFInstance *FF_PLUGIN_ENTRY
FpAdpcmOpen(struct FFHost *host)
{
    struct FFInstance *in;
    struct FpAdpcmCodecPriv *priv;

    if (host == NULL) {
        return NULL;
    }

    if (FpAdpcmUtilityRefCount == 0) {
        UtilityBase = (struct Library *)host->fh_OpenLibrary(
            (CONST_STRPTR)"utility.library", 37);
        if (UtilityBase == NULL) {
            return NULL;
        }
    }

    in = (struct FFInstance *)host->fh_Alloc(sizeof(struct FFInstance),
        MEMF_CLEAR | MEMF_ANY);
    if (in == NULL) {
        if (FpAdpcmUtilityRefCount == 0 && UtilityBase != NULL) {
            host->fh_CloseLibrary((APTR)UtilityBase);
            UtilityBase = NULL;
        }
        return NULL;
    }

    priv = (struct FpAdpcmCodecPriv *)host->fh_Alloc(
        sizeof(struct FpAdpcmCodecPriv), MEMF_CLEAR | MEMF_ANY);
    if (priv == NULL) {
        host->fh_Free(in, sizeof(struct FFInstance));
        if (FpAdpcmUtilityRefCount == 0 && UtilityBase != NULL) {
            host->fh_CloseLibrary((APTR)UtilityBase);
            UtilityBase = NULL;
        }
        return NULL;
    }

    in->fi_Plugin = &FpAdpcmCodecPlugin;
    in->fi_Host = host;
    in->fi_Private = priv;

    FpAdpcmUtilityRefCount++;
    return in;
}

static LONG FF_PLUGIN_ENTRY
FpAdpcmPush(struct FFInstance *inst, struct FFBuffer *buf)
{
    struct FpAdpcmCodecPriv *priv;
    struct FFHost *host;
    const UBYTE *src;
    ULONG srcLen;
    ULONG total;
    ULONG usable;
    ULONG remainder;
    ULONG samples;
    ULONG outBytes;
    ULONG i;
    UBYTE *comb;
    UBYTE *scratch;
    UBYTE *out;

    if (inst == NULL || inst->fi_Private == NULL || buf == NULL) {
        return -1;
    }
    priv = (struct FpAdpcmCodecPriv *)inst->fi_Private;
    host = inst->fi_Host;

    if (buf->fb_Type == FFBT_PACKET) {
        CopyMem((APTR)&buf->fb_Audio, (APTR)&priv->cp_In,
            sizeof(struct FFAudioFormat));
        priv->cp_HaveFormat = 1;
        /* af_Pad carries the FP_ADPCM compressed sample width. */
        if (buf->fb_Audio.af_Pad >= 2 && buf->fb_Audio.af_Pad <= 4) {
            priv->cp_Bits = (UBYTE)buf->fb_Audio.af_Pad;
        }
    }

    if (priv->cp_Out != NULL) {
        host->fh_Free(priv->cp_Out, priv->cp_OutCap);
        priv->cp_Out = NULL;
        priv->cp_OutLen = 0;
        priv->cp_OutCap = 0;
    }

    if (priv->cp_Bits < 2 || priv->cp_Bits > 4) {
        return -1;
    }

    src = (const UBYTE *)buf->fb_Data;
    srcLen = buf->fb_Size;
    if (src == NULL || srcLen == 0) {
        return 0;
    }

    total = (ULONG)priv->cp_CarryLen + srcLen;
    usable = (total / 3UL) * 3UL;
    remainder = total - usable;

    if (usable == 0) {
        /* Not enough yet for one 3-byte group; keep buffering. */
        for (i = 0; i < srcLen; i++) {
            priv->cp_Carry[priv->cp_CarryLen + i] = src[i];
        }
        priv->cp_CarryLen = (UBYTE)total;
        return 0;
    }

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

    samples = FPADPCMSampleCount(priv->cp_Bits, usable);
    outBytes = samples * 2UL;

    scratch = (UBYTE *)host->fh_Alloc(samples, MEMF_ANY);
    if (scratch == NULL) {
        host->fh_Free(comb, total);
        return -1;
    }

    priv->cp_JoinCode = FPADPCMDecompress(priv->cp_Bits, comb, usable,
        scratch, priv->cp_JoinCode);

    out = (UBYTE *)host->fh_Alloc(outBytes, MEMF_ANY);
    if (out == NULL) {
        host->fh_Free(scratch, samples);
        host->fh_Free(comb, total);
        return -1;
    }

    for (i = 0; i < samples; i++) {
        WORD v;

        /* Promote the centred signed-8 sample to signed-16 big-endian. */
        v = (WORD)((BYTE)scratch[i]);
        v = (WORD)(v << 8);
        out[i * 2 + 0] = (UBYTE)((v >> 8) & 0xFF);
        out[i * 2 + 1] = (UBYTE)(v & 0xFF);
    }

    for (i = 0; i < remainder; i++) {
        priv->cp_Carry[i] = comb[usable + i];
    }
    priv->cp_CarryLen = (UBYTE)remainder;

    host->fh_Free(scratch, samples);
    host->fh_Free(comb, total);

    priv->cp_Out = out;
    priv->cp_OutLen = outBytes;
    priv->cp_OutCap = outBytes;
    return 0;
}

static LONG FF_PLUGIN_ENTRY
FpAdpcmPull(struct FFInstance *inst, struct FFBuffer *buf)
{
    struct FpAdpcmCodecPriv *priv;
    ULONG i;

    if (inst == NULL || inst->fi_Private == NULL || buf == NULL) {
        return -1;
    }
    priv = (struct FpAdpcmCodecPriv *)inst->fi_Private;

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
    if (buf->fb_Audio.af_Channels == 0) {
        buf->fb_Audio.af_Channels = 1;
    }
    buf->fb_Audio.af_Pad = 0;

    inst->fi_Host->fh_Free(priv->cp_Out, priv->cp_OutCap);
    priv->cp_Out = NULL;
    priv->cp_OutLen = 0;
    priv->cp_OutCap = 0;
    return 0;
}

static void FF_PLUGIN_ENTRY
FpAdpcmClose(struct FFInstance *inst)
{
    struct FFHost *host;
    struct FpAdpcmCodecPriv *priv;

    if (inst == NULL) {
        return;
    }
    host = inst->fi_Host;
    priv = (struct FpAdpcmCodecPriv *)inst->fi_Private;

    if (priv != NULL) {
        if (priv->cp_Out != NULL) {
            host->fh_Free(priv->cp_Out, priv->cp_OutCap);
        }
        host->fh_Free(priv, sizeof(struct FpAdpcmCodecPriv));
    }
    host->fh_Free(inst, sizeof(struct FFInstance));

    if (FpAdpcmUtilityRefCount > 0) {
        FpAdpcmUtilityRefCount--;
        if (FpAdpcmUtilityRefCount == 0 && UtilityBase != NULL) {
            host->fh_CloseLibrary((APTR)UtilityBase);
            UtilityBase = NULL;
        }
    }
}
