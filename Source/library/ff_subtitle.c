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
 * ff_subtitle.c - text subtitles: cue store, decoders, sidecar .srt
 *
 * Two sources, one lookup:
 *   - a sidecar .srt next to the media file (same base name), read
 *     whole at build time into a sorted cue array;
 *   - otherwise the first text subtitle stream of the container. The
 *     router in FFRunAudioChain hands its packets to FFSubtitlePush,
 *     which decodes each into a slot of a small ring.
 * The application asks FFMT_SubtitleText for the cue at the clock
 * position. Drawing is the application's job: overlaying text inside
 * the video sink would cost a C2P pass per frame on planar screens.
 *
 * All text is stored as ISO-8859-1 (Amiga fonts): UTF-8 is converted,
 * bytes that are not valid UTF-8 are taken as Latin-1 already, and
 * HTML-style (<i>) and ASS override ({\an8}) tags are removed.
 *
 * The parsers above the FF_SUB_HOSTTEST guard are plain C so they can
 * be exercised on a host.
 */

#ifndef FF_SUB_HOSTTEST
#include <exec/types.h>
#include <exec/memory.h>
#include <proto/exec.h>
#include <proto/dos.h>
#include <dos/dos.h>

#include <libraries/ffplugin.h>
#include <libraries/fastforward.h>
#include <fastforward/ff_internal.h>
#endif

/* Longest <tag> / {\tag} that is removed rather than shown. */
#define FF_SUB_TAG_MAX 64UL

/*
 * One Unicode code point to Latin-1. Typographic quotes and dashes,
 * which are everywhere in modern subtitles, get ASCII stand-ins; the
 * rest of the BMP becomes '?'. Returns bytes written (0..3).
 */
static ULONG
FFSubPutCode(ULONG cp, UBYTE *d)
{
    if (cp == 0xFEFFUL) {
        return 0;                       /* BOM / zero-width no-break */
    }
    if (cp < 0x100UL) {
        d[0] = (UBYTE)cp;
        return 1;
    }
    switch (cp) {
    case 0x2018UL: case 0x2019UL: case 0x201AUL: case 0x2032UL:
        d[0] = '\'';
        return 1;
    case 0x201CUL: case 0x201DUL: case 0x201EUL: case 0x2033UL:
        d[0] = '"';
        return 1;
    case 0x2010UL: case 0x2011UL: case 0x2012UL: case 0x2013UL:
    case 0x2014UL: case 0x2015UL: case 0x2212UL:
        d[0] = '-';
        return 1;
    case 0x2022UL:
        d[0] = 0xB7;                    /* bullet -> middle dot */
        return 1;
    case 0x2026UL:
        d[0] = '.';
        d[1] = '.';
        d[2] = '.';
        return 3;
    case 0x266AUL: case 0x266BUL:
        d[0] = '#';                     /* music note (SDH lyrics) */
        return 1;
    case 0x200BUL: case 0x200EUL: case 0x200FUL:
        return 0;                       /* zero-width / direction marks */
    default:
        d[0] = '?';
        return 1;
    }
}

/*
 * Decode one UTF-8 sequence at s[0..n). Returns its length and the
 * code point, or 0 when it is not well-formed (caller then takes the
 * byte as Latin-1, which is how legacy .srt files are encoded).
 */
static ULONG
FFSubUtf8(const UBYTE *s, ULONG n, ULONG *cp)
{
    ULONG need;
    ULONG c;
    ULONG i;

    c = s[0];
    if (c >= 0xC2 && c <= 0xDF) {
        need = 2;
        c &= 0x1F;
    } else if (c >= 0xE0 && c <= 0xEF) {
        need = 3;
        c &= 0x0F;
    } else if (c >= 0xF0 && c <= 0xF4) {
        need = 4;
        c &= 0x07;
    } else {
        return 0;
    }
    if (need > n) {
        return 0;
    }
    for (i = 1; i < need; i++) {
        if ((s[i] & 0xC0) != 0x80) {
            return 0;
        }
        c = (c << 6) | (ULONG)(s[i] & 0x3F);
    }
    if ((need == 3 && c < 0x800UL) || (need == 4 && c < 0x10000UL)) {
        return 0;                       /* overlong */
    }
    *cp = c;
    return need;
}

