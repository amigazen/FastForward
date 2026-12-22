/*
 * SPDX-License-Identifier: BSD-2-Clause
 * SPDX-FileCopyrightText: Copyright 2026 amigazen project
 *
 * Copyright (c) 2026, amigazen project
 * All rights reserved.
 *
 * Redistribution and use in source and binary forms, with or without
 * modification, are permitted provided that the following conditions
 * are met:
 *
 * 1. Redistributions of source code must retain the above copyright
 *    notice, this list of conditions and the following disclaimer.
 *
 * 2. Redistributions in binary form must reproduce the above copyright
 *    notice, this list of conditions and the following disclaimer in
 *    the documentation and/or other materials provided with the
 *    distribution.
 *
 * THIS SOFTWARE IS PROVIDED BY THE COPYRIGHT HOLDERS AND CONTRIBUTORS
 * "AS IS" AND ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT
 * LIMITED TO, THE IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS
 * FOR A PARTICULAR PURPOSE ARE DISCLAIMED. IN NO EVENT SHALL THE
 * COPYRIGHT HOLDER OR CONTRIBUTORS BE LIABLE FOR ANY DIRECT, INDIRECT,
 * INCIDENTAL, SPECIAL, EXEMPLARY, OR CONSEQUENTIAL DAMAGES (INCLUDING,
 * BUT NOT LIMITED TO, PROCUREMENT OF SUBSTITUTE GOODS OR SERVICES;
 * LOSS OF USE, DATA, OR PROFITS; OR BUSINESS INTERRUPTION) HOWEVER
 * CAUSED AND ON ANY THEORY OF LIABILITY, WHETHER IN CONTRACT, STRICT
 * LIABILITY, OR TORT (INCLUDING NEGLIGENCE OR OTHERWISE) ARISING IN
 * ANY WAY OUT OF THE USE OF THIS SOFTWARE, EVEN IF ADVISED OF THE
 * POSSIBILITY OF SUCH DAMAGE.
 */

/*
 * fade_filter.c - PCM fade-in / fade-out envelope
 *
 * Applies a linear volume ramp to the start and/or end of a PCM
 * stream. This is the streaming generalisation of Peter C. Capasso's
 * "fade_cdda" CDDA crossfade utility (Aminet mus/edit): that tool
 * linearly interpolated whole CDDA files into a mix, the core being a
 * per-sample weight (x / len) ramped from 0..1. Here the same linear
 * weight is applied as an attenuation envelope over a configurable
 * number of leading samples (fade-in) and trailing samples (fade-out)
 * of a single stream, so it composes cleanly into a FastForward audio
 * pipeline rather than mixing two separate files.
 *
 * Configuration (all sample counts are PER CHANNEL, matching the
 * fade_cdda convention where 44100 samples == one second at CD rate):
 *
 *   FADET_FadeInSamples   ramp gain 0 -> unity over the first N frames
 *   FADET_FadeOutSamples  ramp gain unity -> 0 over the last N frames
 *   FADET_TotalSamples    total stream length, per channel; required for
 *                         the fade-out, whose position is total - N. If
 *                         left 0 (length unknown) the fade-out is simply
 *                         disabled - a pure push filter cannot otherwise
 *                         know where the end is.
 *
 * The gain is computed in 16.16 fixed point so we avoid the C math
 * library entirely (fade_cdda used float; a DATA=FARONLY LoadSeg plugin
 * must not pull sc.lib's float/startup machinery - see PLUGIN_GUIDE.md).
 * fade_cdda's float ramp temp2 = x / len becomes the integer expression
 *
 *     gain = (pos * SCALE / span) << SHIFT       (0 <= gain <= 0x10000)
 *
 * where SCALE = 1024 keeps pos * SCALE inside a signed 32-bit value for
 * the maximum 40-second (1764000-sample) fade fade_cdda supported
 * (1764000 * 1024 < 2^31), and SHIFT = 6 promotes the 0..1024 result to
 * the 0..0x10000 unity scale shared with volume.filter. The 1/1024
 * quantisation of the ramp is inaudible.
 *
 * Supported sample formats: FFAF_S8 / FFAF_S16BE / FFAF_S16LE / FFAF_U8.
 * Any other format, an empty buffer, or a position outside both ramp
 * regions forwards the buffer untouched (the steady region needs no
 * multiply, so the common case stays cheap).
 */

#include <exec/types.h>
#include <exec/memory.h>
#include <proto/exec.h>
#include <proto/utility.h>

#include <libraries/ffplugin.h>
#include <libraries/fastforward.h>

