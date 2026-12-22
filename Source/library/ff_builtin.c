/*
 * SPDX-License-Identifier: BSD-2-Clause
 * SPDX-FileCopyrightText: Copyright 2026 amigazen project
 *
 * Copyright (c) 2026, amigazen project
 * All rights reserved.
 *
 * Redistribution and use in source and binary forms, with or without
 * modification, are permitted provided that the following conditions
 * are met:
 *
 * 1. Redistributions of source code must retain the above copyright
 *    notice, this list of conditions and the following disclaimer.
 *
 * 2. Redistributions in binary form must reproduce the above copyright
 *    notice, this list of conditions and the following disclaimer in
 *    the documentation and/or other materials provided with the
 *    distribution.
 *
 * THIS SOFTWARE IS PROVIDED BY THE COPYRIGHT HOLDERS AND CONTRIBUTORS
 * "AS IS" AND ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT
 * LIMITED TO, THE IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS
 * FOR A PARTICULAR PURPOSE ARE DISCLAIMED. IN NO EVENT SHALL THE
 * COPYRIGHT HOLDER OR CONTRIBUTORS BE LIABLE FOR ANY DIRECT, INDIRECT,
 * INCIDENTAL, SPECIAL, EXEMPLARY, OR CONSEQUENTIAL DAMAGES (INCLUDING,
 * BUT NOT LIMITED TO, PROCUREMENT OF SUBSTITUTE GOODS OR SERVICES;
 * LOSS OF USE, DATA, OR PROFITS; OR BUSINESS INTERRUPTION) HOWEVER
 * CAUSED AND ON ANY THEORY OF LIABILITY, WHETHER IN CONTRACT, STRICT
 * LIABILITY, OR TORT (INCLUDING NEGLIGENCE OR OTHERWISE) ARISING IN
 * ANY WAY OUT OF THE USE OF THIS SOFTWARE, EVEN IF ADVISED OF THE
 * POSSIBILITY OF SUCH DAMAGE.
 */

/*
 * ff_builtin.c - register built-in plugins for monolithic / dev builds.
 *
 * In production fastforward.library is shipped as a thin engine and the
 * media plugins are external LoadSeg files in LIBS:FastForward/Plugins/.
 * The app callback sink stays resident because it is part of the engine's
 * host API, not an external codec/demux/source plugin.
 *
 * Defining FF_LINK_BUILTIN_PLUGINS creates a monolithic development build
 * that also links the sample source/demux/codec/sink plugins into the
 * library. The default smakefile does not set that symbol, so the library
 * link must not reference FileSourcePlugin, PcmDemuxPlugin, etc.
 */

#include <libraries/ffplugin.h>
#include <fastforward/ff_builtin.h>

extern struct FFPlugin FFCallbackSinkPlugin;

#ifdef FF_LINK_BUILTIN_PLUGINS
extern struct FFPlugin FileSourcePlugin;
extern struct FFPlugin MemSourcePlugin;
extern struct FFPlugin PcmDemuxPlugin;
extern struct FFPlugin PcmCodecPlugin;
extern struct FFPlugin AhiSinkPlugin;
#endif

void
FFRegisterBuiltinPlugins(void)
{
    FFRegistryAddPlugin(&FFCallbackSinkPlugin);

#ifdef FF_LINK_BUILTIN_PLUGINS
    FFRegistryAddPlugin(&FileSourcePlugin);
    FFRegistryAddPlugin(&MemSourcePlugin);
    FFRegistryAddPlugin(&PcmDemuxPlugin);
    FFRegistryAddPlugin(&PcmCodecPlugin);
    FFRegistryAddPlugin(&AhiSinkPlugin);
#endif
}
