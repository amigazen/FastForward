/*
 * SPDX-License-Identifier: BSD-2-Clause
 * SPDX-FileCopyrightText: Copyright 2026 amigazen project
 *
 * vorbis_codec.c - Ogg Vorbis decoder via bundled Tremor (Xiph BSD)
 */

#include <exec/types.h>
#include <exec/memory.h>
#include <proto/exec.h>
#include <proto/dos.h>
#include <proto/utility.h>

#include <libraries/ffplugin.h>
#include <fastforward/ff_string.h>

/* Bare includes; smakefile adds INCLUDEDIR=/3rdparty/tremor for
 * this object so '..' is never written here (SAS/C rejects '..'
 * in #include). */
#include "ivorbiscodec.h"
#include "ivorbisfile.h"

/*
 * The plugin SCOPTIONS sets UTILLIB, so the 32-bit integer multiply
 * and divide that Tremor's fixed-point decode (and this wrapper) rely
 * on are emitted as calls into utility.library (UMult32 / UDivMod32).
 * The linked Tremor objects therefore reference _UtilityBase, so the
 * wrapper owns a single non-static global that every object resolves
 * against. The library is opened lazily on the first Open() and
 * released by the last Close(), mirroring fpadpcm.codec / ima4.codec.
 */
struct Library *UtilityBase = NULL;
static ULONG VorbUtilityRefCount = 0;

struct VorbCodecPriv {
    struct FFAudioFormat cp_In;
    UBYTE             cp_HaveFormat;
    UBYTE             cp_HaveVf;
    UBYTE             cp_Pad[2];
    OggVorbis_File    cp_Vf;
    UBYTE            *cp_OggData;
    ULONG             cp_OggLen;
    ULONG             cp_OggPos;
};

static CONST_STRPTR VorbCodecTypes[] = { "vorb", NULL };
const UBYTE version[] = "$VER: vorbis.codec 0.1 (FastForward)";

static LONG FF_PLUGIN_ENTRY VorbProbe(struct FFHost *host, struct FFProbe *probe);
static struct FFInstance *FF_PLUGIN_ENTRY VorbOpen(struct FFHost *host);
static LONG FF_PLUGIN_ENTRY VorbPush(struct FFInstance *inst, struct FFBuffer *buf);
static LONG FF_PLUGIN_ENTRY VorbPull(struct FFInstance *inst, struct FFBuffer *buf);
static void FF_PLUGIN_ENTRY VorbClose(struct FFInstance *inst);

static size_t vorb_read(void *ptr, size_t size, size_t nmemb, void *datasource);
static int vorb_seek(void *datasource, ogg_int64_t offset, int whence);
static int vorb_close(void *datasource);
static long vorb_tell(void *datasource);

static ov_callbacks vorb_cb = {
    vorb_read, vorb_seek, vorb_close, vorb_tell
};

struct FFPlugin VorbCodecPlugin = {
    FF_PLUGIN_HEADER("org.amigazen.vorbis.codec", FFK_CODEC,
                     FFC_AUDIO | FFC_REENTRANT, 0, 1),
    "Ogg Vorbis decoder (Tremor)",
    VorbCodecTypes,
    VorbProbe, VorbOpen, NULL,
    VorbPush, VorbPull, VorbClose,
    NULL, NULL, NULL, NULL
};

static size_t
vorb_read(void *ptr, size_t size, size_t nmemb, void *datasource)
{
    struct VorbCodecPriv *priv;
    size_t want;
    size_t avail;

    priv = (struct VorbCodecPriv *)datasource;
    if (priv == NULL || priv->cp_OggData == NULL) {
        return 0;
    }
    want = size * nmemb;
    avail = (size_t)(priv->cp_OggLen - priv->cp_OggPos);
    if (want > avail) {
        want = avail;
    }
    if (want > 0) {
        CopyMem(priv->cp_OggData + priv->cp_OggPos, ptr, (ULONG)want);
        priv->cp_OggPos += (ULONG)want;
    }
    return want;
}

static int
vorb_seek(void *datasource, ogg_int64_t offset, int whence)
{
    struct VorbCodecPriv *priv;

    priv = (struct VorbCodecPriv *)datasource;
    if (priv == NULL) {
        return -1;
    }
    if (whence == SEEK_SET) {
        priv->cp_OggPos = (ULONG)offset;
    } else if (whence == SEEK_CUR) {
        priv->cp_OggPos += (ULONG)offset;
    } else if (whence == SEEK_END) {
        priv->cp_OggPos = priv->cp_OggLen + (ULONG)offset;
    }
    if (priv->cp_OggPos > priv->cp_OggLen) {
        return -1;
    }
    return 0;
}

static int
vorb_close(void *datasource)
{
    (void)datasource;
    return 0;
}

static long
vorb_tell(void *datasource)
{
    struct VorbCodecPriv *priv;

    priv = (struct VorbCodecPriv *)datasource;
    if (priv == NULL) {
        return -1;
    }
    return (long)priv->cp_OggPos;
}

static LONG FF_PLUGIN_ENTRY
VorbProbe(struct FFHost *host, struct FFProbe *probe)
{
    (void)host;
    (void)probe;
    return 0;
}

