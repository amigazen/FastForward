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
 * ff_transport.h - tape-deck convenience macros over the Movie LVOs.
 *
 * FastForward is named for its tape metaphor: a movie is a tape, the
 * engine is the deck, and these are the deck buttons. Each macro
 * composes existing LVOs and adds no dispatch overhead. Included by
 * <clib/fastforward_protos.h>.
 *
 *   RewindFFMovie       Stop + seek to head
 *   EjectFFMovie        Close the movie
 *   ResumeFFMovie       alias of Play, for symmetry with Pause
 *   FastForwardFFMovie  FFMT_PlayRate = 2x forward
 *   ReverseFFMovie      FFMT_PlayRate = 1x reverse
 *   ScanFFMovie(rate)   FFMT_PlayRate = custom signed Q16.16
 *
 * Plugins that only support 1x simply stay at 1x; the engine posts
 * FFEV_QOS so the application can grey out the affordances.
 */

#ifndef FASTFORWARD_FF_TRANSPORT_H
#define FASTFORWARD_FF_TRANSPORT_H

#define ResumeFFMovie(m)    PlayFFMovie(m)
#define EjectFFMovie(m)     CloseFFMovie(m)
#define RewindFFMovie(m) \
    do { \
        struct FFTime _ff_z; \
        FFTIME_SET_ZERO(&_ff_z); \
        StopFFMovie(m); \
        SeekFFMovie((m), &_ff_z, 0UL); \
    } while (0)
#define FFMOVIE_SET_RATE_(m, rate) \
    do { \
        struct TagItem _ff_t[2]; \
        _ff_t[0].ti_Tag = FFMT_PlayRate; \
        _ff_t[0].ti_Data = (ULONG)(rate); \
        _ff_t[1].ti_Tag = TAG_DONE; \
        _ff_t[1].ti_Data = 0; \
        SetFFMovieAttrsA((m), _ff_t); \
    } while (0)
#define FastForwardFFMovie(m)  FFMOVIE_SET_RATE_((m), FF_RATE_FF_2X)
#define ReverseFFMovie(m)      FFMOVIE_SET_RATE_((m), FF_RATE_REVERSE)
#define ScanFFMovie(m, rate)   FFMOVIE_SET_RATE_((m), (rate))

#endif /* FASTFORWARD_FF_TRANSPORT_H */
