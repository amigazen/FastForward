FastForward
===========

Copyright (c) 2026, amigazen project
All rights reserved.

Redistribution and use in source and binary forms, with or without
modification, are permitted provided that the following conditions
are met:

1. Redistributions of source code must retain the above copyright
   notice, this list of conditions and the following disclaimer.

2. Redistributions in binary form must reproduce the above copyright
   notice, this list of conditions and the following disclaimer in
   the documentation and/or other materials provided with the
   distribution.

THIS SOFTWARE IS PROVIDED BY THE COPYRIGHT HOLDERS AND CONTRIBUTORS
"AS IS" AND ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT
LIMITED TO, THE IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS
FOR A PARTICULAR PURPOSE ARE DISCLAIMED. IN NO EVENT SHALL THE
COPYRIGHT HOLDER OR CONTRIBUTORS BE LIABLE FOR ANY DIRECT, INDIRECT,
INCIDENTAL, SPECIAL, EXEMPLARY, OR CONSEQUENTIAL DAMAGES (INCLUDING,
BUT NOT LIMITED TO, PROCUREMENT OF SUBSTITUTE GOODS OR SERVICES;
LOSS OF USE, DATA, OR PROFITS; OR BUSINESS INTERRUPTION) HOWEVER
CAUSED AND ON ANY THEORY OF LIABILITY, WHETHER IN CONTRACT, STRICT
LIABILITY, OR TORT (INCLUDING NEGLIGENCE OR OTHERWISE) ARISING IN
ANY WAY OUT OF THE USE OF THIS SOFTWARE, EVEN IF ADVISED OF THE
POSSIBILITY OF SUCH DAMAGE.


Per-file licensing
------------------

All original FastForward source files are licensed under the BSD 2-Clause
license above, and most carry an SPDX-License-Identifier near the top of
the file. Third-party code keeps its original copyright notices and
licence, listed below.

Third-party libraries are vendored in their own folders
(Source/3rdparty/, Source/plugins-gpl/ and a few under Source/plugins/).
Each folder holds the upstream licence file where the project has one,
and a FASTFORWARD_CHANGES.md and FASTFORWARD.patch recording our changes
against the pristine upstream copy kept in upstream/.

GPL-licensed code is used only by the plugins in Source/plugins-gpl/.
Each of those plugins is a separate LoadSeg binary distributed under the
GNU General Public License version 2 (Source/plugins-gpl/LICENSE.GPLv2);
none of it is linked into fastforward.library or the BSD plugins.


Third-party components
----------------------

Included in BSD-licensed plugins:

| Component | Copyright | Licence | Location | Used by |
|---|---|---|---|---|
| libavc (H.264 decoder) | The Android Open Source Project | Apache License 2.0 (LICENSE, NOTICE) | Source/3rdparty/libavc | h264video.codec |
| libopus 1.3.1 | Xiph.Org, Skype Limited, Octasic, Jean-Marc Valin, Timothy B. Terriberry, CSIRO, Gregory Maxwell, Mark Borgerding, Erik de Castro Lopo | BSD 3-Clause (COPYING) | Source/3rdparty/libopus | opus.codec |
| Tremor | Xiph.Org Foundation | BSD 3-Clause (COPYING) | Source/3rdparty/tremor | vorbis.codec |
| libFLAC 1.3.4 | Josh Coalson, Xiph.Org Foundation | BSD 3-Clause (COPYING.Xiph) | Source/3rdparty/libFLAC | reference only; flac.codec uses FastForward's own decoder |
| minimp3 | lieff | CC0 1.0 (LICENSE) | Source/3rdparty/minimp3 | mpegaudio.codec, Wasm build |
| mpeg2decode 1.2 | MPEG Software Simulation Group | MSSG terms, in each source file | Source/plugins/mpegdec | mpegvideo.codec |
| ALAC decoder | David Hammerton | MIT-style, in the source file | Source/plugins/alac_dec.c | alac.codec |
| RealAudio 1.0 / 2.0 decoder cores | from RAPlay, the Amiga RealAudio player | not stated in the released sources | Source/plugins/raplay | ra144.codec, ra288.codec |
| Cinepak decoder | AMP by Mathias Roslund | not stated in the released sources | Source/plugins/cvid_dec.c | cvid.codec |
| IMA4 and Microsoft Video 1 decoders | ported from AMP by Mathias Roslund; Microsoft Video 1 after Mike Melanson's reference decoder | rewritten, BSD 2-Clause | Source/plugins | ima4.codec, msvc.codec |
| QuickTime RLE, RPZA, SMC, MACE, MS ADPCM and DVI ADPCM decoders | adapted from CyberAVI/CyberQT by Thore Boeckelmann, released as free software in 1999 | rewritten, BSD 2-Clause | Source/plugins/cyberavi | qtrle, rpza, smc, mace, msadpcm and dviadpcm codecs |
| FPADPCM decoder | algorithm by Tobias Seiler and Christian Buchner | public domain | Source/plugins/fpadpcm_dec.c | fpadpcm.codec |

Included in GPL-licensed plugins:

| Component | Copyright | Licence | Location | Used by |
|---|---|---|---|---|
| FAAD2 2.7 | M. Bakker, Nero AG | GNU GPL v2 with Nero AG's terms (COPYING) | Source/plugins-gpl/faad2 | aac.codec |
| xvidcore 1.2.2 | the Xvid Team | GNU GPL v2 (LICENSE) | Source/plugins-gpl/xvid | mpeg4video.codec |
| liba52 0.7.4 | Aaron Holtzman, Michel Lespinasse | GNU GPL v2 (COPYING) | Source/plugins-gpl/a52dec | a52.codec |
| Rockbox libwma | the Rockbox project | GNU GPL v2 (COPYING) | Source/plugins-gpl/libwma | wma.codec |
| SVQ1 decoder | the xine project | GNU GPL v2 or later, in the source file | Source/plugins-gpl/svq1_dec.c | svq1.codec |

As FAAD2's licence requires: Code from FAAD2 is copyright (c) Nero AG,
www.nero.com.

Amiga libraries used at run time (not included):

| Library | Copyright | Licence | Used by |
|---|---|---|---|
| mpega.library | Stéphane Tavenard | GNU LGPL | mpegaudio.codec, native build |
| amihttp.library | AWebZen Project, based on AWeb 3.x | AWeb Public License | http-live.source |