#define FADE_TAG_BASE        (FF_PLUGIN_TAGBASE + 0x0200)
#define FADET_FadeInSamples  (FADE_TAG_BASE + 0x01)  /* (ULONG) frames    */
#define FADET_FadeOutSamples (FADE_TAG_BASE + 0x02)  /* (ULONG) frames    */
#define FADET_TotalSamples   (FADE_TAG_BASE + 0x03)  /* (ULONG) frames    */

#define FADE_UNITY      0x00010000UL
#define FADE_SCALE      1024UL          /* overflow-safe ramp resolution */
#define FADE_SHIFT      6               /* 1024 << 6 == 0x10000          */
#define FADE_S16_MAX    ((LONG)32767)
#define FADE_S16_MIN    ((LONG)-32768)
#define FADE_S8_MAX     ((LONG)127)
#define FADE_S8_MIN     ((LONG)-128)

struct FadeFilterPriv {
    ULONG fp_FadeIn;    /* leading frames to ramp up, 0 = none      */
    ULONG fp_FadeOut;   /* trailing frames to ramp down, 0 = none   */
    ULONG fp_Total;     /* total frames per channel, 0 = unknown    */
    ULONG fp_Pos;       /* frames (per channel) emitted so far      */
};

/*
 * SCOPTIONS sets UTILLIB, so SAS/C turns the 32-bit ramp multiply and
 * divide (pos * FADE_SCALE / span and sample * gain) into utility.library
 * calls that read a global UtilityBase. We open utility.library lazily on
 * the first FadeOpen() and close it on the last FadeClose(), exactly as
 * volume.filter and mpegaudio.demux do.
 */
struct Library *UtilityBase = NULL;
static UWORD FadeUtilityRefCount = 0;

static CONST_STRPTR FadeTypes[] = {
    "audio/pcm",
    NULL
};

const UBYTE version[] =
    "$VER: fade.filter 0.1 (FastForward)";

static LONG FF_PLUGIN_ENTRY FadeProbe(struct FFHost *host,
    struct FFProbe *probe);
static struct FFInstance *FF_PLUGIN_ENTRY FadeOpen(struct FFHost *host);
static LONG FF_PLUGIN_ENTRY FadeConfigure(struct FFInstance *inst,
    struct TagItem *tags);
static LONG FF_PLUGIN_ENTRY FadePush(struct FFInstance *inst,
    struct FFBuffer *buf);
static LONG FF_PLUGIN_ENTRY FadePull(struct FFInstance *inst,
    struct FFBuffer *buf);
static void FF_PLUGIN_ENTRY FadeClose(struct FFInstance *inst);

static ULONG FadeGainAt(struct FadeFilterPriv *priv, ULONG pos);
static void FadeApplyS16BE(WORD *samples, ULONG count, ULONG gain);
static void FadeApplyS16LE(WORD *samples, ULONG count, ULONG gain);
static void FadeApplyS8(BYTE *samples, ULONG count, ULONG gain);
static void FadeApplyU8(UBYTE *samples, ULONG count, ULONG gain);

struct FFPlugin FadeFilterPlugin = {
    FF_PLUGIN_HEADER("org.amigazen.fade.filter", FFK_FILTER,
                     FFC_AUDIO | FFC_REENTRANT, 0, 1),
    "PCM fade-in / fade-out envelope",
    FadeTypes,
    FadeProbe, FadeOpen, FadeConfigure,
    FadePush, FadePull, FadeClose,
    NULL, NULL, NULL, NULL
};

static LONG FF_PLUGIN_ENTRY
FadeProbe(struct FFHost *host, struct FFProbe *probe)
{
    (void)host;
    (void)probe;
    return 5;
}

static struct FFInstance *FF_PLUGIN_ENTRY
FadeOpen(struct FFHost *host)
{
    struct FFInstance *in;
    struct FadeFilterPriv *priv;

    if (host == NULL) {
        return NULL;
    }

    /*
     * Lazy-open utility.library on the first instance. The UTILLIB stubs
     * in FadeGainAt / FadeApply* read this UtilityBase, so it must be
     * live before any Push. utility.library is V37 ROM-resident, well
     * below the engine minimum, so a failure here is fatal.
     */
    if (FadeUtilityRefCount == 0) {
        UtilityBase = (struct Library *)host->fh_OpenLibrary(
            (CONST_STRPTR)"utility.library", 37);
        if (UtilityBase == NULL) {
            return NULL;
        }
    }

    in = (struct FFInstance *)host->fh_Alloc(sizeof(struct FFInstance),
        MEMF_CLEAR | MEMF_ANY);
    if (in == NULL) {
        if (FadeUtilityRefCount == 0 && UtilityBase != NULL) {
            host->fh_CloseLibrary((APTR)UtilityBase);
            UtilityBase = NULL;
        }
        return NULL;
    }

    priv = (struct FadeFilterPriv *)host->fh_Alloc(
        sizeof(struct FadeFilterPriv), MEMF_CLEAR | MEMF_ANY);
    if (priv == NULL) {
        host->fh_Free(in, sizeof(struct FFInstance));
        if (FadeUtilityRefCount == 0 && UtilityBase != NULL) {
            host->fh_CloseLibrary((APTR)UtilityBase);
            UtilityBase = NULL;
        }
        return NULL;
    }

    priv->fp_FadeIn = 0;
    priv->fp_FadeOut = 0;
    priv->fp_Total = 0;
    priv->fp_Pos = 0;

    in->fi_Plugin = &FadeFilterPlugin;
    in->fi_Host = host;
    in->fi_Private = priv;

    FadeUtilityRefCount++;
    return in;
}

