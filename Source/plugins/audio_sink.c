/*
 * SPDX-License-Identifier: BSD-2-Clause
 * SPDX-FileCopyrightText: Copyright 2026 amigazen project
 *
 * Copyright (c) 2026, amigazen project
 * All rights reserved.
 */

/*
 * audio_sink.c - stock audio.device PCM sink.
 *
 * This sink is the baseline AmigaOS output path: it depends only on the
 * NDK audio.device API, so a default FastForward plugin set can make
 * audible sound without requiring the optional AHI developer package.
 *
 * The engine's PCM codec currently produces signed 16-bit big-endian
 * interleaved stereo. Paula's audio.device accepts signed 8-bit sample
 * arrays in chip RAM, one hardware channel per CMD_WRITE. We therefore
 * convert each incoming buffer into left/right signed-byte buffers,
 * allocate available Paula channels with OpenDevice(), then submit one
 * asynchronous CMD_WRITE per channel and wait for both to complete.
 */

#include <exec/types.h>
#include <exec/memory.h>
#include <exec/ports.h>
#include <exec/io.h>
#include <devices/audio.h>
#include <hardware/cia.h>

#include <proto/exec.h>
#include <proto/dos.h>

/*
 * amiga.lib's BeginIO() is the documented entry that passes an
 * IORequest straight to the device's BeginIO vector *without* first
 * clearing io_Flags. We need this exact behaviour for audio.device
 * CMD_WRITE: ADIOF_PERVOL has to survive into the device or
 * Paula's volume / period registers are not (re)loaded for the new
 * sample run. SendIO() does the equivalent of `io_Flags = 0` before
 * the same JSR -30(a6), which silently kills our volume and makes
 * the channel DMA at its last-known volume (zero on a freshly
 * allocated channel) - producing the "no audio, no error" mode we
 * were debugging. See amiga.lib/BeginIO in
 * SDK/NDK/NDK3.2R4/Autodocs/amiga_lib.doc and the ebMuse audio.c
 * reference shipped with this tree.
 */
#include <clib/alib_protos.h>

#include <libraries/ffplugin.h>
#include <libraries/fastforward.h>

#define FF_LOG_COMPONENT "audio.sink"
#include <fastforward/ff_log.h>

/* Log through the instance's host (never a cached static). */
#define AS_HOST(p) ((p)->as_Inst->fi_Host)

/*
 * SCOPTIONS sets UTILLIB, so SAS/C lowers every 32-bit multiply and
 * divide (period = AUDIO_SINK_CLOCK / rate, srcframe = i * inrate /
 * out_rate, the rate conversion in AudioSinkWrite ...) to inline
 * pragma calls into utility.library. Those pragma stubs always read a
 * global named UtilityBase, per the SAS/C developer documentation,
 * so we have to declare one here and keep it live for the duration
 * of any sink instance. utility.library is in V37 ROM, comfortably
 * below the engine minimum, so a failure to open it is fatal for the
 * sink. Mirrors the lazy-open/refcount pattern in volume.filter and
 * mpegaudio.demux.
 */
struct Library *UtilityBase = NULL;
static UWORD AudioSinkUtilityRefCount = 0;

#define AUDIO_SINK_ID          0x4002
#define AUDIO_SINK_CLOCK       3579545UL
#define AUDIO_SINK_MAX_RATE    22050UL
#define AUDIO_SINK_MIN_PERIOD  124UL
#define AUDIO_SINK_MAX_PERIOD  65535UL

/*
 * Output queue. Paula plays from chip RAM through CMD_WRITE requests
 * that audio.device queues per channel, so the sink keeps several
 * slots in flight: while one plays and another waits behind it, the
 * third is filled from the decoder. The previous version submitted one
 * chunk (about 21 ms) and WaitIO'd it before returning, so every
 * millisecond the decoder spent on the next frame was silence: that
 * was the "spluttering" on every file.
 *
 * A slot is AUDIO_SINK_SLOT_BYTES 8-bit samples per channel: 4096 at
 * 22050 Hz is about 186 ms, so with three slots up to ~370 ms is
 * queued ahead of the slot being filled. The sink only blocks when it
 * needs the oldest slot back, which is also when the clock is moved:
 * the end time of a slot is set as the media clock the moment that
 * slot finishes playing, as before.
 */
