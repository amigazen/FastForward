/*
 * cvid_dec.c - Cinepak decoder core (ported from AMP cvid plugin).
 */

#include <exec/types.h>
#include <exec/memory.h>
#include <proto/exec.h>

#define uchar UBYTE
#define ushort UWORD
#define ulong ULONG

/* FIXME: Optimize */
#define get16(dptr) ((dptr[0] << 8) | dptr[1]); dptr+=2
#define get24(dptr) ((dptr[0] << 16) | (dptr[1] << 8) | dptr[2]); dptr+=3
#define get32(dptr) (((ulong)dptr[0] << 24) | ((ulong)dptr[1] << 16) | ((ulong)dptr[2] << 8) | (ulong)dptr[3]); dptr+=4

#define cvidMaxStrips 16

struct Color2x2 {
  uchar y0, y1, y2, y3;
  uchar u, v;
};

struct CVIDData {
  struct Color2x2 *cvidMaps0[cvidMaxStrips];
  struct Color2x2 *cvidMaps1[cvidMaxStrips];
  long cvidVMap0[cvidMaxStrips];
  long cvidVMap1[cvidMaxStrips]; };

#define blockInc(x,y,xmax) {  \
  x+=4;                       \
  if (x>=xmax) { x=0; y+=4; } \
}

struct CVIDData *cvidData = NULL;
static int video_w = 0;
static int video_h = 0;
static int cvid_error = 0;

/*
 * Per exec.doc/AllocMem: NULL is returned on failure. Without checks
 * the loop below would write through a NULL pointer and crash inside
 * Cinepak's first frame. We also ask for MEMF_CLEAR on the outer
 * allocation, so any later code that reads cvidMaps0/1 / cvidVMap0/1
 * pointers before they are populated sees zeroes (the strip wrap-
 * around path in DecodeCVID does exactly this on the very first
 * frame).
 */
int SelectCVIDFuncs(void)
{
  int i;

  if (cvidData == NULL)
  {
    cvidData = (struct CVIDData *)AllocMem(sizeof(struct CVIDData),
        MEMF_CLEAR | MEMF_ANY);
    if (cvidData == NULL)
    {
      return -1;
    }
    for (i=0; i<cvidMaxStrips; i++)
    {
      cvidData->cvidMaps0[i] = (struct Color2x2 *)AllocMem(
          256 * sizeof(struct Color2x2), MEMF_CLEAR | MEMF_ANY);
      cvidData->cvidMaps1[i] = (struct Color2x2 *)AllocMem(
          256 * sizeof(struct Color2x2), MEMF_CLEAR | MEMF_ANY);
      if (cvidData->cvidMaps0[i] == NULL ||
          cvidData->cvidMaps1[i] == NULL)
      {
        return -1;
      }
      cvidData->cvidVMap0[i] = 0;
      cvidData->cvidVMap1[i] = 0;
    }
  }
  return 0;
}

static unsigned char *yuv[3];

#define yuv2x2(Y0, Y1, Y2, Y3, U, V, cmap2x2) \
  cmap2x2->y0=Y0; \
  cmap2x2->y1=Y1; \
  cmap2x2->y2=Y2; \
  cmap2x2->y3=Y3; \
  cmap2x2->u=U; \
  cmap2x2->v=V; \

