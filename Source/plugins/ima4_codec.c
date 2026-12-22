/*
 * ima4_codec.c - QuickTime IMA-ADPCM (ima4) audio decoder plugin.
 *
 * Ported from the AMP ima4 plugin; produces signed 16-bit big-endian
 * stereo PCM for the stock audio.sink path.
 */

#include <exec/types.h>
#include <exec/memory.h>
#include <proto/exec.h>

#include <libraries/ffplugin.h>
#include <libraries/fastforward.h>

/*
 * SCOPTIONS for the plugins folder sets UTILLIB, which makes SAS/C
 * lower 32-bit multiply/divide (output buffer sizing, sample-rate
 * frame counts, ...) to inline pragma calls into utility.library.
 * Those stubs read a global named UtilityBase, so we lazy-open
 * utility.library on the first instance. Same pattern as audio.sink.
 */
struct Library *UtilityBase = NULL;
static UWORD Ima4UtilityRefCount = 0;

struct Ima4CodecPriv {
    UBYTE            ic_HaveFormat;
    UBYTE            ic_Pad[3];
    struct FFAudioFormat ic_In;
    UBYTE           *ic_Src;
    ULONG            ic_SrcLen;
    UBYTE           *ic_Out;
    ULONG            ic_OutLen;
    ULONG            ic_OutCap;
};

static short Ima4IndexTable[16] = {
    -1, -1, -1, -1, 2, 4, 6, 8,
    -1, -1, -1, -1, 2, 4, 6, 8
};

static short Ima4StepSizeTable[89] = {
    7, 8, 9, 10, 11, 12, 13, 14, 16, 17,
    19, 21, 23, 25, 28, 31, 34, 37, 41, 45,
    50, 55, 60, 66, 73, 80, 88, 97, 107, 118,
    130, 143, 157, 173, 190, 209, 230, 253, 279, 307,
    337, 371, 408, 449, 494, 544, 598, 658, 724, 796,
    876, 963, 1060, 1166, 1282, 1411, 1552, 1707, 1878, 2066,
    2272, 2499, 2749, 3024, 3327, 3660, 4026, 4428, 4871, 5358,
    5894, 6484, 7132, 7845, 8630, 9493, 10442, 11487, 12635, 13899,
    15289, 16818, 18500, 20350, 22385, 24623, 27086, 29794, 32767
};

const UBYTE version[] = "$VER: ima4.codec 0.1 (FastForward)";

static CONST_STRPTR Ima4Types[] = {
    "ima4",
    NULL
};

static void Ima4CalcDvi(LONG *valpred, ULONG delta, LONG *index, LONG *step);
static void Ima4DecodeMono(const UBYTE *src, UWORD *dst, ULONG size);
static void Ima4DecodeStereo(const UBYTE *src, UWORD *dst, ULONG size);

static LONG FF_PLUGIN_ENTRY Ima4Probe(struct FFHost *host, struct FFProbe *probe);
static struct FFInstance *FF_PLUGIN_ENTRY Ima4Open(struct FFHost *host);
static LONG FF_PLUGIN_ENTRY Ima4Push(struct FFInstance *inst, struct FFBuffer *buf);
static LONG FF_PLUGIN_ENTRY Ima4Pull(struct FFInstance *inst, struct FFBuffer *buf);
static void FF_PLUGIN_ENTRY Ima4Close(struct FFInstance *inst);

struct FFPlugin Ima4CodecPlugin = {
    FF_PLUGIN_HEADER("org.amigazen.ima4.codec", FFK_CODEC,
                     FFC_AUDIO | FFC_REENTRANT, 0, 1),
    "IMA-ADPCM (QuickTime ima4) decoder",
    Ima4Types,
    Ima4Probe, Ima4Open, NULL,
    Ima4Push, Ima4Pull, Ima4Close,
    NULL, NULL, NULL, NULL
};