#define AUDIO_SINK_SLOTS       3
#define AUDIO_SINK_SLOT_BYTES  4096UL

struct AudioSinkPriv {
    struct MsgPort *as_Port;
    struct IOAudio *as_OpenIO;
    struct IOAudio *as_IO[AUDIO_SINK_SLOTS][2];   /* [slot][L/R] */
    BYTE           *as_Buf[2];   /* chip: SLOTS * SLOT_BYTES each */
    struct FFInstance *as_Inst;  /* for the clock */
    UBYTE           as_DeviceOpen;
    UBYTE           as_Channels;
    UBYTE           as_LeftUnit;
    UBYTE           as_RightUnit;
    UBYTE           as_FirstPushLogged;
    UBYTE           as_CurTimed;  /* the buffer being written has a ts */
    UBYTE           as_Busy[AUDIO_SINK_SLOTS];
    UBYTE           as_SlotTimed[AUDIO_SINK_SLOTS];
    UBYTE           as_FilterOff; /* we switched the audio filter off */
    ULONG           as_Fill;      /* slot being filled */
    ULONG           as_FillLen;   /* samples in it so far */
    ULONG           as_CurOut;    /* output frames of the current buffer */
    ULONG           as_Rate;
    ULONG           as_Volume;
    ULONG           as_TotalFrames;
    ULONG           as_TotalChunks;
    struct FFTime   as_CurTs;     /* timestamp of the buffer being written */
    struct FFTime   as_SlotEnd[AUDIO_SINK_SLOTS];
};

const UBYTE version[] =
    "$VER: audio.sink 0.1 (FastForward)";

static LONG FF_PLUGIN_ENTRY AudioSinkProbe(struct FFHost *host,
    struct FFProbe *probe);
static struct FFInstance *FF_PLUGIN_ENTRY AudioSinkOpen(struct FFHost *host);
static LONG FF_PLUGIN_ENTRY AudioSinkConfigure(struct FFInstance *inst,
    struct TagItem *tags);
static LONG FF_PLUGIN_ENTRY AudioSinkPush(struct FFInstance *inst,
    struct FFBuffer *buf);
static void FF_PLUGIN_ENTRY AudioSinkClose(struct FFInstance *inst);

static LONG AudioSinkInit(struct AudioSinkPriv *priv, ULONG rate);
static void AudioSinkShutdown(struct AudioSinkPriv *priv);
static void AudioSinkDrain(struct AudioSinkPriv *priv);
static LONG AudioSinkWrite(struct AudioSinkPriv *priv, struct FFBuffer *buf);
static UBYTE AudioSinkFirstUnit(UBYTE mask);
static UBYTE AudioSinkSecondUnit(UBYTE mask, UBYTE first);
static UWORD AudioSinkPeriod(ULONG rate);
static ULONG AudioSinkOutputRate(ULONG rate);
static BYTE AudioSinkPcm16ToPaula8(WORD sample);

struct FFPlugin AudioSinkPlugin = {
    FF_PLUGIN_HEADER("org.amigazen.audio.sink", FFK_SINK,
                     FFC_AUDIO | FFC_REENTRANT, 0, 1),
    "audio.device Paula audio sink",
    NULL,
    AudioSinkProbe, AudioSinkOpen, AudioSinkConfigure,
    AudioSinkPush, NULL, AudioSinkClose,
    NULL, NULL, NULL, NULL
};

static LONG FF_PLUGIN_ENTRY
AudioSinkProbe(struct FFHost *host, struct FFProbe *probe)
{
    (void)probe;

    FF_PTRACE((host, "Probe -> 50"));
    return 50;
}

