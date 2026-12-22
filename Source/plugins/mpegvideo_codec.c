/*
 * SPDX-License-Identifier: BSD-2-Clause
 * SPDX-FileCopyrightText: Copyright 2026 amigazen project
 *
 * mpegvideo_codec.c - MPEG-1/2 video decoder FastForward plugin
 *
 * Decodes through the MpvDecoder* API (mpegvideo_dec.h): the MSSG core
 * as 68k code (mpegvideo_adapter.c) in the native build, or as a WARP
 * Wasm kernel (mpegvideo_warp.c) in plugins/wasm/mpegvideo.codec. This
 * file is the same object in both.
 */

#include <exec/types.h>
#include <exec/memory.h>
#include <exec/execbase.h>
#include <proto/exec.h>
#include <proto/utility.h>

#include <libraries/ffplugin.h>
#include <fastforward/ff_string.h>
#include "mpegvideo_dec.h"

/* Elementary-stream reassembly queue: grown on demand up to the cap. */
#define MPV_Q_INITIAL   65536UL
#define MPV_Q_MAX       (2UL * 1024UL * 1024UL)

struct MpvCodecPriv {
    struct FFVideoFormat  cp_In;
    UBYTE                 cp_HaveFormat;
    UBYTE                 cp_DecInited;
    UBYTE                 cp_Eof;
    UBYTE                 cp_Flushed;
    UBYTE                 cp_TsSet;
    UBYTE                 cp_Hurry;   /* last packet had FFBF_HURRY */
    UBYTE                 cp_Pad[2];
    UBYTE                *cp_Q;
    ULONG                 cp_QCap;
    ULONG                 cp_QLen;
    ULONG                 cp_QPos;
    UBYTE                *cp_Out;
    ULONG                 cp_OutCap;
    ULONG                 cp_Width;
    ULONG                 cp_Height;
    struct FFTime         cp_NextTs;
};

/* Frame period in microseconds by MPEG frame_rate_code (1..8). */
static const ULONG MpvFramePeriod[9] = {
    40000UL, 41708UL, 41667UL, 40000UL, 33367UL,
    33333UL, 20000UL, 16683UL, 16667UL
};

struct Library *UtilityBase = NULL;
static UWORD MpvUtilityRefCount = 0;

static CONST_STRPTR MpvCodecTypes[] = {
    "mpgv",
    "mpg1",
    "mpg2",
    "MPEG",
    NULL
};

const UBYTE version[] =
    "$VER: mpegvideo.codec 0.1 (FastForward)";

static LONG FF_PLUGIN_ENTRY MpvCodecProbe(struct FFHost *host,
    struct FFProbe *probe);
static struct FFInstance *FF_PLUGIN_ENTRY MpvCodecOpen(struct FFHost *host);
static LONG FF_PLUGIN_ENTRY MpvCodecPush(struct FFInstance *inst,
    struct FFBuffer *buf);
static LONG FF_PLUGIN_ENTRY MpvCodecPull(struct FFInstance *inst,
    struct FFBuffer *buf);
static void FF_PLUGIN_ENTRY MpvCodecClose(struct FFInstance *inst);

struct FFPlugin MpvCodecPlugin = {
    FF_PLUGIN_HEADER("org.amigazen.mpegvideo.codec", FFK_CODEC,
                     FFC_VIDEO | FFC_DRAIN, 0, 1),
    "MPEG-1/2 video decoder",
    MpvCodecTypes,
    MpvCodecProbe, MpvCodecOpen, NULL,
    MpvCodecPush, MpvCodecPull, MpvCodecClose,
    NULL, NULL, NULL, NULL
};

static LONG FF_PLUGIN_ENTRY
MpvCodecProbe(struct FFHost *host, struct FFProbe *probe)
{
    (void)host;
    (void)probe;
    return 0;
}

