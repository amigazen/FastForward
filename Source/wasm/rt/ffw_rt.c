/*
 * ffw_rt.c - freestanding C runtime shared by FastForward's Wasm kernels
 *
 * Every kernel in Source/wasm links this: the decoders it wraps call
 * malloc/free, and nothing else in a WARP module provides them.
 *
 * The heap
 * --------
 * A decoder's allocations are not known up front (libavc sizes its
 * picture pools from the stream's SPS), so the heap starts empty above
 * the module's static data (__heap_base) and grows linear memory with
 * memory.grow as allocations need it, up to the context's WA_MaxPages
 * cap.
 *
 * warp.library grows memory by allocating the new size and copying the
 * old, so the heap grows geometrically (at least half again, and at
 * least 1 MB) rather than a page at a time: the copies add up to a few
 * times the final size instead of its square.
 *
 * Blocks lie end to end from the heap's start. Each has a 16-byte
 * header with its own size and its predecessor's, so a freed block
 * merges with free neighbours on both sides. Allocation is first fit:
 * decoders keep a few dozen live blocks, so a list walk is cheap.
 *
 * memcpy, memmove, memset, memcmp and strlen are not defined here: they
 * are warp.library imports and run natively on the host.
 *
 * Modelled on WARP's examples/mpegv/mpegv_rt.c (amigazen project).
 *
 * SPDX-License-Identifier: BSD-2-Clause
 * SPDX-FileCopyrightText: Copyright 2026 amigazen project
 */

#include "warpkernel.h"
#include "ffw_rt.h"

#define HEAP_ALIGN      16
#define HEAP_HDR        16
#define HEAP_MINSPLIT   64
#define PAGE_BYTES      65536UL
#define GROW_MIN_PAGES  16UL

struct Blk
{
    unsigned long b_Size;   /* bytes, header included; a multiple of HEAP_ALIGN */
    unsigned long b_Prev;   /* the block before's size; 0 for the first */
    unsigned long b_Used;
    unsigned long b_Pad;
};

extern unsigned char __heap_base;

static unsigned long HeapStart;
static unsigned long HeapTop;       /* end of the last block */
static unsigned long HeapLimit;     /* end of linear memory */
static unsigned long LastBlk;       /* the last block's address; 0 none */
static unsigned long HeapUsed;      /* bytes in used blocks, headers included */
static unsigned long HeapPeak;

int FfwHeapFailed;

static struct Blk *At(unsigned long a)
{
    return (struct Blk *)a;
}

static void HeapInit(void)
{
    if (HeapStart)
        return;
    HeapStart = ((unsigned long)&__heap_base + HEAP_ALIGN - 1) &
        ~(unsigned long)(HEAP_ALIGN - 1);
    HeapTop = HeapStart;
    HeapLimit = (unsigned long)__builtin_wasm_memory_size(0) * PAGE_BYTES;
    LastBlk = 0;
}

/* Makes linear memory reach at least end */
static int HeapReach(unsigned long end)
{
    unsigned long have;
    unsigned long want;
    unsigned long grow;

    if (end <= HeapLimit)
        return 1;
    have = HeapLimit / PAGE_BYTES;
    want = (end - HeapLimit + PAGE_BYTES - 1) / PAGE_BYTES;
    grow = want;
    if (grow < have / 2)
        grow = have / 2;
    if (grow < GROW_MIN_PAGES)
        grow = GROW_MIN_PAGES;
    if (__builtin_wasm_memory_grow(0, grow) == (unsigned long)-1)
    {
        /* the cap is near: try the bare need */
        if (grow == want || __builtin_wasm_memory_grow(0, want) == (unsigned long)-1)
            return 0;
        grow = want;
    }
    HeapLimit += grow * PAGE_BYTES;
    return 1;
}

static void SetPrevOfNext(unsigned long a)
{
    unsigned long n;

    n = a + At(a)->b_Size;
    if (n < HeapTop)
        At(n)->b_Prev = At(a)->b_Size;
}

static void *Used(unsigned long a)
{
    At(a)->b_Used = 1;
    HeapUsed += At(a)->b_Size;
    if (HeapUsed > HeapPeak)
        HeapPeak = HeapUsed;
    return (void *)(a + HEAP_HDR);
}