static struct FFInstance *FF_PLUGIN_ENTRY
AudioSinkOpen(struct FFHost *host)
{
    struct FFInstance *in;
    struct AudioSinkPriv *priv;

    if (host == NULL) {
        return NULL;
    }

    /*
     * Lazy-open utility.library on the first instance: the SAS/C
     * UTILLIB stubs that implement our 32-bit math operations read
     * UtilityBase synchronously, so it must be live before any code
     * path in this plugin runs. Reusing fh_OpenLibrary keeps the
     * library reference attributable to fastforward.library's own
     * library context for symmetry with the engine's other opens.
     */
    if (AudioSinkUtilityRefCount == 0) {
        UtilityBase = (struct Library *)host->fh_OpenLibrary(
            (CONST_STRPTR)"utility.library", 37);
        if (UtilityBase == NULL) {
            return NULL;
        }
    }

    in = (struct FFInstance *)host->fh_Alloc(sizeof(struct FFInstance),
        MEMF_CLEAR | MEMF_ANY);
    if (in == NULL) {
        if (AudioSinkUtilityRefCount == 0 && UtilityBase != NULL) {
            host->fh_CloseLibrary((APTR)UtilityBase);
            UtilityBase = NULL;
        }
        return NULL;
    }

    priv = (struct AudioSinkPriv *)host->fh_Alloc(
        sizeof(struct AudioSinkPriv), MEMF_CLEAR | MEMF_ANY);
    if (priv == NULL) {
        host->fh_Free(in, sizeof(struct FFInstance));
        if (AudioSinkUtilityRefCount == 0 && UtilityBase != NULL) {
            host->fh_CloseLibrary((APTR)UtilityBase);
            UtilityBase = NULL;
        }
        return NULL;
    }

    priv->as_Volume = 0x10000UL;

    in->fi_Host = host;
    in->fi_Plugin = &AudioSinkPlugin;
    in->fi_Private = priv;
    priv->as_Inst = in;

    AudioSinkUtilityRefCount++;

    FF_PTRACE((host, "Open inst=%lx priv=%lx", (ULONG)in, (ULONG)priv));
    return in;
}

static LONG FF_PLUGIN_ENTRY
AudioSinkConfigure(struct FFInstance *inst, struct TagItem *tags)
{
    struct AudioSinkPriv *priv;
    struct TagItem *t;

    if (inst == NULL || inst->fi_Private == NULL) {
        return -1;
    }

    priv = (struct AudioSinkPriv *)inst->fi_Private;
    if (tags == NULL) {
        return 0;
    }

    for (t = tags; t->ti_Tag != TAG_DONE; t++) {
        if (t->ti_Tag == FFT_Volume) {
            priv->as_Volume = t->ti_Data;
        } else if (t->ti_Tag == FFT_AudioSinkMaxRate && t->ti_Data != 0) {
            /* Paula output is resampled to at most this rate anyway. */
            *(ULONG *)t->ti_Data = AUDIO_SINK_MAX_RATE;
        } else if (t->ti_Tag == FFT_AudioSinkMaxChannels &&
            t->ti_Data != 0) {
            *(ULONG *)t->ti_Data = 2;
        }
    }

    FFPLogDebug(inst->fi_Host, "Configure volume=%lx",
        (ULONG)priv->as_Volume);
    return 0;
}

static UBYTE
AudioSinkFirstUnit(UBYTE mask)
{
    UBYTE bit;

    for (bit = 0; bit < ADHARD_CHANNELS; bit++) {
        if ((mask & (1 << bit)) != 0) {
            return (UBYTE)(1 << bit);
        }
    }

    return 0;
}

static UBYTE
AudioSinkSecondUnit(UBYTE mask, UBYTE first)
{
    UBYTE bit;
    UBYTE unit;

    for (bit = 0; bit < ADHARD_CHANNELS; bit++) {
        unit = (UBYTE)(1 << bit);
        if ((mask & unit) != 0 && unit != first) {
            return unit;
        }
    }

    return 0;
}

static ULONG
AudioSinkOutputRate(ULONG rate)
{
    if (rate == 0) {
        return AUDIO_SINK_MAX_RATE;
    }
    if (rate > AUDIO_SINK_MAX_RATE) {
        return AUDIO_SINK_MAX_RATE;
    }
    return rate;
}

static UWORD
AudioSinkPeriod(ULONG rate)
{
    ULONG period;

    if (rate == 0) {
        rate = AUDIO_SINK_MAX_RATE;
    }

    period = AUDIO_SINK_CLOCK / rate;
    if (period < AUDIO_SINK_MIN_PERIOD) {
        period = AUDIO_SINK_MIN_PERIOD;
    }
    if (period > AUDIO_SINK_MAX_PERIOD) {
        period = AUDIO_SINK_MAX_PERIOD;
    }

    return (UWORD)period;
}