void color2x2blk1(ulong xpos, ulong ypos, ulong width, struct Color2x2 *cm)
{
  uchar *y, *u, *v; 
  /*
   * SAS/C uses a 16-bit int in this target configuration. A 320x240
   * Y plane crosses 32767 bytes before the first strip is finished,
   * so a signed int offset wraps negative and points the decoder
   * outside its frame buffers. Keep all pixel-plane offsets in the
   * same 32-bit type as the coordinates.
   */
  ulong off;
  ulong ySize;
  ulong uvSize;
  ulong uvWidth;
  ulong lastY;
  ulong lastUV;

  if (cm == NULL || yuv[0] == NULL || yuv[1] == NULL ||
      yuv[2] == NULL || width == 0 || video_h <= 0 ||
      width < 4 || video_h < 4 ||
      xpos > width - 4 || ypos > (ulong)video_h - 4) {
    return;
  }
  ySize = width * (ulong)video_h;
  uvWidth = width / 2;
  uvSize = ySize / 4;
  off = ypos * width + xpos;
  lastY = off + 3UL + (3UL * width);
  if (lastY >= ySize) {
    return;
  }
  y=yuv[0]+off;

  off = (ypos / 2) * (width / 2) + (xpos / 2);
  lastUV = off + 1UL + uvWidth;
  if (lastUV >= uvSize) {
    return;
  }
  u=yuv[1] + off;
  v=yuv[2] + off;

/* y0y0y1y1
 * y0y0y1y1
 * y2y2y3y3
 * y2y2y3y3
 */

  y[0]=cm->y0;
  y[1]=cm->y0;
  y[2]=cm->y1;
  y[3]=cm->y1;
  y+=width;
  y[0]=cm->y0;
  y[1]=cm->y0;
  y[2]=cm->y1;
  y[3]=cm->y1;
  y+=width;
  y[0]=cm->y2;
  y[1]=cm->y2;
  y[2]=cm->y3;
  y[3]=cm->y3;
  y+=width;
  y[0]=cm->y2;
  y[1]=cm->y2;
  y[2]=cm->y3;
  y[3]=cm->y3;

  width /= 2;

/* u-u-
 * ---- => uu
 * u-u-    uu
 * ----
 *
 * v-v-
 * ---- => vv
 * v-v-    vv
 * ----
 */

  u[0]=cm->u;
  u[1]=cm->u;
  u+=width;
  u[0]=cm->u;
  u[1]=cm->u;

  v[0]=cm->v;
  v[1]=cm->v;
  v+=width;
  v[0]=cm->v;
  v[1]=cm->v;
}

void color2x2blk4(ulong xpos, ulong ypos, ulong width, struct Color2x2 *cm0, struct Color2x2 *cm1, struct Color2x2 *cm2, struct Color2x2 *cm3)
{
  uchar *y, *u, *v; 
  /*
   * Must stay 32-bit for the same reason as color2x2blk1(): even
   * modest MOV frames overflow a 16-bit int scanline offset.
   */
  ulong off;
  ulong ySize;
  ulong uvSize;
  ulong uvWidth;
  ulong lastY;
  ulong lastUV;

  if (cm0 == NULL || cm1 == NULL || cm2 == NULL || cm3 == NULL ||
      yuv[0] == NULL || yuv[1] == NULL || yuv[2] == NULL ||
      width == 0 || video_h <= 0 || width < 4 || video_h < 4 ||
      xpos > width - 4 ||
      ypos > (ulong)video_h - 4) {
    return;
  }
  ySize = width * (ulong)video_h;
  uvWidth = width / 2;
  uvSize = ySize / 4;
  off = ypos * width + xpos;
  lastY = off + 3UL + (3UL * width);
  if (lastY >= ySize) {
    return;
  }
  y=yuv[0]+off;

  off = (ypos / 2) * (width / 2) + (xpos / 2);
  lastUV = off + 1UL + uvWidth;
  if (lastUV >= uvSize) {
    return;
  }
  u=yuv[1] + off;
  v=yuv[2] + off;

/* y0y1 | y0y1
 * y2y3 | y2y3    0 | 1
 * ----------- => ----- 
 * y0y1 | y0y1    2 | 3
 * y2y3 | y2y3
 */

  y[0]=cm0->y0;
  y[1]=cm0->y1;
  y[2]=cm1->y0;
  y[3]=cm1->y1;
  y+=width;
  y[0]=cm0->y2;
  y[1]=cm0->y3;
  y[2]=cm1->y2;
  y[3]=cm1->y3;
  y+=width;
  y[0]=cm2->y0;
  y[1]=cm2->y1;
  y[2]=cm3->y0;
  y[3]=cm3->y1;
  y+=width;
  y[0]=cm2->y2;
  y[1]=cm2->y3;
  y[2]=cm3->y2;
  y[3]=cm3->y3;

  width /= 2;

/* u- | u-
 * -- | --    u0 | u1
 * ------- => -------
 * u- | u-    u2 | u3
 * -- | --
 *
 * v- | v-
 * -- | --    v0 | v1
 * ------- => -------
 * v- | v-    v2 | v3
 * -- | --
 */

  u[0]=cm0->u;
  u[1]=cm1->u;
  u+=width;
  u[0]=cm2->u;
  u[1]=cm3->u;

  v[0]=cm0->v;
  v[1]=cm1->v;
  v+=width;
  v[0]=cm2->v;
  v[1]=cm3->v;
}

/*
 * One inter-frame V4 block: four codebook-0 indices at p[0..3]. Kept
 * out of DecodeCVID's 0x3100 loop to dodge a SAS/C 6.58 code
 * generation bug (see the call site).
 */
