/*
 * cvid_codec.c - Cinepak (CVID) video decoder plugin.
 */

#include <exec/types.h>
#include <exec/memory.h>
#include <proto/exec.h>
#include <proto/dos.h>

#include <libraries/ffplugin.h>
#include <libraries/fastforward.h>

#define FF_LOG_COMPONENT "cvid.codec"
#include <fastforward/ff_log.h>

/*
 * SCOPTIONS for the plugins folder sets UTILLIB, which makes SAS/C
 * lower 32-bit multiply/divide (RGB plane sizing, YUV scanline
 * addressing inside CvidYuv420ToRgb24, ...) to inline pragma calls
 * into utility.library. Those stubs read a global named UtilityBase,
 * so we lazy-open utility.library on the first instance.
 */
struct Library *UtilityBase = NULL;
static UWORD CvidUtilityRefCount = 0;

extern int CvidDecoderInit(int width, int height);
extern void CvidDecoderExit(void);
extern int CvidDecoderFrame(unsigned char *buf, unsigned long length);
extern unsigned char **CvidDecoderYuv(void);
extern int CvidDecoderWidth(void);
extern int CvidDecoderHeight(void);

struct CvidCodecPriv {
    UBYTE            cc_HaveFormat;
    UBYTE            cc_Pad[3];
    struct FFVideoFormat cc_In;
    UBYTE           *cc_Rgb;
    ULONG            cc_RgbBytes;
    UBYTE           *cc_Packet;
    ULONG            cc_PacketLen;
    ULONG            cc_BadFrames;    /* decode failures (log rate limit) */
};

static CONST_STRPTR CvidTypes[] = {
    "CVID",
    "cvid",
    NULL
};

const UBYTE version[] = "$VER: cvid.codec 0.1 (FastForward)";

static void CvidYuv420ToRgb24(const unsigned char **yuv, UWORD w, UWORD h,
    UBYTE *rgb);
static LONG FF_PLUGIN_ENTRY CvidProbe(struct FFHost *host, struct FFProbe *probe);
static struct FFInstance *FF_PLUGIN_ENTRY CvidOpen(struct FFHost *host);
static LONG FF_PLUGIN_ENTRY CvidPush(struct FFInstance *inst, struct FFBuffer *buf);
static LONG FF_PLUGIN_ENTRY CvidPull(struct FFInstance *inst, struct FFBuffer *buf);
static void FF_PLUGIN_ENTRY CvidClose(struct FFInstance *inst);

struct FFPlugin CvidCodecPlugin = {
    FF_PLUGIN_HEADER("org.amigazen.cvid.codec", FFK_CODEC,
                     FFC_VIDEO | FFC_REENTRANT, 0, 1),
    "Cinepak (CVID) decoder",
    CvidTypes,
    CvidProbe, CvidOpen, NULL,
    CvidPush, CvidPull, CvidClose,
    NULL, NULL, NULL, NULL
};

static void
CvidYuv420ToRgb24(const unsigned char **yuv, UWORD w, UWORD h, UBYTE *rgb)
{
    ULONG x;
    ULONG y;
    ULONG ysize;
    const UBYTE *yp;
    const UBYTE *up;
    const UBYTE *vp;
    UBYTE *out;

    ysize = (ULONG)w * (ULONG)h;
    yp = yuv[0];
    up = yuv[1];
    vp = yuv[2];
    for (y = 0; y < h; y++) {
        out = rgb + y * w * 3UL;
        for (x = 0; x < w; x++) {
            LONG yy;
            LONG uu;
            LONG vv;
            LONG rl;
            LONG gl;
            LONG bl;

            yy = (LONG)yp[y * w + x];
            uu = (LONG)up[(y / 2) * (w / 2) + (x / 2)] - 128;
            vv = (LONG)vp[(y / 2) * (w / 2) + (x / 2)] - 128;
            rl = yy + ((vv * 103206L) >> 16);
            gl = yy - ((uu * 25295L) >> 16) - ((vv * 53281L) >> 16);
            bl = yy + ((uu * 129438L) >> 16);
            if (rl < 0) {
                rl = 0;
            } else if (rl > 255) {
                rl = 255;
            }
            if (gl < 0) {
                gl = 0;
            } else if (gl > 255) {
                gl = 255;
            }
            if (bl < 0) {
                bl = 0;
            } else if (bl > 255) {
                bl = 255;
            }
            out[x * 3 + 0] = (UBYTE)rl;
            out[x * 3 + 1] = (UBYTE)gl;
            out[x * 3 + 2] = (UBYTE)bl;
        }
    }
    (void)ysize;
}

