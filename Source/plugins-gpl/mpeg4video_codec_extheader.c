/*
 * SPDX-License-Identifier: GPL-2.0
 */

#include <libraries/ffplugin.h>

extern UBYTE version[];
extern struct FFPlugin M4vCodecPlugin;

#ifdef __VBCC__
static
#endif
const struct FFPluginHead Head = {
    FFPLUGINHEAD_SECURITY, FFPLUGINHEAD_ID, 0, 0,
    FFPLUGINHEAD_VERSION, 0, version, &M4vCodecPlugin
};
