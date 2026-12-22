/*
 * SPDX-License-Identifier: BSD-2-Clause
 * SPDX-FileCopyrightText: Copyright 2026 amigazen project
 *
 * http_live_source.c - HTTP/HTTPS live byte source via amihttp.library.
 *
 * Tier-2 amihttp flow (see amihttp/SDK/Examples/AGet.c and
 * async_demo.c): NewHttpSession, NewHttpTransaction,
 * HttpTransactionPerform, then HttpTransactionReadBody in a loop.
 *
 * ICY/Shoutcast metadata blocks (icy-metaint) are stripped before bytes
 * reach the demuxer, matching the http.stream / internet-radio pattern.
 */

#include <exec/types.h>
#include <exec/memory.h>
#include <proto/exec.h>

#include <libraries/ffplugin.h>
#include <libraries/fastforward.h>
#include <fastforward/ff_string.h>

#include <libraries/amihttp.h>
#include <proto/amihttp.h>

struct Library *HttpBase;

#define HL_READ_CHUNK       8192UL
#define HL_STASH_CAP        16384UL
#define HL_DEFAULT_UA       "FastForward-http-live/0.1 (amihttp)"
#define HL_ICY_STATE_AUDIO  0
#define HL_ICY_STATE_META_LEN 1
#define HL_ICY_STATE_META_SKIP 2

struct HttpLiveSourcePriv {
    struct HttpSession     *sp_Session;
    struct HttpTransaction *sp_Txn;
    STRPTR                  sp_Url;
    STRPTR                  sp_UserAgent;
    ULONG                   sp_TotalBytes;
    UBYTE                  *sp_Stash;
    ULONG                   sp_StashLen;
    ULONG                   sp_StashPos;
    LONG                    sp_MetaInt;
    LONG                    sp_AudioUntilMeta;
    UBYTE                   sp_IcyState;
    UBYTE                   sp_MetaLenByte;
    LONG                    sp_MetaLeft;
    UBYTE                   sp_Performed;
    UBYTE                   sp_Eof;
    UBYTE                   sp_HttpOpen;
    UBYTE                   sp_Pad;
};

static CONST_STRPTR HttpLiveTypes[] = {
    "http/live",
    "http/stream",
    NULL
};

const UBYTE version[] =
    "$VER: http-live.source 0.1 (FastForward)";

static LONG FF_PLUGIN_ENTRY HttpLiveProbe(struct FFHost *host,
    struct FFProbe *probe);
static struct FFInstance *FF_PLUGIN_ENTRY HttpLiveOpen(struct FFHost *host);
static LONG FF_PLUGIN_ENTRY HttpLiveConfigure(struct FFInstance *inst,
    struct TagItem *tags);
static LONG FF_PLUGIN_ENTRY HttpLivePull(struct FFInstance *inst,
    struct FFBuffer *buf);
static void FF_PLUGIN_ENTRY HttpLiveClose(struct FFInstance *inst);

static ULONG HttpLivePathIsUrl(CONST_STRPTR path);
static LONG HttpLiveParsePositive(STRPTR s);
static void HttpLiveFreeStash(struct HttpLiveSourcePriv *priv,
    struct FFHost *host);
static LONG HttpLiveEnsureStash(struct HttpLiveSourcePriv *priv,
    struct FFHost *host);
static LONG HttpLiveReadWire(struct HttpLiveSourcePriv *priv);
static ULONG HttpLiveCopyAudio(struct HttpLiveSourcePriv *priv,
    UBYTE *dst, ULONG maxBytes);
static LONG HttpLiveProcessIcy(struct HttpLiveSourcePriv *priv,
    UBYTE *dst, ULONG maxBytes, ULONG *outCopied);

struct FFPlugin HttpLiveSourcePlugin = {
    FF_PLUGIN_HEADER("org.amigazen.http-live.source", FFK_SOURCE,
                     FFC_AUDIO | FFC_VIDEO | FFC_REENTRANT | FFC_DATA, 0, 3),
    "FastForward HTTP live source (amihttp)",
    HttpLiveTypes,
    HttpLiveProbe, HttpLiveOpen, HttpLiveConfigure,
    NULL, HttpLivePull, HttpLiveClose,
    NULL, NULL, NULL, NULL
};

