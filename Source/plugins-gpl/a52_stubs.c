/*
 * SPDX-License-Identifier: GPL-2.0
 * a52_stubs.c - C-startup hook stubs for a52.codec
 *
 * sc.lib / scm.lib float helpers reference the C-startup hooks _XCEXIT
 * (program exit) and __chkabort / _CXBRK (Ctrl-C poll). A DATA=FARONLY
 * LoadSeg plugin has no startup (c.o) to define them and never reaches
 * them on the decode path, so empty stubs satisfy slink, as in
 * plugins/ra288_codec.c.
 *
 * Kept in its own file on purpose: <stdlib.h> declares _XCEXIT with a
 * different signature, and a52_codec.c includes it through
 * a52dec/config.h (SAS/C Error 72, conflict with previous declaration).
 * Do not include <stdlib.h> here.
 */

#include <exec/types.h>

#ifdef __SASC
int _XCEXIT(void)
{
    return 0;
}
void __regargs __chkabort(void) { }
void __regargs _CXBRK(void)     { }
#endif
