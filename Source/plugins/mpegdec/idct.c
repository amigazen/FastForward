/* idct.c, inverse fast discrete cosine transform                           */

/* Copyright (C) 1996, MPEG Software Simulation Group. All Rights Reserved. */

/*
 * Disclaimer of Warranty
 *
 * These software programs are available to the user without any license fee or
 * royalty on an "as is" basis.  The MPEG Software Simulation Group disclaims
 * any and all warranties, whether express, implied, or statuary, including any
 * implied warranties or merchantability or of fitness for a particular
 * purpose.  In no event shall the copyright-holder be liable for any
 * incidental, punitive, or consequential damages of any kind whatsoever
 * arising from the use of these programs.
 *
 * This disclaimer of warranty extends to the user of these programs and user's
 * customers, employees, agents, transferees, successors, and assigns.
 *
 * The MPEG Software Simulation Group does not represent or warrant that the
 * programs furnished hereunder are free of infringement of any third-party
 * patents.
 *
 * Commercial implementations of MPEG-1 and MPEG-2 video, including shareware,
 * are subject to royalty fees to patent holders.  Many of these patents are
 * general enough such that they are unavoidable regardless of implementation
 * design.
 *
 */

/**********************************************************/
/* inverse two dimensional DCT, Chen-Wang algorithm       */
/* (cf. IEEE ASSP-32, pp. 803-816, Aug. 1984)             */
/* 32-bit integer arithmetic (8 bit coefficients)         */
/* 11 mults, 29 adds per DCT                              */
/*                                      sE, 18.8.91       */
/**********************************************************/
/* coefficients extended to 12 bit for IEEE1180-1990      */
/* compliance                           sE,  2.1.94       */
/**********************************************************/

/* this code assumes >> to be a two's-complement arithmetic */
/* right shift: (-2)>>1 == -1 , (-3)>>1 == -2               */

#include "config.h"

#define W1 2841 /* 2048*sqrt(2)*cos(1*pi/16) */
#define W2 2676 /* 2048*sqrt(2)*cos(2*pi/16) */
#define W3 2408 /* 2048*sqrt(2)*cos(3*pi/16) */
#define W5 1609 /* 2048*sqrt(2)*cos(5*pi/16) */
#define W6 1108 /* 2048*sqrt(2)*cos(6*pi/16) */
#define W7 565  /* 2048*sqrt(2)*cos(7*pi/16) */

/* global declarations */
void Initialize_Fast_IDCT _ANSI_ARGS_((void));
void Fast_IDCT _ANSI_ARGS_((short *block));

/* private data */
static short iclip[1024]; /* clipping table */
static short *iclp;

/*
 * FastForward: clamp arithmetically instead of indexing iclp[] - damaged
 * input can push intermediate values past the table's [-512, 511].
 */
static int iclp_t;
#define ICLP(v) (iclp_t = (v), \
  (iclp_t < -256) ? -256 : ((iclp_t > 255) ? 255 : iclp_t))


/* private prototypes */
static void idctrow _ANSI_ARGS_((short *blk));
static void idctcol _ANSI_ARGS_((short *blk));
static void idctcol_half _ANSI_ARGS_((short *blk));

/* row (horizontal) IDCT
 *
 *           7                       pi         1
 * dst[k] = sum c[l] * src[l] * cos( -- * ( k + - ) * l )
 *          l=0                      8          2
 *
 * where: c[0]    = 128
 *        c[1..7] = 128*sqrt(2)
 */