static ULONG
HttpLivePathIsUrl(CONST_STRPTR path)
{
    if (path == NULL) {
        return 0;
    }
    if (path[0] == 'h' && path[1] == 't' && path[2] == 't' &&
        path[3] == 'p' && path[4] == ':' && path[5] == '/' &&
        path[6] == '/') {
        return 1;
    }
    if (path[0] == 'h' && path[1] == 't' && path[2] == 't' &&
        path[3] == 'p' && path[4] == 's' && path[5] == ':' &&
        path[6] == '/' && path[7] == '/') {
        return 1;
    }
    return 0;
}

static LONG
HttpLiveParsePositive(STRPTR s)
{
    LONG value;
    LONG any;

    value = 0;
    any = 0;
    if (s == NULL) {
        return -1;
    }
    while (s[0] == ' ' || s[0] == '\t') {
        s++;
    }
    while (s[0] >= '0' && s[0] <= '9') {
        any = 1;
        value = value * 10 + (LONG)(s[0] - '0');
        s++;
    }
    if (!any || value <= 0) {
        return -1;
    }
    return value;
}

static LONG FF_PLUGIN_ENTRY
HttpLiveProbe(struct FFHost *host, struct FFProbe *probe)
{
    (void)host;

    if (probe == NULL || probe->fp_Path == NULL) {
        return 0;
    }
    if (!HttpLivePathIsUrl(probe->fp_Path)) {
        return 0;
    }
    return 90;
}

static struct FFInstance *FF_PLUGIN_ENTRY
HttpLiveOpen(struct FFHost *host)
{
    struct FFInstance *in;
    struct HttpLiveSourcePriv *priv;

    if (host == NULL) {
        return NULL;
    }

    in = (struct FFInstance *)host->fh_Alloc(sizeof(struct FFInstance),
        MEMF_CLEAR | MEMF_ANY);
    if (in == NULL) {
        return NULL;
    }

    priv = (struct HttpLiveSourcePriv *)host->fh_Alloc(
        sizeof(struct HttpLiveSourcePriv), MEMF_CLEAR | MEMF_ANY);
    if (priv == NULL) {
        host->fh_Free(in, sizeof(struct FFInstance));
        return NULL;
    }

    in->fi_Host = host;
    in->fi_Plugin = &HttpLiveSourcePlugin;
    in->fi_Private = priv;
    in->fi_PortIndex = 0;

    return in;
}

static void
HttpLiveFreeStash(struct HttpLiveSourcePriv *priv, struct FFHost *host)
{
    if (priv == NULL || host == NULL) {
        return;
    }
    if (priv->sp_Stash != NULL) {
        host->fh_Free(priv->sp_Stash, HL_STASH_CAP);
        priv->sp_Stash = NULL;
    }
    priv->sp_StashLen = 0;
    priv->sp_StashPos = 0;
}

static LONG
HttpLiveEnsureStash(struct HttpLiveSourcePriv *priv, struct FFHost *host)
{
    if (priv->sp_Stash != NULL) {
        return 0;
    }
    priv->sp_Stash = (UBYTE *)host->fh_Alloc(HL_STASH_CAP, MEMF_ANY);
    if (priv->sp_Stash == NULL) {
        return -1;
    }
    priv->sp_StashLen = 0;
    priv->sp_StashPos = 0;
    return 0;
}

static LONG
HttpLiveReadWire(struct HttpLiveSourcePriv *priv)
{
    LONG n;
    ULONG space;

    if (priv == NULL || priv->sp_Txn == NULL || priv->sp_Stash == NULL) {
        return -1;
    }
    if (!priv->sp_Performed) {
        return -1;
    }

    while (priv->sp_StashLen < HL_STASH_CAP) {
        space = HL_STASH_CAP - priv->sp_StashLen;
        if (space > HL_READ_CHUNK) {
            space = HL_READ_CHUNK;
        }
        n = HttpTransactionReadBody(priv->sp_Txn,
            (APTR)(priv->sp_Stash + priv->sp_StashLen), space);
        if (n < 0) {
            return -1;
        }
        if (n == 0) {
            if (HttpError() != 0) {
                return -1;
            }
            priv->sp_Eof = 1;
            return 0;
        }
        priv->sp_StashLen += (ULONG)n;
        priv->sp_TotalBytes += (ULONG)n;
        if (priv->sp_StashLen >= HL_STASH_CAP) {
            break;
        }
    }
    return 0;
}

