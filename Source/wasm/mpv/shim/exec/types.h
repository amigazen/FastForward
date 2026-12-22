/*
 * exec/types.h for the mpv kernel: the AmigaOS types that
 * plugins/mpegvideo_adapter.c, mpegvideo_dec.h and the MSSG core
 * (plugins/mpegdec) use, with the same sizes as on the 68k.
 *
 * SPDX-License-Identifier: BSD-2-Clause
 * SPDX-FileCopyrightText: Copyright 2026 amigazen project
 */

#ifndef EXEC_TYPES_H
#define EXEC_TYPES_H

typedef void           *APTR;
typedef const void     *CONST_APTR;
typedef long            LONG;
typedef unsigned long   ULONG;
typedef short           WORD;
typedef unsigned short  UWORD;
typedef signed char     BYTE;
typedef unsigned char   UBYTE;
typedef unsigned char  *STRPTR;
typedef const unsigned char *CONST_STRPTR;
typedef short           BOOL;

#ifndef NULL
#define NULL ((void *)0)
#endif
#ifndef TRUE
#define TRUE  1
#define FALSE 0
#endif

#endif