static struct FFInstance *FF_PLUGIN_ENTRY
MpvCodecOpen(struct FFHost *host)
{
    struct FFInstance *in;
    struct MpvCodecPriv *priv;

    if (host == NULL) {
        return NULL;
    }
#if defined(_M68020) || defined(_M68030) || defined(_M68040) || \
    defined(_M68060)
    /* Built with MPVCPU=CPU=68020 (see smakefile): needs a 68020+. */
    if (((*(struct ExecBase **)4L)->AttnFlags & AFF_68020) == 0) {
        return NULL;
    }
#endif

    if (MpvUtilityRefCount == 0) {
        UtilityBase = (struct Library *)host->fh_OpenLibrary(
            (CONST_STRPTR)"utility.library", 37);
        if (UtilityBase == NULL) {
            return NULL;
        }
    }

    in = (struct FFInstance *)host->fh_Alloc(sizeof(struct FFInstance),
        MEMF_CLEAR | MEMF_ANY);
    if (in == NULL) {
        if (MpvUtilityRefCount == 0 && UtilityBase != NULL) {
            host->fh_CloseLibrary((APTR)UtilityBase);
            UtilityBase = NULL;
        }
        return NULL;
    }

    priv = (struct MpvCodecPriv *)host->fh_Alloc(sizeof(struct MpvCodecPriv),
        MEMF_CLEAR | MEMF_ANY);
    if (priv == NULL) {
        host->fh_Free(in, sizeof(struct FFInstance));
        if (MpvUtilityRefCount == 0 && UtilityBase != NULL) {
            host->fh_CloseLibrary((APTR)UtilityBase);
            UtilityBase = NULL;
        }
        return NULL;
    }

    /*
     * Start the decoder now, so that a Wasm build without warp.library
     * fails Open (and says why in the log) instead of every Push.
     */
    if (MpvDecoderInit(host) != 0) {
        host->fh_Free(priv, sizeof(struct MpvCodecPriv));
        host->fh_Free(in, sizeof(struct FFInstance));
        if (MpvUtilityRefCount == 0 && UtilityBase != NULL) {
            host->fh_CloseLibrary((APTR)UtilityBase);
            UtilityBase = NULL;
        }
        return NULL;
    }
    priv->cp_DecInited = 1;

    in->fi_Plugin = &MpvCodecPlugin;
    in->fi_Host = host;
    in->fi_Private = priv;
    MpvUtilityRefCount++;
    return in;
}

/*
 * Locate the next whole picture in the queue: from the read position
 * (which may carry sequence / GOP headers) through the picture start
 * code (00 00 01 00) up to the next picture, GOP, sequence header or
 * sequence end code. At EOF the rest of the queue is the last unit.
 * Returns 1 and sets *end when a unit is available.
 */
static int
MpvFindUnit(struct MpvCodecPriv *priv, ULONG *end)
{
    const UBYTE *q;
    ULONG i;
    ULONG n;
    ULONG pic;
    UBYTE c;

    q = priv->cp_Q;
    n = priv->cp_QLen;
    if (q == NULL || priv->cp_QPos + 4UL > n) {
        return 0;
    }
    pic = n;
    for (i = priv->cp_QPos; i + 4UL <= n; i++) {
        if (q[i] == 0 && q[i + 1] == 0 && q[i + 2] == 1 && q[i + 3] == 0) {
            pic = i;
            break;
        }
    }
    if (pic == n) {
        return 0;
    }
    for (i = pic + 4UL; i + 4UL <= n; i++) {
        if (q[i] == 0 && q[i + 1] == 0 && q[i + 2] == 1) {
            c = q[i + 3];
            if (c == 0x00 || c == 0xB3 || c == 0xB8 || c == 0xB7) {
                *end = i;
                return 1;
            }
        }
    }
    if (priv->cp_Eof != 0) {
        *end = n;
        return 1;
    }
    return 0;
}

static void
MpvQueueReset(struct MpvCodecPriv *priv)
{
    priv->cp_QLen = 0;
    priv->cp_QPos = 0;
    priv->cp_Eof = 0;
    priv->cp_Flushed = 0;
    priv->cp_TsSet = 0;
}

static int
MpvQueueAppend(struct FFHost *host, struct MpvCodecPriv *priv,
    const UBYTE *data, ULONG len)
{
    ULONG keep;
    ULONG i;
    ULONG cap;
    UBYTE *nq;

    /* Compact: drop what has been consumed. */
    if (priv->cp_QPos > 0) {
        keep = priv->cp_QLen - priv->cp_QPos;
        for (i = 0; i < keep; i++) {
            priv->cp_Q[i] = priv->cp_Q[priv->cp_QPos + i];
        }
        priv->cp_QLen = keep;
        priv->cp_QPos = 0;
    }
    if (priv->cp_QLen + len > priv->cp_QCap) {
        cap = (priv->cp_QCap != 0) ? priv->cp_QCap : MPV_Q_INITIAL;
        while (cap < priv->cp_QLen + len) {
            cap <<= 1;
        }
        if (cap > MPV_Q_MAX) {
            /* No picture boundary in 2 MB: not decodable, start over. */
            priv->cp_QLen = 0;
            if (len > priv->cp_QCap) {
                return -1;
            }
        } else {
            nq = (UBYTE *)host->fh_Alloc(cap, MEMF_ANY);
            if (nq == NULL) {
                return -1;
            }
            if (priv->cp_Q != NULL) {
                FFCopyBytes(priv->cp_Q, nq, priv->cp_QLen);
                host->fh_Free(priv->cp_Q, priv->cp_QCap);
            }
            priv->cp_Q = nq;
            priv->cp_QCap = cap;
        }
    }
    FFCopyBytes(data, priv->cp_Q + priv->cp_QLen, len);
    priv->cp_QLen += len;
    return 0;
}