static ULONG
HttpLiveCopyAudio(struct HttpLiveSourcePriv *priv, UBYTE *dst, ULONG maxBytes)
{
    ULONG avail;
    ULONG chunk;

    avail = priv->sp_StashLen - priv->sp_StashPos;
    if (avail == 0 || maxBytes == 0 || dst == NULL) {
        return 0;
    }
    chunk = avail;
    if (chunk > maxBytes) {
        chunk = maxBytes;
    }
    FFCopyBytes((APTR)(priv->sp_Stash + priv->sp_StashPos), (APTR)dst, chunk);
    priv->sp_StashPos += chunk;
    if (priv->sp_StashPos >= priv->sp_StashLen) {
        priv->sp_StashLen = 0;
        priv->sp_StashPos = 0;
    }
    return chunk;
}

static LONG
HttpLiveProcessIcy(struct HttpLiveSourcePriv *priv, UBYTE *dst, ULONG maxBytes,
    ULONG *outCopied)
{
    ULONG copied;
    ULONG take;
    UBYTE b;

    copied = 0;
    *outCopied = 0;

    if (priv->sp_MetaInt <= 0) {
        copied = HttpLiveCopyAudio(priv, dst, maxBytes);
        *outCopied = copied;
        return 0;
    }

    while (copied < maxBytes) {
        if (priv->sp_IcyState == HL_ICY_STATE_AUDIO) {
            if (priv->sp_AudioUntilMeta <= 0) {
                priv->sp_IcyState = HL_ICY_STATE_META_LEN;
                priv->sp_MetaLenByte = 0;
                continue;
            }
            take = (ULONG)priv->sp_AudioUntilMeta;
            if (take > maxBytes - copied) {
                take = maxBytes - copied;
            }
            take = HttpLiveCopyAudio(priv, dst + copied, take);
            if (take == 0) {
                break;
            }
            copied += take;
            priv->sp_AudioUntilMeta -= (LONG)take;
            continue;
        }

        if (priv->sp_IcyState == HL_ICY_STATE_META_LEN) {
            if (priv->sp_StashPos >= priv->sp_StashLen) {
                break;
            }
            b = priv->sp_Stash[priv->sp_StashPos++];
            if (priv->sp_StashPos >= priv->sp_StashLen) {
                priv->sp_StashLen = 0;
                priv->sp_StashPos = 0;
            }
            priv->sp_MetaLenByte = b;
            priv->sp_MetaLeft = (LONG)priv->sp_MetaLenByte * 16;
            priv->sp_IcyState = HL_ICY_STATE_META_SKIP;
            if (priv->sp_MetaLeft <= 0) {
                priv->sp_IcyState = HL_ICY_STATE_AUDIO;
                priv->sp_AudioUntilMeta = priv->sp_MetaInt;
            }
            continue;
        }

        if (priv->sp_IcyState == HL_ICY_STATE_META_SKIP) {
            while (priv->sp_MetaLeft > 0 &&
                priv->sp_StashPos < priv->sp_StashLen) {
                priv->sp_StashPos++;
                priv->sp_MetaLeft--;
            }
            if (priv->sp_StashPos >= priv->sp_StashLen) {
                priv->sp_StashLen = 0;
                priv->sp_StashPos = 0;
            }
            if (priv->sp_MetaLeft <= 0) {
                priv->sp_IcyState = HL_ICY_STATE_AUDIO;
                priv->sp_AudioUntilMeta = priv->sp_MetaInt;
            } else {
                break;
            }
        }
    }

    *outCopied = copied;
    return 0;
}