static void cvidInterV4(ulong x, ulong y, ulong width,
    struct Color2x2 *cmap, const uchar *p)
{
  color2x2blk4(x, y, width, &cmap[p[0]], &cmap[p[1]], &cmap[p[2]],
      &cmap[p[3]]);
}

/*
 * Phase markers + optional log hook so cvid_codec.c (which has the
 * host vtable and can FPrintf) can see exactly how far DecodeCVID
 * got before a guru. Crashes inside this function used to look like
 * "video task died, no further log output"; setting these volatile
 * globals at every observable transition means the post-mortem log
 * can pin the failure to a specific strip / chunk-id / coordinate.
 *
 * The hook variant is a live trace path: when DecodeCVIDLogHook
 * is non-NULL, DecodeCVID emits a one-line breadcrumb at each major
 * step. cvid_codec.c no longer installs it (a decoder-global hook has
 * no host to log through without caching one in a static), so it
 * stays NULL and costs one test per breadcrumb.
 */
volatile ULONG DecodeCVIDPhase   = 0;
volatile ULONG DecodeCVIDStrip   = 0;
volatile ULONG DecodeCVIDChunkId = 0;
volatile ULONG DecodeCVIDX       = 0;
volatile ULONG DecodeCVIDY       = 0;

void (*DecodeCVIDLogHook)(ULONG phase, ULONG a, ULONG b, ULONG c) = 0;

#define DCV_HOOK(phase, a, b, c) \
    do { \
        DecodeCVIDPhase = (phase); \
        if (DecodeCVIDLogHook != 0) { \
            DecodeCVIDLogHook((phase), (ULONG)(a), (ULONG)(b), \
                (ULONG)(c)); \
        } \
    } while (0)