void *malloc(unsigned long n)
{
    unsigned long need;
    unsigned long a;
    unsigned long rest;
    struct Blk *b;

    HeapInit();
    if (n > 0x7FFF0000UL)
    {
        FfwHeapFailed = 1;
        return 0;
    }
    need = (n + HEAP_HDR + HEAP_ALIGN - 1) & ~(unsigned long)(HEAP_ALIGN - 1);

    for (a = HeapStart; a < HeapTop; a += At(a)->b_Size)
    {
        b = At(a);
        if (b->b_Used || b->b_Size < need)
            continue;
        rest = b->b_Size - need;
        if (rest >= HEAP_MINSPLIT)
        {
            b->b_Size = need;
            At(a + need)->b_Size = rest;
            At(a + need)->b_Prev = need;
            At(a + need)->b_Used = 0;
            SetPrevOfNext(a + need);
            if (LastBlk == a)
                LastBlk = a + need;
        }
        return Used(a);
    }

    /* Nothing free fits: extend a free last block, or add one at the top */
    if (LastBlk && !At(LastBlk)->b_Used)
    {
        a = LastBlk;
        if (!HeapReach(a + need))
        {
            FfwHeapFailed = 1;
            return 0;
        }
        At(a)->b_Size = need;
        HeapTop = a + need;
        return Used(a);
    }
    a = HeapTop;
    if (!HeapReach(a + need))
    {
        FfwHeapFailed = 1;
        return 0;
    }
    b = At(a);
    b->b_Size = need;
    b->b_Prev = LastBlk ? At(LastBlk)->b_Size : 0;
    HeapTop = a + need;
    LastBlk = a;
    return Used(a);
}

void free(void *p)
{
    unsigned long a;
    unsigned long n;
    unsigned long prev;

    if (!p)
        return;
    a = (unsigned long)p - HEAP_HDR;
    if (!At(a)->b_Used)
        return;                 /* double free: ignore */
    At(a)->b_Used = 0;
    HeapUsed -= At(a)->b_Size;

    /* merge with the next block */
    n = a + At(a)->b_Size;
    if (n < HeapTop && !At(n)->b_Used)
    {
        if (LastBlk == n)
            LastBlk = a;
        At(a)->b_Size += At(n)->b_Size;
        SetPrevOfNext(a);
    }
    /* merge with the block before */
    if (At(a)->b_Prev)
    {
        prev = a - At(a)->b_Prev;
        if (!At(prev)->b_Used)
        {
            if (LastBlk == a)
                LastBlk = prev;
            At(prev)->b_Size += At(a)->b_Size;
            SetPrevOfNext(prev);
        }
    }
}

void *calloc(unsigned long n, unsigned long size)
{
    void *p;

    if (size && n > 0x7FFF0000UL / size)
    {
        FfwHeapFailed = 1;
        return 0;
    }
    p = malloc(n * size);
    if (p)
        memset(p, 0, n * size);
    return p;
}

void *realloc(void *p, unsigned long n)
{
    unsigned long have;
    void *q;

    if (!p)
        return malloc(n);
    if (n == 0)
    {
        free(p);
        return 0;
    }
    have = At((unsigned long)p - HEAP_HDR)->b_Size - HEAP_HDR;
    if (n <= have)
        return p;
    q = malloc(n);
    if (!q)
        return 0;
    memcpy(q, p, have);
    free(p);
    return q;
}

unsigned long FfwHeapPeak(void)
{
    return HeapPeak;
}

unsigned long FfwHeapInUse(void)
{
    return HeapUsed;
}

char *strcpy(char *dst, const char *src)
{
    char *d = dst;

    while ((*d++ = *src++) != 0)
        ;
    return dst;
}

char *strncpy(char *dst, const char *src, unsigned long n)
{
    unsigned long i;

    for (i = 0; i < n && src[i]; i++)
        dst[i] = src[i];
    for (; i < n; i++)
        dst[i] = 0;
    return dst;
}

void abort(void)
{
    warp_abort(-1);
}
