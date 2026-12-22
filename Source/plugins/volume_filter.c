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
 * volume_filter.c - PCM gain control
 *
 * Scales PCM samples in place by a 16.16 fixed-point gain, with
 * saturation at the format's signed full-scale value. Supports
 * FFAF_S8 / FFAF_S16BE / FFAF_S16LE / FFAF_U8.
 *
 * Gain expressed as 16.16: 0x10000 = unity, 0x08000 = -6 dB, 0x20000
 * = +6 dB, 0 = mute. The implementation multiplies sample * gain in
 * 32-bit (sufficient for 16-bit signed * 16.16) and shifts back by
 * 16, then clamps. The math is the same on 68k and PPC; gcc/sasc
 * both pick a single muls.l + asr.l on 68020+.
 *
 * The filter operates in place on the buffer it receives so no extra
 * pool churn happens for a benign pass-through. If the buffer is
 * empty or the format is one we cannot handle, it is forwarded
 * unmodified.
 */

#include <exec/types.h>
#include <exec/memory.h>
#include <proto/exec.h>
#include <proto/utility.h>

#include <libraries/ffplugin.h>
#include <libraries/fastforward.h>

#define VOLUME_TAG_BASE  (FF_PLUGIN_TAGBASE + 0x0100)
#define VOLT_Gain        (VOLUME_TAG_BASE + 0x01)  /* 16.16 fixed gain */

#define VOLUME_UNITY     0x00010000UL
#define VOLUME_S16_MAX   ((LONG)32767)
#define VOLUME_S16_MIN   ((LONG)-32768)
#define VOLUME_S8_MAX    ((LONG)127)
#define VOLUME_S8_MIN    ((LONG)-128)

struct VolumeFilterPriv {
    ULONG vp_Gain;
};

/*
 * SCOPTIONS sets UTILLIB, so SAS/C emits inline calls to utility.library
 * for the 32-bit gain multiply (s * gain) inside VolumeApplyS16BE et al.
 * The compiler-generated stubs always read a global named UtilityBase,
 * per the SAS/C developer's documented behaviour, so we declare one
 * here and open utility.library lazily on the first VolumeOpen(),
 * closing it on the last VolumeClose(). Mirrors the pattern used by
 * mpegaudio.demux.
 */
struct Library *UtilityBase = NULL;
static UWORD VolumeUtilityRefCount = 0;

static CONST_STRPTR VolumeTypes[] = {
    "audio/pcm",
    NULL
};

const UBYTE version[] =
    "$VER: volume.filter 0.1 (FastForward)";

static LONG FF_PLUGIN_ENTRY VolumeProbe(struct FFHost *host,
    struct FFProbe *probe);
static struct FFInstance *FF_PLUGIN_ENTRY VolumeOpen(struct FFHost *host);
static LONG FF_PLUGIN_ENTRY VolumeConfigure(struct FFInstance *inst,
    struct TagItem *tags);
static LONG FF_PLUGIN_ENTRY VolumePush(struct FFInstance *inst,
    struct FFBuffer *buf);
static LONG FF_PLUGIN_ENTRY VolumePull(struct FFInstance *inst,
    struct FFBuffer *buf);
static void FF_PLUGIN_ENTRY VolumeClose(struct FFInstance *inst);

static void VolumeApplyS16BE(WORD *samples, ULONG count, ULONG gain);
static void VolumeApplyS16LE(WORD *samples, ULONG count, ULONG gain);
static void VolumeApplyS8(BYTE *samples, ULONG count, ULONG gain);
static void VolumeApplyU8(UBYTE *samples, ULONG count, ULONG gain);

struct FFPlugin VolumeFilterPlugin = {
    FF_PLUGIN_HEADER("org.amigazen.volume.filter", FFK_FILTER,
                     FFC_AUDIO | FFC_REENTRANT, 0, 1),
    "PCM volume / gain control",
    VolumeTypes,
    VolumeProbe, VolumeOpen, VolumeConfigure,
    VolumePush, VolumePull, VolumeClose,
    NULL, NULL, NULL, NULL
};

