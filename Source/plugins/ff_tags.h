/*
 * ff_tags.h - header-only container metadata helpers for demuxers.
 *
 * Every demux plugin is its own LoadSeg binary, so the shared parsers
 * live here as static functions; include this from a demuxer .c and
 * embed a struct FFTags in its private data.
 *
 *   FFTagID3v2()     ID3v2.2 / 2.3 / 2.4 tag (buffer starts at "ID3")
 *   FFTagID3v1()     128-byte ID3v1 / v1.1 trailer (starts at "TAG")
 *   FFTagVorbis()    Vorbis comment body (vendor length first), as used
 *                    by Ogg Vorbis, OpusTags, FLAC VORBIS_COMMENT
 *   FFTagRiffInfo()  RIFF LIST 'INFO' body (after the 'INFO' id)
 *   FFTagPut()       one raw string for a key (AIFF NAME etc., RM CONT)
 *   FFTagQuery()     answer one FFMETA_xxx QueryFormat tag
 *
 * Strings are stored as ISO-8859-1 (unmappable characters become '?'),
 * trailing spaces / NULs trimmed. The first value stored for a key wins
 * unless FFTagPut() is called with force set.
 *
 * Plain C89 for SAS/C: no libc calls, no 64-bit types.
 */

#ifndef FF_TAGS_H
#define FF_TAGS_H

#define FFTAG_NKEYS 8           /* FFMETA_Title .. FFMETA_Language */
#define FFTAG_LEN   128

#define FFTAG_TITLE     0
#define FFTAG_ARTIST    1
#define FFTAG_ALBUM     2
#define FFTAG_GENRE     3
#define FFTAG_COMMENT   4
#define FFTAG_COPYRIGHT 5
#define FFTAG_DATE      6
#define FFTAG_LANGUAGE  7

/* Source encodings for FFTagPut() */
#define FFTAG_ENC_LATIN1  0
#define FFTAG_ENC_UTF16   1     /* BOM decides, default LE */
#define FFTAG_ENC_UTF16BE 2
#define FFTAG_ENC_UTF8    3
#define FFTAG_ENC_AUTO    4     /* UTF-8 if valid multibyte, else Latin-1 */
#define FFTAG_ENC_UTF16LE 5

struct FFTags {
    UBYTE tg_Str[FFTAG_NKEYS][FFTAG_LEN];
};

static const char *const FFTagGenres[80] = {
    "Blues", "Classic Rock", "Country", "Dance", "Disco", "Funk",
    "Grunge", "Hip-Hop", "Jazz", "Metal", "New Age", "Oldies", "Other",
    "Pop", "R&B", "Rap", "Reggae", "Rock", "Techno", "Industrial",
    "Alternative", "Ska", "Death Metal", "Pranks", "Soundtrack",
    "Euro-Techno", "Ambient", "Trip-Hop", "Vocal", "Jazz+Funk", "Fusion",
    "Trance", "Classical", "Instrumental", "Acid", "House", "Game",
    "Sound Clip", "Gospel", "Noise", "AlternRock", "Bass", "Soul", "Punk",
    "Space", "Meditative", "Instrumental Pop", "Instrumental Rock",
    "Ethnic", "Gothic", "Darkwave", "Techno-Industrial", "Electronic",
    "Pop-Folk", "Eurodance", "Dream", "Southern Rock", "Comedy", "Cult",
    "Gangsta", "Top 40", "Christian Rap", "Pop/Funk", "Jungle",
    "Native American", "Cabaret", "New Wave", "Psychadelic", "Rave",
    "Showtunes", "Trailer", "Lo-Fi", "Tribal", "Acid Punk", "Acid Jazz",
    "Polka", "Retro", "Musical", "Rock & Roll", "Hard Rock"
};

/* Does src[0..len) hold at least one valid multibyte UTF-8 sequence and
 * no invalid ones? */
static int
FFTagLooksUtf8(const UBYTE *s, ULONG len)
{
    ULONG i;
    ULONG k;
    ULONG n;
    int multi;

    multi = 0;
    i = 0;
    while (i < len && s[i] != 0) {
        if (s[i] < 0x80) {
            i++;
            continue;
        }
        if ((s[i] & 0xE0) == 0xC0) {
            n = 1;
        } else if ((s[i] & 0xF0) == 0xE0) {
            n = 2;
        } else if ((s[i] & 0xF8) == 0xF0) {
            n = 3;
        } else {
            return 0;
        }
        for (k = 1; k <= n; k++) {
            if (i + k >= len || (s[i + k] & 0xC0) != 0x80) {
                return 0;
            }
        }
        multi = 1;
        i += n + 1;
    }
    return multi;
}

/*
 * Decode src (len bytes, enc) into dst (FFTAG_LEN bytes) as Latin-1.
 * Stops at a NUL character. Returns the number of characters kept after
 * trimming trailing blanks.
 */