static BYTE
AudioSinkPcm16ToPaula8(WORD sample)
{
    /*
     * Paula's CMD_WRITE consumes signed 8-bit PCM, so we map a
     * signed 16-bit codec sample by taking its high byte (an
     * arithmetic >> 8 on the signed WORD). This is the mathematically
     * correct conversion - sign-extended divide-by-256 - and trusts
     * Paula's own ioa_Volume to scale the result. A previous revision
     * applied a software 4x gain here to "fix" a silence bug, but the
     * real cause was SendIO() clearing ADIOF_PERVOL: see the comment
     * above the alib_protos.h include and the CMD_WRITE submission
     * site. With BeginIO() preserving ADIOF_PERVOL the channel
     * volume is reloaded every chunk, so straight >> 8 reaches Paula
     * audibly without any pre-clipping risk.
     */
    return (BYTE)(sample >> 8);
}

/*
 * Paula's audio low-pass filter is switched by CIA-A port A bit 1
 * (CIAB_LED, the power LED): 0 = filter on (LED bright), 1 = off.
 * The filter (about 3-5 kHz on most models) muffles anything decoded at
 * normal rates, so it is turned off while the sink owns the channels
 * and put back as found when it lets go. Only the one bit is touched,
 * with interrupts off so the read-modify-write cannot race other users
 * of the port.
 */
#define AUDIO_SINK_CIAA_PRA ((volatile UBYTE *)0xBFE001UL)

static void
AudioSinkFilterOff(struct AudioSinkPriv *priv)
{
    if (priv->as_FilterOff) {
        return;
    }
    Disable();
    if ((*AUDIO_SINK_CIAA_PRA & CIAF_LED) == 0) {
        *AUDIO_SINK_CIAA_PRA |= CIAF_LED;
        priv->as_FilterOff = 1;
    }
    Enable();
}

static void
AudioSinkFilterRestore(struct AudioSinkPriv *priv)
{
    if (!priv->as_FilterOff) {
        return;
    }
    Disable();
    *AUDIO_SINK_CIAA_PRA &= (UBYTE)~CIAF_LED;
    Enable();
    priv->as_FilterOff = 0;
}