static LONG FF_PLUGIN_ENTRY
VolumeProbe(struct FFHost *host, struct FFProbe *probe)
{
    (void)host;
    (void)probe;
    return 5;
}

static struct FFInstance *FF_PLUGIN_ENTRY
VolumeOpen(struct FFHost *host)
{
    struct FFInstance *in;
    struct VolumeFilterPriv *priv;

    if (host == NULL) {
        return NULL;
    }

    /*
     * Lazy-open utility.library on the first instance. The compiler-
     * emitted UTILLIB stubs in VolumeApplyS16BE et al. read this
     * UtilityBase when (s * gain) runs, so it must be live before any
     * Push. utility.library is in the V37 ROM, well below our engine
     * minimum, so a failure here is treated as fatal.
     */
    if (VolumeUtilityRefCount == 0) {
        UtilityBase = (struct Library *)host->fh_OpenLibrary(
            (CONST_STRPTR)"utility.library", 37);
        if (UtilityBase == NULL) {
            return NULL;
        }
    }

    in = (struct FFInstance *)host->fh_Alloc(sizeof(struct FFInstance),
        MEMF_CLEAR | MEMF_ANY);
    if (in == NULL) {
        if (VolumeUtilityRefCount == 0 && UtilityBase != NULL) {
            host->fh_CloseLibrary((APTR)UtilityBase);
            UtilityBase = NULL;
        }
        return NULL;
    }

    priv = (struct VolumeFilterPriv *)host->fh_Alloc(
        sizeof(struct VolumeFilterPriv), MEMF_CLEAR | MEMF_ANY);
    if (priv == NULL) {
        host->fh_Free(in, sizeof(struct FFInstance));
        if (VolumeUtilityRefCount == 0 && UtilityBase != NULL) {
            host->fh_CloseLibrary((APTR)UtilityBase);
            UtilityBase = NULL;
        }
        return NULL;
    }

    priv->vp_Gain = VOLUME_UNITY;

    in->fi_Plugin = &VolumeFilterPlugin;
    in->fi_Host = host;
    in->fi_Private = priv;

    VolumeUtilityRefCount++;
    return in;
}

static LONG FF_PLUGIN_ENTRY
VolumeConfigure(struct FFInstance *inst, struct TagItem *tags)
{
    struct VolumeFilterPriv *priv;
    struct TagItem *t;

    if (inst == NULL || inst->fi_Private == NULL) {
        return -1;
    }
    priv = (struct VolumeFilterPriv *)inst->fi_Private;

    /*
     * Recognise both VOLT_Gain (filter-specific 16.16) and the
     * standard FFT_Volume (movie-wide 0..0x10000 envelope) so apps
     * can wire either tag to the gain. FFT_Volume is treated as a
     * 16.16 fraction where 0x10000 = unity; values larger than that
     * are accepted (boost) but clamping in VolumeApplyS16BE keeps
     * the samples in range.
     */
    if (tags != NULL) {
        for (t = tags; t->ti_Tag != TAG_DONE; t++) {
            if (t->ti_Tag == VOLT_Gain || t->ti_Tag == FFT_Volume) {
                priv->vp_Gain = (ULONG)t->ti_Data;
            }
        }
    }
    return 0;
}

static void
VolumeApplyS16BE(WORD *samples, ULONG count, ULONG gain)
{
    ULONG i;
    LONG s;

    for (i = 0; i < count; i++) {
        s = (LONG)samples[i];
        s = (s * (LONG)gain) >> 16;
        if (s > VOLUME_S16_MAX) s = VOLUME_S16_MAX;
        if (s < VOLUME_S16_MIN) s = VOLUME_S16_MIN;
        samples[i] = (WORD)s;
    }
}