static ULONG
FFTagDecode(UBYTE *dst, const UBYTE *src, ULONG len, int enc)
{
    ULONG i;
    ULONG o;
    ULONG c;
    ULONG n;
    ULONG k;
    int be;

    o = 0;
    i = 0;
    if (enc == FFTAG_ENC_AUTO) {
        enc = FFTagLooksUtf8(src, len) ? FFTAG_ENC_UTF8 : FFTAG_ENC_LATIN1;
    }
    if (enc == FFTAG_ENC_UTF16 || enc == FFTAG_ENC_UTF16BE ||
        enc == FFTAG_ENC_UTF16LE) {
        be = (enc == FFTAG_ENC_UTF16BE);
        if (enc == FFTAG_ENC_UTF16 && len >= 2) {
            if (src[0] == 0xFE && src[1] == 0xFF) {
                be = 1;
                i = 2;
            } else if (src[0] == 0xFF && src[1] == 0xFE) {
                i = 2;
            }
        }
        while (i + 1 < len && o < FFTAG_LEN - 1) {
            c = be ? (((ULONG)src[i] << 8) | src[i + 1])
                   : (((ULONG)src[i + 1] << 8) | src[i]);
            i += 2;
            if (c == 0) {
                break;
            }
            if (c == 0xFEFF) {
                continue;               /* stray BOM */
            }
            if (c >= 0xD800 && c <= 0xDBFF) {
                i += 2;                 /* skip low surrogate */
                c = '?';
            } else if (c > 0xFF) {
                c = '?';
            }
            dst[o++] = (UBYTE)c;
        }
    } else if (enc == FFTAG_ENC_UTF8) {
        while (i < len && src[i] != 0 && o < FFTAG_LEN - 1) {
            c = src[i];
            if (c < 0x80) {
                n = 0;
            } else if ((c & 0xE0) == 0xC0) {
                n = 1;
                c &= 0x1F;
            } else if ((c & 0xF0) == 0xE0) {
                n = 2;
                c &= 0x0F;
            } else if ((c & 0xF8) == 0xF0) {
                n = 3;
                c &= 0x07;
            } else {
                n = 0;
                c = '?';
            }
            i++;
            for (k = 0; k < n; k++) {
                if (i >= len || (src[i] & 0xC0) != 0x80) {
                    c = '?';
                    break;
                }
                c = (c << 6) | (src[i] & 0x3F);
                i++;
            }
            if (c == 0xFEFF) {
                continue;
            }
            dst[o++] = (UBYTE)(c > 0xFF ? '?' : c);
        }
    } else {
        while (i < len && src[i] != 0 && o < FFTAG_LEN - 1) {
            dst[o++] = src[i++];
        }
    }
    while (o > 0 && (dst[o - 1] == ' ' || dst[o - 1] == '\t' ||
                     dst[o - 1] == '\r' || dst[o - 1] == '\n')) {
        o--;
    }
    /* control characters (other than none) shown as spaces */
    for (k = 0; k < o; k++) {
        if (dst[k] < 0x20) {
            dst[k] = ' ';
        }
    }
    dst[o] = 0;
    return o;
}

/* Store a value for key unless one is already set (or force). */
static void
FFTagPut(struct FFTags *tg, int key, const UBYTE *src, ULONG len, int enc,
    int force)
{
    UBYTE tmp[FFTAG_LEN];
    ULONG n;
    ULONG i;

    if (tg == NULL || key < 0 || key >= FFTAG_NKEYS || src == NULL) {
        return;
    }
    if (tg->tg_Str[key][0] != 0 && !force) {
        return;
    }
    n = FFTagDecode(tmp, src, len, enc);
    if (n == 0) {
        return;
    }
    for (i = 0; i <= n; i++) {
        tg->tg_Str[key][i] = tmp[i];
    }
}

static void
FFTagPutStr(struct FFTags *tg, int key, const char *s, int force)
{
    ULONG n;

    for (n = 0; s[n] != 0; n++) {
    }
    FFTagPut(tg, key, (const UBYTE *)s, n, FFTAG_ENC_LATIN1, force);
}

/* Answer one QueryFormat tag. Returns 1 if t was an FFMETA text key. */
static int
FFTagQuery(struct FFTags *tg, struct TagItem *t)
{
    ULONG k;

    if (t->ti_Tag < FFMETA_Title || t->ti_Tag > FFMETA_Language) {
        return 0;
    }
    k = t->ti_Tag - FFMETA_Title;
    if (t->ti_Data != 0) {
        *(STRPTR *)t->ti_Data = (tg != NULL && tg->tg_Str[k][0] != 0) ?
            (STRPTR)tg->tg_Str[k] : NULL;
    }
    return 1;
}

/* Case-insensitive ASCII compare of a (alen bytes) with NUL-terminated b */
static int
FFTagKeyIs(const UBYTE *a, ULONG alen, const char *b)
{
    ULONG i;
    UBYTE c;

    for (i = 0; i < alen; i++) {
        c = a[i];
        if (c >= 'a' && c <= 'z') {
            c = (UBYTE)(c - 32);
        }
        if (b[i] == 0 || c != (UBYTE)b[i]) {
            return 0;
        }
    }
    return b[alen] == 0;
}

/*
 * Genre from an ID3 TCON / ID3v1 style value: "(17)", "(17)Rock", "17",
 * "(RX)", "(CR)" or free text. Free text after a "(n)" wins.
 */
static void
FFTagPutGenre(struct FFTags *tg, const UBYTE *s, ULONG len, int force)
{
    ULONG i;
    ULONG g;

    if (len == 0 || s[0] == 0) {
        return;
    }
    if (len >= 4 && s[0] == '(' && s[3] == ')' &&
        ((s[1] == 'R' && s[2] == 'X') || (s[1] == 'C' && s[2] == 'R'))) {
        if (len > 4 && s[4] != 0) {
            FFTagPut(tg, FFTAG_GENRE, s + 4, len - 4, FFTAG_ENC_LATIN1,
                force);
        } else {
            FFTagPutStr(tg, FFTAG_GENRE, s[1] == 'R' ? "Remix" : "Cover",
                force);
        }
        return;
    }
    i = (s[0] == '(') ? 1UL : 0UL;
    g = 0;
    while (i < len && s[i] >= '0' && s[i] <= '9' && g < 1000) {
        g = g * 10 + (ULONG)(s[i] - '0');
        i++;
    }
    if (s[0] == '(' && i > 1 && i < len && s[i] == ')') {
        i++;
        if (i < len && s[i] != 0) {
            FFTagPut(tg, FFTAG_GENRE, s + i, len - i, FFTAG_ENC_LATIN1,
                force);
        } else if (g < 80) {
            FFTagPutStr(tg, FFTAG_GENRE, FFTagGenres[g], force);
        }
        return;
    }
    if (s[0] != '(' && i > 0 && (i >= len || s[i] == 0)) {
        if (g < 80) {
            FFTagPutStr(tg, FFTAG_GENRE, FFTagGenres[g], force);
        }
        return;
    }
    FFTagPut(tg, FFTAG_GENRE, s, len, FFTAG_ENC_LATIN1, force);
}

