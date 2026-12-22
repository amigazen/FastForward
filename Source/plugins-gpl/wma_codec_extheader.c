/*
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include <libraries/ffplugin.h>

extern UBYTE version[];
extern struct FFPlugin WmaCodecPlugin;

#ifdef __VBCC__
static
#endif
const struct FFPluginHead Head = {
    FFPLUGINHEAD_SECURITY, FFPLUGINHEAD_ID, 0, 0,
    FFPLUGINHEAD_VERSION, 0, version, &WmaCodecPlugin
};