static LONG FF_PLUGIN_ENTRY
HttpLiveConfigure(struct FFInstance *inst, struct TagItem *tags)
{
    struct HttpLiveSourcePriv *priv;
    struct FFHost *host;
    struct TagItem *t;
    STRPTR url;
    STRPTR useragent;
    ULONG len;
    LONG rv;
    LONG status;
    STRPTR metaint_hdr;

    if (inst == NULL || inst->fi_Private == NULL || tags == NULL) {
        return -1;
    }

    priv = (struct HttpLiveSourcePriv *)inst->fi_Private;
    host = inst->fi_Host;
    url = NULL;
    useragent = (STRPTR)HL_DEFAULT_UA;

    for (t = tags; t->ti_Tag != TAG_DONE; t++) {
        if (t->ti_Tag == FFT_Path && t->ti_Data != 0) {
            url = (STRPTR)t->ti_Data;
        } else if (t->ti_Tag == FFSO_URL && t->ti_Data != 0) {
            url = (STRPTR)t->ti_Data;
        } else if (t->ti_Tag == FFSO_UserAgent && t->ti_Data != 0) {
            useragent = (STRPTR)t->ti_Data;
        }
    }

    if (url == NULL || !HttpLivePathIsUrl(url)) {
        return -1;
    }

    if (priv->sp_Url != NULL) {
        host->fh_Free(priv->sp_Url, FFStrLen(priv->sp_Url) + 1);
        priv->sp_Url = NULL;
    }
    if (priv->sp_UserAgent != NULL &&
        priv->sp_UserAgent != (STRPTR)HL_DEFAULT_UA) {
        host->fh_Free(priv->sp_UserAgent,
            FFStrLen(priv->sp_UserAgent) + 1);
        priv->sp_UserAgent = NULL;
    }

    len = FFStrLen(url);
    priv->sp_Url = (STRPTR)host->fh_Alloc(len + 1, MEMF_ANY);
    if (priv->sp_Url == NULL) {
        return -1;
    }
    FFStrCopy(priv->sp_Url, url);

    if (useragent != NULL && useragent[0] != '\0') {
        len = FFStrLen(useragent);
        priv->sp_UserAgent = (STRPTR)host->fh_Alloc(len + 1, MEMF_ANY);
        if (priv->sp_UserAgent == NULL) {
            return -1;
        }
        FFStrCopy(priv->sp_UserAgent, useragent);
    } else {
        priv->sp_UserAgent = (STRPTR)HL_DEFAULT_UA;
    }

    if (HttpLiveEnsureStash(priv, host) < 0) {
        return -1;
    }

    if (!priv->sp_HttpOpen) {
        HttpBase = (struct Library *)host->fh_OpenLibrary(
            (STRPTR)AMIHTTPNAME, AMIHTTPVERSION);
        if (HttpBase == NULL) {
            return -1;
        }
        priv->sp_HttpOpen = 1;
    }

    rv = HttpBaseTags(
        HTBT_DEFAULT_USERAGENT, (ULONG)priv->sp_UserAgent,
        HTBT_DEFAULT_TIMEOUT,   (ULONG)120,
        HTBT_MAX_IDLE_CONNECTIONS, (ULONG)2,
        HTBT_IDLE_TIMEOUT,      (ULONG)30,
        TAG_DONE);
    if (!rv) {
        return -1;
    }

    if (priv->sp_Session == NULL) {
        priv->sp_Session = NewHttpSession();
        if (priv->sp_Session == NULL) {
            return -1;
        }
    }

    rv = SetHttpSessionAttrs(
        priv->sp_Session,
        HTSA_USERAGENT,        (ULONG)priv->sp_UserAgent,
        HTSA_FOLLOW_REDIRECTS, (ULONG)TRUE,
        HTSA_MAX_REDIRECTS,    (ULONG)8,
        HTSA_KEEPALIVE,        (ULONG)FALSE,
        HTSA_CONNECT_TIMEOUT,  (ULONG)60,
        HTSA_READ_TIMEOUT,     (ULONG)0,
        TAG_DONE);
    if (!rv) {
        return -1;
    }

    if (priv->sp_Txn != NULL) {
        DisposeHttpTransaction(priv->sp_Txn);
        priv->sp_Txn = NULL;
    }

    priv->sp_Txn = NewHttpTransaction(priv->sp_Session);
    if (priv->sp_Txn == NULL) {
        return -1;
    }

    rv = SetHttpTransactionAttrs(
        priv->sp_Txn,
        HTTA_URL,       (ULONG)priv->sp_Url,
        HTTA_METHOD,    (ULONG)"GET",
        HTTA_USERAGENT, (ULONG)priv->sp_UserAgent,
        HTTA_NO_CACHE,  (ULONG)TRUE,
        TAG_DONE);
    if (!rv) {
        return -1;
    }

    rv = HttpTransactionPerform(priv->sp_Txn);
    if (!rv) {
        return -1;
    }

    status = HttpTransactionGetStatusCode(priv->sp_Txn);
    if (status < 200 || status >= 300) {
        return -1;
    }

    priv->sp_Performed = 1;
    priv->sp_Eof = 0;
    priv->sp_StashLen = 0;
    priv->sp_StashPos = 0;
    priv->sp_MetaInt = -1;
    priv->sp_AudioUntilMeta = 0;
    priv->sp_IcyState = HL_ICY_STATE_AUDIO;
    priv->sp_MetaLeft = 0;

    metaint_hdr = HttpTransactionRespHeader(priv->sp_Txn,
        (STRPTR)"icy-metaint");
    if (metaint_hdr == NULL) {
        metaint_hdr = HttpTransactionRespHeader(priv->sp_Txn,
            (STRPTR)"Icy-Metaint");
    }
    if (metaint_hdr != NULL) {
        priv->sp_MetaInt = HttpLiveParsePositive(metaint_hdr);
        if (priv->sp_MetaInt > 0) {
            priv->sp_AudioUntilMeta = priv->sp_MetaInt;
            priv->sp_IcyState = HL_ICY_STATE_AUDIO;
        }
    }

    return 0;
}