static void
Ima4CalcDvi(LONG *valpred, ULONG delta, LONG *index, LONG *step)
{
    LONG vpdiff;
    LONG sign;

    *index += Ima4IndexTable[delta];
    if (*index < 0) {
        *index = 0;
    } else if (*index > 88) {
        *index = 88;
    }
    sign = (LONG)(delta & 8);
    delta = delta & 7;
    vpdiff = *step >> 3;
    if (delta & 4) {
        vpdiff += *step;
    }
    if (delta & 2) {
        vpdiff += *step >> 1;
    }
    if (delta & 1) {
        vpdiff += *step >> 2;
    }
    if (sign) {
        *valpred -= vpdiff;
    } else {
        *valpred += vpdiff;
    }
    if (*valpred > 32767) {
        *valpred = 32767;
    } else if (*valpred < -32768) {
        *valpred = -32768;
    }
    *step = Ima4StepSizeTable[*index];
}

static void
Ima4DecodeMono(const UBYTE *src, UWORD *dst, ULONG size)
{
    ULONG todo;
    ULONG blockCnt;
    ULONG hiNibble;
    const UBYTE *from;
    UWORD *to;

    from = src;
    to = dst;
    todo = (size / 0x40UL) * 0x22UL;
    blockCnt = 0x40UL;
    hiNibble = 0;
    while (todo > 0) {
        LONG valPred;
        LONG index;
        LONG step;
        ULONG n;
        UBYTE firstNibble;
        ULONG loNibble;

        valPred = (LONG)((from[0] << 8) | from[1]);
        from += 2;
        index = valPred & 0x7f;
        if (index > 88) {
            index = 88;
        }
        valPred &= 0xff80;
        if (valPred & 0x8000) {
            valPred -= 0x10000;
        }
        step = Ima4StepSizeTable[index];
        todo -= 2;
        if (todo <= 0) {
            return;
        }
        firstNibble = 1;
        for (n = 0; n < blockCnt; n++) {
            if (firstNibble) {
                loNibble = *from++;
                hiNibble = (loNibble >> 4) & 0x0f;
                loNibble = loNibble & 0x0f;
                todo--;
                if (todo == 0) {
                    return;
                }
                firstNibble = 0;
            } else {
                loNibble = hiNibble;
                firstNibble = 1;
            }
            Ima4CalcDvi(&valPred, loNibble, &index, &step);
            *to++ = (UWORD)valPred;
        }
    }
}

static void
Ima4DecodeStereo(const UBYTE *src, UWORD *dst, ULONG size)
{
    ULONG todo;
    ULONG blockCnt;
    ULONG hiNibbleL;
    ULONG hiNibbleR;
    const UBYTE *from;
    const UBYTE *fromLeft;
    const UBYTE *fromRight;
    UWORD *to;

    from = src;
    to = dst;
    todo = ((size >> 1) / 0x40UL * 0x22UL);
    blockCnt = 0x40UL;
    fromLeft = from;
    fromRight = from + 0x22;
    hiNibbleL = 0;
    hiNibbleR = 0;
    while (todo > 0) {
        LONG lValPred;
        LONG rValPred;
        LONG lIndex;
        LONG rIndex;
        LONG lStep;
        LONG rStep;
        ULONG n;
        UBYTE firstNibble;
        ULONG loNibbleL;
        ULONG loNibbleR;

        lValPred = (LONG)((fromLeft[0] << 8) | fromLeft[1]);
        fromLeft += 2;
        lIndex = lValPred & 0x7f;
        if (lIndex > 88) {
            lIndex = 88;
        }
        lValPred &= 0xff80;
        if (lValPred & 0x8000) {
            lValPred -= 0x10000;
        }
        lStep = Ima4StepSizeTable[lIndex];

        rValPred = (LONG)((fromRight[0] << 8) | fromRight[1]);
        fromRight += 2;
        rIndex = rValPred & 0x7f;
        if (rIndex > 88) {
            rIndex = 88;
        }
        rValPred &= 0xff80;
        if (rValPred & 0x8000) {
            rValPred -= 0x10000;
        }
        rStep = Ima4StepSizeTable[rIndex];

        todo -= 2;
        if (todo <= 0) {
            return;
        }
        firstNibble = 1;
        for (n = 0; n < blockCnt; n++) {
            if (firstNibble) {
                loNibbleL = *fromLeft++;
                hiNibbleL = (loNibbleL >> 4) & 0x0f;
                loNibbleL = loNibbleL & 0x0f;
                loNibbleR = *fromRight++;
                hiNibbleR = (loNibbleR >> 4) & 0x0f;
                loNibbleR = loNibbleR & 0x0f;
                todo--;
                if (todo == 0) {
                    return;
                }
                firstNibble = 0;
            } else {
                loNibbleL = hiNibbleL;
                loNibbleR = hiNibbleR;
                firstNibble = 1;
            }
            Ima4CalcDvi(&lValPred, loNibbleL, &lIndex, &lStep);
            *to++ = (UWORD)lValPred;
            Ima4CalcDvi(&rValPred, loNibbleR, &rIndex, &rStep);
            *to++ = (UWORD)rValPred;
        }
        fromLeft += 0x22;
        fromRight += 0x22;
    }
}