static LONG
AudioSinkInit(struct AudioSinkPriv *priv, ULONG rate)
{
    UBYTE allocs[6];
    UBYTE unitmask;
    ULONG k;
    ULONG c;
    struct IOAudio *io;

    if (priv == NULL) {
        return -1;
    }
    if (priv->as_DeviceOpen != 0) {
        return 0;
    }

    priv->as_Port = CreateMsgPort();
    if (priv->as_Port == NULL) {
        return -1;
    }

    priv->as_OpenIO = (struct IOAudio *)CreateIORequest(priv->as_Port,
        sizeof(struct IOAudio));
    if (priv->as_OpenIO == NULL) {
        AudioSinkShutdown(priv);
        return -1;
    }
    for (k = 0; k < AUDIO_SINK_SLOTS; k++) {
        for (c = 0; c < 2; c++) {
            priv->as_IO[k][c] = (struct IOAudio *)CreateIORequest(
                priv->as_Port, sizeof(struct IOAudio));
            if (priv->as_IO[k][c] == NULL) {
                AudioSinkShutdown(priv);
                return -1;
            }
        }
    }

    /*
     * Prefer common left/right pairs first, then fall back to any single
     * Paula channel so playback still works when the system is busy.
     */
    allocs[0] = 0x03;
    allocs[1] = 0x0c;
    allocs[2] = 0x05;
    allocs[3] = 0x0a;
    allocs[4] = 0x01;
    allocs[5] = 0x02;

    priv->as_OpenIO->ioa_Request.io_Message.mn_Node.ln_Pri = 0;
    priv->as_OpenIO->ioa_Request.io_Message.mn_ReplyPort = priv->as_Port;
    priv->as_OpenIO->ioa_Data = allocs;
    priv->as_OpenIO->ioa_Length = sizeof(allocs);
    priv->as_OpenIO->ioa_AllocKey = 0;

    if (OpenDevice(AUDIONAME, 0, (struct IORequest *)priv->as_OpenIO,
            0) != 0) {
        FFPLogError(AS_HOST(priv), "OpenDevice(audio.device) failed"
            " - another app holds Paula?");
        AudioSinkShutdown(priv);
        return -1;
    }

    priv->as_DeviceOpen = 1;
    AudioSinkFilterOff(priv);
    /*
     * audio.device returns the allocated channel bit map in io_Unit.
     * That field is declared as struct Unit *, but for audio.device
     * specifically it is reinterpreted as a UBYTE bit mask (bits 0..3
     * for channels 0..3). See audio.doc / ADCMD_ALLOCATE OUTPUTS.
     */
    unitmask = (UBYTE)(ULONG)priv->as_OpenIO->ioa_Request.io_Unit;
    FFPLogDebug(AS_HOST(priv), "OpenDevice ok unitmask=%lx"
        " allocKey=%lx io_Device=%lx",
        (ULONG)unitmask,
        (ULONG)priv->as_OpenIO->ioa_AllocKey,
        (ULONG)priv->as_OpenIO->ioa_Request.io_Device);

    priv->as_LeftUnit = AudioSinkFirstUnit(unitmask);
    priv->as_RightUnit = AudioSinkSecondUnit(unitmask, priv->as_LeftUnit);
    priv->as_Channels = (priv->as_RightUnit != 0) ? 2 : 1;
    priv->as_Rate = AudioSinkOutputRate(rate);

    /*
     * Do not use structure assignment here. SAS/C 6.55 can lower that
     * to the private __CXAMEMCPY helper in sc.lib, and LoadSeg plugins
     * deliberately do not link the C runtime. Copy only the fields a
     * CMD_WRITE request actually needs from the OpenDevice() request.
     */
    for (k = 0; k < AUDIO_SINK_SLOTS; k++) {
        for (c = 0; c < 2; c++) {
            io = priv->as_IO[k][c];
            io->ioa_Request.io_Device =
                priv->as_OpenIO->ioa_Request.io_Device;
            io->ioa_AllocKey = priv->as_OpenIO->ioa_AllocKey;
            io->ioa_Request.io_Message.mn_ReplyPort = priv->as_Port;
        }
        priv->as_Busy[k] = 0;
        priv->as_SlotTimed[k] = 0;
    }
    priv->as_Fill = 0;
    priv->as_FillLen = 0;

    /*
     * Chip-RAM sample buffers, allocated once: one block per channel
     * holding every slot.
     */
    priv->as_Buf[0] = (BYTE *)AllocVec(AUDIO_SINK_SLOTS *
        AUDIO_SINK_SLOT_BYTES, MEMF_CHIP | MEMF_PUBLIC | MEMF_CLEAR);
    priv->as_Buf[1] = (BYTE *)AllocVec(AUDIO_SINK_SLOTS *
        AUDIO_SINK_SLOT_BYTES, MEMF_CHIP | MEMF_PUBLIC | MEMF_CLEAR);
    if (priv->as_Buf[0] == NULL || priv->as_Buf[1] == NULL) {
        FFPLogError(AS_HOST(priv), "chip-RAM AllocVec failed size=%lu",
            (ULONG)(AUDIO_SINK_SLOTS * AUDIO_SINK_SLOT_BYTES));
        AudioSinkShutdown(priv);
        return -1;
    }

    FFPLogDebug(AS_HOST(priv), "Init rate=%lu chans=%lu"
        " unitL=%lx unitR=%lx",
        priv->as_Rate, (ULONG)priv->as_Channels,
        (ULONG)priv->as_LeftUnit, (ULONG)priv->as_RightUnit);
    FFPLogDebug(AS_HOST(priv), "Init volume=%lu paula=%lu"
        " filteroff=%lu",
        priv->as_Volume, (ULONG)((priv->as_Volume >> 10) > 64 ? 64 :
        (priv->as_Volume >> 10)), (ULONG)priv->as_FilterOff);
    return 0;
}

/* Wait for slot k to finish playing, then move the clock to its end. */
static void
AudioSinkSlotDone(struct AudioSinkPriv *priv, ULONG k)
{
    struct FFHost *host;

    if (!priv->as_Busy[k]) {
        return;
    }
    WaitIO((struct IORequest *)priv->as_IO[k][0]);
    if (priv->as_Channels > 1) {
        WaitIO((struct IORequest *)priv->as_IO[k][1]);
    }
    priv->as_Busy[k] = 0;
    if (priv->as_SlotTimed[k] && priv->as_Inst != NULL &&
        priv->as_Inst->fi_Clock != NULL) {
        host = priv->as_Inst->fi_Host;
        if (host != NULL && host->fh_SetClockTime != NULL) {
            host->fh_SetClockTime(host, priv->as_Inst->fi_Clock,
                &priv->as_SlotEnd[k]);
        }
    }
}

