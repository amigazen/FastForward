/*
 * svq1_codec.c - Sorenson SVQ1 video decoder plugin.
 *
 * The decoder core (svq1_dec.c, svq1_codebooks.h) is from the xine
 * project and licensed under the GNU GPL v2 or later, so the linked
 * svq1.codec binary is distributed under the GPL (see LICENSE.GPLv2).
 */

#include <exec/types.h>
#include <exec/memory.h>
#include <proto/exec.h>

#include <libraries/ffplugin.h>
#include <libraries/fastforward.h>

/*
 * SCOPTIONS for the plugins folder sets UTILLIB, which makes SAS/C
 * lower 32-bit multiply/divide (YUV plane sizing inside the SVQ1
 * decoder wrapper, ...) to inline pragma calls into utility.library.
 * Those stubs read a global named UtilityBase, so we lazy-open
 * utility.library on the first instance.
 */
struct Library *UtilityBase = NULL;
static UWORD Svq1UtilityRefCount = 0;

extern int Svq1DecoderInit(int width, int height);
extern void Svq1DecoderExit(void);
extern int Svq1DecoderFrame(unsigned char *buf, int gray);
extern unsigned char **Svq1DecoderYuv(void);
extern int Svq1DecoderWidth(void);
extern int Svq1DecoderHeight(void);

struct Svq1CodecPriv {
    UBYTE            sc_HaveFormat;
    UBYTE            sc_Pad[3];
    struct FFVideoFormat sc_In;
    UBYTE           *sc_Yuv;
    ULONG            sc_YuvBytes;
    UBYTE           *sc_Packet;
    ULONG            sc_PacketLen;
};

static CONST_STRPTR Svq1Types[] = {
    "SVQ1",
    "svq1",
    NULL
};

const UBYTE version[] = "$VER: svq1.codec 0.1 (FastForward)";

static LONG FF_PLUGIN_ENTRY Svq1Probe(struct FFHost *host, struct FFProbe *probe);
static struct FFInstance *FF_PLUGIN_ENTRY Svq1Open(struct FFHost *host);
static LONG FF_PLUGIN_ENTRY Svq1Push(struct FFInstance *inst, struct FFBuffer *buf);
static LONG FF_PLUGIN_ENTRY Svq1Pull(struct FFInstance *inst, struct FFBuffer *buf);
static void FF_PLUGIN_ENTRY Svq1Close(struct FFInstance *inst);

struct FFPlugin Svq1CodecPlugin = {
    FF_PLUGIN_HEADER("org.amigazen.svq1.codec", FFK_CODEC,
                     FFC_VIDEO | FFC_REENTRANT, 0, 1),
    "Sorenson SVQ1 decoder",
    Svq1Types,
    Svq1Probe, Svq1Open, NULL,
    Svq1Push, Svq1Pull, Svq1Close,
    NULL, NULL, NULL, NULL
};

static LONG FF_PLUGIN_ENTRY
Svq1Probe(struct FFHost *host, struct FFProbe *probe)
{
    (void)host;
    (void)probe;
    return 10;
}

static struct FFInstance *FF_PLUGIN_ENTRY
Svq1Open(struct FFHost *host)
{
    struct FFInstance *in;
    struct Svq1CodecPriv *priv;

    if (host == NULL) {
        return NULL;
    }

    if (Svq1UtilityRefCount == 0) {
        UtilityBase = (struct Library *)host->fh_OpenLibrary(
            (CONST_STRPTR)"utility.library", 37);
        if (UtilityBase == NULL) {
            return NULL;
        }
    }

    priv = (struct Svq1CodecPriv *)host->fh_Alloc(
        sizeof(struct Svq1CodecPriv), MEMF_CLEAR | MEMF_ANY);
    if (priv == NULL) {
        if (Svq1UtilityRefCount == 0 && UtilityBase != NULL) {
            host->fh_CloseLibrary((APTR)UtilityBase);
            UtilityBase = NULL;
        }
        return NULL;
    }
    in = (struct FFInstance *)host->fh_Alloc(sizeof(struct FFInstance),
        MEMF_CLEAR | MEMF_ANY);
    if (in == NULL) {
        host->fh_Free(priv, sizeof(struct Svq1CodecPriv));
        if (Svq1UtilityRefCount == 0 && UtilityBase != NULL) {
            host->fh_CloseLibrary((APTR)UtilityBase);
            UtilityBase = NULL;
        }
        return NULL;
    }
    in->fi_Host = host;
    in->fi_Plugin = &Svq1CodecPlugin;
    in->fi_Private = priv;
    Svq1UtilityRefCount++;
    return in;
}