/* Length of a removable tag starting at s[0] ('<' or '{'), or 0. */
static ULONG
FFSubTagLen(const UBYTE *s, ULONG n)
{
    UBYTE close;
    ULONG i;

    if (n < 3) {
        return 0;
    }
    if (s[0] == '{') {
        if (s[1] != '\\') {
            return 0;                   /* only ASS overrides {\...} */
        }
        close = '}';
    } else if (s[0] == '<') {
        if (!((s[1] >= 'a' && s[1] <= 'z') || (s[1] >= 'A' && s[1] <= 'Z')
            || s[1] == '/')) {
            return 0;                   /* "<3", "< 5": keep as text */
        }
        close = '>';
    } else {
        return 0;
    }
    for (i = 1; i < n && i < FF_SUB_TAG_MAX; i++) {
        if (s[i] == close) {
            return i + 1;
        }
        if (s[i] == '\n') {
            break;
        }
    }
    return 0;
}

/*
 * Convert cue text to Latin-1 with tags removed. ass != 0 also turns
 * the ASS escapes \N, \n into line breaks and \h into a space. Leading
 * and trailing blank lines are trimmed. Always NUL-terminates dst
 * (cap >= 1); returns the length.
 */
ULONG
FFSubConvert(const UBYTE *src, ULONG len, UBYTE *dst, ULONG cap, UBYTE ass)
{
    ULONG i;
    ULONG o;
    ULONG k;
    ULONG cp;
    UBYTE tmp[4];
    UBYTE c;

    o = 0;
    i = 0;
    if (cap == 0) {
        return 0;
    }
    while (i < len && src[i] != 0) {
        c = src[i];
        if (c == '\r') {
            i++;
            continue;
        }
        if (c == '<' || c == '{') {
            k = FFSubTagLen(src + i, len - i);
            if (k != 0) {
                i += k;
                continue;
            }
        }
        if (ass && c == '\\' && i + 1 < len) {
            if (src[i + 1] == 'N' || src[i + 1] == 'n') {
                tmp[0] = '\n';
                k = 1;
                i += 2;
                goto put;
            }
            if (src[i + 1] == 'h') {
                tmp[0] = ' ';
                k = 1;
                i += 2;
                goto put;
            }
        }
        if (c < 0x80) {
            tmp[0] = (c == '\t') ? (UBYTE)' ' : c;
            k = 1;
            i++;
        } else {
            k = FFSubUtf8(src + i, len - i, &cp);
            if (k != 0) {
                i += k;
                k = FFSubPutCode(cp, tmp);
            } else {
                tmp[0] = c;             /* already Latin-1 */
                k = 1;
                i++;
            }
        }
put:
        if (k == 0) {
            continue;
        }
        if (tmp[0] == '\n' && o == 0) {
            continue;                   /* leading blank line */
        }
        if (o + k >= cap) {
            break;
        }
        for (cp = 0; cp < k; cp++) {
            dst[o++] = tmp[cp];
        }
    }
    while (o > 0 && (dst[o - 1] == '\n' || dst[o - 1] == ' ')) {
        o--;
    }
    dst[o] = '\0';
    return o;
}

/*
 * One subtitle packet (fourcc FFSUB_*) to display text. Returns the
 * text length; 0 means "no text" (a tx3g gap sample clears the line).
 */