static void idctrow(blk)
short *blk;
{
  int x0, x1, x2, x3, x4, x5, x6, x7, x8;

  /* shortcut */
  if (!((x1 = blk[4]<<11) | (x2 = blk[6]) | (x3 = blk[2]) |
        (x4 = blk[1]) | (x5 = blk[7]) | (x6 = blk[5]) | (x7 = blk[3])))
  {
    blk[0]=blk[1]=blk[2]=blk[3]=blk[4]=blk[5]=blk[6]=blk[7]=blk[0]<<3;
    return;
  }

  x0 = (blk[0]<<11) + 128; /* for proper rounding in the fourth stage */

  /* first stage */
  x8 = W7*(x4+x5);
  x4 = x8 + (W1-W7)*x4;
  x5 = x8 - (W1+W7)*x5;
  x8 = W3*(x6+x7);
  x6 = x8 - (W3-W5)*x6;
  x7 = x8 - (W3+W5)*x7;
  
  /* second stage */
  x8 = x0 + x1;
  x0 -= x1;
  x1 = W6*(x3+x2);
  x2 = x1 - (W2+W6)*x2;
  x3 = x1 + (W2-W6)*x3;
  x1 = x4 + x6;
  x4 -= x6;
  x6 = x5 + x7;
  x5 -= x7;
  
  /* third stage */
  x7 = x8 + x3;
  x8 -= x3;
  x3 = x0 + x2;
  x0 -= x2;
  x2 = (181*(x4+x5)+128)>>8;
  x4 = (181*(x4-x5)+128)>>8;
  
  /* fourth stage */
  blk[0] = (x7+x1)>>8;
  blk[1] = (x3+x2)>>8;
  blk[2] = (x0+x4)>>8;
  blk[3] = (x8+x6)>>8;
  blk[4] = (x8-x6)>>8;
  blk[5] = (x0-x4)>>8;
  blk[6] = (x3-x2)>>8;
  blk[7] = (x7-x1)>>8;
}

/* column (vertical) IDCT
 *
 *             7                         pi         1
 * dst[8*k] = sum c[l] * src[8*l] * cos( -- * ( k + - ) * l )
 *            l=0                        8          2
 *
 * where: c[0]    = 1/1024
 *        c[1..7] = (1/1024)*sqrt(2)
 */
static void idctcol(blk)
short *blk;
{
  int x0, x1, x2, x3, x4, x5, x6, x7, x8;

  /* shortcut */
  if (!((x1 = (blk[8*4]<<8)) | (x2 = blk[8*6]) | (x3 = blk[8*2]) |
        (x4 = blk[8*1]) | (x5 = blk[8*7]) | (x6 = blk[8*5]) | (x7 = blk[8*3])))
  {
    blk[8*0]=blk[8*1]=blk[8*2]=blk[8*3]=blk[8*4]=blk[8*5]=blk[8*6]=blk[8*7]=
      ICLP((blk[8*0]+32)>>6);
    return;
  }

  x0 = (blk[8*0]<<8) + 8192;

  /* first stage */
  x8 = W7*(x4+x5) + 4;
  x4 = (x8+(W1-W7)*x4)>>3;
  x5 = (x8-(W1+W7)*x5)>>3;
  x8 = W3*(x6+x7) + 4;
  x6 = (x8-(W3-W5)*x6)>>3;
  x7 = (x8-(W3+W5)*x7)>>3;
  
  /* second stage */
  x8 = x0 + x1;
  x0 -= x1;
  x1 = W6*(x3+x2) + 4;
  x2 = (x1-(W2+W6)*x2)>>3;
  x3 = (x1+(W2-W6)*x3)>>3;
  x1 = x4 + x6;
  x4 -= x6;
  x6 = x5 + x7;
  x5 -= x7;
  
  /* third stage */
  x7 = x8 + x3;
  x8 -= x3;
  x3 = x0 + x2;
  x0 -= x2;
  x2 = (181*(x4+x5)+128)>>8;
  x4 = (181*(x4-x5)+128)>>8;
  
  /* fourth stage */
  blk[8*0] = ICLP((x7+x1)>>14);
  blk[8*1] = ICLP((x3+x2)>>14);
  blk[8*2] = ICLP((x0+x4)>>14);
  blk[8*3] = ICLP((x8+x6)>>14);
  blk[8*4] = ICLP((x8-x6)>>14);
  blk[8*5] = ICLP((x0-x4)>>14);
  blk[8*6] = ICLP((x3-x2)>>14);
  blk[8*7] = ICLP((x7-x1)>>14);
}

/*
 * FastForward: column IDCT for blocks whose rows 4-7 are known to be
 * zero after the row pass. Same arithmetic as idctcol() with the
 * x1 = x2 = x5 = x6 = 0 terms folded out (bit-exact).
 */