static LONG FF_PLUGIN_ENTRY
Ima4Probe(struct FFHost *host, struct FFProbe *probe)
{
    (void)host;
    (void)probe;
    return 10;
}

static struct FFInstance *FF_PLUGIN_ENTRY
Ima4Open(struct FFHost *host)
{
    struct FFInstance *in;
    struct Ima4CodecPriv *priv;

    if (host == NULL) {
        return NULL;
    }

    if (Ima4UtilityRefCount == 0) {
        UtilityBase = (struct Library *)host->fh_OpenLibrary(
            (CONST_STRPTR)"utility.library", 37);
        if (UtilityBase == NULL) {
            return NULL;
        }
    }

    priv = (struct Ima4CodecPriv *)host->fh_Alloc(
        sizeof(struct Ima4CodecPriv), MEMF_CLEAR | MEMF_ANY);
    if (priv == NULL) {
        if (Ima4UtilityRefCount == 0 && UtilityBase != NULL) {
            host->fh_CloseLibrary((APTR)UtilityBase);
            UtilityBase = NULL;
        }
        return NULL;
    }
    in = (struct FFInstance *)host->fh_Alloc(sizeof(struct FFInstance),
        MEMF_CLEAR | MEMF_ANY);
    if (in == NULL) {
        host->fh_Free(priv, sizeof(struct Ima4CodecPriv));
        if (Ima4UtilityRefCount == 0 && UtilityBase != NULL) {
            host->fh_CloseLibrary((APTR)UtilityBase);
            UtilityBase = NULL;
        }
        return NULL;
    }
    in->fi_Host = host;
    in->fi_Plugin = &Ima4CodecPlugin;
    in->fi_Private = priv;
    Ima4UtilityRefCount++;
    return in;
}

static LONG FF_PLUGIN_ENTRY
Ima4Push(struct FFInstance *inst, struct FFBuffer *buf)
{
    struct Ima4CodecPriv *priv;
    struct FFHost *host;
    UBYTE *nb;
    ULONG outbytes;
    ULONG outcap;
    UWORD *outw;
    ULONG ch;
    ULONG i;
    UBYTE *dst;
    UWORD sample;

    if (inst == NULL || inst->fi_Private == NULL || buf == NULL) {
        return -1;
    }
    priv = (struct Ima4CodecPriv *)inst->fi_Private;
    host = inst->fi_Host;
    if (buf->fb_Type == FFBT_PACKET) {
        priv->ic_In = buf->fb_Audio;
        priv->ic_HaveFormat = 1;
    }
    if (priv->ic_Src != NULL) {
        host->fh_Free(priv->ic_Src, priv->ic_SrcLen);
        priv->ic_Src = NULL;
        priv->ic_SrcLen = 0;
    }
    if (priv->ic_Out != NULL) {
        host->fh_Free(priv->ic_Out, priv->ic_OutCap);
        priv->ic_Out = NULL;
        priv->ic_OutCap = 0;
        priv->ic_OutLen = 0;
    }
    nb = (UBYTE *)host->fh_Alloc(buf->fb_Size, MEMF_ANY);
    if (nb == NULL) {
        return -1;
    }
    for (i = 0; i < buf->fb_Size; i++) {
        nb[i] = ((UBYTE *)buf->fb_Data)[i];
    }
    priv->ic_Src = nb;
    priv->ic_SrcLen = buf->fb_Size;

    ch = priv->ic_In.af_Channels;
    if (ch == 0) {
        ch = 1;
    }
    if (ch > 1) {
        outcap = ((buf->fb_Size >> 1) / 0x40UL * 0x22UL) * 4UL;
    } else {
        outcap = (buf->fb_Size / 0x40UL * 0x22UL) * 4UL;
    }
    outw = (UWORD *)host->fh_Alloc(outcap, MEMF_ANY);
    if (outw == NULL) {
        return -1;
    }
    if (ch > 1) {
        Ima4DecodeStereo(nb, outw, buf->fb_Size);
        outbytes = outcap;
    } else {
        Ima4DecodeMono(nb, outw, buf->fb_Size);
        outbytes = (buf->fb_Size / 0x40UL * 0x22UL) * 4UL;
    }
    host->fh_Free(nb, priv->ic_SrcLen);
    priv->ic_Src = NULL;
    priv->ic_SrcLen = 0;

    dst = (UBYTE *)host->fh_Alloc(outbytes, MEMF_ANY);
    if (dst == NULL) {
        host->fh_Free(outw, outcap);
        return -1;
    }
    for (i = 0; i < outbytes / 2UL; i++) {
        sample = outw[i];
        dst[i * 2 + 0] = (UBYTE)(sample >> 8);
        dst[i * 2 + 1] = (UBYTE)(sample & 0xFF);
    }
    host->fh_Free(outw, outcap);
    if (ch == 1) {
        ULONG j;
        ULONG samples;

        samples = outbytes / 4UL;
        for (j = samples; j > 0; j--) {
            ULONG k;

            k = j - 1;
            dst[k * 4 + 0] = dst[k * 2 + 0];
            dst[k * 4 + 1] = dst[k * 2 + 1];
            dst[k * 4 + 2] = dst[k * 2 + 0];
            dst[k * 4 + 3] = dst[k * 2 + 1];
        }
    }
    priv->ic_Out = dst;
    priv->ic_OutLen = outbytes;
    priv->ic_OutCap = outbytes;
    return 0;
}