static LONG FF_PLUGIN_ENTRY
CvidProbe(struct FFHost *host, struct FFProbe *probe)
{
    (void)host;
    (void)probe;
    return 10;
}

static struct FFInstance *FF_PLUGIN_ENTRY
CvidOpen(struct FFHost *host)
{
    struct FFInstance *in;
    struct CvidCodecPriv *priv;

    if (host == NULL) {
        return NULL;
    }

    if (CvidUtilityRefCount == 0) {
        UtilityBase = (struct Library *)host->fh_OpenLibrary(
            (CONST_STRPTR)"utility.library", 37);
        if (UtilityBase == NULL) {
            FFPLogError(host, "Open: utility.library failed");
            return NULL;
        }
    }

    priv = (struct CvidCodecPriv *)host->fh_Alloc(
        sizeof(struct CvidCodecPriv), MEMF_CLEAR | MEMF_ANY);
    if (priv == NULL) {
        if (CvidUtilityRefCount == 0 && UtilityBase != NULL) {
            host->fh_CloseLibrary((APTR)UtilityBase);
            UtilityBase = NULL;
        }
        return NULL;
    }
    in = (struct FFInstance *)host->fh_Alloc(sizeof(struct FFInstance),
        MEMF_CLEAR | MEMF_ANY);
    if (in == NULL) {
        host->fh_Free(priv, sizeof(struct CvidCodecPriv));
        if (CvidUtilityRefCount == 0 && UtilityBase != NULL) {
            host->fh_CloseLibrary((APTR)UtilityBase);
            UtilityBase = NULL;
        }
        return NULL;
    }
    in->fi_Host = host;
    in->fi_Plugin = &CvidCodecPlugin;
    in->fi_Private = priv;
    CvidUtilityRefCount++;
    FF_PTRACE((host, "Open inst=%lx priv=%lx", (ULONG)in, (ULONG)priv));
    return in;
}

static LONG FF_PLUGIN_ENTRY
CvidPush(struct FFInstance *inst, struct FFBuffer *buf)
{
    struct CvidCodecPriv *priv;
    struct FFHost *host;
    UWORD w;
    UWORD h;
    ULONG i;
    unsigned char **yuv;
    if (inst == NULL || inst->fi_Private == NULL || buf == NULL) {
        return -1;
    }
    priv = (struct CvidCodecPriv *)inst->fi_Private;
    host = inst->fi_Host;
    FF_PTRACE((host, "Push size=%lu type=%lx", buf->fb_Size,
        (ULONG)buf->fb_Type));
    if (buf->fb_Type == FFBT_PACKET) {
        /* CopyMem: see mov_demux.c, plugins do not link sc.lib. */
        CopyMem((APTR)&buf->fb_Video, (APTR)&priv->cc_In,
            sizeof(struct FFVideoFormat));
        priv->cc_HaveFormat = 1;
    }
    w = (UWORD)priv->cc_In.vf_Width;
    h = (UWORD)priv->cc_In.vf_Height;
    if (w == 0 || h == 0) {
        w = (UWORD)buf->fb_Video.vf_Width;
        h = (UWORD)buf->fb_Video.vf_Height;
    }
    if (w == 0 || h == 0) {
        FFPLogError(host, "Push: zero frame dimensions");
        return -1;
    }
    if (!priv->cc_HaveFormat) {
        priv->cc_In.vf_Width = w;
        priv->cc_In.vf_Height = h;
    }
    if (CvidDecoderWidth() != (int)w || CvidDecoderHeight() != (int)h) {
        FFPLogDebug(host, "decoder init w=%lu h=%lu", (ULONG)w, (ULONG)h);
        CvidDecoderExit();
        if (CvidDecoderInit((int)w, (int)h) < 0) {
            FFPLogError(host, "decoder init failed w=%lu h=%lu",
                (ULONG)w, (ULONG)h);
            return -1;
        }
    }
    if (priv->cc_Packet != NULL) {
        host->fh_Free(priv->cc_Packet, priv->cc_PacketLen);
    }
    priv->cc_Packet = (UBYTE *)host->fh_Alloc(buf->fb_Size, MEMF_ANY);
    if (priv->cc_Packet == NULL) {
        FFPLogError(host, "Push: packet alloc failed size=%lu",
            buf->fb_Size);
        priv->cc_PacketLen = 0;
        return -1;
    }
    for (i = 0; i < buf->fb_Size; i++) {
        priv->cc_Packet[i] = ((UBYTE *)buf->fb_Data)[i];
    }
    priv->cc_PacketLen = buf->fb_Size;
    if (CvidDecoderFrame(priv->cc_Packet, priv->cc_PacketLen) < 0) {
        priv->cc_BadFrames++;
        if (FF_LOG_RATE_OK(priv->cc_BadFrames)) {
            FFPLogWarn(host, "frame decode failed len=%lu n=%lu",
                priv->cc_PacketLen, priv->cc_BadFrames);
        }
        return -1;
    }
    yuv = CvidDecoderYuv();
    if (priv->cc_Rgb != NULL) {
        host->fh_Free(priv->cc_Rgb, priv->cc_RgbBytes);
    }
    priv->cc_RgbBytes = (ULONG)w * (ULONG)h * 3UL;
    priv->cc_Rgb = (UBYTE *)host->fh_Alloc(priv->cc_RgbBytes, MEMF_ANY);
    if (priv->cc_Rgb == NULL) {
        FFPLogError(host, "Push: RGB alloc failed bytes=%lu",
            priv->cc_RgbBytes);
        priv->cc_RgbBytes = 0;
        return -1;
    }
    CvidYuv420ToRgb24((const unsigned char **)yuv, w, h, priv->cc_Rgb);
    return 0;
}