/* ID3v1 / v1.1: p points at the 128-byte "TAG" block. */
static void
FFTagID3v1(struct FFTags *tg, const UBYTE *p)
{
    UBYTE y[5];
    ULONG i;

    if (p[0] != 'T' || p[1] != 'A' || p[2] != 'G') {
        return;
    }
    FFTagPut(tg, FFTAG_TITLE, p + 3, 30, FFTAG_ENC_AUTO, 0);
    FFTagPut(tg, FFTAG_ARTIST, p + 33, 30, FFTAG_ENC_AUTO, 0);
    FFTagPut(tg, FFTAG_ALBUM, p + 63, 30, FFTAG_ENC_AUTO, 0);
    for (i = 0; i < 4; i++) {
        y[i] = p[93 + i];
    }
    y[4] = 0;
    FFTagPut(tg, FFTAG_DATE, y, 4, FFTAG_ENC_LATIN1, 0);
    /* v1.1 keeps a track number in the last two comment bytes */
    FFTagPut(tg, FFTAG_COMMENT, p + 97,
        (p[125] == 0 && p[126] != 0) ? 28UL : 30UL, FFTAG_ENC_AUTO, 0);
    if (p[127] < 80) {
        FFTagPutStr(tg, FFTAG_GENRE, FFTagGenres[p[127]], 0);
    }
}

/* Remove ID3 unsynchronisation (FF 00 -> FF) in place; returns new len */
static ULONG
FFTagUnsync(UBYTE *p, ULONG len)
{
    ULONG i;
    ULONG o;

    o = 0;
    for (i = 0; i < len; i++) {
        p[o++] = p[i];
        if (p[i] == 0xFF && i + 1 < len && p[i + 1] == 0x00) {
            i++;
        }
    }
    return o;
}

static ULONG
FFTagSyncsafe(const UBYTE *p)
{
    return ((ULONG)(p[0] & 0x7F) << 21) | ((ULONG)(p[1] & 0x7F) << 14) |
           ((ULONG)(p[2] & 0x7F) << 7) | (ULONG)(p[3] & 0x7F);
}

/* Length of an encoded string terminator-delimited field (excl. NUL) */
static ULONG
FFTagFieldLen(const UBYTE *p, ULONG len, int enc)
{
    ULONG i;

    if (enc == 1 || enc == 2) {
        for (i = 0; i + 1 < len; i += 2) {
            if (p[i] == 0 && p[i + 1] == 0) {
                return i;
            }
        }
        return len;
    }
    for (i = 0; i < len && p[i] != 0; i++) {
    }
    return i;
}

/* One ID3v2 frame body: id (3 or 4 chars), data, len. */
static void
FFTagID3Frame(struct FFTags *tg, const UBYTE *id, int idlen,
    const UBYTE *d, ULONG len)
{
    int key;
    int enc;
    int denc;
    ULONG dl;
    UBYTE tmp[FFTAG_LEN];
    ULONG n;

    if (len < 2) {
        return;
    }
    key = -1;
    if (idlen == 4) {
        if (FFTagKeyIs(id, 4, "TIT2")) key = FFTAG_TITLE;
        else if (FFTagKeyIs(id, 4, "TPE1")) key = FFTAG_ARTIST;
        else if (FFTagKeyIs(id, 4, "TALB")) key = FFTAG_ALBUM;
        else if (FFTagKeyIs(id, 4, "TCON")) key = FFTAG_GENRE;
        else if (FFTagKeyIs(id, 4, "COMM")) key = FFTAG_COMMENT;
        else if (FFTagKeyIs(id, 4, "TCOP")) key = FFTAG_COPYRIGHT;
        else if (FFTagKeyIs(id, 4, "TDRC")) key = FFTAG_DATE;
        else if (FFTagKeyIs(id, 4, "TYER")) key = FFTAG_DATE;
        else if (FFTagKeyIs(id, 4, "TLAN")) key = FFTAG_LANGUAGE;
    } else {
        if (FFTagKeyIs(id, 3, "TT2")) key = FFTAG_TITLE;
        else if (FFTagKeyIs(id, 3, "TP1")) key = FFTAG_ARTIST;
        else if (FFTagKeyIs(id, 3, "TAL")) key = FFTAG_ALBUM;
        else if (FFTagKeyIs(id, 3, "TCO")) key = FFTAG_GENRE;
        else if (FFTagKeyIs(id, 3, "COM")) key = FFTAG_COMMENT;
        else if (FFTagKeyIs(id, 3, "TCR")) key = FFTAG_COPYRIGHT;
        else if (FFTagKeyIs(id, 3, "TYE")) key = FFTAG_DATE;
        else if (FFTagKeyIs(id, 3, "TLA")) key = FFTAG_LANGUAGE;
    }
    if (key < 0) {
        return;
    }
    enc = d[0];
    if (enc > 3) {
        return;
    }
    denc = (enc == 0) ? FFTAG_ENC_LATIN1 : (enc == 1) ? FFTAG_ENC_UTF16 :
           (enc == 2) ? FFTAG_ENC_UTF16BE : FFTAG_ENC_UTF8;
    d++;
    len--;
    if (key == FFTAG_COMMENT) {
        /* language[3], short description, text. Prefer the comment with
         * an empty description; skip iTunes' machine-readable ones. */
        if (len < 3) {
            return;
        }
        d += 3;
        len -= 3;
        dl = FFTagFieldLen(d, len, enc);
        n = FFTagDecode(tmp, d, dl, denc);
        dl += (enc == 1 || enc == 2) ? 2 : 1;
        if (dl > len) {
            return;
        }
        if (n == 0) {
            FFTagPut(tg, key, d + dl, len - dl, denc, 1);
        } else if (!(tmp[0] == 'i' && tmp[1] == 'T' && tmp[2] == 'u' &&
                     tmp[3] == 'n')) {
            FFTagPut(tg, key, d + dl, len - dl, denc, 0);
        }
        return;
    }
    if (key == FFTAG_GENRE) {
        n = FFTagDecode(tmp, d, len, denc);
        FFTagPutGenre(tg, tmp, n, 0);
        return;
    }
    FFTagPut(tg, key, d, len, denc, 0);
}