/*
 * Queue the slot being filled (if it has anything in it) and make the
 * next one ready, waiting for it to drain if it is still queued.
 * lastOut is the index, in the current buffer's output frames, one
 * past the last frame written: the slot's end time is the buffer's
 * timestamp plus that much.
 */
static void
AudioSinkSubmit(struct AudioSinkPriv *priv, ULONG lastOut)
{
    ULONG k;
    ULONG c;
    ULONG volume;
    UWORD period;
    struct IOAudio *io;
    struct FFHost *host;

    k = priv->as_Fill;
    if (priv->as_FillLen == 0) {
        return;
    }
    priv->as_SlotTimed[k] = 0;
    host = (priv->as_Inst != NULL) ? priv->as_Inst->fi_Host : NULL;
    if (priv->as_CurTimed && host != NULL && host->fh_MulDivTime != NULL &&
        priv->as_Rate > 0) {
        struct FFTime span;

        FFTIME_SET_USEC(&span, lastOut);
        host->fh_MulDivTime(&span, &span, FF_USEC_PER_SEC, priv->as_Rate);
        FFTIME_ADD(&priv->as_SlotEnd[k], &priv->as_CurTs, &span);
        priv->as_SlotTimed[k] = 1;
    }

    period = AudioSinkPeriod(priv->as_Rate);
    volume = (priv->as_Volume >> 10);
    if (volume > 64) {
        volume = 64;
    }
    for (c = 0; c < priv->as_Channels; c++) {
        io = priv->as_IO[k][c];
        io->ioa_Request.io_Message.mn_ReplyPort = priv->as_Port;
        io->ioa_Request.io_Command = CMD_WRITE;
        /*
         * BeginIO() rather than SendIO(): SendIO() clears io_Flags and
         * with it ADIOF_PERVOL, leaving Paula at the channel's last
         * volume (zero on a fresh channel).
         */
        io->ioa_Request.io_Flags = ADIOF_PERVOL;
        io->ioa_Request.io_Unit = (struct Unit *)(ULONG)
            (c == 0 ? priv->as_LeftUnit : priv->as_RightUnit);
        io->ioa_Data = (UBYTE *)(priv->as_Buf[c] + k * AUDIO_SINK_SLOT_BYTES);
        io->ioa_Length = priv->as_FillLen;
        io->ioa_Period = period;
        io->ioa_Volume = (UWORD)volume;
        io->ioa_Cycles = 1;
    }
    if (priv->as_TotalChunks == 0) {
        FFPLogDebug(AS_HOST(priv), "first CMD_WRITE unit=%lx"
            " period=%lu volume=%lu len=%lu",
            (ULONG)priv->as_LeftUnit, (ULONG)period, volume,
            priv->as_FillLen);
    }
    if (priv->as_Channels > 1) {
        BeginIO((struct IORequest *)priv->as_IO[k][1]);
    }
    BeginIO((struct IORequest *)priv->as_IO[k][0]);
    priv->as_Busy[k] = 1;
    priv->as_TotalFrames += priv->as_FillLen;
    priv->as_TotalChunks++;

    priv->as_Fill = (k + 1) % AUDIO_SINK_SLOTS;
    priv->as_FillLen = 0;
    AudioSinkSlotDone(priv, priv->as_Fill);
}

/* Let everything queued play out (EOF). */
static void
AudioSinkDrain(struct AudioSinkPriv *priv)
{
    ULONG i;

    if (priv->as_DeviceOpen == 0) {
        return;
    }
    AudioSinkSubmit(priv, priv->as_CurOut);
    for (i = 0; i < AUDIO_SINK_SLOTS; i++) {
        AudioSinkSlotDone(priv, (priv->as_Fill + i) % AUDIO_SINK_SLOTS);
    }
}