ULONG
FFSubDecodePacket(ULONG fourcc, const UBYTE *data, ULONG len,
    UBYTE *dst, ULONG cap)
{
    ULONG n;
    ULONG i;
    ULONG commas;
    ULONG want;
    ULONG o;

    if (cap == 0) {
        return 0;
    }
    dst[0] = '\0';
    if (data == NULL || len == 0) {
        return 0;
    }
    if (fourcc == FFSUB_TX3G) {
        /* 16-bit text length, text, then optional style boxes. */
        if (len < 2) {
            return 0;
        }
        n = ((ULONG)data[0] << 8) | (ULONG)data[1];
        if (n > len - 2) {
            n = len - 2;
        }
        data += 2;
        if (n >= 2 && data[0] == 0xFE && data[1] == 0xFF) {
            /* UTF-16BE (BOM): rare; plain code-unit mapping. */
            o = 0;
            for (i = 2; i + 1 < n && o + 3 < cap; i += 2) {
                ULONG u = ((ULONG)data[i] << 8) | (ULONG)data[i + 1];

                if (u == '\r') {
                    continue;
                }
                o += FFSubPutCode(u, dst + o);
            }
            while (o > 0 && (dst[o - 1] == '\n' || dst[o - 1] == ' ')) {
                o--;
            }
            dst[o] = '\0';
            return o;
        }
        return FFSubConvert(data, n, dst, cap, 0);
    }
    if (fourcc == FFSUB_ASS) {
        /*
         * Matroska stores "ReadOrder,Layer,Style,Name,MarginL,MarginR,
         * MarginV,Effect,Text": the text follows the 8th comma (and may
         * itself contain commas). A raw "Dialogue:" line has one more
         * field (Start/End replace ReadOrder).
         */
        want = 8;
        if (len > 9 && data[0] == 'D' && data[1] == 'i' && data[2] == 'a' &&
            data[8] == ':') {
            want = 9;
        }
        commas = 0;
        for (i = 0; i < len && commas < want; i++) {
            if (data[i] == ',') {
                commas++;
            }
        }
        if (commas == want) {
            data += i;
            len -= i;
        }
        return FFSubConvert(data, len, dst, cap, 1);
    }
    return FFSubConvert(data, len, dst, cap, 0);
}

/*
 * SRT time "H:MM:SS,mmm" (also '.' before the milliseconds, and any
 * number of hour digits) at *pp; advances *pp. Returns 0 on success.
 */
static LONG
FFSubSrtTime(const UBYTE **pp, const UBYTE *end, ULONG *ms)
{
    const UBYTE *p;
    ULONG f[3];
    ULONG nf;
    ULONG frac;
    ULONG fd;
    ULONG v;

    p = *pp;
    while (p < end && (*p == ' ' || *p == '\t')) {
        p++;
    }
    nf = 0;
    for (;;) {
        if (p >= end || *p < '0' || *p > '9') {
            return -1;
        }
        v = 0;
        while (p < end && *p >= '0' && *p <= '9') {
            v = v * 10UL + (ULONG)(*p - '0');
            p++;
        }
        f[nf++] = v;
        if (nf < 3 && p < end && *p == ':') {
            p++;
            continue;
        }
        break;
    }
    if (nf < 2) {
        return -1;
    }
    frac = 0;
    if (p < end && (*p == ',' || *p == '.')) {
        p++;
        fd = 0;
        while (p < end && *p >= '0' && *p <= '9') {
            if (fd < 3) {
                frac = frac * 10UL + (ULONG)(*p - '0');
            }
            fd++;
            p++;
        }
        while (fd < 3) {                /* ",5" means 500 ms */
            frac *= 10UL;
            fd++;
        }
    }
    if (nf == 3) {
        v = (f[0] * 60UL + f[1]) * 60UL + f[2];
    } else {
        v = f[0] * 60UL + f[1];
    }
    *ms = v * 1000UL + frac;
    *pp = p;
    return 0;
}

/* Count "-->" (upper bound on cues) so the caller can size arrays. */
ULONG
FFSubSrtCountCues(const UBYTE *buf, ULONG len)
{
    ULONG i;
    ULONG n;

    n = 0;
    for (i = 0; i + 2 < len; i++) {
        if (buf[i] == '-' && buf[i + 1] == '-' && buf[i + 2] == '>') {
            n++;
            i += 2;
        }
    }
    return n;
}

/*
 * Parse a whole .srt. Each cue's converted text goes into pool,
 * NUL-terminated. Conversion never emits more bytes than it consumes
 * (U+2026 is three in, three out), so poolcap = len + maxcues + 1 is
 * always enough. Cues are sorted by start. Returns the cue count.
 */
