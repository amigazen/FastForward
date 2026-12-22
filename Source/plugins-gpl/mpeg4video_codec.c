/*
 * SPDX-License-Identifier: GPL-2.0
 * mpeg4video_codec.c - MPEG-4 Part 2 (ASP) video decoder plugin
 *                      (xvidcore 1.2.2 decoder, GPL)
 *
 * Decodes MPEG-4 Visual simple / advanced simple profile: MP4/MOV
 * 'mp4v' and the AVI FourCCs used by XviD, DivX 4/5 and friends.
 *
 * Packets are whole VOPs (AVI chunk / MP4 sample). DivX "packed"
 * bitstreams carry two VOPs in one packet, so Push queues the bytes and
 * each Pull decodes until one frame comes out, setting FFBF_MORE while
 * bytes remain. The VOL header comes from fb_CodecSetup.cs_ExtraData
 * (MP4 esds DecoderSpecificInfo) when the container has it, otherwise
 * from the first keyframe in-band.
 *
 * Output is YUV420P written by xvid straight into the pull buffer
 * (XVID_CSP_I420, stride = width). B-frames make xvid output one frame
 * late, so timestamps are synthesised: first packet time + n * frame
 * period (vf_FrameRateNum / Den from the demuxer). At EOF the held
 * reference frame is flushed (FFC_DRAIN).
 *
 * xvidcore is reached only through ff_m4vdec.h, so this file is the
 * same object in both builds: the native one links ff_m4vdec.c (xvid as
 * 68k code, built plain C, 32-bit, big-endian with FF_XVID_GLUE, see
 * xvid/portab.h, xvid/ff_xvid_glue.c), the Wasm one ff_m4vdec_warp.c
 * (xvid in a WARP Wasm kernel, see Docs/WASM_BUILDS.md). 32-bit
 * multiplies/divides may go through utility.library (UTILLIB), so
 * UtilityBase is opened here.
 */

#include <exec/types.h>
#include <exec/memory.h>
#include <exec/execbase.h>
#include <proto/exec.h>
#include <proto/dos.h>

#include <libraries/ffplugin.h>
#include <fastforward/ff_string.h>
#define FF_LOG_COMPONENT "mpeg4video.codec"
#include <fastforward/ff_log.h>

#include "ff_m4vdec.h"

#define M4V_Q_INITIAL   (64UL * 1024UL)
#define M4V_Q_MAX       (4UL * 1024UL * 1024UL)
/* xvid's bit reader loads aligned words up to 8 bytes past the end. */
#define M4V_Q_PAD       FFM4V_PAD
/* Frame period when the demuxer gives no rate (25 fps). */
#define M4V_DEFAULT_PERIOD_NUM  25UL
#define M4V_DEFAULT_PERIOD_DEN  1UL
/* Give up on a Pull after this many decode calls without a frame. */
#define M4V_MAX_CALLS   8

struct M4vCodecPriv {
    struct FFHost        *cp_Host;       /* the instance's host (logging) */
    struct FFVideoFormat  cp_In;
    ffm4v_t              *cp_Dec;        /* xvid decoder (ff_m4vdec.h) */
    UBYTE                 cp_SetupDone;  /* VOL from extradata fed */
    UBYTE                 cp_Eof;
    UBYTE                 cp_Flushed;
    UBYTE                 cp_TsSet;
    UBYTE                 cp_Discont;    /* next decode: FFM4V_F_DISCONT */
    UBYTE                 cp_Hurry;      /* last packet had FFBF_HURRY */
    UBYTE                 cp_Pad[3];
    UBYTE                *cp_Q;
    ULONG                 cp_QCap;
    ULONG                 cp_QLen;
    ULONG                 cp_QPos;
    ULONG                 cp_Width;
    ULONG                 cp_Height;
    ULONG                 cp_Frames;     /* frames output since cp_BaseTs */
    ULONG                 cp_BadRun;
    struct FFTime         cp_BaseTs;
};

