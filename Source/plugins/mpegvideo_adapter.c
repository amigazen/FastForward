/*
 * SPDX-License-Identifier: BSD-2-Clause
 * SPDX-FileCopyrightText: Copyright 2026 amigazen project
 *
 * mpegvideo_adapter.c - memory-buffer glue for MSSG mpeg2dec core
 *
 * Adapts the MSSG reference decoder (plugins/mpegdec/) for FastForward
 * packet I/O. MSSG files retain their original copyright; this adapter
 * is BSD-2.
 */

#include <stdio.h>
#include <stdlib.h>

#include <exec/memory.h>
#include <proto/exec.h>

#define MPV_GLOBALS
/* Bare includes; smakefile adds INCLUDEDIR=mpegdec for this
 * object so '..' is never written here (SAS/C rejects '..' in
 * #include). */
#include "config.h"
#include "global.h"

#include "mpegvideo_dec.h"

UBYTE MpvCaptureEnabled = 0;
static UBYTE MpvCapturePending = 0;
/*
 * The captured frame is the decoder's own picture buffer, not a copy:
 * the codec copies it out right after the MpvDecoderDecode() or
 * MpvDecoderFlush() that produced it, before the next picture can
 * overwrite it.
 */
static UBYTE *MpvOutY = NULL;
static UBYTE *MpvOutU = NULL;
static UBYTE *MpvOutV = NULL;
static int MpvInited = 0;
/* Skip B-pictures while the player is behind (MpvDecoderSetHurry). */
static int MpvHurry = 0;
/* Whether the first field of the current field pair was skipped. */
static int MpvSkipField = 0;
static int MpvSeqReady = 0;
static int MpvHadPicture = 0;
static int MpvPicCount = 0;

extern UBYTE MpvMemBufEnabled;
extern UBYTE *MpvMemBuf;
extern ULONG MpvMemBufSize;
extern ULONG MpvMemBufPos;

static void MpvClearOptions(void);
static void MpvInitializeDecoder(void);
static void MpvInitializeSequence(void);
static void MpvDeinitializeSequence(void);
static void *MpvAlloc(ULONG size);
static void MpvFree(void *ptr);

static void *
MpvAlloc(ULONG size)
{
    ULONG total;
    ULONG *mem;

    if (size == 0) {
        return NULL;
    }
    total = size + sizeof(ULONG);
    mem = (ULONG *)AllocMem(total, MEMF_CLEAR | MEMF_ANY);
    if (mem == NULL) {
        return NULL;
    }
    mem[0] = total;
    return (void *)(mem + 1);
}

static void
MpvFree(void *ptr)
{
    ULONG *mem;

    if (ptr == NULL) {
        return;
    }
    mem = ((ULONG *)ptr) - 1;
    FreeMem((APTR)mem, mem[0]);
}

void
Error(char *text)
{
    (void)text;
}

/* The MSSG bitstream tracer Print_Bits() lives in the unlinked
 * mpeg2dec.c. Several linked decoder sources reference it from their
 * trace paths (gated by Trace_Flag, which is forced off here), so a
 * no-op definition satisfies the linker without pulling in stdio. */
void
Print_Bits(int code, int bits, int len)
{
    (void)code;
    (void)bits;
    (void)len;
}

void
MpvCaptureFrame(unsigned char *src[], int frame)
{
    (void)frame;
    if (src == NULL) {
        return;
    }
    MpvOutY = (UBYTE *)src[0];
    MpvOutU = (UBYTE *)src[1];
    MpvOutV = (UBYTE *)src[2];
    MpvCapturePending = 1;
}

static void
MpvClearOptions(void)
{
    Verbose_Flag = 0;
    Output_Type = 0;
    Output_Picture_Filename = " ";
    hiQdither = 0;
    Frame_Store_Flag = 1;
    Spatial_Flag = 0;
    Lower_Layer_Picture_Filename = " ";
    Reference_IDCT_Flag = 0;
    Trace_Flag = 0;
    Quiet_Flag = 1;
    Ersatz_Flag = 0;
    Substitute_Picture_Filename = " ";
    Two_Streams = 0;
    Enhancement_Layer_Bitstream_Filename = " ";
    Big_Picture_Flag = 0;
    Main_Bitstream_Flag = 0;
    Main_Bitstream_Filename = " ";
    Verify_Flag = 0;
    Stats_Flag = 0;
    User_Data_Flag = 0;
    System_Stream_Flag = 0;
}

