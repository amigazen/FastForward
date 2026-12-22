/*
 * SPDX-License-Identifier: BSD-2-Clause
 * SPDX-FileCopyrightText: Copyright 2026 amigazen project
 *
 * mpegaudio_codec_extheader.c - LoadSeg header for mpegaudio.codec
 */

#include <libraries/ffplugin.h>

extern UBYTE version[];
extern struct FFPlugin MpaCodecPlugin;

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
    &MpaCodecPlugin
};