/* Kept for any DOS call; diagnostics go through <fastforward/ff_log.h>. */
struct DosLibrary *DOSBase = NULL;

struct Library *UtilityBase = NULL;
static UWORD M4vRefCount = 0;

static CONST_STRPTR M4vCodecTypes[] = {
    "mp4v", "MP4V",
    "XVID", "xvid",
    "DIVX", "divx", "DX50", "dx50",
    "FMP4", "fmp4", "MP4S", "M4S2", "3IV2", "3iv2",
    NULL
};

const UBYTE version[] =
    "$VER: mpeg4video.codec 0.1 (GPL FastForward)";

static LONG FF_PLUGIN_ENTRY M4vProbe(struct FFHost *host,
    struct FFProbe *probe);
static struct FFInstance *FF_PLUGIN_ENTRY M4vOpen(struct FFHost *host);
static LONG FF_PLUGIN_ENTRY M4vPush(struct FFInstance *inst,
    struct FFBuffer *buf);
static LONG FF_PLUGIN_ENTRY M4vPull(struct FFInstance *inst,
    struct FFBuffer *buf);
static void FF_PLUGIN_ENTRY M4vClose(struct FFInstance *inst);

struct FFPlugin M4vCodecPlugin = {
    FF_PLUGIN_HEADER("org.amigazen.mpeg4video.codec", FFK_CODEC,
                     FFC_VIDEO | FFC_DRAIN, 0, 1),
    "MPEG-4 ASP video decoder (xvidcore, GPL)",
    M4vCodecTypes,
    M4vProbe, M4vOpen, NULL,
    M4vPush, M4vPull, M4vClose,
    NULL, NULL, NULL, NULL
};

static LONG FF_PLUGIN_ENTRY
M4vProbe(struct FFHost *host, struct FFProbe *probe)
{
    (void)host;
    (void)probe;
    return 0;
}

static void
M4vUtilityClose(struct FFHost *host)
{
    if (M4vRefCount == 0 && UtilityBase != NULL) {
        host->fh_CloseLibrary((APTR)UtilityBase);
        UtilityBase = NULL;
    }
}

static struct FFInstance *FF_PLUGIN_ENTRY
M4vOpen(struct FFHost *host)
{
    struct FFInstance *in;
    struct M4vCodecPriv *priv;

    if (host == NULL) {
        return NULL;
    }
    /* Built with CPU=68020 (inline 32-bit MULS.L/DIVS.L). */
    if (((*(struct ExecBase **)4L)->AttnFlags & AFF_68020) == 0) {
        return NULL;
    }
    if (M4vRefCount == 0) {
        UtilityBase = (struct Library *)host->fh_OpenLibrary(
            (CONST_STRPTR)"utility.library", 37);
        if (UtilityBase == NULL) {
            return NULL;
        }
    }
    if (DOSBase == NULL) {
        DOSBase = (struct DosLibrary *)host->fh_DOSBase;
    }

    in = (struct FFInstance *)host->fh_Alloc(sizeof(struct FFInstance),
        MEMF_CLEAR | MEMF_ANY);
    if (in == NULL) {
        M4vUtilityClose(host);
        return NULL;
    }
    priv = (struct M4vCodecPriv *)host->fh_Alloc(sizeof(struct M4vCodecPriv),
        MEMF_CLEAR | MEMF_ANY);
    if (priv == NULL) {
        host->fh_Free(in, sizeof(struct FFInstance));
        M4vUtilityClose(host);
        return NULL;
    }
    /* Size taken from the VOL header. The Wasm build logs its failures. */
    priv->cp_Dec = ffm4v_open(host);
    if (priv->cp_Dec == NULL) {
        FFPLogError(host, "decoder create failed");
        host->fh_Free(priv, sizeof(struct M4vCodecPriv));
        host->fh_Free(in, sizeof(struct FFInstance));
        M4vUtilityClose(host);
        return NULL;
    }

    in->fi_Plugin = &M4vCodecPlugin;
    priv->cp_Host = host;
    in->fi_Host = host;
    in->fi_Private = priv;
    M4vRefCount++;
    return in;
}