/*
 * ID3v2 tag; p[0..len) starts at "ID3" (len may be truncated: frames
 * that run past the end are dropped). Modifies p in place when the tag
 * is unsynchronised.
 */
static void
FFTagID3v2(struct FFTags *tg, UBYTE *p, ULONG len)
{
    UBYTE ver;
    UBYTE flags;
    ULONG size;
    ULONG pos;
    ULONG fsz;
    ULONG hl;
    UBYTE f2;
    UBYTE *d;
    ULONG dl;

    if (len < 10 || p[0] != 'I' || p[1] != 'D' || p[2] != '3') {
        return;
    }
    ver = p[3];
    flags = p[5];
    if (ver < 2 || ver > 4) {
        return;
    }
    size = FFTagSyncsafe(p + 6);
    p += 10;
    len -= 10;
    if (size < len) {
        len = size;
    }
    if (ver < 4 && (flags & 0x80)) {
        len = FFTagUnsync(p, len);
    }
    if (ver == 2 && (flags & 0x40)) {
        return;                         /* v2.2 compression: unsupported */
    }
    pos = 0;
    if (ver >= 3 && (flags & 0x40) && len >= 4) {
        if (ver == 3) {
            pos = 4UL + (((ULONG)p[0] << 24) | ((ULONG)p[1] << 16) |
                         ((ULONG)p[2] << 8) | p[3]);
        } else {
            pos = FFTagSyncsafe(p);
        }
    }
    hl = (ver == 2) ? 6UL : 10UL;
    while (pos + hl <= len) {
        if (p[pos] == 0) {
            break;                      /* padding */
        }
        f2 = 0;
        if (ver == 2) {
            fsz = ((ULONG)p[pos + 3] << 16) | ((ULONG)p[pos + 4] << 8) |
                  p[pos + 5];
        } else if (ver == 3) {
            fsz = ((ULONG)p[pos + 4] << 24) | ((ULONG)p[pos + 5] << 16) |
                  ((ULONG)p[pos + 6] << 8) | p[pos + 7];
            f2 = p[pos + 9];
        } else {
            fsz = FFTagSyncsafe(p + pos + 4);
            f2 = p[pos + 9];
        }
        if (fsz > len - pos - hl) {
            break;
        }
        d = p + pos + hl;
        dl = fsz;
        if (ver == 3) {
            if (f2 & 0xC0) {            /* compressed / encrypted */
                d = NULL;
            } else if (f2 & 0x20) {     /* grouping id */
                d++;
                dl = dl > 0 ? dl - 1 : 0;
            }
        } else if (ver == 4) {
            if (f2 & 0x0C) {
                d = NULL;
            } else {
                if ((f2 & 0x40) && dl > 0) {
                    d++;
                    dl--;
                }
                if ((f2 & 0x01) && dl >= 4) {
                    d += 4;
                    dl -= 4;
                }
                if ((f2 & 0x02) || (flags & 0x80)) {
                    dl = FFTagUnsync(d, dl);
                }
            }
        }
        if (d != NULL) {
            FFTagID3Frame(tg, p + pos, (ver == 2) ? 3 : 4, d, dl);
        }
        pos += hl + fsz;
    }
}

static ULONG
FFTagLE32(const UBYTE *p)
{
    return ((ULONG)p[3] << 24) | ((ULONG)p[2] << 16) |
           ((ULONG)p[1] << 8) | (ULONG)p[0];
}