static struct FFInstance *FF_PLUGIN_ENTRY
VorbOpen(struct FFHost *host)
{
    struct FFInstance *in;
    struct VorbCodecPriv *priv;

    if (host == NULL) {
        return NULL;
    }
    if (VorbUtilityRefCount == 0) {
        UtilityBase = (struct Library *)host->fh_OpenLibrary(
            (CONST_STRPTR)"utility.library", 37);
        if (UtilityBase == NULL) {
            return NULL;
        }
    }
    in = (struct FFInstance *)host->fh_Alloc(sizeof(struct FFInstance),
        MEMF_CLEAR | MEMF_ANY);
    if (in == NULL) {
        if (VorbUtilityRefCount == 0 && UtilityBase != NULL) {
            host->fh_CloseLibrary((APTR)UtilityBase);
            UtilityBase = NULL;
        }
        return NULL;
    }
    priv = (struct VorbCodecPriv *)host->fh_Alloc(sizeof(struct VorbCodecPriv),
        MEMF_CLEAR | MEMF_ANY);
    if (priv == NULL) {
        host->fh_Free(in, sizeof(struct FFInstance));
        if (VorbUtilityRefCount == 0 && UtilityBase != NULL) {
            host->fh_CloseLibrary((APTR)UtilityBase);
            UtilityBase = NULL;
        }
        return NULL;
    }
    in->fi_Plugin = &VorbCodecPlugin;
    in->fi_Host = host;
    in->fi_Private = priv;
    VorbUtilityRefCount++;
    return in;
}

static LONG FF_PLUGIN_ENTRY
VorbPush(struct FFInstance *inst, struct FFBuffer *buf)
{
    struct VorbCodecPriv *priv;
    UBYTE *nb;
    int rc;

    if (inst == NULL || inst->fi_Private == NULL || buf == NULL) {
        return -1;
    }
    priv = (struct VorbCodecPriv *)inst->fi_Private;

    if (buf->fb_Type == FFBT_PACKET) {
        CopyMem((APTR)&buf->fb_Audio, (APTR)&priv->cp_In,
            sizeof(struct FFAudioFormat));
        priv->cp_HaveFormat = 1;
    }

    if (priv->cp_HaveVf != 0) {
        ov_clear(&priv->cp_Vf);
        priv->cp_HaveVf = 0;
    }
    if (priv->cp_OggData != NULL) {
        inst->fi_Host->fh_Free(priv->cp_OggData, priv->cp_OggLen);
        priv->cp_OggData = NULL;
        priv->cp_OggLen = 0;
    }

    nb = (UBYTE *)inst->fi_Host->fh_Alloc(buf->fb_Size, MEMF_ANY);
    if (nb == NULL) {
        return -1;
    }
    FFCopyBytes(buf->fb_Data, nb, buf->fb_Size);
    priv->cp_OggData = nb;
    priv->cp_OggLen = buf->fb_Size;
    priv->cp_OggPos = 0;

    rc = ov_open_callbacks(priv, &priv->cp_Vf, NULL, 0, vorb_cb);
    if (rc < 0) {
        return -1;
    }
    priv->cp_HaveVf = 1;
    return 0;
}

static LONG FF_PLUGIN_ENTRY
VorbPull(struct FFInstance *inst, struct FFBuffer *buf)
{
    struct VorbCodecPriv *priv;
    long ret;
    int section;
    vorbis_info *vi;
    long outbytes;

    if (inst == NULL || inst->fi_Private == NULL || buf == NULL) {
        return -1;
    }
    priv = (struct VorbCodecPriv *)inst->fi_Private;
    if (priv->cp_HaveVf == 0) {
        buf->fb_Size = 0;
        return 0;
    }

    vi = ov_info(&priv->cp_Vf, -1);
    if (vi == NULL) {
        return -1;
    }

    if (buf->fb_Data == NULL) {
        buf->fb_Size = 0;
        return 0;
    }

    ret = ov_read(&priv->cp_Vf, (char *)buf->fb_Data, (int)buf->fb_Size,
        &section);
    if (ret == 0) {
        buf->fb_Size = 0;
        buf->fb_Flags |= FFBF_EOF;
        return 0;
    }
    if (ret < 0) {
        return -1;
    }

    outbytes = ret;
    buf->fb_Size = (ULONG)outbytes;
    buf->fb_Type = FFBT_PCM;
    buf->fb_Flags = 0;
    buf->fb_Audio.af_SampleRate = (ULONG)vi->rate;
    buf->fb_Audio.af_Channels = (UWORD)vi->channels;
    buf->fb_Audio.af_Format = FFAF_S16BE;
    buf->fb_Audio.af_Bits = 16;
    return 0;
}

static void FF_PLUGIN_ENTRY
VorbClose(struct FFInstance *inst)
{
    struct FFHost *host;
    struct VorbCodecPriv *priv;

    if (inst == NULL) {
        return;
    }
    host = inst->fi_Host;
    priv = (struct VorbCodecPriv *)inst->fi_Private;
    if (priv != NULL) {
        if (priv->cp_HaveVf != 0) {
            ov_clear(&priv->cp_Vf);
        }
        if (priv->cp_OggData != NULL) {
            host->fh_Free(priv->cp_OggData, priv->cp_OggLen);
        }
        host->fh_Free(priv, sizeof(struct VorbCodecPriv));
    }
    host->fh_Free(inst, sizeof(struct FFInstance));

    if (VorbUtilityRefCount > 0) {
        VorbUtilityRefCount--;
        if (VorbUtilityRefCount == 0 && UtilityBase != NULL) {
            host->fh_CloseLibrary((APTR)UtilityBase);
            UtilityBase = NULL;
        }
    }
}