ULONG
FFSubParseSrt(const UBYTE *buf, ULONG len, struct FFSubCue *cues,
    ULONG maxcues, UBYTE *pool, ULONG poolcap)
{
    const UBYTE *p;
    const UBYTE *end;
    const UBYTE *ls;
    const UBYTE *le;
    const UBYTE *arrow;
    const UBYTE *ts;
    const UBYTE *te;
    const UBYTE *q;
    struct FFSubCue tmp;
    ULONG count;
    ULONG poolpos;
    ULONG t0;
    ULONG t1;
    ULONG n;
    ULONG i;
    ULONG j;
    UBYTE blank;

    count = 0;
    poolpos = 0;
    p = buf;
    end = buf + len;
    if (len >= 3 && p[0] == 0xEF && p[1] == 0xBB && p[2] == 0xBF) {
        p += 3;                         /* UTF-8 BOM */
    }
    while (p < end && count < maxcues) {
        ls = p;
        le = p;
        while (le < end && *le != '\n') {
            le++;
        }
        p = (le < end) ? le + 1 : end;
        arrow = NULL;
        for (q = ls; q + 2 < le; q++) {
            if (q[0] == '-' && q[1] == '-' && q[2] == '>') {
                arrow = q;
                break;
            }
        }
        if (arrow == NULL) {
            continue;                   /* index number, junk, blank */
        }
        q = ls;
        if (FFSubSrtTime(&q, arrow, &t0) != 0) {
            continue;
        }
        q = arrow + 3;
        if (FFSubSrtTime(&q, le, &t1) != 0) {
            continue;
        }
        /* Text: following lines up to a blank one. */
        ts = p;
        te = p;
        while (p < end) {
            le = p;
            blank = 1;
            while (le < end && *le != '\n') {
                if (*le != ' ' && *le != '\t' && *le != '\r') {
                    blank = 0;
                }
                le++;
            }
            if (blank) {
                p = (le < end) ? le + 1 : end;
                break;
            }
            te = le;
            p = (le < end) ? le + 1 : end;
        }
        if (poolpos >= poolcap) {
            break;
        }
        n = FFSubConvert(ts, (ULONG)(te - ts), pool + poolpos,
            poolcap - poolpos, 0);
        if (t1 <= t0) {
            t1 = t0 + FF_SUB_DEFAULT_MS;
        }
        cues[count].sc_Start = t0;
        cues[count].sc_End = t1;
        cues[count].sc_Text = pool + poolpos;
        count++;
        poolpos += n + 1;
    }
    /* Insertion sort: files are almost always in order already. */
    for (i = 1; i < count; i++) {
        tmp = cues[i];
        j = i;
        while (j > 0 && cues[j - 1].sc_Start > tmp.sc_Start) {
            cues[j] = cues[j - 1];
            j--;
        }
        cues[j] = tmp;
    }
    return count;
}

/*
 * Cue at ms in a sorted array: the latest-starting cue that covers it
 * (overlapping cues: the newer one wins). Returns its index or -1.
 */
LONG
FFSubFindCue(const struct FFSubCue *cues, ULONG count, ULONG ms)
{
    ULONG lo;
    ULONG hi;
    ULONG mid;
    ULONG k;

    if (count == 0 || cues[0].sc_Start > ms) {
        return -1;
    }
    /* Last cue with start <= ms. */
    lo = 0;
    hi = count;
    while (hi - lo > 1) {
        mid = (lo + hi) / 2;
        if (cues[mid].sc_Start <= ms) {
            lo = mid;
        } else {
            hi = mid;
        }
    }
    /* A few back for a longer cue still running underneath. */
    for (k = 0; k < 8; k++) {
        if (ms < cues[lo].sc_End && cues[lo].sc_Text[0] != '\0') {
            return (LONG)lo;
        }
        if (lo == 0) {
            break;
        }
        lo--;
    }
    return -1;
}

#ifndef FF_SUB_HOSTTEST

/* ---- engine side ---------------------------------------------------- */

void
FFSubtitleInit(struct FFPipeline *pipe)
{
    pipe->p_SubStream = -1;
    pipe->p_SubFourCC = 0;
    pipe->p_SubNext = 0;
    InitSemaphore(&pipe->p_SubLock);
}

void
FFSubtitleFree(struct FFPipeline *pipe)
{
    if (pipe->p_SrtCues != NULL) {
        FreeMem(pipe->p_SrtCues, pipe->p_SrtCuesSize);
        pipe->p_SrtCues = NULL;
    }
    if (pipe->p_SrtPool != NULL) {
        FreeMem(pipe->p_SrtPool, pipe->p_SrtPoolSize);
        pipe->p_SrtPool = NULL;
    }
    pipe->p_SrtCount = 0;
}