void DecodeCVID(uchar *from, ulong width, ulong height, ulong encSize)
{
  long x, y, cvidMapNum;
  ulong len;
  ulong kk, strips, cNum, yTop;

  DCV_HOOK(1, (ULONG)from, encSize, 0);
  x=0;
  y=0;
  yTop=0;
  from++;
  len=get24(from);
  DCV_HOOK(2, len, encSize, 0);
  if (len!=encSize) {
    if (len & 0x01) len++;
    if (len!=encSize) {
      DCV_HOOK(3, len, encSize, 0);
      return;
    }
  }
  from+=4;
  strips=get16(from);
  DCV_HOOK(4, strips, 0, 0);
  if (strips == 0 || strips > cvidMaxStrips) {
    DCV_HOOK(5, strips, 0, 0);
    return;
  }
  cvidMapNum=strips;

  for (kk=0; kk<strips; kk++) {
    ulong cid, y1;
    long topSize, cSize;
    struct Color2x2 *cvidCMap0;
    struct Color2x2 *cvidCMap1;
    DecodeCVIDStrip = kk;
    DCV_HOOK(10, kk, (ULONG)from, 0);
    cvidCMap0=cvidData->cvidMaps0[kk];
    cvidCMap1=cvidData->cvidMaps1[kk];
    if (cvidData->cvidVMap0[kk]==0) {
      ulong idx;
      struct Color2x2 *src, *dst;
      idx=(kk==0)?(strips-1):(kk-1);
      src=cvidData->cvidMaps0[idx];
      dst=cvidData->cvidMaps0[kk];
      cvidData->cvidVMap0[kk]=1;
      CopyMem((APTR)src, (APTR)dst, sizeof(struct Color2x2)*256);
    }
    if (cvidData->cvidVMap1[kk]==0) {
      ulong idx;
      struct Color2x2 *src, *dst;
      idx=(kk==0)?(strips-1):(kk-1);
      src=cvidData->cvidMaps1[idx];
      dst=cvidData->cvidMaps1[kk];
      cvidData->cvidVMap1[kk]=1;
      CopyMem((APTR)src, (APTR)dst, sizeof(struct Color2x2)*256);
    }
    from+=2;
    topSize=get16(from);
    from+=4;
    y1=get16(from);
    from+=2;

    yTop+=y1;
    if (yTop > height) {
      yTop = height;
    }
    topSize-=12;
    x=0;
    DCV_HOOK(11, kk, topSize, yTop);
    while (topSize>0) {
      cid=get16(from);
      cSize=get16(from);
      DecodeCVIDChunkId = cid;
      DCV_HOOK(12, cid, cSize, topSize);
      if (cSize < 4 || cSize > topSize) {
        DCV_HOOK(98, cid, cSize, topSize);
        return;
      }
      topSize-=cSize;
      cSize-=4;
      switch (cid) {
        case 0x2000:
        case 0x2200:
          { ulong i;
            struct Color2x2 *cvidMap;
            DCV_HOOK(20, cid, cSize, kk);
            //void (*yuv2x2) (ulong y0, ulong y1, ulong y2, ulong y3, ulong u, ulong v, struct Color2x2 *cmap2x2);
            if (cid==0x2200) {
              cvidMap=cvidCMap1;
              for (i=0; i<cvidMapNum; i++) cvidData->cvidVMap1[i]=0;
              cvidData->cvidVMap1[kk]=1;
              //yuv2x2=yuv2x2_14;
            } else {
              cvidMap=cvidCMap0;
              for (i=0; i<cvidMapNum; i++) cvidData->cvidVMap0[i]=0;
              cvidData->cvidVMap0[kk]=1;
              //yuv2x2=yuv2x2_42;
            }
            cNum=cSize/6;
            /* The codebook holds 256 slots; never write past it. */
            if (cNum > 256) {
              cNum = 256;
            }
            DCV_HOOK(21, cNum, (ULONG)cvidMap, 0);
            for (i=0; i<cNum; i++) {
              ulong Y0, Y1, Y2, Y3, U, V;
              Y0=from[0];
              Y1=from[1];
              Y2=from[2];
              Y3=from[3];
              /*
               * Cinepak stores the codebook U/V as SIGNED bytes
               * (two's complement, -128..127, centred on 0). The
               * downstream YUV->RGB pass subtracts 128 expecting an
               * unsigned-biased 0..255 chroma, so we sign-extend here
               * and re-add the 128 bias. Reading the raw byte without
               * this left neutral chroma (0) decoding as -128, which
               * drove the red term (R = Y + 1.575*V) hard negative and
               * clamped red to zero - the "blue/green, no red" frames.
               */
              U=(ulong)((signed char)from[4] + 128);
              V=(ulong)((signed char)from[5] + 128);
              yuv2x2(Y0,Y1,Y2,Y3,U,V,cvidMap);
              cvidMap++;
              from+=6;
            }
            DCV_HOOK(22, cid, cNum, 0);
          }
          break;

        case 0x2100:
        case 0x2300:
          { ulong flag, mask, ci;
            struct Color2x2 *cvidBase;
            if (cid==0x2300) {
              cvidBase=cvidCMap1;
            } else {
              cvidBase=cvidCMap0;
            }
            /*
             * Each flag word positionally maps its 32 mask bits onto
             * 32 codebook slots, so a complete update is 8 words
             * covering indices 0..255. A malformed or mis-sized chunk
             * must never walk past the 256-entry codebook: doing so
             * wrote through cvidMap beyond the AllocMem block and
             * corrupted the heap, which is what crashed B5_battle2.mov
             * a moment later inside the 0x3100 inter-frame decode (its
             * 0x2100 chunk size was not a clean 32-flag + 6-byte
             * multiple). Track the slot index explicitly and clamp it
             * so the dereference below is always in range; the cSize<6
             * guard likewise stops a short tail from underflowing the
             * byte counter and over-reading the packet.
             */
            ci=0;
            while (cSize>=4 && ci<256) {
              /*
               * Cinepak chunks are byte-packed. Do not cast `from`
               * to ULONG*: on 68k many chunk positions are not
               * long-aligned and an unaligned 32-bit load raises an
               * address error. Read the big-endian flag bytewise.
               */
              flag=get32(from);
              cSize-=4;
              mask=0x80000000;
              while (mask && ci<256) {
                if (mask & flag) {
                  ulong Y0, Y1, Y2, Y3, U, V;
                  if (cSize < 6) {
                    cSize=0;
                    break;
                  }
                  Y0=from[0];
                  Y1=from[1];
                  Y2=from[2];
                  Y3=from[3];
                  /* Signed Cinepak chroma; see the 0x2000/0x2200
                   * codebook case above for why we re-bias by 128. */
                  U=(ulong)((signed char)from[4] + 128);
                  V=(ulong)((signed char)from[5] + 128);
                  cSize-=6;
                  from+=6;
                  yuv2x2(Y0,Y1,Y2,Y3,U,V,(cvidBase+ci));
                }
                ci++;
                mask>>=1;
              }
            }
          }
          break;

        case 0x3000:
          { ulong flag;
            DCV_HOOK(30, cSize, x, y);
            while ((cSize>0) && (y<yTop)) {
              ulong mask;
              /*
               * Bytewise read; see the 0x2100/0x2300 case above for
               * why pointer-casting packet data is unsafe on 68k.
               */
              if (cSize < 4) {
                break;
              }
              if (x == 0 && y == 0) {
                DCV_HOOK(32, (ULONG)from, cSize, 0);
              }
              flag=get32(from);
              if (x == 0 && y == 0) {
                DCV_HOOK(33, flag, cSize, 0);
              }
              cSize-=4;
              mask=0x80000000;
              while (mask) {
                if (y>=yTop) break;
                DecodeCVIDX = (ULONG)x;
                DecodeCVIDY = (ULONG)y;
                if (mask & flag) {
                  ulong d0, d1, d2, d3;
                  if (cSize < 4) {
                    cSize = 0;
                    break;
                  }
                  d0=from[0];
                  d1=from[1];
                  d2=from[2];
                  d3=from[3];
                  if (x == 0 && y == 0) {
                    DCV_HOOK(34, d0, d1, d2);
                  }
                  cSize-=4;
                  from+=4;
                  color2x2blk4(x,y,width,&cvidCMap0[d0],&cvidCMap0[d1],&cvidCMap0[d2],&cvidCMap0[d3]);
                  if (x == 0 && y == 0) {
                    DCV_HOOK(35, d3, cSize, (ULONG)from);
                  }
                } else {
                  ulong d;
                  if (cSize < 1) {
                    cSize = 0;
                    break;
                  }
                  d=*from++;
                  if (x == 0 && y == 0) {
                    DCV_HOOK(36, d, cSize, (ULONG)from);
                  }
                  cSize--;
                  color2x2blk1(x,y,width,&cvidCMap1[d]);
                  if (x == 0 && y == 0) {
                    DCV_HOOK(37, d, cSize, (ULONG)from);
                  }
                }
                blockInc(x,y,width);
                mask>>=1;
              }
              if (cSize>0 && cSize<4) {
                from+=cSize;
                cSize=0;
              }
            }
            if (cSize>0) from+=cSize;
            DCV_HOOK(31, x, y, yTop);
          }
          break;

        case 0x3200:
          { while ((cSize>0) && (y<yTop)) {
              ulong d;
              d=*from++;
              cSize--;
              color2x2blk1(x,y,width,&cvidCMap1[d]);
              blockInc(x,y,width);
            }
            if (cSize) from+=cSize;
          }
          break;

        case 0x3100:
          { ulong flag, mask;
            /*
             * Inter-coded strip (Cinepak spec, as in XAnim/ffmpeg):
             * one flag bit per 4x4 block; 0 = skip (keep previous
             * pixels). 1 = coded, then the NEXT flag bit picks V4
             * (four codebook-0 bytes) or V1 (one codebook-1 byte).
             * The flag word is refilled whenever all 32 bits are used,
             * including between the two bits of one block. The old
             * 2-bit opcode state machine here mis-parsed the stream
             * and could advance the block cursor twice per block.
             */
            DCV_HOOK(40, cSize, x, y);
            flag=0;
            mask=0;
            while (y<yTop) {
              DecodeCVIDX = (ULONG)x;
              DecodeCVIDY = (ULONG)y;
              if (mask==0) {
                if (cSize < 4) break;
                flag=get32(from);
                cSize-=4;
                mask=0x80000000;
              }
              if (flag & mask) {
                mask>>=1;
                if (mask==0) {
                  if (cSize < 4) break;
                  flag=get32(from);
                  cSize-=4;
                  mask=0x80000000;
                }
                if (flag & mask) {
                  if (cSize < 4) break;
                  /*
                   * Separate function on purpose: inlined here, SAS/C
                   * 6.58's optimiser copies `from` to a scratch
                   * register with LEA (A5)+,A2 ($45DD), which is not a
                   * legal 68k addressing mode, so the first V4 block
                   * of the first inter frame raised an illegal-
                   * instruction guru (test_cvid_pcm.mov, frame 2).
                   * Rewriting the reads inline did not avoid it.
                   */
                  cvidInterV4((ulong)x, (ulong)y, width, cvidCMap0, from);
                  from+=4;
                  cSize-=4;
                } else {
                  ulong d;
                  if (cSize < 1) break;
                  d=*from++;
                  cSize--;
                  color2x2blk1(x,y,width,&cvidCMap1[d]);
                }
              }
              mask>>=1;
              blockInc(x,y,width);
            }
            if (cSize>0) from+=cSize;
            DCV_HOOK(41, x, y, yTop);
          }
          break;

        case 0x2400:
        case 0x2600:
          { ulong i, cNum;
            struct Color2x2 *cvidMap;
            if (cid==0x2600) {
              cvidMap=cvidCMap1;
              for (i=0; i<cvidMapNum; i++) cvidData->cvidVMap1[i]=0;
              cvidData->cvidVMap1[kk]=1;
            } else {
              cvidMap=cvidCMap0;
              for (i=0; i<cvidMapNum; i++) cvidData->cvidVMap0[i]=0;
              cvidData->cvidVMap0[kk]=1;
            }
            cNum=cSize/4;
            for (i=0; i<cNum; i++) {
#if 0 // Some dither helper, I don't care...
              cvidMap[i].clr00=from[0];
              cvidMap[i].clr10=from[1];
              cvidMap[i].clr20=from[2];
              cvidMap[i].clr30=from[3];
#endif
              from+=4;
            }
          }
          break;

        case 0x2500:
        case 0x2700:
          { ulong flag, mask, ci;
            struct Color2x2 *cvidMap;
            if (cid==0x2700)
              cvidMap=cvidCMap1;
            else
              cvidMap=cvidCMap0;
            ci=0;
            while (cSize>=4 && ci<256) {
              /*
               * Bytewise read; the packet cursor is not guaranteed
               * to be long-aligned.
               */
              flag=get32(from);
              cSize-=4;
              mask=0x80000000;
              while (mask && ci<256) {
                if (mask & flag) {
                  if (cSize < 4) {
                    cSize=0;
                    break;
                  }
#if 0 // Some dither helper, I don't care...
                  cvidMap[ci].clr00=from[0];
                  cvidMap[ci].clr10=from[1];
                  cvidMap[ci].clr20=from[2];
                  cvidMap[ci].clr30=from[3];
#endif
                  from+=4;
                  cSize-=4;
                }
                ci++;
                mask>>=1;
              }
            }
          }
          break;

        default:
          DCV_HOOK(99, cid, cSize, kk);
          return;
          break;
      }
      DCV_HOOK(13, kk, topSize, (ULONG)from);
    }
    DCV_HOOK(14, kk, y, yTop);
  }
  DCV_HOOK(100, 0, 0, 0);
}