static void
AudioSinkShutdown(struct AudioSinkPriv *priv)
{
    ULONG k;
    ULONG c;

    if (priv == NULL) {
        return;
    }

    /* Stop anything still queued before its chip RAM goes away. */
    for (k = 0; k < AUDIO_SINK_SLOTS; k++) {
        if (priv->as_Busy[k]) {
            for (c = 0; c < priv->as_Channels; c++) {
                AbortIO((struct IORequest *)priv->as_IO[k][c]);
                WaitIO((struct IORequest *)priv->as_IO[k][c]);
            }
            priv->as_Busy[k] = 0;
        }
    }
    priv->as_FillLen = 0;

    if (priv->as_DeviceOpen != 0 && priv->as_OpenIO != NULL) {
        CloseDevice((struct IORequest *)priv->as_OpenIO);
        priv->as_DeviceOpen = 0;
    }
    AudioSinkFilterRestore(priv);

    for (k = 0; k < AUDIO_SINK_SLOTS; k++) {
        for (c = 0; c < 2; c++) {
            if (priv->as_IO[k][c] != NULL) {
                DeleteIORequest((struct IORequest *)priv->as_IO[k][c]);
                priv->as_IO[k][c] = NULL;
            }
        }
    }
    if (priv->as_OpenIO != NULL) {
        DeleteIORequest((struct IORequest *)priv->as_OpenIO);
        priv->as_OpenIO = NULL;
    }
    if (priv->as_Port != NULL) {
        DeleteMsgPort(priv->as_Port);
        priv->as_Port = NULL;
    }
    for (c = 0; c < 2; c++) {
        if (priv->as_Buf[c] != NULL) {
            FreeVec(priv->as_Buf[c]);
            priv->as_Buf[c] = NULL;
        }
    }
}