static LONG FF_PLUGIN_ENTRY
HttpLivePull(struct FFInstance *inst, struct FFBuffer *buf)
{
    struct HttpLiveSourcePriv *priv;
    ULONG copied;
    ULONG chunk;
    ULONG want;
    LONG rv;

    if (inst == NULL || inst->fi_Private == NULL || buf == NULL) {
        return -1;
    }

    priv = (struct HttpLiveSourcePriv *)inst->fi_Private;
    if (!priv->sp_Performed || priv->sp_Txn == NULL) {
        buf->fb_Flags = FFBF_ERROR;
        buf->fb_Size = 0;
        return -1;
    }

    if (priv->sp_Eof && priv->sp_StashPos >= priv->sp_StashLen) {
        buf->fb_Flags = FFBF_EOF;
        buf->fb_Size = 0;
        return 0;
    }

    want = buf->fb_Size;
    if (want == 0) {
        want = HL_READ_CHUNK;
    }
    if (buf->fb_Data == NULL) {
        buf->fb_Flags = FFBF_ERROR;
        buf->fb_Size = 0;
        return -1;
    }

    copied = 0;
    while (copied < want) {
        if (priv->sp_StashPos >= priv->sp_StashLen && !priv->sp_Eof) {
            rv = HttpLiveReadWire(priv);
            if (rv < 0) {
                buf->fb_Flags = FFBF_ERROR;
                buf->fb_Size = 0;
                return -1;
            }
        }
        if (priv->sp_StashPos >= priv->sp_StashLen) {
            break;
        }

        chunk = 0;
        rv = HttpLiveProcessIcy(priv, (UBYTE *)buf->fb_Data + copied,
            want - copied, &chunk);
        if (rv < 0) {
            buf->fb_Flags = FFBF_ERROR;
            buf->fb_Size = 0;
            return -1;
        }
        if (chunk == 0) {
            if (priv->sp_Eof) {
                break;
            }
            continue;
        }
        copied += chunk;
    }

    buf->fb_Size = copied;
    buf->fb_Type = FFBT_PACKET;
    buf->fb_Flags = 0;
    if (copied == 0 && priv->sp_Eof) {
        buf->fb_Flags = FFBF_EOF;
    }
    return 0;
}

static void FF_PLUGIN_ENTRY
HttpLiveClose(struct FFInstance *inst)
{
    struct HttpLiveSourcePriv *priv;
    struct FFHost *host;

    if (inst == NULL || inst->fi_Private == NULL) {
        return;
    }

    host = inst->fi_Host;
    priv = (struct HttpLiveSourcePriv *)inst->fi_Private;

    if (priv->sp_Txn != NULL) {
        DisposeHttpTransaction(priv->sp_Txn);
        priv->sp_Txn = NULL;
    }
    if (priv->sp_Session != NULL) {
        DisposeHttpSession(priv->sp_Session);
        priv->sp_Session = NULL;
    }
    if (priv->sp_HttpOpen && HttpBase != NULL) {
        host->fh_CloseLibrary(HttpBase);
        HttpBase = NULL;
        priv->sp_HttpOpen = 0;
    }

    HttpLiveFreeStash(priv, host);

    if (priv->sp_Url != NULL) {
        host->fh_Free(priv->sp_Url, FFStrLen(priv->sp_Url) + 1);
        priv->sp_Url = NULL;
    }
    if (priv->sp_UserAgent != NULL &&
        priv->sp_UserAgent != (STRPTR)HL_DEFAULT_UA) {
        host->fh_Free(priv->sp_UserAgent,
            FFStrLen(priv->sp_UserAgent) + 1);
        priv->sp_UserAgent = NULL;
    }

    host->fh_Free(priv, sizeof(struct HttpLiveSourcePriv));
    host->fh_Free(inst, sizeof(struct FFInstance));
}
