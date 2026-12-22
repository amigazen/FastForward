/*
 * SPDX-License-Identifier: BSD-2-Clause
 * SPDX-FileCopyrightText: Copyright 2026 amigazen project
 *
 * flac_dec.c - compact FLAC frame decoder (FastForward native code)
 *
 * Written from the FLAC format specification (xiph.org/flac/format.html)
 * because libFLAC (3rdparty/libFLAC) needs 64-bit integers and C99
 * <stdint.h>, neither of which SAS/C 6.58 has. Decoder only:
 *   - all subframe types (CONSTANT, VERBATIM, FIXED 0-4, LPC 1-32),
 *     wasted bits, both residual coding methods and escape partitions;
 *   - independent, left/side, right/side and mid/side channels;
 *   - 4..32 bits per sample (side channels of 32-bit audio excepted);
 *   - LPC is summed modulo 2^32 and, where libFLAC would switch to a
 *     64-bit sum, the sample is sign-extended from 32-shift bits, which
 *     is exact whenever bps + shift <= 32 (always for 16-bit audio);
 *     only beyond that (24-bit audio with large shifts) a 16.16 split
 *     accumulator is used. No 64-bit type is needed anywhere.
 * The frame CRC-16 and stream MD5 are not checked (CPU); the demuxer
 * already checks the header CRC-8 when it frames the stream.
 */

#include "flac_dec.h"

typedef FLACDEC_S32          FD_S32;
typedef unsigned FLACDEC_S32 FD_U32;

/* true once bits past the end of the packet have been consumed */
#define FD_OVERRUN(b) ((b)->pad * 8UL > (FD_U32)(b)->left)

struct FDBits {
    const unsigned char *p;
    const unsigned char *end;
    FD_U32 cache;               /* left-aligned unread bits            */
    int    left;                /* valid bits in cache                 */
    FD_U32 pad;                 /* zero bytes appended past the end    */
};

static void
FDRefill(struct FDBits *b)
{
    FD_U32 v;

    while (b->left <= 24) {
        if (b->p < b->end) {
            v = (FD_U32)*b->p++;
        } else {
            v = 0;
            b->pad++;
        }
        b->cache |= v << (24 - b->left);
        b->left += 8;
    }
}

/* 0..24 bits */
static FD_U32
FDGet(struct FDBits *b, int n)
{
    FD_U32 v;

    if (n == 0) {
        return 0;
    }
    if (b->left < n) {
        FDRefill(b);
    }
    v = b->cache >> (32 - n);
    b->cache <<= n;
    b->left -= n;
    return v;
}

/* 0..32 bits */
static FD_U32
FDGetLong(struct FDBits *b, int n)
{
    FD_U32 hi;

    if (n <= 24) {
        return FDGet(b, n);
    }
    hi = FDGet(b, n - 16);
    return (hi << 16) | FDGet(b, 16);
}

/* signed 1..32 bits */
static FD_S32
FDGetSigned(struct FDBits *b, int n)
{
    FD_U32 v;

    if (n <= 0) {
        return 0;
    }
    v = FDGetLong(b, n);
    if (n < 32 && (v & (1UL << (n - 1))) != 0) {
        v |= ~((1UL << n) - 1UL);
    }
    return (FD_S32)v;
}

/* count zero bits up to and including the terminating 1 */
static FD_U32
FDUnary(struct FDBits *b)
{
    FD_U32 zeros;
    FD_U32 c;
    int z;

    zeros = 0;
    for (;;) {
        if (b->left < 8) {
            FDRefill(b);
        }
        if (b->cache == 0) {
            if (b->pad > 8) {
                return zeros;
            }
            zeros += (FD_U32)b->left;
            b->left = 0;
            continue;
        }
        c = b->cache;
        z = 0;
        while ((c & 0xFF000000UL) == 0) {
            c <<= 8;
            z += 8;
        }
        while ((c & 0x80000000UL) == 0) {
            c <<= 1;
            z++;
        }
        b->cache = (z < 31) ? (b->cache << (z + 1)) : 0;
        b->left -= z + 1;
        return zeros + (FD_U32)z;
    }
}

static const FD_U32 FDRates[12] = {
    0UL, 88200UL, 176400UL, 192000UL, 8000UL, 16000UL, 22050UL,
    24000UL, 32000UL, 44100UL, 48000UL, 96000UL
};
static const unsigned char FDSizes[8] = { 0, 8, 12, 0, 16, 20, 24, 32 };

static FD_U32
FDBE24(const unsigned char *p)
{
    return ((FD_U32)p[0] << 16) | ((FD_U32)p[1] << 8) | (FD_U32)p[2];
}

