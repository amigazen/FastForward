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
 * file_source.c - read local files into packet buffers (AsyncIO via dos)
 */

#include <exec/types.h>
#include <exec/memory.h>
#include <dos/dosextens.h>
#include <proto/exec.h>
#include <proto/utility.h>
#include <proto/dos.h>

#include <libraries/ffplugin.h>
#include <libraries/fastforward.h>
#include <fastforward/ff_string.h>

struct DosLibrary *DOSBase = NULL;

#define FF_LOG_COMPONENT "file.source"
#include <fastforward/ff_log.h>

/* dos.library comes from the host; set on every entry that has one. */
#define FILE_SOURCE_DOS(host) \
    do { \
        if (DOSBase == NULL && (host) != NULL) { \
            DOSBase = (struct DosLibrary *)(host)->fh_DOSBase; \
        } \
    } while (0)

struct FileSourcePriv {
    BPTR   sp_File;
    STRPTR sp_Path;
    ULONG  sp_Pos;
    ULONG  sp_Size;
    UBYTE  sp_FirstPullLogged;
    UBYTE  sp_EofLogged;
    UBYTE  sp_Pad[2];
    ULONG  sp_TotalPullBytes;
    ULONG  sp_PullCalls;
};

static CONST_STRPTR FileTypes[] = {
    "file/local",
    NULL
};

const UBYTE version[] =
    "$VER: file.source 0.1 (FastForward)";

static LONG FF_PLUGIN_ENTRY FileProbe(struct FFHost *host,
    struct FFProbe *probe);
static struct FFInstance *FF_PLUGIN_ENTRY FileOpen(struct FFHost *host);
static LONG FF_PLUGIN_ENTRY FileConfigure(struct FFInstance *inst,
    struct TagItem *tags);
static LONG FF_PLUGIN_ENTRY FilePull(struct FFInstance *inst,
    struct FFBuffer *buf);
static void FF_PLUGIN_ENTRY FileClose(struct FFInstance *inst);
static LONG FF_PLUGIN_ENTRY FileSeek(struct FFInstance *inst,
    const struct FFTime *time, ULONG flags);

struct FFPlugin FileSourcePlugin = {
    FF_PLUGIN_HEADER("org.amigazen.file.source", FFK_SOURCE,
                     FFC_AUDIO | FFC_REENTRANT, 0, 1),
    "FastForward file source",
    FileTypes,
    FileProbe, FileOpen, FileConfigure,
    NULL, FilePull, FileClose,
    NULL, FileSeek, NULL, NULL
};

static LONG FF_PLUGIN_ENTRY
FileProbe(struct FFHost *host, struct FFProbe *probe)
{
    FILE_SOURCE_DOS(host);

    if (probe == NULL || probe->fp_Path == NULL) {
        return 0;
    }

    FF_PTRACE((host, "Probe path='%s' -> 50", (ULONG)probe->fp_Path));
    return 50;
}

static struct FFInstance *FF_PLUGIN_ENTRY
FileOpen(struct FFHost *host)
{
    struct FFInstance *in;
    struct FileSourcePriv *priv;

    if (host == NULL) {
        return NULL;
    }

    FILE_SOURCE_DOS(host);

    in = (struct FFInstance *)host->fh_Alloc(sizeof(struct FFInstance),
        MEMF_CLEAR | MEMF_ANY);
    if (in == NULL) {
        FFPLogError(host, "Open: instance alloc failed");
        return NULL;
    }

    priv = (struct FileSourcePriv *)host->fh_Alloc(
        sizeof(struct FileSourcePriv), MEMF_CLEAR | MEMF_ANY);
    if (priv == NULL) {
        host->fh_Free(in, sizeof(struct FFInstance));
        FFPLogError(host, "Open: priv alloc failed");
        return NULL;
    }

    priv->sp_File = 0;
    priv->sp_Path = NULL;
    priv->sp_Pos = 0;
    priv->sp_Size = 0;
    priv->sp_FirstPullLogged = 0;
    priv->sp_EofLogged = 0;
    priv->sp_TotalPullBytes = 0;
    priv->sp_PullCalls = 0;

    in->fi_Host = host;
    in->fi_Plugin = &FileSourcePlugin;
    in->fi_Private = priv;
    in->fi_PortIndex = 0;

    FF_PTRACE((host, "Open inst=%lx priv=%lx", (ULONG)in, (ULONG)priv));
    return in;
}

static LONG FF_PLUGIN_ENTRY
FileConfigure(struct FFInstance *inst, struct TagItem *tags)
{
    struct FileSourcePriv *priv;
    struct TagItem *t;
    ULONG len;
    BPTR fh;
    struct FileInfoBlock *fib;

    if (inst == NULL || inst->fi_Private == NULL || tags == NULL) {
        return -1;
    }
    FILE_SOURCE_DOS(inst->fi_Host);

    priv = (struct FileSourcePriv *)inst->fi_Private;

    for (t = tags; t->ti_Tag != TAG_DONE; t++) {
        if (t->ti_Tag == FFT_Path && t->ti_Data != 0) {
            len = FFStrLen((STRPTR)t->ti_Data);
            priv->sp_Path = (STRPTR)inst->fi_Host->fh_Alloc(len + 1,
                MEMF_ANY);
            if (priv->sp_Path == NULL) {
                FFPLogError(inst->fi_Host, "Configure: path alloc failed"
                    " len=%lu", len + 1);
                return -1;
            }
            FFStrCopy(priv->sp_Path, (STRPTR)t->ti_Data);

            fh = Open(priv->sp_Path, MODE_OLDFILE);
            if (fh == 0) {
                FFPLogError(inst->fi_Host, "Configure: Open('%s') failed"
                    " IoErr=%ld", (ULONG)priv->sp_Path, (LONG)IoErr());
                return -1;
            }

            fib = (struct FileInfoBlock *)AllocDosObject(DOS_FIB, NULL);
            if (fib != NULL) {
                /*
                 * fh is the BPTR returned by Open(). Examine() expects a
                 * directory/file lock, not a file handle; passing fh to it
                 * causes dos.library to interpret the FileHandle as a lock
                 * and can fault. ExamineFH() is the V36 API for open files.
                 */
                if (ExamineFH(fh, fib)) {
                    priv->sp_Size = fib->fib_Size;
                } else {
                    FFPLogWarn(inst->fi_Host, "Configure: ExamineFH failed"
                        " IoErr=%ld", (LONG)IoErr());
                }
                FreeDosObject(DOS_FIB, fib);
            }

            priv->sp_File = fh;
            priv->sp_Pos = 0;
            FFPLogDebug(inst->fi_Host, "Configure opened '%s' size=%ld",
                (ULONG)priv->sp_Path, (LONG)priv->sp_Size);
            return 0;
        }
    }

    FFPLogError(inst->fi_Host, "Configure: no FFT_Path tag");
    return -1;
}