static LONG FF_PLUGIN_ENTRY
MpvCodecPush(struct FFInstance *inst, struct FFBuffer *buf)
{
    struct MpvCodecPriv *priv;
    struct FFHost *host;

    if (inst == NULL || inst->fi_Private == NULL || buf == NULL) {
        return -1;
    }
    priv = (struct MpvCodecPriv *)inst->fi_Private;
    host = inst->fi_Host;

    if (buf->fb_Type == FFBT_PACKET) {
        CopyMem((APTR)&buf->fb_Video, (APTR)&priv->cp_In,
            sizeof(struct FFVideoFormat));
        priv->cp_HaveFormat = 1;
    }

    if (priv->cp_DecInited == 0) {
        if (MpvDecoderInit(host) != 0) {
            return -1;
        }
        priv->cp_DecInited = 1;
    }

    if (buf->fb_Flags & FFBF_DISCONT) {
        MpvQueueReset(priv);
        MpvDecoderReset();
    }
    if (buf->fb_Flags & FFBF_EOF) {
        priv->cp_Eof = 1;
    }

    if (buf->fb_Data == NULL || buf->fb_Size == 0) {
        return 0;
    }
    /* The chain sets FFBF_HURRY while it is behind the clock. */
    priv->cp_Hurry = (UBYTE)((buf->fb_Flags & FFBF_HURRY) != 0);
    if (priv->cp_TsSet == 0 && !FFTIME_IS_NONE(&buf->fb_Timestamp)) {
        FFTIME_COPY(&priv->cp_NextTs, &buf->fb_Timestamp);
        priv->cp_TsSet = 1;
    }
    if (MpvQueueAppend(host, priv, (const UBYTE *)buf->fb_Data,
            buf->fb_Size) != 0) {
        return -1;
    }
    return 0;
}

/*
 * Step the codec's own presentation clock by one frame period. Returns
 * the frame_rate_code used (0 when the stream's is not valid).
 */
static int
MpvAdvanceTs(struct MpvCodecPriv *priv)
{
    int code;

    if (priv->cp_TsSet == 0) {
        FFTIME_SET_ZERO(&priv->cp_NextTs);
        priv->cp_TsSet = 1;
    }
    code = MpvDecoderFrameRateCode();
    if (code < 1 || code > 8) {
        code = 0;
    }
    FFTIME_ADD_USEC(&priv->cp_NextTs, MpvFramePeriod[code]);
    return code;
}

static LONG
MpvEmit(struct MpvCodecPriv *priv, struct FFHost *host, struct FFBuffer *buf)
{
    ULONG ysize;
    ULONG uvsize;
    ULONG outsize;
    ULONG cw;
    int code;
    int rc;

    (void)host;
    priv->cp_Width = (ULONG)MpvDecoderWidth();
    priv->cp_Height = (ULONG)MpvDecoderHeight();
    if (priv->cp_Width == 0 || priv->cp_Height == 0) {
        MpvDecoderClearFrameReady();
        return 0;
    }

    cw = priv->cp_Width >> 1;
    ysize = priv->cp_Width * priv->cp_Height;
    uvsize = cw * (priv->cp_Height >> 1);
    outsize = ysize + uvsize + uvsize;
    if (buf->fb_Data == NULL || buf->fb_Size < outsize) {
        MpvDecoderClearFrameReady();
        buf->fb_Flags |= FFBF_ERROR;
        return -1;
    }

    /* Packed I420 (the Wasm build has usually written it already). */
    rc = MpvDecoderCopyFrame((UBYTE *)buf->fb_Data, buf->fb_Size);
    MpvDecoderClearFrameReady();
    if (rc != 0) {
        return 0;
    }

    buf->fb_Size = outsize;
    buf->fb_Type = FFBT_VIDEO;
    buf->fb_Flags = 0;
    CopyMem((APTR)&priv->cp_In, (APTR)&buf->fb_Video,
        sizeof(struct FFVideoFormat));
    buf->fb_Video.vf_Width = priv->cp_Width;
    buf->fb_Video.vf_Height = priv->cp_Height;
    buf->fb_Video.vf_PixelFormat = FFVF_YUV420P;
    buf->fb_Video.vf_Stride = priv->cp_Width;

    if (priv->cp_TsSet == 0) {
        FFTIME_SET_ZERO(&priv->cp_NextTs);
        priv->cp_TsSet = 1;
    }
    FFTIME_COPY(&buf->fb_Timestamp, &priv->cp_NextTs);
    code = MpvAdvanceTs(priv);
    /*
     * Frame rate for the sink's late-drop window: it computes the
     * period as 1e6 * Den / Num, so Num = 100000, Den = period / 10
     * keeps that product inside 32 bits.
     */
    buf->fb_Video.vf_FrameRateNum = 100000UL;
    buf->fb_Video.vf_FrameRateDen = MpvFramePeriod[code] / 10UL;
    return 1;
}