/* Vorbis comment: p starts at the vendor length field. */
static void
FFTagVorbis(struct FFTags *tg, const UBYTE *p, ULONG len)
{
    ULONG pos;
    ULONG cnt;
    ULONG cl;
    ULONG k;
    ULONG i;
    const UBYTE *c;
    int key;

    if (len < 8) {
        return;
    }
    cl = FFTagLE32(p);
    if (cl > len - 8) {
        return;
    }
    pos = 4 + cl;
    cnt = FFTagLE32(p + pos);
    pos += 4;
    for (i = 0; i < cnt && pos + 4 <= len; i++) {
        cl = FFTagLE32(p + pos);
        pos += 4;
        if (cl > len - pos) {
            break;
        }
        c = p + pos;
        pos += cl;
        for (k = 0; k < cl && c[k] != '='; k++) {
        }
        if (k >= cl) {
            continue;
        }
        key = -1;
        if (FFTagKeyIs(c, k, "TITLE")) key = FFTAG_TITLE;
        else if (FFTagKeyIs(c, k, "ARTIST")) key = FFTAG_ARTIST;
        else if (FFTagKeyIs(c, k, "ALBUM")) key = FFTAG_ALBUM;
        else if (FFTagKeyIs(c, k, "GENRE")) key = FFTAG_GENRE;
        else if (FFTagKeyIs(c, k, "COMMENT")) key = FFTAG_COMMENT;
        else if (FFTagKeyIs(c, k, "DESCRIPTION")) key = FFTAG_COMMENT;
        else if (FFTagKeyIs(c, k, "COPYRIGHT")) key = FFTAG_COPYRIGHT;
        else if (FFTagKeyIs(c, k, "DATE")) key = FFTAG_DATE;
        else if (FFTagKeyIs(c, k, "YEAR")) key = FFTAG_DATE;
        else if (FFTagKeyIs(c, k, "LANGUAGE")) key = FFTAG_LANGUAGE;
        if (key >= 0) {
            FFTagPut(tg, key, c + k + 1, cl - k - 1, FFTAG_ENC_UTF8, 0);
        }
    }
}

/* RIFF LIST 'INFO' body: p starts after the 'INFO' form type. */
static void
FFTagRiffInfo(struct FFTags *tg, const UBYTE *p, ULONG len)
{
    ULONG pos;
    ULONG cl;
    int key;

    pos = 0;
    while (pos + 8 <= len) {
        cl = FFTagLE32(p + pos + 4);
        if (cl > len - pos - 8) {
            cl = len - pos - 8;
        }
        key = -1;
        if (FFTagKeyIs(p + pos, 4, "INAM")) key = FFTAG_TITLE;
        else if (FFTagKeyIs(p + pos, 4, "IART")) key = FFTAG_ARTIST;
        else if (FFTagKeyIs(p + pos, 4, "IPRD")) key = FFTAG_ALBUM;
        else if (FFTagKeyIs(p + pos, 4, "IGNR")) key = FFTAG_GENRE;
        else if (FFTagKeyIs(p + pos, 4, "ICMT")) key = FFTAG_COMMENT;
        else if (FFTagKeyIs(p + pos, 4, "ICOP")) key = FFTAG_COPYRIGHT;
        else if (FFTagKeyIs(p + pos, 4, "ICRD")) key = FFTAG_DATE;
        else if (FFTagKeyIs(p + pos, 4, "ILNG")) key = FFTAG_LANGUAGE;
        if (key >= 0) {
            FFTagPut(tg, key, p + pos + 8, cl, FFTAG_ENC_AUTO, 0);
        }
        pos += 8 + cl + (cl & 1);
    }
}

/* ---- embedded cover art (FFMETA_Picture) --------------------------- */

/*
 *   FFTagApic()         ID3v2 APIC / v2.2 PIC frame body
 *   FFTagFlacPicture()  FLAC METADATA_BLOCK_PICTURE body
 *   FFTagBase64()       in-place base64 decode (Vorbis comment art)
 *   FFTagPicSet()       keep one picture (front cover preferred)
 *   FFTagID3Pic()       APIC / PIC from an ID3v2 tag in a file
 *   FFTagPicQuery()     answer FFMETA_Picture
 *   FFTagPicFree()      release it (demux Close)
 *
 * The picture bytes live in one host->fh_Alloc block owned by the
 * FFTagPic, so the demuxer frees nothing but that at Close.
 */

#define FFTAG_PIC_MAX (4UL * 1024UL * 1024UL)   /* larger art is skipped */

struct FFTagPic {
    struct FFPicture tp_Pic;    /* handed out by FFMETA_Picture        */
    UBYTE *tp_Buf;              /* fh_Alloc block holding fp_Data      */
    ULONG  tp_BufSize;
    UBYTE  tp_Mime[32];         /* fp_Mime when not a known type       */
};

/* Does the picture at d look like JPEG / PNG / GIF / BMP? */
static STRPTR
FFTagPicSniff(const UBYTE *d, ULONG len)
{
    if (len >= 3 && d[0] == 0xFF && d[1] == 0xD8 && d[2] == 0xFF) {
        return (STRPTR)"image/jpeg";
    }
    if (len >= 4 && d[0] == 0x89 && d[1] == 'P' && d[2] == 'N' &&
        d[3] == 'G') {
        return (STRPTR)"image/png";
    }
    if (len >= 4 && d[0] == 'G' && d[1] == 'I' && d[2] == 'F' &&
        d[3] == '8') {
        return (STRPTR)"image/gif";
    }
    if (len >= 2 && d[0] == 'B' && d[1] == 'M') {
        return (STRPTR)"image/bmp";
    }
    return NULL;
}

/* Would a picture of this type replace the one held (if any)? */
static int
FFTagPicWant(struct FFTagPic *tp, ULONG type)
{
    if (tp->tp_Buf == NULL) {
        return 1;
    }
    return (tp->tp_Pic.fp_Type != FFPIC_FRONT_COVER &&
            type == FFPIC_FRONT_COVER);
}

static void
FFTagPicFree(struct FFHost *host, struct FFTagPic *tp)
{
    ULONG i;
    UBYTE *b;

    if (tp->tp_Buf != NULL) {
        host->fh_Free(tp->tp_Buf, tp->tp_BufSize);
    }
    b = (UBYTE *)tp;
    for (i = 0; i < sizeof(struct FFTagPic); i++) {
        b[i] = 0;
    }
}