void
FlacDecStreamInfo(struct FlacDecState *st, const unsigned char *si)
{
    if (st == 0 || si == 0) {
        return;
    }
    /* bytes 10..13: rate(20) channels-1(3) bps-1(5) ... */
    st->fd_DefRate = (FDBE24(si + 10) >> 4) & 0xFFFFFUL;
    st->fd_DefBits = (unsigned int)((((si[12] & 0x01) << 4) |
        (si[13] >> 4)) + 1);
}

const unsigned char *
FlacDecFindStreamInfo(const unsigned char *p, unsigned long len)
{
    if (p == 0) {
        return 0;
    }
    if (len >= 4 && p[0] == 'f' && p[1] == 'L' && p[2] == 'a' &&
        p[3] == 'C') {
        p += 4;
        len -= 4;
    }
    if (len == 34) {
        return p;                               /* bare STREAMINFO     */
    }
    if (len >= 38 && (p[0] & 0x7F) == 0 && FDBE24(p + 1) >= 34) {
        return p + 4;                           /* block header + body */
    }
    if (len >= 42 && p[0] == 0 && p[1] == 0 && p[2] == 0 && p[3] == 0 &&
        (p[4] & 0x7F) == 0 && FDBE24(p + 5) >= 34) {
        return p + 8;                           /* MP4 'dfLa' body     */
    }
    return 0;
}

static int
FDResidual(struct FDBits *b, FD_S32 *out, FD_U32 blocksize, int order)
{
    int method;
    int porder;
    int pbits;
    int esc;
    FD_U32 parts;
    FD_U32 part;
    FD_U32 n;
    FD_U32 i;
    FD_U32 q;
    FD_U32 v;
    int k;

    method = (int)FDGet(b, 2);
    if (method > 1) {
        return -1;
    }
    pbits = (method == 0) ? 4 : 5;
    esc = (method == 0) ? 15 : 31;
    porder = (int)FDGet(b, 4);
    parts = 1UL << porder;
    if ((blocksize & (parts - 1UL)) != 0 ||
        (blocksize >> porder) < (FD_U32)order) {
        return -1;
    }
    for (part = 0; part < parts; part++) {
        n = blocksize >> porder;
        if (part == 0) {
            n -= (FD_U32)order;
        }
        k = (int)FDGet(b, pbits);
        if (k == esc) {
            k = (int)FDGet(b, 5);
            for (i = 0; i < n; i++) {
                *out++ = FDGetSigned(b, k);
            }
        } else {
            for (i = 0; i < n; i++) {
                q = FDUnary(b);
                v = (q << k) | FDGetLong(b, k);
                *out++ = (FD_S32)(v >> 1) ^ -(FD_S32)(v & 1UL);
            }
        }
        if (FD_OVERRUN(b)) {
            return -1;
        }
    }
    return 0;
}

static void
FDFixed(FD_S32 *x, FD_U32 n, int order)
{
    FD_U32 i;

    switch (order) {
    case 1:
        for (i = 1; i < n; i++) {
            x[i] += x[i - 1];
        }
        break;
    case 2:
        for (i = 2; i < n; i++) {
            x[i] += (x[i - 1] << 1) - x[i - 2];
        }
        break;
    case 3:
        for (i = 3; i < n; i++) {
            x[i] += ((x[i - 1] - x[i - 2]) << 1) + (x[i - 1] - x[i - 2]) +
                x[i - 3];
        }
        break;
    case 4:
        for (i = 4; i < n; i++) {
            x[i] += ((x[i - 1] + x[i - 3]) << 2) -
                ((x[i - 2] << 2) + (x[i - 2] << 1)) - x[i - 4];
        }
        break;
    default:
        break;
    }
}

#define FD_LPC_EXACT 0
#define FD_LPC_WRAP  1
#define FD_LPC_WIDE  2