static LONG
AudioSinkWrite(struct AudioSinkPriv *priv, struct FFBuffer *buf)
{
    ULONG inframes;
    ULONG outframes;
    ULONG o;
    ULONG inrate;
    ULONG rate;
    ULONG step;
    ULONG stride;
    ULONG acc;
    ULONG srcframe;
    ULONG chans;
    const UBYTE *src;
    const UBYTE *s;
    BYTE *left;
    BYTE *right;
    WORD lsample;
    WORD rsample;

    if (priv == NULL || buf == NULL || buf->fb_Data == NULL) {
        return -1;
    }
    if (buf->fb_Audio.af_Format != FFAF_S16BE ||
        buf->fb_Audio.af_Channels < 1 || buf->fb_Audio.af_Bits != 16) {
        FFPLogWarn(AS_HOST(priv), "Write rejected"
            " af_Format=%lu af_Channels=%lu af_Bits=%lu"
            " (need S16BE/1+/16)",
            (ULONG)buf->fb_Audio.af_Format,
            (ULONG)buf->fb_Audio.af_Channels,
            (ULONG)buf->fb_Audio.af_Bits);
        return 0;
    }

    inrate = buf->fb_Audio.af_SampleRate;
    if (inrate == 0) {
        inrate = AUDIO_SINK_MAX_RATE;
    }

    rate = AudioSinkOutputRate(inrate);
    if (priv->as_DeviceOpen == 0) {
        if (AudioSinkInit(priv, rate) < 0) {
            return -1;
        }
    }
    if (priv->as_Buf[0] == NULL || priv->as_Buf[1] == NULL) {
        return -1;
    }

    chans = buf->fb_Audio.af_Channels;
    stride = chans * 2UL;
    inframes = buf->fb_Size / stride;
    if (inframes == 0) {
        return 0;
    }
    outframes = (inframes * priv->as_Rate) / inrate;
    if (outframes == 0) {
        outframes = 1;
    }
    if (priv->as_FirstPushLogged == 0) {
        FFPLogDebug(AS_HOST(priv), "first Push fb_Size=%lu"
            " inrate=%lu inframes=%lu outframes=%lu",
            buf->fb_Size, inrate, inframes, outframes);
        priv->as_FirstPushLogged = 1;
    }

    priv->as_CurTimed = (UBYTE)!FFTIME_IS_NONE(&buf->fb_Timestamp);
    FFTIME_COPY(&priv->as_CurTs, &buf->fb_Timestamp);

    /*
     * Nearest-sample rate conversion with a 16.16 step instead of a
     * divide per sample (each one a utility.library call on 68020).
     */
    if (inrate < 65536UL) {
        step = (inrate << 16) / priv->as_Rate;
    } else {
        step = ((inrate << 8) / priv->as_Rate) << 8;
    }
    priv->as_CurOut = outframes;
    acc = 0;
    src = (const UBYTE *)buf->fb_Data;
    left = priv->as_Buf[0] + priv->as_Fill * AUDIO_SINK_SLOT_BYTES;
    right = priv->as_Buf[1] + priv->as_Fill * AUDIO_SINK_SLOT_BYTES;
    for (o = 0; o < outframes; o++) {
        srcframe = acc >> 16;
        if (srcframe >= inframes) {
            srcframe = inframes - 1;
        }
        acc += step;
        s = src + srcframe * stride;
        lsample = (WORD)(((UWORD)s[0] << 8) | (UWORD)s[1]);
        rsample = (chans > 1) ? (WORD)(((UWORD)s[2] << 8) | (UWORD)s[3]) :
            lsample;
        if (priv->as_Channels > 1) {
            left[priv->as_FillLen] = AudioSinkPcm16ToPaula8(lsample);
            right[priv->as_FillLen] = AudioSinkPcm16ToPaula8(rsample);
        } else {
            left[priv->as_FillLen] = AudioSinkPcm16ToPaula8(
                (WORD)(((LONG)lsample + (LONG)rsample) >> 1));
        }
        priv->as_FillLen++;
        if (priv->as_FillLen >= AUDIO_SINK_SLOT_BYTES) {
            AudioSinkSubmit(priv, o + 1);
            left = priv->as_Buf[0] + priv->as_Fill * AUDIO_SINK_SLOT_BYTES;
            right = priv->as_Buf[1] + priv->as_Fill * AUDIO_SINK_SLOT_BYTES;
        }
    }
    return 0;
}
static LONG FF_PLUGIN_ENTRY
AudioSinkPush(struct FFInstance *inst, struct FFBuffer *buf)
{
    struct AudioSinkPriv *priv;
    LONG err;

    if (inst == NULL || inst->fi_Private == NULL || buf == NULL) {
        return -1;
    }

    priv = (struct AudioSinkPriv *)inst->fi_Private;

    if ((buf->fb_Flags & FFBF_EOF) != 0) {
        FFPLogDebug(inst->fi_Host, "EOF received"
            " totalChunks=%lu totalFrames=%lu",
            priv->as_TotalChunks, priv->as_TotalFrames);
        AudioSinkDrain(priv);
        AudioSinkShutdown(priv);
        return 0;
    }
    if (buf->fb_Type != FFBT_PCM || buf->fb_Size == 0) {
        FF_PTRACE((inst->fi_Host, "ignoring non-PCM fb_Type=%lu fb_Size=%lu",
            (ULONG)buf->fb_Type, buf->fb_Size));
        return 0;
    }

    /* The clock moves as each queued slot finishes (AudioSinkSlotDone). */
    err = AudioSinkWrite(priv, buf);
    return err;
}

static void FF_PLUGIN_ENTRY
AudioSinkClose(struct FFInstance *inst)
{
    struct AudioSinkPriv *priv;
    struct FFHost *host;

    if (inst == NULL || inst->fi_Private == NULL) {
        return;
    }

    host = inst->fi_Host;
    priv = (struct AudioSinkPriv *)inst->fi_Private;

    FFPLogDebug(host, "Close chunks=%lu frames=%lu",
        priv->as_TotalChunks, priv->as_TotalFrames);
    AudioSinkShutdown(priv);
    host->fh_Free(priv, sizeof(struct AudioSinkPriv));
    host->fh_Free(inst, sizeof(struct FFInstance));

    /*
     * Pair the lazy-open in AudioSinkOpen: the last surviving instance
     * releases utility.library so plugin unload does not leak a
     * library reference. UtilityBase is set to NULL afterwards so any
     * later inline-math call fails loudly rather than chasing a stale
     * pointer.
     */
    if (AudioSinkUtilityRefCount > 0) {
        AudioSinkUtilityRefCount--;
        if (AudioSinkUtilityRefCount == 0 && UtilityBase != NULL) {
            host->fh_CloseLibrary((APTR)UtilityBase);
            UtilityBase = NULL;
        }
    }
}
