/*
 * SPDX-License-Identifier: GPL-2.0
 * ff_aacdec.c - the ffaac_* API (ff_aacdec.h) over FAAD2 as 68k code,
 * for the native aac.codec
 *
 * The Wasm build links ff_aacdec_warp.c instead. What happens to the
 * decoded PCM is ff_aacdec_core.h, shared with the Wasm kernel.
 *
 * FAAD2 is built FIXED_POINT with FF_NO_INT64 (see faad2/common.h and
 * faad2/ff_faad_glue.c); it allocates through ff_FaadHost, and its
 * 32-bit multiplies/divides go through utility.library (UTILLIB), which
 * aac_codec.c opens.
 *
 * FAAD2 keeps large work arrays on the stack: ~24 KB nested for AAC-LC
 * and up to ~90 KB with SBR/PS (HE-AAC v1/v2). The audio chain runs in
 * the 16 KB "FastForward Movie" process, so decoding runs on a private
 * stack per decoder, entered with exec StackSwap().
 *
 * AacDecodeOnStack() reads and writes only the AacCall globals: after
 * StackSwap the stack pointer no longer addresses this function's
 * caller frame. AacCallLock serialises the globals, and FAAD2's own
 * globals (ff_FaadHost, ff_FaadSkipSbr), between processes.
 */

#include <exec/types.h>
#include <exec/memory.h>
#include <exec/tasks.h>
#include <exec/semaphores.h>
#include <proto/exec.h>

#include <libraries/ffplugin.h>

#include "faad2/neaacdec.h"
#include "ff_aacdec.h"
#include "ff_aacdec_core.h"

#define AAC_DECODE_STACK  (96UL * 1024UL)

struct ffaac_s {
    struct ffaac_core    ad_Core;
    struct FFHost       *ad_Host;
    UBYTE               *ad_Stack;      /* private decode stack */
};

/* ff_faad_glue.c: FAAD2 allocations go through this host. */
extern struct FFHost *ff_FaadHost;

static struct SignalSemaphore AacCallLock;
static UBYTE                  AacCallLockReady = 0;
static struct StackSwapStruct AacCallSss;
static NeAACDecHandle         AacCallHnd;
static NeAACDecFrameInfo     *AacCallInfo;
static UBYTE                 *AacCallData;
static ULONG                  AacCallSize;
static void                  *AacCallResult;

/* Not static: must never be inlined into its caller. */
void AacDecodeOnStack(void);

void
AacDecodeOnStack(void)
{
    StackSwap(&AacCallSss);
    AacCallResult = NeAACDecDecode(AacCallHnd, AacCallInfo,
        (unsigned char *)AacCallData, (unsigned long)AacCallSize);
    StackSwap(&AacCallSss);
}

static void
AacLock(struct FFHost *host)
{
    Forbid();
    if (AacCallLockReady == 0) {
        InitSemaphore(&AacCallLock);
        AacCallLockReady = 1;
    }
    Permit();
    ObtainSemaphore(&AacCallLock);
    ff_FaadHost = host;
}

static void
AacUnlock(void)
{
    ReleaseSemaphore(&AacCallLock);
}

ffaac_t *
ffaac_open(struct FFHost *host)
{
    ffaac_t *ad;
    int rc;

    if (host == NULL) {
        return NULL;
    }
    ad = (ffaac_t *)host->fh_Alloc(sizeof(ffaac_t), MEMF_CLEAR | MEMF_ANY);
    if (ad == NULL) {
        return NULL;
    }
    ad->ad_Host = host;
    ad->ad_Stack = (UBYTE *)host->fh_Alloc(AAC_DECODE_STACK, MEMF_ANY);
    if (ad->ad_Stack == NULL) {
        host->fh_Free(ad, sizeof(ffaac_t));
        return NULL;
    }
    AacLock(host);
    rc = ffaac_core_open(&ad->ad_Core);
    AacUnlock();
    if (rc != 0) {
        host->fh_Free(ad->ad_Stack, AAC_DECODE_STACK);
        host->fh_Free(ad, sizeof(ffaac_t));
        return NULL;
    }
    return ad;
}

LONG
ffaac_init(ffaac_t *ad, const UBYTE *asc, ULONG asclen, const UBYTE *data,
    ULONG len, ULONG maxrate, ULONG *rate, ULONG *channels)
{
    unsigned long r;
    unsigned long ch;
    int rc;

    if (ad == NULL) {
        return FFAAC_ERROR;
    }
    r = 0;
    ch = 0;
    AacLock(ad->ad_Host);
    rc = ffaac_core_init(&ad->ad_Core, asc, asclen, data, len, maxrate,
        &r, &ch);
    AacUnlock();
    if (rc != FFAAC_C_OK) {
        return FFAAC_ERROR;
    }
    *rate = (ULONG)r;
    *channels = (ULONG)ch;
    return FFAAC_OK;
}

LONG
ffaac_decode(ffaac_t *ad, const UBYTE *data, ULONG len, ULONG maxrate,
    UBYTE *out, ULONG outcap, struct FFAacFrame *fr)
{
    NeAACDecFrameInfo info;
    struct ffaac_core_frame cf;
    void *pcm;
    int rc;

    fr->af_Bytes = 0;
    fr->af_Samples = 0;
    fr->af_Channels = 0;
    fr->af_SampleRate = 0;
    fr->af_OutRate = 0;
    fr->af_Error = 0;
    if (ad == NULL || data == NULL) {
        return FFAAC_ERROR;
    }

    AacLock(ad->ad_Host);
    ff_FaadSkipSbr = ffaac_core_skipsbr(maxrate);
    AacCallSss.stk_Lower = (APTR)ad->ad_Stack;
    AacCallSss.stk_Upper = (ULONG)(ad->ad_Stack + AAC_DECODE_STACK);
    AacCallSss.stk_Pointer = (APTR)(ad->ad_Stack + AAC_DECODE_STACK);
    AacCallHnd = ad->ad_Core.fc_Hnd;
    AacCallInfo = &info;
    AacCallData = (UBYTE *)data;
    AacCallSize = len;
    AacCallResult = NULL;
    AacDecodeOnStack();
    pcm = AacCallResult;
    AacUnlock();

    rc = ffaac_core_output(&ad->ad_Core, &info, (const short *)pcm, maxrate,
        out, outcap, &cf);
    fr->af_Bytes = (ULONG)cf.cf_Bytes;
    fr->af_Samples = (ULONG)cf.cf_Samples;
    fr->af_Channels = (ULONG)cf.cf_Channels;
    fr->af_SampleRate = (ULONG)cf.cf_SampleRate;
    fr->af_OutRate = (ULONG)cf.cf_OutRate;
    fr->af_Error = (ULONG)cf.cf_Error;
    if (rc == FFAAC_C_NOROOM) {
        return FFAAC_NOROOM;
    }
    return (rc == FFAAC_C_OK) ? FFAAC_OK : FFAAC_ERROR;
}

void
ffaac_reset(ffaac_t *ad)
{
    if (ad == NULL) {
        return;
    }
    ffaac_core_reset(&ad->ad_Core);
}

void
ffaac_close(ffaac_t *ad)
{
    struct FFHost *host;

    if (ad == NULL) {
        return;
    }
    host = ad->ad_Host;
    AacLock(host);
    ffaac_core_close(&ad->ad_Core);
    AacUnlock();
    host->fh_Free(ad->ad_Stack, AAC_DECODE_STACK);
    host->fh_Free(ad, sizeof(ffaac_t));
}