static void
MpvInitializeDecoder(void)
{
    int i;

    if (!(Clip = (unsigned char *)MpvAlloc(1024))) {
        Error("Clip[] malloc failed\n");
        return;
    }

    Clip += 384;

    for (i = -384; i < 640; i++) {
        Clip[i] = (i < 0) ? 0 : ((i > 255) ? 255 : i);
    }

    if (Reference_IDCT_Flag) {
        Initialize_Reference_IDCT();
    } else {
        Initialize_Fast_IDCT();
    }
}

static void
MpvInitializeSequence(void)
{
    int cc;
    int size;
    static int Table_6_20[3] = { 6, 8, 12 };

    if (!base.MPEG2_Flag) {
        progressive_sequence = 1;
        progressive_frame = 1;
        picture_structure = FRAME_PICTURE;
        frame_pred_frame_dct = 1;
        chroma_format = CHROMA420;
        matrix_coefficients = 5;
    }

    mb_width = (horizontal_size + 15) / 16;
    mb_height = (base.MPEG2_Flag && !progressive_sequence) ?
        2 * ((vertical_size + 31) / 32) : (vertical_size + 15) / 16;

    Coded_Picture_Width = 16 * mb_width;
    Coded_Picture_Height = 16 * mb_height;

    Chroma_Width = (chroma_format == CHROMA444) ? Coded_Picture_Width
        : Coded_Picture_Width >> 1;
    Chroma_Height = (chroma_format != CHROMA420) ? Coded_Picture_Height
        : Coded_Picture_Height >> 1;

    block_count = Table_6_20[chroma_format - 1];

    for (cc = 0; cc < 3; cc++) {
        if (cc == 0) {
            size = Coded_Picture_Width * Coded_Picture_Height;
        } else {
            size = Chroma_Width * Chroma_Height;
        }

        if (!(backward_reference_frame[cc] =
                (unsigned char *)MpvAlloc(size))) {
            Error("backward_reference_frame[] malloc failed\n");
            return;
        }
        if (!(forward_reference_frame[cc] =
                (unsigned char *)MpvAlloc(size))) {
            Error("forward_reference_frame[] malloc failed\n");
            return;
        }
        if (!(auxframe[cc] = (unsigned char *)MpvAlloc(size))) {
            Error("auxframe[] malloc failed\n");
            return;
        }
    }
    MpvSeqReady = 1;
}

static void
MpvDeinitializeSequence(void)
{
    int i;

    base.MPEG2_Flag = 0;

    for (i = 0; i < 3; i++) {
        if (backward_reference_frame[i] != NULL) {
            MpvFree(backward_reference_frame[i]);
            backward_reference_frame[i] = NULL;
        }
        if (forward_reference_frame[i] != NULL) {
            MpvFree(forward_reference_frame[i]);
            forward_reference_frame[i] = NULL;
        }
        if (auxframe[i] != NULL) {
            MpvFree(auxframe[i]);
            auxframe[i] = NULL;
        }
    }
    MpvSeqReady = 0;
}

int
MpvDecoderInit(struct FFHost *host)
{
    (void)host;
    if (MpvInited != 0) {
        return 0;
    }
    MpvClearOptions();
    ld = &base;
    base.Infile = -1;
    MpvInitializeDecoder();
    MpvCaptureEnabled = 1;
    MpvInited = 1;
    return 0;
}

void
MpvDecoderExit(void)
{
    MpvDeinitializeSequence();
    MpvOutY = NULL;
    MpvOutU = NULL;
    MpvOutV = NULL;
    /* Clip points 384 bytes into its allocation (see MpvInitializeDecoder). */
    if (Clip != NULL) {
        MpvFree(Clip - 384);
        Clip = NULL;
    }
    MpvCaptureEnabled = 0;
    MpvInited = 0;
}

int
MpvDecoderReset(void)
{
    MpvDeinitializeSequence();
    MpvCapturePending = 0;
    MpvOutY = NULL;
    MpvOutU = NULL;
    MpvOutV = NULL;
    MpvHadPicture = 0;
    MpvPicCount = 0;
    MpvSkipField = 0;
    return 0;
}

void
MpvDecoderSetHurry(int hurry)
{
    MpvHurry = hurry;
}