int
CvidDecoderInit(int width, int height)
{
    video_w = width;
    video_h = height;
    cvid_error = 0;
    /*
     * MEMF_CLEAR: Cinepak only writes the U/V planes at the strip
     * positions actually present in the bitstream. The first frame
     * of a movie is a full intra frame, but later inter frames may
     * leave U/V samples untouched at the bottom/right edges, and
     * any subsequent CvidYuv420ToRgb24 pass would then read random
     * AmigaOS chip RAM into the output (visible as colour confetti
     * or, when the unmapped byte fed the Y/U-V table, a hard crash
     * on systems with MMU enforcer protection).
     */
    yuv[0] = (uchar *)AllocMem((ULONG)width * (ULONG)height,
        MEMF_CLEAR | MEMF_ANY);
    yuv[1] = (uchar *)AllocMem((ULONG)width * (ULONG)height / 4UL,
        MEMF_CLEAR | MEMF_ANY);
    yuv[2] = (uchar *)AllocMem((ULONG)width * (ULONG)height / 4UL,
        MEMF_CLEAR | MEMF_ANY);
    if (yuv[0] == NULL || yuv[1] == NULL || yuv[2] == NULL) {
        cvid_error = 1;
        return -1;
    }
    if (SelectCVIDFuncs() < 0) {
        cvid_error = 1;
        return -1;
    }
    return 0;
}

void
CvidDecoderExit(void)
{
    int i;
    ULONG y_size;
    ULONG uv_size;

    y_size = (ULONG)video_w * (ULONG)video_h;
    uv_size = y_size / 4UL;
    for (i = 0; i < 3; i++) {
        if (yuv[i] != NULL) {
            if (i == 0) {
                FreeMem(yuv[i], y_size);
            } else {
                FreeMem(yuv[i], uv_size);
            }
            yuv[i] = NULL;
        }
    }
    video_w = 0;
    video_h = 0;
}

int
CvidDecoderFrame(uchar *buf, ulong length)
{
    if (cvid_error != 0 || length == 0) {
        return -1;
    }
    DecodeCVID(buf, (ulong)video_w, (ulong)video_h, length);
    return 0;
}

uchar **
CvidDecoderYuv(void)
{
    return yuv;
}

int
CvidDecoderWidth(void)
{
    return video_w;
}

int
CvidDecoderHeight(void)
{
    return video_h;
}