static void
FDLpc(FD_S32 *x, FD_U32 n, const FD_S32 *coef, int order, int shift,
    int mode)
{
    FD_U32 i;
    int j;
    FD_U32 sum;
    FD_S32 hi;
    FD_S32 lo;
    FD_S32 s;
    const FD_S32 *hist;

    if (mode != FD_LPC_WIDE) {
        /*
         * Modular 32-bit sum. FD_LPC_EXACT: cannot overflow. FD_LPC_WRAP:
         * the sum may wrap, but the result is right modulo 2^(32-shift)
         * and the sample fits in bps <= 32-shift bits, so sign-extending
         * from 32-shift bits restores it exactly. This keeps 16-bit audio
         * (bps <= 17, shift <= 15) on the fast path at any precision.
         */
        for (i = (FD_U32)order; i < n; i++) {
            sum = 0;
            hist = x + i;
            for (j = 0; j < order; j++) {
                sum += (FD_U32)coef[j] * (FD_U32)*--hist;
            }
            x[i] += (FD_S32)sum >> shift;
            if (mode == FD_LPC_WRAP && shift != 0) {
                x[i] = (FD_S32)((FD_U32)x[i] << shift) >> shift;
            }
        }
        return;
    }
    /*
     * Wide: sum = hi * 65536 + lo with 0 <= lo < 65536, accumulating
     * coef * (sample split into a signed high and unsigned low half).
     */
    for (i = (FD_U32)order; i < n; i++) {
        hi = 0;
        lo = 0;
        hist = x + i;
        for (j = 0; j < order; j++) {
            s = *--hist;
            hi += coef[j] * (s >> 16);
            lo += coef[j] * (FD_S32)(s & 0xFFFFL);
            hi += lo >> 16;
            lo &= 0xFFFFL;
        }
        if (shift <= 16) {
            sum = ((FD_U32)hi << (16 - shift)) + ((FD_U32)lo >> shift);
        } else {
            sum = (FD_U32)(hi >> (shift - 16));
        }
        x[i] += (FD_S32)sum;
    }
}

static int
FDBitsFor(FD_U32 v)
{
    int n;

    n = 0;
    while (v != 0) {
        n++;
        v >>= 1;
    }
    return n;
}

static int
FDSubframe(struct FDBits *b, FD_S32 *x, FD_U32 blocksize, int bps)
{
    int type;
    int wasted;
    int order;
    int prec;
    int shift;
    int mode;
    int i;
    FD_U32 u;
    FD_S32 v;
    FD_S32 coef[32];

    if (FDGet(b, 1) != 0) {
        return -1;
    }
    type = (int)FDGet(b, 6);
    wasted = 0;
    if (FDGet(b, 1) != 0) {
        wasted = (int)FDUnary(b) + 1;
        bps -= wasted;
        if (bps <= 0) {
            return -1;
        }
    }
    if (bps > 32) {
        return -1;
    }
    if (type == 0) {
        v = FDGetSigned(b, bps);
        for (u = 0; u < blocksize; u++) {
            x[u] = v;
        }
    } else if (type == 1) {
        for (u = 0; u < blocksize; u++) {
            x[u] = FDGetSigned(b, bps);
        }
    } else if (type >= 8 && type <= 12) {
        order = type - 8;
        if ((FD_U32)order > blocksize) {
            return -1;
        }
        for (i = 0; i < order; i++) {
            x[i] = FDGetSigned(b, bps);
        }
        if (FDResidual(b, x + order, blocksize, order) != 0) {
            return -1;
        }
        FDFixed(x, blocksize, order);
    } else if (type >= 32) {
        order = (type & 31) + 1;
        if ((FD_U32)order > blocksize) {
            return -1;
        }
        for (i = 0; i < order; i++) {
            x[i] = FDGetSigned(b, bps);
        }
        prec = (int)FDGet(b, 4) + 1;
        if (prec == 16) {
            return -1;
        }
        shift = (int)FDGetSigned(b, 5);
        if (shift < 0) {
            return -1;
        }
        for (i = 0; i < order; i++) {
            coef[i] = FDGetSigned(b, prec);
        }
        if (FDResidual(b, x + order, blocksize, order) != 0) {
            return -1;
        }
        if (bps + prec + FDBitsFor((FD_U32)order) - 1 <= 32) {
            mode = FD_LPC_EXACT;            /* as libFLAC's 32-bit test */
        } else if (bps + shift <= 32) {
            mode = FD_LPC_WRAP;
        } else {
            mode = FD_LPC_WIDE;
        }
        FDLpc(x, blocksize, coef, order, shift, mode);
    } else {
        return -1;
    }
    if (FD_OVERRUN(b)) {
        return -1;
    }
    if (wasted != 0) {
        for (u = 0; u < blocksize; u++) {
            x[u] = (FD_S32)((FD_U32)x[u] << wasted);
        }
    }
    return 0;
}