static LONG FF_PLUGIN_ENTRY
FilePull(struct FFInstance *inst, struct FFBuffer *buf)
{
    struct FileSourcePriv *priv;
    LONG n;
    ULONG toread;

    if (inst == NULL || inst->fi_Private == NULL || buf == NULL) {
        return -1;
    }

    priv = (struct FileSourcePriv *)inst->fi_Private;
    priv->sp_PullCalls++;

    if (priv->sp_File == 0) {
        buf->fb_Flags = FFBF_ERROR;
        FFPLogError(inst->fi_Host, "Pull: file not open");
        return -1;
    }

    if (priv->sp_Pos >= priv->sp_Size) {
        buf->fb_Flags = FFBF_EOF;
        buf->fb_Size = 0;
        if (!priv->sp_EofLogged) {
            priv->sp_EofLogged = 1;
            FFPLogDebug(inst->fi_Host, "EOF totalBytes=%ld calls=%ld",
                (LONG)priv->sp_TotalPullBytes,
                (LONG)priv->sp_PullCalls);
        }
        return 0;
    }

    toread = buf->fb_Size;
    if (priv->sp_Pos + toread > priv->sp_Size) {
        toread = priv->sp_Size - priv->sp_Pos;
    }

    n = Read(priv->sp_File, buf->fb_Data, toread);
    if (n <= 0) {
        buf->fb_Flags = FFBF_EOF;
        buf->fb_Size = 0;
        FFPLogWarn(inst->fi_Host, "Read() returned %ld IoErr=%ld pos=%lu",
            (LONG)n, (LONG)IoErr(), priv->sp_Pos);
        return 0;
    }

    priv->sp_Pos += (ULONG)n;
    priv->sp_TotalPullBytes += (ULONG)n;
    buf->fb_Size = (ULONG)n;
    buf->fb_Type = FFBT_PACKET;
    buf->fb_Flags = 0;

    if (priv->sp_Pos >= priv->sp_Size) {
        buf->fb_Flags |= FFBF_EOF;
    }

    if (!priv->sp_FirstPullLogged) {
        priv->sp_FirstPullLogged = 1;
        FF_PTRACE((inst->fi_Host, "first read bytes=%ld pos=%ld size=%ld",
            (LONG)n, (LONG)priv->sp_Pos, (LONG)priv->sp_Size));
    }

    return 0;
}

/*
 * Byte seek (sources are always called with FFSEEK_BYTE). Used to
 * rewind push-fed demuxers (MP3, MPEG) when a movie is replayed.
 */
static LONG FF_PLUGIN_ENTRY
FileSeek(struct FFInstance *inst, const struct FFTime *time, ULONG flags)
{
    struct FileSourcePriv *priv;
    ULONG pos;

    if (inst == NULL || inst->fi_Private == NULL || time == NULL ||
        (flags & FFSEEK_BYTE) == 0) {
        return -1;
    }
    priv = (struct FileSourcePriv *)inst->fi_Private;
    if (priv->sp_File == 0 || time->ft_Hi != 0) {
        return -1;
    }
    pos = time->ft_Lo;
    if (pos > priv->sp_Size) {
        pos = priv->sp_Size;
    }
    if (Seek(priv->sp_File, (LONG)pos, OFFSET_BEGINNING) == -1) {
        return -1;
    }
    priv->sp_Pos = pos;
    priv->sp_EofLogged = 0;
    FF_PTRACE((inst->fi_Host, "Seek pos=%lu", pos));
    return 0;
}

static void FF_PLUGIN_ENTRY
FileClose(struct FFInstance *inst)
{
    struct FileSourcePriv *priv;
    struct FFHost *host;

    if (inst == NULL || inst->fi_Private == NULL) {
        return;
    }

    host = inst->fi_Host;
    priv = (struct FileSourcePriv *)inst->fi_Private;

    FFPLogDebug(host, "Close totalPullBytes=%ld calls=%ld",
        (LONG)priv->sp_TotalPullBytes, (LONG)priv->sp_PullCalls);

    if (priv->sp_File != 0) {
        Close(priv->sp_File);
        priv->sp_File = 0;
    }

    if (priv->sp_Path != NULL) {
        host->fh_Free(priv->sp_Path, FFStrLen(priv->sp_Path) + 1);
        priv->sp_Path = NULL;
    }

    host->fh_Free(priv, sizeof(struct FileSourcePriv));
    host->fh_Free(inst, sizeof(struct FFInstance));
}