/*
 * Take ownership of buf (bufsize bytes, from host->fh_Alloc) holding a
 * picture at buf+off, len bytes. mime (mlen bytes, need not be NUL
 * terminated) may be NULL; the data's magic number wins over it, and
 * ID3v2.2 "JPG" / "PNG" are mapped. Frees buf when not kept. Returns 1
 * when the picture was kept.
 */
static int
FFTagPicSet(struct FFHost *host, struct FFTagPic *tp, UBYTE *buf,
    ULONG bufsize, ULONG off, ULONG len, const UBYTE *mime, ULONG mlen,
    ULONG type)
{
    STRPTR m;
    ULONG i;
    UBYTE c;

    if (buf == NULL) {
        return 0;
    }
    if (len < 8 || off > bufsize || len > bufsize - off ||
        !FFTagPicWant(tp, type)) {
        host->fh_Free(buf, bufsize);
        return 0;
    }
    FFTagPicFree(host, tp);
    tp->tp_Buf = buf;
    tp->tp_BufSize = bufsize;
    tp->tp_Pic.fp_Data = (APTR)(buf + off);
    tp->tp_Pic.fp_Size = len;
    tp->tp_Pic.fp_Type = type;
    m = FFTagPicSniff(buf + off, len);
    if (m == NULL && mime != NULL && mlen > 0) {
        if (mlen == 3 && FFTagKeyIs(mime, 3, "JPG")) {
            m = (STRPTR)"image/jpeg";
        } else if (mlen == 3 && FFTagKeyIs(mime, 3, "PNG")) {
            m = (STRPTR)"image/png";
        } else {
            for (i = 0; i < mlen && i < sizeof(tp->tp_Mime) - 1 &&
                        mime[i] != 0; i++) {
                c = mime[i];
                if (c >= 'A' && c <= 'Z') {
                    c = (UBYTE)(c + 32);
                }
                tp->tp_Mime[i] = c;
            }
            tp->tp_Mime[i] = 0;
            if (i > 0) {
                m = (STRPTR)tp->tp_Mime;
            }
        }
    }
    tp->tp_Pic.fp_Mime = m;
    return 1;
}

/* FFMETA_Picture: copy the picture out (zeroed when there is none). */
static int
FFTagPicQuery(struct FFTagPic *tp, struct TagItem *t)
{
    struct FFPicture *out;
    ULONG i;

    if (t->ti_Tag != FFMETA_Picture) {
        return 0;
    }
    out = (struct FFPicture *)t->ti_Data;
    if (out != NULL) {
        if (tp != NULL && tp->tp_Buf != NULL) {
            *out = tp->tp_Pic;
        } else {
            out->fp_Data = NULL;
            out->fp_Size = 0;
            out->fp_Mime = NULL;
            out->fp_Type = 0;
            for (i = 0; i < 2; i++) {
                out->fp_Reserved[i] = 0;
            }
        }
    }
    return 1;
}

/*
 * APIC (v2.3/2.4) or PIC (v2.2, v22 set) frame body d[0..len): text
 * encoding, MIME type (NUL-terminated; PIC: 3-char format), picture
 * type, description in the text encoding (UTF-16 ends with a double
 * NUL), then the image. Returns 1 and the image offset / MIME / type.
 * Linked pictures (MIME "-->") are refused.
 */
static int
FFTagApic(const UBYTE *d, ULONG len, int v22, ULONG *off,
    const UBYTE **mime, ULONG *mlen, ULONG *type)
{
    ULONG p;
    ULONG n;
    int enc;

    if (len < 6) {
        return 0;
    }
    enc = d[0];
    if (enc > 3) {
        return 0;
    }
    p = 1;
    if (v22) {
        *mime = d + 1;
        *mlen = 3;
        p = 4;
    } else {
        for (n = 0; p + n < len && d[p + n] != 0; n++) {
        }
        if (p + n >= len) {
            return 0;
        }
        *mime = d + p;
        *mlen = n;
        p += n + 1;
    }
    if (*mlen == 3 && (*mime)[0] == '-' && (*mime)[1] == '-' &&
        (*mime)[2] == '>') {
        return 0;
    }
    if (p >= len) {
        return 0;
    }
    *type = d[p++];
    n = FFTagFieldLen(d + p, len - p, enc);
    p += n + ((enc == 1 || enc == 2) ? 2UL : 1UL);
    if (p >= len) {
        return 0;
    }
    *off = p;
    return 1;
}

static ULONG
FFTagBE32(const UBYTE *p)
{
    return ((ULONG)p[0] << 24) | ((ULONG)p[1] << 16) |
           ((ULONG)p[2] << 8) | (ULONG)p[3];
}

/*
 * FLAC PICTURE block body (also the decoded Vorbis comment
 * METADATA_BLOCK_PICTURE): type, MIME length + MIME, description
 * length + UTF-8 description, width, height, depth, colours, data
 * length, data; all big-endian 32-bit.
 */
static int
FFTagFlacPicture(const UBYTE *d, ULONG len, ULONG *off, ULONG *dlen,
    const UBYTE **mime, ULONG *mlen, ULONG *type)
{
    ULONG p;
    ULONG n;

    if (len < 32) {
        return 0;
    }
    *type = FFTagBE32(d);
    n = FFTagBE32(d + 4);
    if (n > len - 8) {
        return 0;
    }
    *mime = d + 8;
    *mlen = n;
    p = 8 + n;
    if (len - p < 4) {
        return 0;
    }
    n = FFTagBE32(d + p);
    if (n > len - p - 4) {
        return 0;
    }
    p += 4 + n;
    if (len - p < 20) {
        return 0;
    }
    p += 16;                            /* width height depth colours */
    n = FFTagBE32(d + p);
    p += 4;
    if (n > len - p) {
        return 0;
    }
    *off = p;
    *dlen = n;
    return 1;
}