int
FlacDecodeFrame(struct FlacDecState *st, const unsigned char *data,
    unsigned long len)
{
    struct FDBits b;
    FD_U32 blocksize;
    FD_U32 rate;
    FD_U32 u;
    FD_S32 m;
    FD_S32 s;
    FD_S32 *c0;
    FD_S32 *c1;
    int bscode;
    int ratecode;
    int assign;
    int channels;
    int bps;
    int ch;
    int i;
    int n;

    if (st == 0 || data == 0 || len < 6) {
        return FLACDEC_ERROR;
    }
    if (data[0] != 0xFF || (data[1] & 0xFE) != 0xF8) {
        return FLACDEC_ERROR;
    }
    bscode = data[2] >> 4;
    ratecode = data[2] & 0x0F;
    assign = data[3] >> 4;
    bps = FDSizes[(data[3] >> 1) & 7];
    if (bscode == 0 || ratecode == 15 || assign > 10 ||
        ((data[3] >> 1) & 7) == 3) {
        return FLACDEC_ERROR;
    }
    if (bps == 0) {
        bps = (int)st->fd_DefBits;
        if (bps == 0) {
            return FLACDEC_ERROR;
        }
    }
    channels = (assign < 8) ? assign + 1 : 2;

    b.p = data + 4;
    b.end = data + len;
    b.cache = 0;
    b.left = 0;
    b.pad = 0;

    /* UTF-8 style frame / sample number: skip it */
    u = FDGet(&b, 8);
    n = 0;
    while (n < 7 && (u & (0x80UL >> n)) != 0) {
        n++;
    }
    if (n == 1 || (n == 7 && (u & 1) != 0)) {
        return FLACDEC_ERROR;
    }
    for (i = 1; i < n; i++) {
        (void)FDGet(&b, 8);
    }

    if (bscode == 1) {
        blocksize = 192;
    } else if (bscode <= 5) {
        blocksize = 576UL << (bscode - 2);
    } else if (bscode == 6) {
        blocksize = FDGet(&b, 8) + 1;
    } else if (bscode == 7) {
        blocksize = FDGet(&b, 16) + 1;
    } else {
        blocksize = 256UL << (bscode - 8);
    }

    if (ratecode == 0) {
        rate = st->fd_DefRate;
    } else if (ratecode < 12) {
        rate = FDRates[ratecode];
    } else if (ratecode == 12) {
        rate = FDGet(&b, 8) * 1000UL;
    } else if (ratecode == 13) {
        rate = FDGet(&b, 16);
    } else {
        rate = FDGet(&b, 16) * 10UL;
    }
    (void)FDGet(&b, 8);                         /* header CRC-8 */
    if (FD_OVERRUN(&b)) {
        return FLACDEC_ERROR;
    }

    if (blocksize > st->fd_Cap || channels > FLACDEC_MAXCH) {
        st->fd_Need = blocksize;
        st->fd_NeedCh = (unsigned int)channels;
        return (channels > FLACDEC_MAXCH) ? FLACDEC_ERROR : FLACDEC_NEEDBUF;
    }
    for (ch = 0; ch < channels; ch++) {
        if (st->fd_Ch[ch] == 0) {
            st->fd_Need = blocksize;
            st->fd_NeedCh = (unsigned int)channels;
            return FLACDEC_NEEDBUF;
        }
    }

    for (ch = 0; ch < channels; ch++) {
        n = bps;
        if ((assign == 8 && ch == 1) || (assign == 9 && ch == 0) ||
            (assign == 10 && ch == 1)) {
            n++;                                /* side channel */
        }
        if (FDSubframe(&b, st->fd_Ch[ch], blocksize, n) != 0) {
            return FLACDEC_ERROR;
        }
    }

    /* byte-align, then the frame footer CRC-16 (not checked) */
    (void)FDGet(&b, b.left & 7);
    (void)FDGet(&b, 16);
    if (FD_OVERRUN(&b)) {
        return FLACDEC_ERROR;
    }
    st->fd_Used = (unsigned long)(b.p - data) + (unsigned long)b.pad -
        (unsigned long)(b.left >> 3);

    c0 = st->fd_Ch[0];
    c1 = st->fd_Ch[1];
    if (assign == 8) {                          /* left / side  */
        for (u = 0; u < blocksize; u++) {
            c1[u] = c0[u] - c1[u];
        }
    } else if (assign == 9) {                   /* side / right */
        for (u = 0; u < blocksize; u++) {
            c0[u] += c1[u];
        }
    } else if (assign == 10) {                  /* mid / side   */
        for (u = 0; u < blocksize; u++) {
            s = c1[u];
            m = (FD_S32)((FD_U32)c0[u] << 1) | (s & 1);
            c0[u] = (m + s) >> 1;
            c1[u] = (m - s) >> 1;
        }
    }

    st->fd_Samples = blocksize;
    st->fd_Channels = (unsigned int)channels;
    st->fd_Bits = (unsigned int)bps;
    st->fd_Rate = rate;
    return FLACDEC_OK;
}
