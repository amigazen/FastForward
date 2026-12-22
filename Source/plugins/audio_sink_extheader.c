/*
 * SPDX-License-Identifier: BSD-2-Clause
 * SPDX-FileCopyrightText: Copyright 2026 amigazen project
 *
 * Copyright (c) 2026, amigazen project
 * All rights reserved.
 */

/*
 * audio_sink_extheader.c - LoadSeg header for audio.sink
 */

#include <libraries/ffplugin.h>

extern UBYTE version[];
extern struct FFPlugin AudioSinkPlugin;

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
    &AudioSinkPlugin
};