static LONG FF_PLUGIN_ENTRY
MpvCodecPull(struct FFInstance *inst, struct FFBuffer *buf)
{
    struct MpvCodecPriv *priv;
    struct FFHost *host;
    ULONG end;
    LONG rc;
    int tries;
    UBYTE *q;

    if (inst == NULL || inst->fi_Private == NULL || buf == NULL) {
        return -1;
    }
    priv = (struct MpvCodecPriv *)inst->fi_Private;
    host = inst->fi_Host;
    if (priv->cp_DecInited == 0) {
        buf->fb_Size = 0;
        return 0;
    }

    rc = 0;
    MpvDecoderSetHurry((int)priv->cp_Hurry);
    MpvDecoderSetOutput((UBYTE *)buf->fb_Data,
        (buf->fb_Data != NULL) ? buf->fb_Size : 0);
    /* A picture may yield no frame (first reference): try the next. */
    for (tries = 0; tries < 4 && rc == 0; tries++) {
        if (MpvFindUnit(priv, &end)) {
            if (MpvDecoderDecode(priv->cp_Q + priv->cp_QPos,
                    end - priv->cp_QPos) == 1) {
                /*
                 * A skipped B-picture still takes its frame period:
                 * the next frame out is stamped after it.
                 */
                MpvAdvanceTs(priv);
            }
            priv->cp_QPos = end;
            q = priv->cp_Q + end;
            if (end + 4UL <= priv->cp_QLen && q[0] == 0 && q[1] == 0 &&
                q[2] == 1 && q[3] == 0xB7) {
                priv->cp_QPos += 4UL;
            }
        } else if (priv->cp_Eof != 0 && priv->cp_Flushed == 0) {
            priv->cp_Flushed = 1;
            MpvDecoderFlush();
        } else {
            break;
        }
        if (MpvDecoderFrameReady()) {
            rc = MpvEmit(priv, host, buf);
            if (rc < 0) {
                return -1;
            }
        }
    }

    if (rc == 0) {
        buf->fb_Size = 0;
        buf->fb_Flags = 0;
        return 0;
    }
    if (MpvFindUnit(priv, &end) ||
        (priv->cp_Eof != 0 && priv->cp_Flushed == 0)) {
        buf->fb_Flags |= FFBF_MORE;
    }
    return 0;
}

static void FF_PLUGIN_ENTRY
MpvCodecClose(struct FFInstance *inst)
{
    struct FFHost *host;
    struct MpvCodecPriv *priv;

    if (inst == NULL) {
        return;
    }
    host = inst->fi_Host;
    priv = (struct MpvCodecPriv *)inst->fi_Private;

    if (priv != NULL) {
        if (priv->cp_DecInited != 0) {
            MpvDecoderExit();
        }
        if (priv->cp_Q != NULL) {
            host->fh_Free(priv->cp_Q, priv->cp_QCap);
        }
        if (priv->cp_Out != NULL) {
            host->fh_Free(priv->cp_Out, priv->cp_OutCap);
        }
        host->fh_Free(priv, sizeof(struct MpvCodecPriv));
    }
    host->fh_Free(inst, sizeof(struct FFInstance));

    if (MpvUtilityRefCount > 0) {
        MpvUtilityRefCount--;
        if (MpvUtilityRefCount == 0 && UtilityBase != NULL) {
            host->fh_CloseLibrary((APTR)UtilityBase);
            UtilityBase = NULL;
        }
    }
}

#ifdef __SASC
/*
 * The MSSG mpeg2dec core (mpegdec/systems.c, spatscal.c, mpeg2dec.c)
 * calls exit() on malformed input. Pulling exit() out of sc.lib drags
 * in the C-startup exit handler __XCEXIT (and the Ctrl-C poll hooks
 * __chkabort / _CXBRK), which a DATA=FARONLY LoadSeg plugin has no
 * startup (c.o) to define - so slink leaves them unresolved. These
 * error paths are not reached on the normal decode path, so provide
 * empty stubs to satisfy the linker, the same trick LibInit.c and
 * ra288_codec.c use. (The C identifier _XCEXIT is emitted by SAS/C as
 * the assembler symbol __XCEXIT that slink asks for.) The stubs live
 * here rather than in mpegvideo_adapter.c because that file includes
 * <stdlib.h>, which already prototypes _XCEXIT with a different
 * signature (conflicting redeclaration); this file does not.
 */
int _XCEXIT(void)
{
    return 0;
}
void __regargs __chkabort(void) { }
void __regargs _CXBRK(void)     { }
#endif