/* Stream fourccs FFSubtitlePush can turn into text. */
BOOL
FFSubtitleWanted(ULONG fourcc)
{
    return (BOOL)(fourcc == FFSUB_SRT || fourcc == FFSUB_ASS ||
        fourcc == FFSUB_TX3G);
}

/* Largest sidecar read; a feature film's .srt is ~100 KiB. */
#define FF_SRT_MAX (1024UL * 1024UL)

/*
 * Load "<path without extension>.srt" if it exists. Returns 1 when
 * cues were loaded. The sidecar wins over an embedded stream: a user
 * who drops an .srt next to a file means it.
 */
LONG
FFSubtitleLoadSidecar(struct FastForwardBase *base, struct FFPipeline *pipe,
    CONST_STRPTR path)
{
    UBYTE *name;
    UBYTE *raw;
    ULONG plen;
    ULONG nlen;
    ULONG dot;
    ULONG i;
    ULONG size;
    ULONG maxcues;
    LONG got;
    BPTR fh;

    (void)base;
    if (pipe == NULL || path == NULL) {
        return 0;
    }
    plen = 0;
    while (path[plen] != '\0') {
        plen++;
    }
    /* Extension starts at the last '.' after the last '/' or ':'. */
    dot = plen;
    for (i = 0; i < plen; i++) {
        if (path[i] == '/' || path[i] == ':') {
            dot = plen;
        } else if (path[i] == '.') {
            dot = i;
        }
    }
    nlen = dot + 5;
    name = (UBYTE *)AllocMem(nlen, MEMF_ANY);
    if (name == NULL) {
        return 0;
    }
    for (i = 0; i < dot; i++) {
        name[i] = (UBYTE)path[i];
    }
    name[dot] = '.';
    name[dot + 1] = 's';
    name[dot + 2] = 'r';
    name[dot + 3] = 't';
    name[dot + 4] = '\0';
    /* "foo.srt" opened as its own media: nothing to add. */
    fh = 0;
    if (!(dot < plen && (path[dot + 1] | 0x20) == 's' &&
        (path[dot + 2] | 0x20) == 'r' && (path[dot + 3] | 0x20) == 't')) {
        fh = Open((STRPTR)name, MODE_OLDFILE);
    }
    FreeMem(name, nlen);
    if (fh == 0) {
        return 0;
    }
    Seek(fh, 0, OFFSET_END);
    got = Seek(fh, 0, OFFSET_BEGINNING);
    if (got <= 0 || (ULONG)got > FF_SRT_MAX) {
        Close(fh);
        return 0;
    }
    size = (ULONG)got;
    raw = (UBYTE *)AllocMem(size, MEMF_ANY);
    if (raw == NULL) {
        Close(fh);
        return 0;
    }
    got = Read(fh, raw, (LONG)size);
    Close(fh);
    if (got != (LONG)size) {
        FreeMem(raw, size);
        return 0;
    }
    maxcues = FFSubSrtCountCues(raw, size);
    if (maxcues == 0) {
        FreeMem(raw, size);
        return 0;
    }
    pipe->p_SrtCuesSize = maxcues * sizeof(struct FFSubCue);
    pipe->p_SrtPoolSize = size + maxcues + 1;
    pipe->p_SrtCues = (struct FFSubCue *)AllocMem(pipe->p_SrtCuesSize,
        MEMF_ANY);
    pipe->p_SrtPool = (UBYTE *)AllocMem(pipe->p_SrtPoolSize, MEMF_ANY);
    if (pipe->p_SrtCues == NULL || pipe->p_SrtPool == NULL) {
        FreeMem(raw, size);
        FFSubtitleFree(pipe);
        return 0;
    }
    pipe->p_SrtCount = FFSubParseSrt(raw, size, pipe->p_SrtCues, maxcues,
        pipe->p_SrtPool, pipe->p_SrtPoolSize);
    FreeMem(raw, size);
    if (pipe->p_SrtCount == 0) {
        FFSubtitleFree(pipe);
        return 0;
    }
    return 1;
}