static void
VolumeApplyS16LE(WORD *samples, ULONG count, ULONG gain)
{
    ULONG i;
    LONG s;
    UWORD v;

    for (i = 0; i < count; i++) {
        v = (UWORD)samples[i];
        s = (LONG)((WORD)((v >> 8) | (v << 8)));
        s = (s * (LONG)gain) >> 16;
        if (s > VOLUME_S16_MAX) s = VOLUME_S16_MAX;
        if (s < VOLUME_S16_MIN) s = VOLUME_S16_MIN;
        v = (UWORD)s;
        samples[i] = (WORD)((v >> 8) | (v << 8));
    }
}

static void
VolumeApplyS8(BYTE *samples, ULONG count, ULONG gain)
{
    ULONG i;
    LONG s;

    for (i = 0; i < count; i++) {
        s = (LONG)samples[i];
        s = (s * (LONG)gain) >> 16;
        if (s > VOLUME_S8_MAX) s = VOLUME_S8_MAX;
        if (s < VOLUME_S8_MIN) s = VOLUME_S8_MIN;
        samples[i] = (BYTE)s;
    }
}

static void
VolumeApplyU8(UBYTE *samples, ULONG count, ULONG gain)
{
    ULONG i;
    LONG s;

    for (i = 0; i < count; i++) {
        s = (LONG)samples[i] - 128;
        s = (s * (LONG)gain) >> 16;
        if (s > VOLUME_S8_MAX) s = VOLUME_S8_MAX;
        if (s < VOLUME_S8_MIN) s = VOLUME_S8_MIN;
        samples[i] = (UBYTE)(s + 128);
    }
}

static LONG FF_PLUGIN_ENTRY
VolumePush(struct FFInstance *inst, struct FFBuffer *buf)
{
    struct VolumeFilterPriv *priv;
    UWORD format;
    ULONG count;

    if (inst == NULL || inst->fi_Private == NULL || buf == NULL) {
        return -1;
    }
    priv = (struct VolumeFilterPriv *)inst->fi_Private;

    if (priv->vp_Gain == VOLUME_UNITY) {
        return 0;
    }
    if (buf->fb_Type != FFBT_PCM || buf->fb_Data == NULL ||
        buf->fb_Size == 0) {
        return 0;
    }

    format = buf->fb_Audio.af_Format;
    switch (format) {
        case FFAF_S16BE:
            count = buf->fb_Size / 2;
            VolumeApplyS16BE((WORD *)buf->fb_Data, count, priv->vp_Gain);
            break;
        case FFAF_S16LE:
            count = buf->fb_Size / 2;
            VolumeApplyS16LE((WORD *)buf->fb_Data, count, priv->vp_Gain);
            break;
        case FFAF_S8:
            count = buf->fb_Size;
            VolumeApplyS8((BYTE *)buf->fb_Data, count, priv->vp_Gain);
            break;
        case FFAF_U8:
            count = buf->fb_Size;
            VolumeApplyU8((UBYTE *)buf->fb_Data, count, priv->vp_Gain);
            break;
        default:
            break;
    }
    return 0;
}

static LONG FF_PLUGIN_ENTRY
VolumePull(struct FFInstance *inst, struct FFBuffer *buf)
{
    return VolumePush(inst, buf);
}

static void FF_PLUGIN_ENTRY
VolumeClose(struct FFInstance *inst)
{
    struct FFHost *host;
    struct VolumeFilterPriv *priv;

    if (inst == NULL) {
        return;
    }
    host = inst->fi_Host;
    priv = (struct VolumeFilterPriv *)inst->fi_Private;

    if (priv != NULL) {
        host->fh_Free(priv, sizeof(struct VolumeFilterPriv));
    }
    host->fh_Free(inst, sizeof(struct FFInstance));

    /*
     * Pair the lazy-open in VolumeOpen: the last surviving instance
     * releases utility.library so plugin unload does not leak a
     * library reference. UtilityBase is set to NULL afterwards so
     * any later inline-math call fails loudly rather than chasing a
     * stale pointer.
     */
    if (VolumeUtilityRefCount > 0) {
        VolumeUtilityRefCount--;
        if (VolumeUtilityRefCount == 0 && UtilityBase != NULL) {
            host->fh_CloseLibrary((APTR)UtilityBase);
            UtilityBase = NULL;
        }
    }
}