int
MpvDecoderDecode(const UBYTE *data, ULONG len)
{
    int ret;
    int bfn;
    int skip;

    if (MpvInited == 0 || data == NULL || len == 0) {
        return -1;
    }

    MpvMemBuf = (UBYTE *)data;
    MpvMemBufSize = len;
    MpvMemBufPos = 0;
    MpvMemBufEnabled = 1;
    MpvCapturePending = 0;

    ld = &base;
    base.Infile = -1;
    Initialize_Buffer();

    ret = Get_Hdr();
    if (ret == 0) {
        MpvMemBufEnabled = 0;
        return -1;
    }

    if (MpvSeqReady == 0) {
        MpvInitializeSequence();
    }

    /*
     * Behind the clock: skip a B-picture without decoding it. Nothing
     * predicts from a B-picture, so the references stay intact and the
     * stream carries on at the next picture. Both fields of a field
     * pair get the same decision; Second_Field toggles as it would in
     * Decode_Picture() so the pairing stays in step.
     */
    if (picture_structure != FRAME_PICTURE && Second_Field) {
        skip = MpvSkipField;
    } else {
        skip = (MpvHurry != 0 && picture_coding_type == B_TYPE);
        MpvSkipField = skip;
    }
    if (skip) {
        ret = 1;
        if (picture_structure != FRAME_PICTURE) {
            /* Only the second field completes a skipped frame. */
            ret = Second_Field ? 1 : 2;
            Second_Field = !Second_Field;
        }
        MpvPicCount++;
        MpvMemBufEnabled = 0;
        return ret;
    }

    /*
     * frame_reorder() only emits output when the sequence frame number
     * is non-zero: picture N outputs the previous reference (or the B
     * picture itself), so the counter must advance per picture.
     */
    bfn = MpvPicCount;
    Decode_Picture(bfn, MpvPicCount);
    MpvPicCount++;
    MpvHadPicture = 1;
    MpvMemBufEnabled = 0;

    if (MpvCapturePending == 0) {
        return -1;
    }
    return 0;
}

int
MpvDecoderWidth(void)
{
    return Coded_Picture_Width;
}

int
MpvDecoderHeight(void)
{
    return vertical_size;
}

const UBYTE *
MpvDecoderPlaneY(void)
{
    return MpvOutY;
}

const UBYTE *
MpvDecoderPlaneU(void)
{
    return MpvOutU;
}

const UBYTE *
MpvDecoderPlaneV(void)
{
    return MpvOutV;
}

int
MpvDecoderFrameReady(void)
{
    return (int)MpvCapturePending;
}

void
MpvDecoderClearFrameReady(void)
{
    MpvCapturePending = 0;
}

void
MpvDecoderSetOutput(UBYTE *dst, ULONG cap)
{
    /* Native: the frame is copied by MpvDecoderCopyFrame() alone. */
    (void)dst;
    (void)cap;
}

int
MpvDecoderCopyFrame(UBYTE *dst, ULONG cap)
{
    ULONG w;
    ULONG h;
    ULONG cw;
    ULONG ysize;
    ULONG uvsize;
    ULONG row;

    w = (ULONG)Coded_Picture_Width;
    h = (ULONG)vertical_size;
    if (MpvOutY == NULL || MpvOutU == NULL || MpvOutV == NULL ||
        w == 0 || h == 0 || dst == NULL) {
        return -1;
    }
    cw = w >> 1;
    ysize = w * h;
    uvsize = cw * (h >> 1);
    if (cap < ysize + uvsize + uvsize) {
        return -1;
    }
    /* Planes use the coded width as stride; output is packed. */
    CopyMem((APTR)MpvOutY, (APTR)dst, ysize);
    for (row = 0; row < (h >> 1); row++) {
        CopyMem((APTR)(MpvOutU + row * cw), (APTR)(dst + ysize + row * cw),
            cw);
        CopyMem((APTR)(MpvOutV + row * cw),
            (APTR)(dst + ysize + uvsize + row * cw), cw);
    }
    return 0;
}

/*
 * End of stream: output the reference picture the reorder logic is
 * still holding back. Returns 0 when a frame was captured.
 */
int
MpvDecoderFlush(void)
{
    if (MpvInited == 0 || MpvSeqReady == 0 || MpvPicCount == 0) {
        return -1;
    }
    MpvCapturePending = 0;
    Output_Last_Frame_of_Sequence(MpvPicCount);
    MpvPicCount = 0;
    return (MpvCapturePending != 0) ? 0 : -1;
}

int
MpvDecoderFrameRateCode(void)
{
    return frame_rate_code;
}