static LONG FF_PLUGIN_ENTRY
Svq1Push(struct FFInstance *inst, struct FFBuffer *buf)
{
    struct Svq1CodecPriv *priv;
    struct FFHost *host;
    UWORD w;
    UWORD h;
    ULONG i;
    unsigned char **yuv;
    ULONG ysize;

    if (inst == NULL || inst->fi_Private == NULL || buf == NULL) {
        return -1;
    }
    priv = (struct Svq1CodecPriv *)inst->fi_Private;
    host = inst->fi_Host;
    if (buf->fb_Type == FFBT_PACKET) {
        /* CopyMem: see mov_demux.c, plugins do not link sc.lib. */
        CopyMem((APTR)&buf->fb_Video, (APTR)&priv->sc_In,
            sizeof(struct FFVideoFormat));
        priv->sc_HaveFormat = 1;
    }
    w = (UWORD)priv->sc_In.vf_Width;
    h = (UWORD)priv->sc_In.vf_Height;
    if (w == 0 || h == 0) {
        w = (UWORD)buf->fb_Video.vf_Width;
        h = (UWORD)buf->fb_Video.vf_Height;
    }
    if (w == 0 || h == 0) {
        return -1;
    }
    if (Svq1DecoderWidth() != (int)w || Svq1DecoderHeight() != (int)h) {
        Svq1DecoderExit();
        if (Svq1DecoderInit((int)w, (int)h) < 0) {
            return -1;
        }
    }
    if (priv->sc_Packet != NULL) {
        host->fh_Free(priv->sc_Packet, priv->sc_PacketLen);
    }
    priv->sc_Packet = (UBYTE *)host->fh_Alloc(buf->fb_Size, MEMF_ANY);
    if (priv->sc_Packet == NULL) {
        return -1;
    }
    for (i = 0; i < buf->fb_Size; i++) {
        priv->sc_Packet[i] = ((UBYTE *)buf->fb_Data)[i];
    }
    priv->sc_PacketLen = buf->fb_Size;
    if (Svq1DecoderFrame(priv->sc_Packet, 0) < 0) {
        return -1;
    }
    yuv = Svq1DecoderYuv();
    ysize = (ULONG)w * (ULONG)h;
    if (priv->sc_Yuv != NULL) {
        host->fh_Free(priv->sc_Yuv, priv->sc_YuvBytes);
    }
    priv->sc_YuvBytes = ysize + ysize / 2UL;
    priv->sc_Yuv = (UBYTE *)host->fh_Alloc(priv->sc_YuvBytes, MEMF_ANY);
    if (priv->sc_Yuv == NULL) {
        return -1;
    }
    for (i = 0; i < ysize; i++) {
        priv->sc_Yuv[i] = yuv[0][i];
    }
    for (i = 0; i < ysize / 4UL; i++) {
        priv->sc_Yuv[ysize + i] = yuv[1][i];
        priv->sc_Yuv[ysize + ysize / 4UL + i] = yuv[2][i];
    }
    return 0;
}

static LONG FF_PLUGIN_ENTRY
Svq1Pull(struct FFInstance *inst, struct FFBuffer *buf)
{
    struct Svq1CodecPriv *priv;
    ULONG i;

    if (inst == NULL || inst->fi_Private == NULL || buf == NULL) {
        return -1;
    }
    priv = (struct Svq1CodecPriv *)inst->fi_Private;
    if (priv->sc_Yuv == NULL) {
        return -1;
    }
    if (priv->sc_YuvBytes > buf->fb_Size) {
        return -1;
    }
    for (i = 0; i < priv->sc_YuvBytes; i++) {
        ((UBYTE *)buf->fb_Data)[i] = priv->sc_Yuv[i];
    }
    buf->fb_Size = priv->sc_YuvBytes;
    buf->fb_Type = FFBT_VIDEO;
    buf->fb_Flags = 0;
    CopyMem((APTR)&priv->sc_In, (APTR)&buf->fb_Video,
        sizeof(struct FFVideoFormat));
    buf->fb_Video.vf_PixelFormat = FFVF_YUV420P;
    return 0;
}

static void FF_PLUGIN_ENTRY
Svq1Close(struct FFInstance *inst)
{
    struct Svq1CodecPriv *priv;
    struct FFHost *host;

    if (inst == NULL || inst->fi_Private == NULL) {
        return;
    }
    host = inst->fi_Host;
    priv = (struct Svq1CodecPriv *)inst->fi_Private;
    Svq1DecoderExit();
    if (priv->sc_Packet != NULL) {
        host->fh_Free(priv->sc_Packet, priv->sc_PacketLen);
    }
    if (priv->sc_Yuv != NULL) {
        host->fh_Free(priv->sc_Yuv, priv->sc_YuvBytes);
    }
    host->fh_Free(priv, sizeof(struct Svq1CodecPriv));
    host->fh_Free(inst, sizeof(struct FFInstance));

    if (host != NULL && Svq1UtilityRefCount > 0) {
        Svq1UtilityRefCount--;
        if (Svq1UtilityRefCount == 0 && UtilityBase != NULL) {
            host->fh_CloseLibrary((APTR)UtilityBase);
            UtilityBase = NULL;
        }
    }
}