static LONG FF_PLUGIN_ENTRY
FadeConfigure(struct FFInstance *inst, struct TagItem *tags)
{
    struct FadeFilterPriv *priv;
    struct TagItem *t;

    if (inst == NULL || inst->fi_Private == NULL) {
        return -1;
    }
    priv = (struct FadeFilterPriv *)inst->fi_Private;

    if (tags != NULL) {
        for (t = tags; t->ti_Tag != TAG_DONE; t++) {
            switch (t->ti_Tag) {
                case FADET_FadeInSamples:
                    priv->fp_FadeIn = (ULONG)t->ti_Data;
                    break;
                case FADET_FadeOutSamples:
                    priv->fp_FadeOut = (ULONG)t->ti_Data;
                    break;
                case FADET_TotalSamples:
                    priv->fp_Total = (ULONG)t->ti_Data;
                    break;
                default:
                    break;
            }
        }
    }
    return 0;
}

/*
 * Linear envelope weight at per-channel frame position pos, returned as
 * a 16.16 gain in [0, FADE_UNITY]. Mirrors fade_cdda's temp2 = x / len
 * ramp but in overflow-safe fixed point. The fade-out wins ties with
 * the fade-in only when the ramps would overlap on a very short stream;
 * we evaluate fade-in first so the opening ramp is always honoured.
 */
static ULONG
FadeGainAt(struct FadeFilterPriv *priv, ULONG pos)
{
    ULONG fadeStart;
    ULONG rem;

    if (priv->fp_FadeIn != 0 && pos < priv->fp_FadeIn) {
        return (pos * FADE_SCALE / priv->fp_FadeIn) << FADE_SHIFT;
    }

    if (priv->fp_FadeOut != 0 && priv->fp_Total != 0) {
        fadeStart = (priv->fp_Total > priv->fp_FadeOut)
            ? (priv->fp_Total - priv->fp_FadeOut) : 0;
        if (pos >= fadeStart) {
            if (pos >= priv->fp_Total) {
                return 0;
            }
            rem = priv->fp_Total - pos;
            if (rem >= priv->fp_FadeOut) {
                return FADE_UNITY;
            }
            return (rem * FADE_SCALE / priv->fp_FadeOut) << FADE_SHIFT;
        }
    }

    return FADE_UNITY;
}

static void
FadeApplyS16BE(WORD *samples, ULONG count, ULONG gain)
{
    ULONG i;
    LONG s;

    for (i = 0; i < count; i++) {
        s = (LONG)samples[i];
        s = (s * (LONG)gain) >> 16;
        if (s > FADE_S16_MAX) s = FADE_S16_MAX;
        if (s < FADE_S16_MIN) s = FADE_S16_MIN;
        samples[i] = (WORD)s;
    }
}

static void
FadeApplyS16LE(WORD *samples, ULONG count, ULONG gain)
{
    ULONG i;
    LONG s;
    UWORD v;

    for (i = 0; i < count; i++) {
        v = (UWORD)samples[i];
        s = (LONG)((WORD)((v >> 8) | (v << 8)));
        s = (s * (LONG)gain) >> 16;
        if (s > FADE_S16_MAX) s = FADE_S16_MAX;
        if (s < FADE_S16_MIN) s = FADE_S16_MIN;
        v = (UWORD)s;
        samples[i] = (WORD)((v >> 8) | (v << 8));
    }
}

static void
FadeApplyS8(BYTE *samples, ULONG count, ULONG gain)
{
    ULONG i;
    LONG s;

    for (i = 0; i < count; i++) {
        s = (LONG)samples[i];
        s = (s * (LONG)gain) >> 16;
        if (s > FADE_S8_MAX) s = FADE_S8_MAX;
        if (s < FADE_S8_MIN) s = FADE_S8_MIN;
        samples[i] = (BYTE)s;
    }
}