static void
M4vQueueReset(struct M4vCodecPriv *priv)
{
    priv->cp_QLen = 0;
    priv->cp_QPos = 0;
}

/* Append len bytes; the queue keeps M4V_Q_PAD zero bytes after them. */
static int
M4vQueueAppend(struct FFHost *host, struct M4vCodecPriv *priv,
    const UBYTE *data, ULONG len)
{
    ULONG keep;
    ULONG i;
    ULONG cap;
    UBYTE *nq;

    if (priv->cp_QPos > 0) {
        keep = priv->cp_QLen - priv->cp_QPos;
        for (i = 0; i < keep; i++) {
            priv->cp_Q[i] = priv->cp_Q[priv->cp_QPos + i];
        }
        priv->cp_QLen = keep;
        priv->cp_QPos = 0;
    }
    if (priv->cp_QLen + len + M4V_Q_PAD > priv->cp_QCap) {
        cap = (priv->cp_QCap != 0) ? priv->cp_QCap : M4V_Q_INITIAL;
        while (cap < priv->cp_QLen + len + M4V_Q_PAD) {
            cap <<= 1;
        }
        if (cap > M4V_Q_MAX) {
            return -1;
        }
        /* Longword-aligned: xvid reads the stream as aligned ULONGs. */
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
    FFCopyBytes(data, priv->cp_Q + priv->cp_QLen, len);
    priv->cp_QLen += len;
    FFFillBytes(priv->cp_Q + priv->cp_QLen, M4V_Q_PAD, 0);
    return 0;
}

/*
 * One decode call on bitstream (len < 0: flush). Output goes to out (or
 * nowhere when out is NULL). Returns bytes consumed (>= 0) or a
 * negative error; *type receives the FFM4V_T_* type.
 */
static int
M4vDecode(struct M4vCodecPriv *priv, UBYTE *bits, int len, UBYTE *out,
    int *type)
{
    struct FFM4vResult res;
    ULONG flags;
    LONG r;

    flags = 0;
    if (priv->cp_Discont != 0) {
        flags |= FFM4V_F_DISCONT;
        priv->cp_Discont = 0;
    }
    if (priv->cp_Hurry != 0) {
        flags |= FFM4V_F_SKIPB;         /* behind: skip B-VOPs */
    }
    r = ffm4v_decode(priv->cp_Dec, bits, (LONG)len, flags, out,
        priv->cp_Width, priv->cp_Height, &res);
    *type = (int)res.mr_Type;
    if (r >= 0 && res.mr_Type == FFM4V_T_VOL) {
        priv->cp_Width = res.mr_Width;
        priv->cp_Height = res.mr_Height;
        FFPLogDebug(priv->cp_Host, "VOL size=%lux%lu", (ULONG)priv->cp_Width,
            (ULONG)priv->cp_Height);
    }
    return (int)r;
}

static LONG FF_PLUGIN_ENTRY
M4vPush(struct FFInstance *inst, struct FFBuffer *buf)
{
    struct M4vCodecPriv *priv;
    struct FFHost *host;
    int type;

    if (inst == NULL || inst->fi_Private == NULL || buf == NULL) {
        return -1;
    }
    priv = (struct M4vCodecPriv *)inst->fi_Private;
    host = inst->fi_Host;

    if (buf->fb_Type == FFBT_PACKET) {
        CopyMem((APTR)&buf->fb_Video, (APTR)&priv->cp_In,
            sizeof(struct FFVideoFormat));
    }
    if ((buf->fb_Flags & FFBF_DISCONT) != 0) {
        /* Seek/rewind: drop queued bytes, restart frame history. */
        M4vQueueReset(priv);
        priv->cp_Eof = 0;
        priv->cp_Flushed = 0;
        priv->cp_TsSet = 0;
        priv->cp_Frames = 0;
        priv->cp_Discont = 1;
    }
    if ((buf->fb_Flags & FFBF_EOF) != 0) {
        priv->cp_Eof = 1;
    }
    if (buf->fb_Data != NULL && buf->fb_Size > 0) {
        priv->cp_Hurry = (UBYTE)((buf->fb_Flags & FFBF_HURRY) != 0);
    }

    /* VOL header from the container (MP4 esds), fed once. */
    if (priv->cp_SetupDone == 0 &&
        buf->fb_CodecSetup.cs_ExtraData != NULL &&
        buf->fb_CodecSetup.cs_ExtraDataLen > 0) {
        priv->cp_SetupDone = 1;
        if (M4vQueueAppend(host, priv,
                (const UBYTE *)buf->fb_CodecSetup.cs_ExtraData,
                buf->fb_CodecSetup.cs_ExtraDataLen) == 0) {
            (void)M4vDecode(priv, priv->cp_Q, (int)priv->cp_QLen, NULL,
                &type);
            M4vQueueReset(priv);
        }
    }

    if (buf->fb_Data == NULL || buf->fb_Size == 0) {
        return 0;
    }
    if (priv->cp_TsSet == 0 && !FFTIME_IS_NONE(&buf->fb_Timestamp)) {
        FFTIME_COPY(&priv->cp_BaseTs, &buf->fb_Timestamp);
        priv->cp_Frames = 0;
        priv->cp_TsSet = 1;
    }
    if (M4vQueueAppend(host, priv, (const UBYTE *)buf->fb_Data,
            buf->fb_Size) != 0) {
        /* Oversized: drop it rather than stall the stream. */
        M4vQueueReset(priv);
        return 0;
    }
    return 0;
}

/* Fill in the output buffer for a decoded frame. */
static void
M4vStampFrame(struct M4vCodecPriv *priv, struct FFHost *host,
    struct FFBuffer *buf)
{
    struct FFTime off;
    ULONG num;
    ULONG den;

    buf->fb_Size = priv->cp_Width * priv->cp_Height +
        ((priv->cp_Width >> 1) * (priv->cp_Height >> 1)) * 2UL;
    buf->fb_Type = FFBT_VIDEO;
    buf->fb_Flags = 0;
    CopyMem((APTR)&priv->cp_In, (APTR)&buf->fb_Video,
        sizeof(struct FFVideoFormat));
    buf->fb_Video.vf_Width = priv->cp_Width;
    buf->fb_Video.vf_Height = priv->cp_Height;
    buf->fb_Video.vf_PixelFormat = FFVF_YUV420P;
    buf->fb_Video.vf_Stride = priv->cp_Width;

    num = priv->cp_In.vf_FrameRateNum;
    den = priv->cp_In.vf_FrameRateDen;
    if (num == 0 || den == 0) {
        num = M4V_DEFAULT_PERIOD_NUM;
        den = M4V_DEFAULT_PERIOD_DEN;
        buf->fb_Video.vf_FrameRateNum = num;
        buf->fb_Video.vf_FrameRateDen = den;
    }
    if (priv->cp_TsSet == 0) {
        FFTIME_SET_ZERO(&priv->cp_BaseTs);
        priv->cp_TsSet = 1;
    }
    /*
     * ts = base + frames * den / num seconds: frames * den first (exact),
     * then * 1e6 / num, both with the host's 96-bit intermediate.
     */
    FFTIME_SET_USEC(&off, priv->cp_Frames);
    if (host->fh_MulDivTime != NULL) {
        host->fh_MulDivTime(&off, &off, den, 1UL);
        host->fh_MulDivTime(&off, &off, FF_USEC_PER_SEC, num);
    }
    FFTIME_ADD(&buf->fb_Timestamp, &priv->cp_BaseTs, &off);
    priv->cp_Frames++;
}

static LONG FF_PLUGIN_ENTRY
M4vPull(struct FFInstance *inst, struct FFBuffer *buf)
{
    struct M4vCodecPriv *priv;
    struct FFHost *host;
    ULONG need;
    UBYTE *out;
    int calls;
    int r;
    int type;
    int left;
    int got;

    if (inst == NULL || inst->fi_Private == NULL || buf == NULL) {
        return -1;
    }
    priv = (struct M4vCodecPriv *)inst->fi_Private;
    host = inst->fi_Host;
    got = 0;

    for (calls = 0; calls < M4V_MAX_CALLS && got == 0; calls++) {
        out = NULL;
        if (priv->cp_Width != 0 && priv->cp_Height != 0) {
            need = FFM4V_FRAMESIZE(priv->cp_Width, priv->cp_Height);
            if (buf->fb_Data == NULL || buf->fb_Size < need) {
                buf->fb_Flags |= FFBF_ERROR;
                return -1;
            }
            out = (UBYTE *)buf->fb_Data;
        }
        left = (int)(priv->cp_QLen - priv->cp_QPos);
        if (left > 0) {
            r = M4vDecode(priv, priv->cp_Q + priv->cp_QPos, left, out,
                &type);
            if (r < 0 || r == 0) {
                /* Undecodable rest (or a 1-byte N-VOP stub): drop it. */
                if (r < 0 && priv->cp_BadRun < 4) {
                    FFPLogWarn(inst->fi_Host, "decode error=%ld bytes=%ld",
                        (LONG)r, (LONG)left);
                }
                if (r < 0) {
                    priv->cp_BadRun++;
                }
                priv->cp_QPos = priv->cp_QLen;
            } else {
                priv->cp_BadRun = 0;
                priv->cp_QPos += (ULONG)r;
                if (priv->cp_QPos > priv->cp_QLen) {
                    priv->cp_QPos = priv->cp_QLen;
                }
            }
            /* Fewer than 4 bytes left cannot hold a VOP start code. */
            if (priv->cp_QLen - priv->cp_QPos < 4UL) {
                priv->cp_QPos = priv->cp_QLen;
            }
        } else if (priv->cp_Eof != 0 && priv->cp_Flushed == 0) {
            priv->cp_Flushed = 1;
            r = M4vDecode(priv, NULL, -1, out, &type);
            if (r < 0) {
                type = FFM4V_T_NOTHING;
            }
        } else {
            break;
        }
        if (type == FFM4V_T_SKIPPED) {
            /* A skipped B-VOP still takes its display slot. */
            priv->cp_Frames++;
        } else if (type > 0 && out != NULL) {
            got = 1;
        }
    }

    if (got == 0) {
        buf->fb_Size = 0;
        buf->fb_Flags = 0;
        return 0;
    }
    M4vStampFrame(priv, host, buf);
    if (priv->cp_QPos < priv->cp_QLen ||
        (priv->cp_Eof != 0 && priv->cp_Flushed == 0)) {
        buf->fb_Flags |= FFBF_MORE;
    }
    return 0;
}

static void FF_PLUGIN_ENTRY
M4vClose(struct FFInstance *inst)
{
    struct FFHost *host;
    struct M4vCodecPriv *priv;

    if (inst == NULL) {
        return;
    }
    host = inst->fi_Host;
    priv = (struct M4vCodecPriv *)inst->fi_Private;
    if (priv != NULL) {
        ffm4v_close(priv->cp_Dec);
        if (priv->cp_Q != NULL) {
            host->fh_Free(priv->cp_Q, priv->cp_QCap);
        }
        host->fh_Free(priv, sizeof(struct M4vCodecPriv));
    }
    host->fh_Free(inst, sizeof(struct FFInstance));
    if (M4vRefCount > 0) {
        M4vRefCount--;
        M4vUtilityClose(host);
    }
}
