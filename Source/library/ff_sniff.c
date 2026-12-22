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
 * ff_sniff.c - byte-fetch front-end for demuxer-driven recognition.
 *
 * No hard-coded MIME tables live in here. Recognition is the demuxer
 * plugins' job, exactly the way datatypes.library lets each DataType
 * descriptor recognise its own files: this layer's only role is to
 * (1) acquire the first few hundred bytes of the candidate stream and
 * (2) hand them to the caller in an FFProbe so it can ask the plugin
 * registry "which of you wants this?". FFRegistryFindDemux is the
 * counterpart to ObtainDataTypeA() / DTM_FRAMEBOX - it walks every
 * registered demuxer, lets each FFPlugin.p_Probe inspect the bytes,
 * and returns the highest-scoring claimer. A plugin probe that wants
 * downstream code to know what it matched writes fp_Mime itself,
 * which mirrors how a DTDescriptor leaves dtn_Name populated.
 *
 * Why this matters: an embedded MIME table here would silently veto
 * every new demuxer that ships outside of fastforward.library (CDXL,
 * AVI, custom formats), because the pipeline would never reach the
 * plugin walk for any file whose magic is not in the table. Keep
 * recognition where the format knowledge lives - in the plugin.
 *
 * Public surface unchanged: FFSniffFile / FFSniffBuffer / FFSniffURL
 * still return 1 on success and populate the FFProbe. "Success" now
 * only means "got bytes / got a path", not "I know what this is".
 * The pipeline (or ff_probe) drives the registry walk afterwards.
 */

#include <exec/types.h>
#include <proto/dos.h>

#include <libraries/ffplugin.h>
#include <fastforward/ff_internal.h>

static UBYTE SniffBuf[FF_SNIFF_SIZE];

/*
 * Populate the byte-bearing fields of probe so a downstream registry
 * walk has everything to call each plugin's p_Probe with. We touch
 * fp_Mime / fp_MediaTypesId / fp_Score only to clear them, because
 * the plugin probe is the canonical writer of those fields.
 */
static void
FFSniffSeed(struct FFProbe *probe, APTR header, ULONG len,
    CONST_STRPTR path)
{
    probe->fp_Path = (STRPTR)path;
    probe->fp_Header = header;
    probe->fp_HeaderLen = len;
    probe->fp_Score = 0;
    probe->fp_Mime = NULL;
    probe->fp_MediaTypesId = 0;
}

LONG
FFSniffBuffer(APTR data, ULONG len, struct FFProbe *probe)
{
    if (probe == NULL) {
        return 0;
    }
    /*
     * Always normalise the probe so a caller that ignores our return
     * value still sees consistent NULL/zero fields rather than the
     * stale contents of its stack frame.
     */
    FFSniffSeed(probe, data, len, NULL);

    if (data == NULL || len == 0) {
        return 0;
    }
    return 1;
}

LONG
FFSniffFile(CONST_STRPTR path, struct FFProbe *probe)
{
    BPTR fh;
    LONG n;

    if (probe == NULL) {
        return 0;
    }
    /*
     * Pre-seed with the path so callers can read fp_Path even when
     * Open() fails (e.g. for error reporting). Header/len follow once
     * we know how many bytes were actually available.
     */
    FFSniffSeed(probe, SniffBuf, 0, path);

    if (path == NULL) {
        return 0;
    }

    fh = Open((STRPTR)path, MODE_OLDFILE);
    if (fh == (BPTR)NULL) {
        /*
         * Leaving probe->fp_Header pointed at SniffBuf with len=0 is
         * safe: every plugin probe in the registry already guards on
         * fp_HeaderLen before dereferencing, so a Open-failed file
         * cannot trick a probe into reading uninitialised bytes.
         */
        return 0;
    }

    n = Read(fh, SniffBuf, FF_SNIFF_SIZE);
    Close(fh);

    if (n <= 0) {
        return 0;
    }

    probe->fp_HeaderLen = (ULONG)n;
    return 1;
}

/*
 * URL sniff: we may not have any bytes yet (typical for http/rtsp/hls
 * before the first read), so we only seed fp_Path. A plugin probe
 * that wants to claim "by name" must inspect probe->fp_Path itself;
 * this matches how a DataType descriptor with no Magic but a non-NULL
 * dtn_FileType[] entry is still considered a valid recogniser.
 */
LONG
FFSniffURL(CONST_STRPTR url, struct FFProbe *probe)
{
    if (probe == NULL) {
        return 0;
    }
    FFSniffSeed(probe, NULL, 0, url);

    if (url == NULL) {
        return 0;
    }
    return 1;
}

ULONG
FFPathIsHttpUrl(CONST_STRPTR path)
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

LONG
FFSniffPath(CONST_STRPTR path, struct FFProbe *probe)
{
    if (FFPathIsHttpUrl(path)) {
        return FFSniffURL(path, probe);
    }
    return FFSniffFile(path, probe);
}