static void
FadeApplyU8(UBYTE *samples, ULONG count, ULONG gain)
{
    ULONG i;
    LONG s;

    for (i = 0; i < count; i++) {
        s = (LONG)samples[i] - 128;
        s = (s * (LONG)gain) >> 16;
        if (s > FADE_S8_MAX) s = FADE_S8_MAX;
        if (s < FADE_S8_MIN) s = FADE_S8_MIN;
        samples[i] = (UBYTE)(s + 128);
    }
}

static LONG FF_PLUGIN_ENTRY
FadePush(struct FFInstance *inst, struct FFBuffer *buf)
{
    struct FadeFilterPriv *priv;
    UWORD format;
    UWORD channels;
    ULONG bytesPerSample;
    ULONG samples;
    ULONG frames;
    ULONG frame;
    ULONG gain;
    UBYTE *base;

    if (inst == NULL || inst->fi_Private == NULL || buf == NULL) {
        return -1;
    }
    priv = (struct FadeFilterPriv *)inst->fi_Private;

    if (buf->fb_Type != FFBT_PCM || buf->fb_Data == NULL ||
        buf->fb_Size == 0) {
        return 0;
    }

    format = buf->fb_Audio.af_Format;
    switch (format) {
        case FFAF_S16BE:
        case FFAF_S16LE:
            bytesPerSample = 2;
            break;
        case FFAF_S8:
        case FFAF_U8:
            bytesPerSample = 1;
            break;
        default:
            return 0;   /* unhandled format: pass through untouched */
    }

    channels = buf->fb_Audio.af_Channels;
    if (channels == 0) {
        channels = 1;
    }

    samples = buf->fb_Size / bytesPerSample;
    frames = samples / channels;
    if (frames == 0) {
        return 0;
    }

    /*
     * If neither ramp can ever apply within this stream, advance the
     * position counter and forward without touching the data. This is
     * the steady-state path once the opening fade is past and either no
     * fade-out is configured or the stream length is unknown.
     */
    if (priv->fp_FadeIn == 0 &&
        (priv->fp_FadeOut == 0 || priv->fp_Total == 0)) {
        priv->fp_Pos += frames;
        return 0;
    }
    if (priv->fp_Pos >= priv->fp_FadeIn &&
        (priv->fp_FadeOut == 0 || priv->fp_Total == 0)) {
        priv->fp_Pos += frames;
        return 0;
    }

    base = (UBYTE *)buf->fb_Data;
    for (frame = 0; frame < frames; frame++) {
        gain = FadeGainAt(priv, priv->fp_Pos + frame);
        if (gain != FADE_UNITY) {
            switch (format) {
                case FFAF_S16BE:
                    FadeApplyS16BE((WORD *)(base + (frame * channels * 2)),
                        (ULONG)channels, gain);
                    break;
                case FFAF_S16LE:
                    FadeApplyS16LE((WORD *)(base + (frame * channels * 2)),
                        (ULONG)channels, gain);
                    break;
                case FFAF_S8:
                    FadeApplyS8((BYTE *)(base + (frame * channels)),
                        (ULONG)channels, gain);
                    break;
                case FFAF_U8:
                    FadeApplyU8((UBYTE *)(base + (frame * channels)),
                        (ULONG)channels, gain);
                    break;
                default:
                    break;
            }
        }
    }

    priv->fp_Pos += frames;
    return 0;
}

static LONG FF_PLUGIN_ENTRY
FadePull(struct FFInstance *inst, struct FFBuffer *buf)
{
    return FadePush(inst, buf);
}

static void FF_PLUGIN_ENTRY
FadeClose(struct FFInstance *inst)
{
    struct FFHost *host;
    struct FadeFilterPriv *priv;

    if (inst == NULL) {
        return;
    }
    host = inst->fi_Host;
    priv = (struct FadeFilterPriv *)inst->fi_Private;

    if (priv != NULL) {
        host->fh_Free(priv, sizeof(struct FadeFilterPriv));
    }
    host->fh_Free(inst, sizeof(struct FFInstance));

    /*
     * Pair the lazy-open in FadeOpen: the last surviving instance
     * releases utility.library so plugin unload does not leak a library
     * reference. UtilityBase is set to NULL so any later inline-math
     * call fails loudly rather than chasing a stale pointer.
     */
    if (FadeUtilityRefCount > 0) {
        FadeUtilityRefCount--;
        if (FadeUtilityRefCount == 0 && UtilityBase != NULL) {
            host->fh_CloseLibrary((APTR)UtilityBase);
            UtilityBase = NULL;
        }
    }
}