/* Decode base64 in place (whitespace skipped, stops at '='/junk). */
static ULONG
FFTagBase64(UBYTE *p, ULONG len)
{
    ULONG i;
    ULONG o;
    ULONG acc;
    ULONG bits;
    ULONG v;
    UBYTE c;

    o = 0;
    acc = 0;
    bits = 0;
    for (i = 0; i < len; i++) {
        c = p[i];
        if (c >= 'A' && c <= 'Z') {
            v = (ULONG)(c - 'A');
        } else if (c >= 'a' && c <= 'z') {
            v = (ULONG)(c - 'a') + 26;
        } else if (c >= '0' && c <= '9') {
            v = (ULONG)(c - '0') + 52;
        } else if (c == '+' || c == '-') {
            v = 62;
        } else if (c == '/' || c == '_') {
            v = 63;
        } else if (c == ' ' || c == '\r' || c == '\n' || c == '\t') {
            continue;
        } else {
            break;
        }
        acc = (acc << 6) | v;
        bits += 6;
        if (bits >= 8) {
            bits -= 8;
            p[o++] = (UBYTE)(acc >> bits);
        }
    }
    return o;
}

/*
 * A FLAC PICTURE block (blen bytes, also a decoded Vorbis comment
 * METADATA_BLOCK_PICTURE) in buf (bufsize bytes from host->fh_Alloc):
 * keep the picture; ownership of buf passes to FFTagPicSet.
 */
static int
FFTagFlacPicBuf(struct FFHost *host, struct FFTagPic *tp, UBYTE *buf,
    ULONG bufsize, ULONG blen)
{
    ULONG off;
    ULONG dlen;
    ULONG mlen;
    ULONG type;
    const UBYTE *mime;

    if (!FFTagFlacPicture(buf, blen, &off, &dlen, &mime, &mlen, &type)) {
        host->fh_Free(buf, bufsize);
        return 0;
    }
    return FFTagPicSet(host, tp, buf, bufsize, off, dlen, mime, mlen, type);
}

/* FLAC PICTURE block body (blen bytes) at the file position. */
static void
FFTagFlacPicFile(struct FFHost *host, struct FFTagPic *tp, BPTR fh,
    ULONG blen)
{
    UBYTE *buf;

    if (blen < 32 || blen > FFTAG_PIC_MAX + 1024UL ||
        (tp->tp_Buf != NULL && tp->tp_Pic.fp_Type == FFPIC_FRONT_COVER)) {
        return;
    }
    buf = (UBYTE *)host->fh_Alloc(blen, MEMF_ANY);
    if (buf == NULL) {
        return;
    }
    if (Read(fh, buf, (LONG)blen) != (LONG)blen) {
        host->fh_Free(buf, blen);
        return;
    }
    FFTagFlacPicBuf(host, tp, buf, blen, blen);
}

/*
 * Vorbis comment METADATA_BLOCK_PICTURE (base64 of a FLAC PICTURE
 * block); p starts at the vendor length field as for FFTagVorbis().
 * Decodes in place, so call it after FFTagVorbis() on the same body.
 * The image bytes are copied into their own allocation.
 */
static void
FFTagVorbisPic(struct FFHost *host, struct FFTagPic *tp, UBYTE *p,
    ULONG len)
{
    ULONG pos;
    ULONG cnt;
    ULONG cl;
    ULONG k;
    ULONG i;
    ULONG n;
    ULONG off;
    ULONG dlen;
    ULONG mlen;
    ULONG type;
    const UBYTE *mime;
    UBYTE *c;
    UBYTE *buf;

    if (len < 8) {
        return;
    }
    cl = FFTagLE32(p);
    if (cl > len - 8) {
        return;
    }
    pos = 4 + cl;
    cnt = FFTagLE32(p + pos);
    pos += 4;
    for (i = 0; i < cnt && pos + 4 <= len; i++) {
        cl = FFTagLE32(p + pos);
        pos += 4;
        if (cl > len - pos) {
            break;
        }
        c = p + pos;
        pos += cl;
        for (k = 0; k < cl && c[k] != '='; k++) {
        }
        if (k >= cl || !FFTagKeyIs(c, k, "METADATA_BLOCK_PICTURE")) {
            continue;
        }
        n = FFTagBase64(c + k + 1, cl - k - 1);
        if (!FFTagFlacPicture(c + k + 1, n, &off, &dlen, &mime, &mlen,
                &type) || dlen > FFTAG_PIC_MAX || !FFTagPicWant(tp, type)) {
            continue;
        }
        buf = (UBYTE *)host->fh_Alloc(dlen, MEMF_ANY);
        if (buf != NULL) {
            CopyMem((APTR)(c + k + 1 + off), (APTR)buf, dlen);
            FFTagPicSet(host, tp, buf, dlen, 0, dlen, mime, mlen, type);
        }
    }
}

/*
 * One APIC / PIC frame payload read into buf (bufsize bytes from
 * host->fh_Alloc, len of them used): undo the frame's grouping byte,
 * data length indicator and unsynchronisation, then keep the picture
 * (ownership of buf passes to FFTagPicSet). tflags are the tag header
 * flags, fflags the frame's second flag byte (0 for v2.2).
 */
