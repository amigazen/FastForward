/*
 * SPDX-License-Identifier: BSD-2-Clause
 * SPDX-FileCopyrightText: Copyright 2026 amigazen project
 *
 * http_live_source_extheader.c - LoadSeg header for http-live.source
 */

#include <libraries/ffplugin.h>

extern UBYTE version[];
extern struct FFPlugin HttpLiveSourcePlugin;

#ifdef __VBCC__
static
#endif
const struct FFPluginHead Head = {
    FFPLUGINHEAD_SECURITY,
    FFPLUGINHEAD_ID,
    0,
    0,
    FFPLUGINHEAD_VERSION,
    0,
    version,
    &HttpLiveSourcePlugin
};