static LONG FF_PLUGIN_ENTRY
Ima4Pull(struct FFInstance *inst, struct FFBuffer *buf)
{
    struct Ima4CodecPriv *priv;
    ULONG i;

    if (inst == NULL || inst->fi_Private == NULL || buf == NULL) {
        return -1;
    }
    priv = (struct Ima4CodecPriv *)inst->fi_Private;
    if (priv->ic_Out == NULL || priv->ic_OutLen == 0) {
        return -1;
    }
    if (priv->ic_OutLen > buf->fb_Size) {
        return -1;
    }
    for (i = 0; i < priv->ic_OutLen; i++) {
        ((UBYTE *)buf->fb_Data)[i] = priv->ic_Out[i];
    }
    buf->fb_Size = priv->ic_OutLen;
    buf->fb_Type = FFBT_PCM;
    buf->fb_Flags = 0;
    CopyMem((APTR)&priv->ic_In, (APTR)&buf->fb_Audio,
        sizeof(struct FFAudioFormat));
    buf->fb_Audio.af_Format = FFAF_S16BE;
    buf->fb_Audio.af_Bits = 16;
    buf->fb_Audio.af_Channels = 2;
    inst->fi_Host->fh_Free(priv->ic_Out, priv->ic_OutCap);
    priv->ic_Out = NULL;
    priv->ic_OutLen = 0;
    priv->ic_OutCap = 0;
    return 0;
}

static void FF_PLUGIN_ENTRY
Ima4Close(struct FFInstance *inst)
{
    struct Ima4CodecPriv *priv;
    struct FFHost *host;

    if (inst == NULL || inst->fi_Private == NULL) {
        return;
    }
    host = inst->fi_Host;
    priv = (struct Ima4CodecPriv *)inst->fi_Private;
    if (priv->ic_Src != NULL) {
        host->fh_Free(priv->ic_Src, priv->ic_SrcLen);
    }
    if (priv->ic_Out != NULL) {
        host->fh_Free(priv->ic_Out, priv->ic_OutCap);
    }
    host->fh_Free(priv, sizeof(struct Ima4CodecPriv));
    host->fh_Free(inst, sizeof(struct FFInstance));

    if (host != NULL && Ima4UtilityRefCount > 0) {
        Ima4UtilityRefCount--;
        if (Ima4UtilityRefCount == 0 && UtilityBase != NULL) {
            host->fh_CloseLibrary((APTR)UtilityBase);
            UtilityBase = NULL;
        }
    }
}