static int
FFTagID3PicFrame(struct FFHost *host, struct FFTagPic *tp, UBYTE *buf,
    ULONG bufsize, ULONG len, UBYTE ver, UBYTE tflags, UBYTE fflags)
{
    ULONG s;
    ULONG off;
    ULONG mlen;
    ULONG type;
    const UBYTE *mime;

    s = 0;
    if (ver == 3) {
        if (fflags & 0xC0) {            /* compressed / encrypted */
            len = 0;
        } else if ((fflags & 0x20) && len > 0) {
            s = 1;                      /* grouping id */
        }
    } else if (ver == 4) {
        if (fflags & 0x0C) {
            len = 0;
        } else {
            if ((fflags & 0x40) && len > 0) {
                s = 1;
            }
            if ((fflags & 0x01) && len >= s + 4) {
                s += 4;                 /* data length indicator */
            }
            if ((fflags & 0x02) || (tflags & 0x80)) {
                len = s + FFTagUnsync(buf + s, len - s);
            }
        }
    }
    if (len <= s || !FFTagApic(buf + s, len - s, ver == 2, &off, &mime,
                               &mlen, &type)) {
        host->fh_Free(buf, bufsize);
        return 0;
    }
    return FFTagPicSet(host, tp, buf, bufsize, s + off, len - s - off,
        mime, mlen, type);
}

/*
 * Cover art from the ID3v2 tag at file offset tagpos (its 10-byte
 * header): walk the frame headers in the file and read only APIC /
 * PIC frames, so large artwork anywhere in the tag costs no more than
 * its own size. A v2.2/2.3 tag unsynchronised as a whole has its frame
 * headers unsynchronised too; such a tag (rare) is read whole when it
 * fits FFTAG_PIC_MAX. Leaves the file position undefined.
 */
static void
FFTagID3Pic(struct FFHost *host, struct FFTagPic *tp, BPTR fh,
    ULONG tagpos)
{
    UBYTE h[10];
    UBYTE ver;
    UBYTE flags;
    UBYTE f2;
    ULONG size;
    ULONG pos;
    ULONG end;
    ULONG fsz;
    ULONG hl;
    ULONG wl;
    UBYTE *buf;
    UBYTE *whole;
    int isPic;

    if (Seek(fh, (LONG)tagpos, OFFSET_BEGINNING) == -1 ||
        Read(fh, h, 10) != 10 || h[0] != 'I' || h[1] != 'D' ||
        h[2] != '3') {
        return;
    }
    ver = h[3];
    flags = h[5];
    if (ver < 2 || ver > 4 || (ver == 2 && (flags & 0x40))) {
        return;
    }
    size = FFTagSyncsafe(h + 6);
    whole = NULL;
    wl = 0;
    if (ver < 4 && (flags & 0x80)) {
        if (size > FFTAG_PIC_MAX) {
            return;
        }
        whole = (UBYTE *)host->fh_Alloc(size + 1, MEMF_ANY);
        if (whole == NULL) {
            return;
        }
        if (Read(fh, whole, (LONG)size) != (LONG)size) {
            host->fh_Free(whole, size + 1);
            return;
        }
        wl = FFTagUnsync(whole, size);
        end = wl;
        pos = 0;
    } else {
        end = tagpos + 10 + size;
        pos = tagpos + 10;
    }
    if (ver >= 3 && (flags & 0x40)) {
        if (whole != NULL) {
            if (wl >= 4) {
                pos = 4UL + FFTagBE32(whole);
            }
        } else if (Read(fh, h, 4) == 4) {
            pos += (ver == 3) ? 4UL + FFTagBE32(h) : FFTagSyncsafe(h);
        }
    }
    hl = (ver == 2) ? 6UL : 10UL;
    while (pos < end && end - pos >= hl &&
           (tp->tp_Buf == NULL || tp->tp_Pic.fp_Type != FFPIC_FRONT_COVER)) {
        if (whole != NULL) {
            CopyMem((APTR)(whole + pos), (APTR)h, hl);
        } else if (Seek(fh, (LONG)pos, OFFSET_BEGINNING) == -1 ||
                   Read(fh, h, (LONG)hl) != (LONG)hl) {
            break;
        }
        if (h[0] == 0) {
            break;                      /* padding */
        }
        f2 = 0;
        if (ver == 2) {
            fsz = ((ULONG)h[3] << 16) | ((ULONG)h[4] << 8) | h[5];
            isPic = (h[0] == 'P' && h[1] == 'I' && h[2] == 'C');
        } else {
            fsz = (ver == 3) ? FFTagBE32(h + 4) : FFTagSyncsafe(h + 4);
            f2 = h[9];
            isPic = (h[0] == 'A' && h[1] == 'P' && h[2] == 'I' &&
                     h[3] == 'C');
        }
        if (fsz > end - pos - hl) {
            break;
        }
        if (isPic && fsz > 16 && fsz <= FFTAG_PIC_MAX) {
            buf = (UBYTE *)host->fh_Alloc(fsz, MEMF_ANY);
            if (buf != NULL) {
                if (whole != NULL) {
                    CopyMem((APTR)(whole + pos + hl), (APTR)buf, fsz);
                    FFTagID3PicFrame(host, tp, buf, fsz, fsz, ver, 0, f2);
                } else if (Read(fh, buf, (LONG)fsz) == (LONG)fsz) {
                    FFTagID3PicFrame(host, tp, buf, fsz, fsz, ver, flags,
                        f2);
                } else {
                    host->fh_Free(buf, fsz);
                }
            }
        }
        pos += hl + fsz;
    }
    if (whole != NULL) {
        host->fh_Free(whole, size + 1);
    }
}

#endif /* FF_TAGS_H */