/* FFTime (usec) to ms, saturating; NONE / negative read as 0. */
static ULONG
FFSubMs(const struct FFTime *t)
{
    if (FFTIME_IS_NONE(t) || t->ft_Hi < 0) {
        return 0;
    }
    if (t->ft_Hi != 0) {
        return 0xFFFFFFFFUL;
    }
    return t->ft_Lo / 1000UL;
}

/*
 * Router hook (audio chain Process): decode one packet of p_SubStream
 * into the next ring slot. A full ring overwrites the oldest cue,
 * which is long past by then.
 */
void
FFSubtitlePush(struct FFPipeline *pipe, struct FFBuffer *buf)
{
    struct FFSubSlot *s;
    ULONG start;
    ULONG dur;

    if (pipe == NULL || buf == NULL || buf->fb_Data == NULL ||
        pipe->p_SrtCount != 0) {
        return;
    }
    start = FFSubMs(&buf->fb_Timestamp);
    dur = FFSubMs(&buf->fb_Duration);
    if (dur == 0) {
        dur = FF_SUB_DEFAULT_MS;        /* the next cue cuts it short */
    }
    ObtainSemaphore(&pipe->p_SubLock);
    s = &pipe->p_SubRing[pipe->p_SubNext];
    FFSubDecodePacket(pipe->p_SubFourCC,
        (const UBYTE *)buf->fb_Data + buf->fb_Offset, buf->fb_Size,
        s->ss_Text, FF_SUB_TEXT);
    s->ss_Start = start;
    s->ss_End = (start + dur < start) ? 0xFFFFFFFFUL : start + dur;
    pipe->p_SubNext = (pipe->p_SubNext + 1) % FF_SUB_RING;
    ReleaseSemaphore(&pipe->p_SubLock);
}

/* After a seek / rewind: stream cues from the old position are void. */
void
FFSubtitleReset(struct FFPipeline *pipe)
{
    ULONG i;

    if (pipe == NULL) {
        return;
    }
    ObtainSemaphore(&pipe->p_SubLock);
    for (i = 0; i < FF_SUB_RING; i++) {
        pipe->p_SubRing[i].ss_Start = 0;
        pipe->p_SubRing[i].ss_End = 0;
        pipe->p_SubRing[i].ss_Text[0] = '\0';
    }
    pipe->p_SubNext = 0;
    ReleaseSemaphore(&pipe->p_SubLock);
}

BOOL
FFSubtitleAvailable(struct FFPipeline *pipe)
{
    return (BOOL)(pipe != NULL &&
        (pipe->p_SrtCount != 0 || pipe->p_SubStream >= 0));
}

/*
 * Copy the cue showing at ms into dst (cap bytes). Returns its length,
 * 0 when nothing is showing.
 */
ULONG
FFSubtitleLookup(struct FFPipeline *pipe, ULONG ms, UBYTE *dst, ULONG cap)
{
    const UBYTE *src;
    struct FFSubSlot *s;
    struct FFSubSlot *best;
    LONG k;
    ULONG i;
    ULONG n;

    if (cap == 0) {
        return 0;
    }
    dst[0] = '\0';
    if (pipe == NULL) {
        return 0;
    }
    src = NULL;
    ObtainSemaphore(&pipe->p_SubLock);
    if (pipe->p_SrtCount != 0) {
        k = FFSubFindCue(pipe->p_SrtCues, pipe->p_SrtCount, ms);
        if (k >= 0) {
            src = pipe->p_SrtCues[k].sc_Text;
        }
    } else {
        /*
         * Latest-starting slot that covers ms; an empty slot (tx3g
         * gap sample) that starts later hides an older cue.
         */
        best = NULL;
        for (i = 0; i < FF_SUB_RING; i++) {
            s = &pipe->p_SubRing[i];
            if (s->ss_End == 0 || s->ss_Start > ms || ms >= s->ss_End) {
                continue;
            }
            if (best == NULL || s->ss_Start >= best->ss_Start) {
                best = s;
            }
        }
        if (best != NULL) {
            src = best->ss_Text;
        }
    }
    n = 0;
    if (src != NULL) {
        while (src[n] != '\0' && n + 1 < cap) {
            dst[n] = src[n];
            n++;
        }
        dst[n] = '\0';
    }
    ReleaseSemaphore(&pipe->p_SubLock);
    return n;
}

#endif /* FF_SUB_HOSTTEST */