static LONG FF_PLUGIN_ENTRY
CvidPull(struct FFInstance *inst, struct FFBuffer *buf)
{
    struct CvidCodecPriv *priv;
    ULONG i;
    if (inst == NULL || inst->fi_Private == NULL || buf == NULL) {
        return -1;
    }
    priv = (struct CvidCodecPriv *)inst->fi_Private;
    if (priv->cc_Rgb == NULL) {
        FF_PTRACE((inst->fi_Host, "Pull: no frame"));
        return -1;
    }
    if (priv->cc_RgbBytes > buf->fb_Size) {
        FFPLogError(inst->fi_Host, "Pull: buffer too small need=%lu"
            " have=%lu", priv->cc_RgbBytes, buf->fb_Size);
        return -1;
    }
    for (i = 0; i < priv->cc_RgbBytes; i++) {
        ((UBYTE *)buf->fb_Data)[i] = priv->cc_Rgb[i];
    }
    buf->fb_Size = priv->cc_RgbBytes;
    buf->fb_Type = FFBT_VIDEO;
    buf->fb_Flags = 0;
    CopyMem((APTR)&priv->cc_In, (APTR)&buf->fb_Video,
        sizeof(struct FFVideoFormat));
    buf->fb_Video.vf_PixelFormat = FFVF_RGB24;
    FF_PTRACE((inst->fi_Host, "Pull bytes=%lu", priv->cc_RgbBytes));
    return 0;
}

static void FF_PLUGIN_ENTRY
CvidClose(struct FFInstance *inst)
{
    struct CvidCodecPriv *priv;
    struct FFHost *host;

    if (inst == NULL || inst->fi_Private == NULL) {
        return;
    }
    host = inst->fi_Host;
    priv = (struct CvidCodecPriv *)inst->fi_Private;
    CvidDecoderExit();
    if (priv->cc_Packet != NULL) {
        host->fh_Free(priv->cc_Packet, priv->cc_PacketLen);
    }
    if (priv->cc_Rgb != NULL) {
        host->fh_Free(priv->cc_Rgb, priv->cc_RgbBytes);
    }
    host->fh_Free(priv, sizeof(struct CvidCodecPriv));
    host->fh_Free(inst, sizeof(struct FFInstance));

    if (host != NULL && CvidUtilityRefCount > 0) {
        CvidUtilityRefCount--;
        if (CvidUtilityRefCount == 0 && UtilityBase != NULL) {
            host->fh_CloseLibrary((APTR)UtilityBase);
            UtilityBase = NULL;
        }
    }
}