static void idctcol_half(blk)
short *blk;
{
  int x0, x1, x2, x3, x4, x5, x6, x7, x8;

  x3 = blk[8*2];
  x4 = blk[8*1];
  x7 = blk[8*3];
  if (!(x3 | x4 | x7))
  {
    blk[8*0]=blk[8*1]=blk[8*2]=blk[8*3]=blk[8*4]=blk[8*5]=blk[8*6]=blk[8*7]=
      ICLP((blk[8*0]+32)>>6);
    return;
  }

  x0 = (blk[8*0]<<8) + 8192;

  /* first stage (x5 = x6 = 0) */
  x8 = W7*x4 + 4;
  x4 = (x8+(W1-W7)*x4)>>3;
  x5 = x8>>3;
  x8 = W3*x7 + 4;
  x6 = x8>>3;
  x7 = (x8-(W3+W5)*x7)>>3;

  /* second stage (x1 = x2 = 0) */
  x8 = x0;
  x1 = W6*x3 + 4;
  x2 = x1>>3;
  x3 = (x1+(W2-W6)*x3)>>3;
  x1 = x4 + x6;
  x4 -= x6;
  x6 = x5 + x7;
  x5 -= x7;

  /* third stage */
  x7 = x8 + x3;
  x8 -= x3;
  x3 = x0 + x2;
  x0 -= x2;
  x2 = (181*(x4+x5)+128)>>8;
  x4 = (181*(x4-x5)+128)>>8;

  /* fourth stage */
  blk[8*0] = ICLP((x7+x1)>>14);
  blk[8*1] = ICLP((x3+x2)>>14);
  blk[8*2] = ICLP((x0+x4)>>14);
  blk[8*3] = ICLP((x8+x6)>>14);
  blk[8*4] = ICLP((x8-x6)>>14);
  blk[8*5] = ICLP((x0-x4)>>14);
  blk[8*6] = ICLP((x3-x2)>>14);
  blk[8*7] = ICLP((x7-x1)>>14);
}

/* two dimensional inverse discrete cosine transform */
void Fast_IDCT(block)
short *block;
{
  int i;
  int rows;
  short v;
  short *r;

  /*
   * FastForward: coefficients are already within [-2048, 2047]
   * (getblk.c saturates MPEG-1 AC and DC, Saturate() handles MPEG-2).
   *
   * Most coded blocks are sparse, so find the last row holding a
   * non-zero coefficient and use the cheapest exact path:
   *   DC only     -> every sample = clip((DC*8 + 32) >> 6)
   *   row 0 only  -> row IDCT, then each column is its DC shortcut
   *   rows 0..3   -> skip zero rows, half column IDCT
   * Results are bit-exact with the full row/column passes.
   */
  rows = 8;
  r = block + 56;
  while (rows > 1 && (r[0] | r[1] | r[2] | r[3] | r[4] | r[5] | r[6] | r[7]) == 0)
  {
    rows--;
    r -= 8;
  }

  if (rows == 1)
  {
    if ((block[1] | block[2] | block[3] | block[4] | block[5] | block[6] |
         block[7]) == 0)
    {
      v = ICLP(((block[0]<<3)+32)>>6);
      for (i=0; i<64; i+=8)
      {
        block[i] = block[i+1] = block[i+2] = block[i+3] =
          block[i+4] = block[i+5] = block[i+6] = block[i+7] = v;
      }
      return;
    }
    idctrow(block);
    for (i=0; i<8; i++)
    {
      v = ICLP((block[i]+32)>>6);
      block[i] = block[8+i] = block[16+i] = block[24+i] =
        block[32+i] = block[40+i] = block[48+i] = block[56+i] = v;
    }
    return;
  }

  /* Rows at or past 'rows' are zero and stay zero, as idctrow() leaves them. */
  for (i=0; i<rows; i++)
    idctrow(block+8*i);

  if (rows <= 4)
  {
    for (i=0; i<8; i++)
      idctcol_half(block+i);
  }
  else
  {
    for (i=0; i<8; i++)
      idctcol(block+i);
  }
}

void Initialize_Fast_IDCT()
{
  int i;

  iclp = iclip+512;
  for (i= -512; i<512; i++)
    iclp[i] = (i<-256) ? -256 : ((i>255) ? 255 : i);
}
