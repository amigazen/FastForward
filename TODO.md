# FastForward TODO

## Now: ABI v1 freeze — pre-beta course corrections

Outcome of the private-alpha architecture/API peer review (2026-12).
These change the public contract, so they land before any third-party
plugin or client exists. Everything stays SAS/C 6.x C89-clean
(no `//`, no mixed declarations, no `long long` outside
`<fastforward/compiler.h>` guards). Host-side gate while no Amiga
toolchain is to hand: `clang -std=c89 -fsyntax-only` against NDK 3.2R4
headers (catches prototype/type breakage, not codegen).

Status (2026-12-19): everything except 5, 11 and part of 8 is done in the
working tree (uncommitted). It passes the host C89 gate (0 new errors
against the pre-change baseline), the tag table has 0 duplicates, and
`FFTimeMulDiv` matched Python big integers on 4009 fuzz cases. **None of it
has been compiled with SAS/C or run on target yet.** First on-target
steps: build everything, run `abi_selftest`, then play a >72-minute file
and a 44.1 kHz MOV, checking the A/V timestamps.

Order: 1+4 (mechanical) → 2+3 (shared signatures) → 5+11 (structural)
→ 6–10 (ABI freeze pass) → header self-test.

### 1. Tag ID collisions  `[x]`
- `FFT_TrackKind` == `FFT_PluginDir` (`FF_TAGBASE+0x03`).
- `FFE_Description..FFE_BytesOut` (0x310–0x315) overlap
  `FFE_RunMode..FFE_PoolDepth` (0x310–0x314): reading `FFE_Description`
  is indistinguishable from `FFE_RunMode`.
- `FFCT_*` (0x400–0x407) overlap `FFPG_Path..FFPG_MemData`.
- Fix: one range per family, renumber, document the range map in
  `fastforward.h`, add a duplicate-ID check to the header self-test.

### 2. 32-bit microsecond time wraps at ~71.6 min  `[x]`
- Affects `fb_Timestamp`, `fb_Duration`, `SeekFFMovie`, `p_Seek`,
  `p_QueryDuration`, `FFMT_Position`, clock get/set, subtitle/image
  timing. Feature films exceed it.
- Fix: `struct FFTime` (hi/lo ULONG pair, signed microseconds) used
  everywhere a time crosses the ABI, with C89 inline-macro helpers
  (add/sub/compare/from-usec/to-msec) in `<libraries/ffplugin.h>`.
  No `long long` in public headers (SAS/C has none).

### 3. Process-global state inside a shared library  `[x]`
- `fb_LastError` is one slot: concurrent apps clobber each other.
  → per-task error record keyed by `FindTask(NULL)`, plus per-movie
  last error.
- `fh_LogOutput` / `SetFFLogLevel` is one handle: app A redirects app
  B's plugin logging. → log target per graph/movie; host stays a
  fallback.
- One `FFHost` for all instances, so instance-scoped callbacks
  (`fh_BumpDropped`, `fh_NotifyVideoPresented`, `fh_PostEvent`,
  `fh_SetClockTime`) cannot tell which movie they belong to
  (`fh_BumpDropped` walks every movie). → these take
  `struct FFInstance *`.
- **As built:** instead of adding an instance argument, each graph gets
  its own `FFHost` copy (`fg_Host`, `fh_Context` = graph), so the
  existing callbacks are graph-scoped without changing their
  signatures. Per-client `FFClient` records (`library/ff_client.c`)
  hold the log level and output and the last error, keyed by task.
  Engine-spawned Processes are registered as aliases of their owner.
- `ei_Message[128]` truncation (see "counted FFString" below) fixed in
  the same pass.

### 4. Version numbers disagree  `[x]`
- `Docs/ABI_v0.md` says frozen v0 (`FFPLUGIN_VERSION 1`,
  `FFENGINE_VERSION 0`, `FF_API_VERSION 0`); headers say 2/1/1;
  `FFBuffer`/`FFHost` carry "v1..v8 additions" history comments.
- Fix: collapse to a single clean v1, delete the history comments
  (and the misleading LoadSeg/`fb_Size` war stories), rewrite the ABI
  doc as `Docs/ABI_v1.md`.

### 5. Demuxers have a single output — make pads part of the ABI  `[ ]`
- Today: one `p_Pull(inst, buf)`; `fi_PortIndex` is never read. A/V
  files open a *second* source + demuxer per branch filtered by
  `FFT_TrackKind` (`ff_pipeline.c`). Doubles I/O and seeks, cannot work
  on non-seekable streams (HTTP live, RTSP), does not scale to
  multi-audio or subtitles, and A/V sync depends on two parsers
  agreeing.
- Fix: demuxer reports streams (`p_QueryFormat` with
  `FFT_StreamCount` / per-stream `FFT_StreamIndex` +
  `FFT_StreamKind` / `FFT_TrackCodecSetup`), every pulled packet
  carries `fb_Stream`; the engine routes packets to the per-stream
  branch. One demuxer instance per file. `FFT_TrackKind` retired.
- Every demuxer (mov, avi, cdxl, mpeg, ts, ogg, mkv, rm, flac, pcm,
  au, mpegaudio, fpadpcm) migrated.

### 6. Calling convention is implicit  `[x]`
- Plugin function pointers have no declared convention; a plugin built
  with different `PARMS=` (or GCC vs SAS/C) can get its arguments in
  the wrong place. The `p_Open` "pointer corrupted across the LoadSeg
  boundary" note is probably this mismatch, not LoadSeg (unverified).
- Fix: `FF_ABI` (= `__stdargs` on SAS/C, nothing on GCC/VBCC where
  stack args are the default) on every ABI function-pointer typedef and
  every implementation; documented in the plugin guide.

### 7. No safe extension of public tables  `[x]`
- `FFHost` gains `fh_Version` + `fh_Size`; plugins test
  `FF_HOST_HAS(host, field)` before calling late-added members.
- `FFPlugin` gains `p_StructSize` and reserved slots.
- App-allocated structs (`FFCallbacks`, `FFIOCallbacks`) gain a leading
  `cb_StructSize` / `io_StructSize`; library-returned ones
  (`FFMediaInfo`, `FFErrorInfo`) carry `mi_StructSize` /
  `ei_StructSize` and stay readable via the tag getters.

### 8. `FFBuffer` is a fat union with three ownership schemes  `[~]`
- Plugins obtain buffers only from the engine (`fh_AllocBuffer*`), so
  the struct may grow; `FFBUFFER_SIZE` is not part of the ABI.
- Stream format moves to the stream/pad + `FFEV_FORMAT` events; the
  per-buffer copies remain only as a read-only convenience mirror.
- Reference counting is the only ownership model: `fb_Owner` removed,
  `fb_Envelope` private.
- **Done:** `fb_Owner` and `FFBO_*` removed; timestamp and duration are
  `FFTime`; `fb_Stream` added; the "never sizeof()" rule is documented.
  **Open:** moving the stream format onto pads and `FFEV_FORMAT` goes
  with item 5.

### 9. `p_Identifier` will collide  `[x]`
- `UWORD` with no allocation authority. → `p_Name` reverse-DNS string
  (e.g. `"org.amigazen.mov.demux"`) is the upgrade key; numeric id
  kept only as a registry-local handle.

### 10. Media-type identification decided now  `[x]`
- `p_HandledTypes` stays MIME strings / FourCC strings forever in the
  ABI; when `mediatypes.library` lands the *engine* maps strings to
  ids internally. Plugins never see runtime-allocated ids.

### 11. Two pipeline engines; Graph API has no real client  `[ ]`
- `FFGraphBuildFromFile` delegates to `FFPipelineBuildFromFile`; none
  of Play, Examine, the gadgets, the datatype or transcode use
  `NewFFElementA` / `LinkFFPads`.
- Fix: Movie built on Graph; remove `CreateFFPipelineA`,
  `DeleteFFPipeline`, `BuildFFPipelineFromFile`, `RunFFPipeline`,
  `StopFFPipeline` LVOs before v1; port `transcode` to the Graph API
  as the proving client.
- **Done:** the pipeline LVOs are gone from the `.sfd` and the vector
  table (`FFGraphBuildFromFile` still uses `ff_pipeline.c` internally).
  **Open:** rebuilding Movie on Graph, together with item 5. The live
  runtime (`FFRunAudioChain` / `FFRunVideoChain`, about 820 lines of
  hardware-tuned code) needs on-target testing, so this is not done
  blind.

### 12. ~~Move C2P/quantise/HAM out of the core~~ — declined
- Kept in core: every video client needs them and the code will be
  stable once battle-tested. (Review suggestion recorded for history.)

### 13. Threading contract undefined  `[x]`
- Document, per plugin entry point, which task may call it; which task
  runs `FFCallbacks` (always the element's run-mode task, never the
  app's unless `FFER_INLINE`); lifetime of `PollFFMovieEvent`
  `fe_Tags` (valid until the next Poll on that movie).

### 14. Small items  `[x]`
- `FFIOSeekFunc` 32-bit offset: document the 2 GiB limit.
- `fh_Log` is pre-formatted only → add `fh_LogFmt(inst, level, fmt,
  argv)` via `RawDoFmt` (subsumes "Public diagnostic LVO" below).
- `FFMT_Loop` (BOOL) duplicates `FFMT_LoopMode` → remove `FFMT_Loop`.
- **As built:** `fh_Log(host, level, fmt, args)` itself now formats
  through `VFPrintf` under the log lock (no separate `fh_LogFmt`).
  The 2 GiB limit is documented on `FFIOSeekFunc`. `FFMT_Loop`,
  `FFMT_TimeScale`, `FFCT_TimeScale` and `FF_TIMESCALE_*` are removed.
  The `.sfd` file is now the source of truth for the LVO table
  (`tools/genlvo.py`).

### 15. Header self-test  `[x]`
- `Source/test_prg/abi_selftest.c`: compile-time tag uniqueness,
  struct size/offset assertions for every ABI struct, version-field
  presence. Runs under the host C89 gate and on target.
- **Done:** `test_prg/abi_selftest.c` with a generated tag table
  (`tools/genselftest.py`). It checks uniqueness and ranges at runtime
  and prints `sizeof()` of every struct; pin those sizes in
  `ABI_v1.md` after the first SAS/C build.

### 16. Found while fixing — engine bugs  `[ ]`
- `[x]` mov: `MDTicksToUsec` overflowed for any timescale > 4294, so
  44.1/48 kHz audio timestamps were wrong. Now uses `fh_MulDivTime`.
- `[x]` mkv: timestamps were 1000× too small. Now
  `MulDiv(tc, timecode_scale, 1000)`.
- `[x]` `PollFFMovieEvent` `fe_Tags` pointed at the poster's freed
  tags. Now cloned, and kept until the next poll.
- `[x]` The FPS and bitrate statistics divided by `fm_Position`, which
  only changes on seek, so they were usually 0. They now use the live
  clock.
- `[x]` Audio chain picked *any* best-scoring sink: planar.sink and
  audio.sink both score 50, so decoded audio could go to planar.sink
  (silence, depending on plugin load order). Now `FFRegistryFindSink`
  with `FFC_AUDIO`.
- `[x]` mov: uncompressed audio (`raw `/`twos`/`sowt`) was indexed one
  packet per PCM frame (1-byte packets, dropped by audio.sink) and
  filled the 65,536-entry index on long files. Now per chunk, <= 4 KB.
- `[x]` mov stored the 32-bit fourcc in the UWORD `af_Format`
  (truncated), so pcm.codec never matched and copied bytes raw. Only
  16-bit `twos` worked, by accident. mov now sets `FFAF_*`; pcm.codec
  maps from `fb_CodecSetup.cs_CodecFourCC`. Also `raw ` = unsigned 8-bit
  (was treated as S16BE), plus U8-stereo and 8-bit `twos` paths, and the
  `"raw "` / `.mp3` / `ms\0U` codec type aliases.
- `[x]` cvid: the 0x3100 inter-frame decoder was a non-spec 2-bit
  opcode state machine (could advance the block cursor twice, mis-read
  the stream). Rewritten to the spec skip/V1/V4 bit-pair walk with
  flag-word refill.
- `[x]` cvid: test_cvid_pcm.mov / test_svq1_pcm.mov illegal-instruction
  guru on frame 2. SAS/C 6.58's optimiser emitted `LEA (A5)+,A2` ($45DD,
  not a legal 68k mode) for the 0x3100 V4 `from[0..3]; from+=4` read.
  Rewriting the reads inline still produced it; the read now lives in
  a separate function (`cvidInterV4`). `tools`-less check: scan .o code hunks with
  capstone for LEA with (An)+/-(An)/Dn/An source modes (tremor
  window.o / mdct.o also flag, probably const tables in the code hunk;
  unverified).
- `[x]` svq1: Svq1DecoderInit pre-set svq1->width/height, so
  svq1_decode_frame skipped allocating current/previous/motion and the
  first frame decoded through NULL into chip RAM (test_svq1_pcm.mov:
  corrupted display + crash). Also every free() was FreeMem(p, 0)
  (leak); sizes are now tracked.
- `[x]` mpegaudio.codec could never stream: every Push closed the MPEGA
  stream and appended to a queue nothing consumed; every Pull reopened
  at queue start (first frame repeated) until the 512 KB cap made Push
  fail. Now one stream for the movie, the bitstream hook consumes the
  queue, Pull decodes every frame that fits, gated on >= 4 KB queued so
  mpega never sees a false 0-byte EOF. FFBF_DISCONT resets.
- `[x]` mpegaudio.codec bitstream hook had `__SAVE_DS__`: with DATA=FARONLY SAS/C loaded A4 on entry and lost A1 (access), so MPEGA_open always failed. Removed here and in ahi_sink.c; seek hook now returns 0 on success.
- `[x]` mpegaudio.codec decoded at <= 24 kHz (MPA_CODEC_FREQ_MAX) to suit Paula. The rate now comes from the sink (`FFT_DecodeMaxRate`, see "Decode budget"), so AHI gets full rate.
- `[x]` (fixed in FFRunAudioChain: last source chunk carrying FFBF_EOF is now pushed, demux drained, codec sent EOF and drained; inner loop checks p_Stop) Engine never sends EOF to the audio codec, so codecs that buffer
  (mpegaudio: last < 4 KB of input) lose their tail. Push an FFBF_EOF
  buffer + Pull after demux EOF (phase 2 router).
- `[x]` Byte-reversed fourcc constants: mpegaudio.demux ('mpga',
  'mp1 '..'mp3 '), mpeg.demux ('mpga', 'mpgv'), flac.demux ('flac').
  No codec matched, so MP3 fell back to the first codec (QuickTime
  RLE) and hung the player.
- `[x]` mkv.demux had the same byte-reversed fourccs ('mpgv', 'aac ',
  'vorb', ...), so no Matroska track ever matched its codec. Fixed;
  also maps `V_MPEG4/ISO/AVC` to 'avc1' and passes CodecPrivate as
  cs_ExtraData (avcC, AudioSpecificConfig).
- `[x]` Video chain output buffer was fixed at 640x480x4 (1.2 MB): I420
  above ~1280x640 (720p H.264) did not fit. `out` is now sized from the
  demuxer's FFT_Width/Height (x4, 16-aligned, falls back to the old size
  if the memory is not free). Push-fed MPEG still starts at 640x480x4.
- `[ ]` h264video.codec: libavc needs ~14-16 MB at SD sizes (picture and
  MV buffers sized from the stream level). Consider capping the DPB
  to the SPS's max_num_ref_frames + reorder depth.
- `[~]` No-codec fallback: audio-only files now fail with "no codec for
  fourcc 'xxxx'" and the lookup runs for every container. Video
  containers with an undecodable audio track still open "any codec"
  (it can be fed foreign data); phase 2 should drop the audio branch.
- `[ ]` Harness idea (parked): amitools `vamos` (Musashi) driving
  plugins single-task on the host, writing WAV/PPM + golden summaries.
- `[ ]` `FFMovieSeek` repositions only the audio demuxer; the video
  branch's second demuxer is not seeked (dual-demuxer bug; goes away
  with item 5).
- `[ ]` `FFIOCallbacks` / `FFMT_IOCallbacks` are declared but not
  implemented.
- `[ ]` `DecodeFFThumbnailA` is a stub that always fails.
- `[ ]` `FFMT_LoopMode` / `LoopStart` / `LoopEnd` are stored but not
  acted on during playback. player.gadget and the docs already use
  `FFLM_LOOP`.
- `[ ]` Only the mov, avi, cdxl and mkv demuxers stamp packets; the
  others leave `fb_Timestamp` NONE.
- `[ ]` `transcode/` and `FastForwardDT/` are empty directories;
  nothing exercises the Graph API (Play and RePlay use the movie API).
- `[~]` Bugs found while updating the autodoc (`SDK/Autodocs/fastforward.doc`):
  - fixed: a second `LoadFFPlugins` linked the built-in callback sink to
    itself and hung (the library stays resident, so Play then RePlay
    could hit it); the default directory is now scanned once until
    `UnloadFFPlugins`, and Play no longer unloads plugins at exit.
  - open: Get*Attrs functions write through a NULL `ti_Data` for
    FFE_Name/PluginName, FFPA_Name/Peer/AudioFormat/VideoFormat,
    FFPG_Mime/Title/DemuxerName.
  - open: `FFMT_VideoBitrate` counts bytes out of `pn_Codec` (the audio
    codec) instead of the video codec.
  - open: `DeleteFFGraph` on a file-built graph never frees the pipeline
    record or closes a visual; DisposeFFElement on a wrapped element
    closes an instance the pipeline still uses.
  - open: FFREC_HEAVY probing sets `mi_DemuxerName` twice and leaks the
    first copy.
  - open: many LONG calls return -1 on failure, the same value as
    `FFERR_NOMEM`; `FFE_Active` is never set.
  - open: header comments name `GetFFClockAttrs` (doesn't exist) and
    call `FFMT_FileHandle` a takeover (it is ignored).
- `[x]` Album art visualiser (`albumart.visual`): demuxers answer
  `FFMETA_Picture` (MP3/WAV/AIFF ID3v2 APIC/PIC, M4A `covr`, FLAC
  PICTURE, Ogg Vorbis/Opus `METADATA_BLOCK_PICTURE`); the engine passes
  it to the visual as `FFMT_Picture`; the visual decodes it with
  picture datatypes (memory on V44+, T: file before) and draws art left,
  scope right. RePlay pref "Show album art" (`ALBUMART=`). Works on the
  Amiga with guile.mp3; jpeg.datatype refuses DTST_MEMORY (IoErr 212),
  so the visual falls back to a T: temp file. Still to try: RTG
  BitMapScale, M4A/FLAC/Ogg art on the Amiga. Not supported: Matroska
  attachments, Ogg FLAC, ID3 tags at the end of a file. Play still
  passes `FFMT_Visual ""`; `test_prg/abi_tags.h` needs regenerating.
- `[x]` Audio louder after a seek: really the native `mpegaudio.codec`
  being 2-5x too quiet on every stream played from the start of the
  file (level meter: peaks ~6000 cold, ~32000 after any seek; the Wasm
  build with minimp3 is right from the start). Reopening the stream did
  not help (2.3x quiet). Now `ff_mpadec.c` skips a leading Xing / Info
  / VBRI header frame before MPEGA_open, as minimp3 and ffmpeg do: a
  cold start feeds it to mpega, a seek never does. Fixed, Amiga-tested.
  The mpega C core built on the Mac decodes the cold start correctly
  even with that frame, so the trigger is in the Amiga library binary.
- `[~]` Hang reopening a movie: RePlay locked up inside `OpenFFMovieA`
  (before any plugin probe) when reopening after uniconify, with debug
  logging on. Cause: plugin trace macros cached the last host pointer in
  a static; `p_Probe` gets `&base->fb_Host` (no log handle), so the
  trace used the previous movie's freed graph host. Fixed properly by
  the logging standardisation: no plugin keeps a host pointer in a
  static any more (the trace caches are gone; the opus, a52 and Tremor
  allocator caches keep only `fh_Alloc`/`fh_Free`), the engine-wide host
  logs, and the `fb_GraphPool` stopgap is removed (graphs are freed
  again). Awaiting an Amiga test: reopen after uniconify with `DEBUG`.
- `[~]` `a52.codec` did not build with SAS/C: `a52dec/` was vendored
  without liba52's public headers (`a52.h`, `attributes.h`,
  `mm_accel.h`) and a `config.h`. Fixed: headers vendored, our own
  `config.h` (SAS/C `__inline`, IEEE double maths library, allocator
  redirect), and `a52_codec.c` rewritten (it used the opaque
  `a52_state_t`, decoded one block of six and never synced). Host
  C89 gate clean; awaiting the SAS/C build and an AC-3 test file.
  Software float: expect it to be slow without an FPU.
- `[ ]` `ahi.sink` applies the volume only when playback starts; mute and
  volume changes need the same live `FFT_Volume` Configure that
  `audio.sink` now handles.

## Next: Play app stream panel and audio visualisers

### 1. Stream panel below the tape deck  `[~]` (implemented, awaiting Amiga test)
- Done: a text row under the deck with `[x] Video WxH` / `[x] Audio NNk` toggles
  (click to flip, via `SetFFTrackAttrsA(FFTA_Enabled)`); the engine honours it:
  video off skips decode and resumes at the next keyframe, audio off plays
  silence so the audio clock keeps running.
- Still to do: codec names, more than one stream per kind, clearing the video
  area when video is turned off.
- One row per stream from `FFT_StreamCount` / `FFT_StreamKind` / `FFT_StreamFourCC`:
  kind icon, codec name, size or rate/channels, and an on/off checkbox.
- Turning video off tears down (or never builds) the video branch, so the
  CPU goes to audio. Turning audio off runs video against the system clock.
- Needs engine support: a per-stream enable tag at open time, and a way to
  switch at run time (cheapest first version: reopen at the current position).
- Audio-only files: no video area; the window shrinks to the deck, the panel
  and the time code (the earlier "audio-only layout" request).

### 2. Time code  `[~]` (position shown; duration only when the movie reports one)
- Position / duration as `h:mm:ss` beside the tape deck, from the movie clock.
  Needs a duration query (`FFT_Duration`) from the demuxers that know it.

### 3. Visualiser plugins (`FFK_VISUAL`)  `[~]` (implemented, awaiting Amiga test)
- Done: `FFK_VISUAL` kind, `FFMT_Visual` / `FFMT_VisualHeight` movie tags, an
  audio-chain PCM tap and a "FastForward Visual" Process (~25 snapshots/s),
  and `scope.visual` (oscilloscope + stereo peak meters, drawn with
  graphics.library). Play asks for the first installed visualiser and leaves
  72 px for it in the audio-only layout.
- Still to do: a fixed-point FFT spectrum visualiser, a menu to pick one,
  and showing a visualiser when the video track is switched off.
- A new plugin kind that taps the PCM going to the audio sink and draws into
  a RastPort, used when there is no video stream (or video is turned off).
- Fed decimated PCM (for example 512 mono samples per frame at about 25 Hz)
  through a ring that never blocks the audio chain; the visualiser runs in the
  video chain process and paces against the audio clock.
- First plugins: oscilloscope, VU / peak meter, then a fixed-point FFT spectrum.
  These draw through the same chunky buffer + C2P path as `planar.sink`.

## Next: RePlay (ReAction media player, `Source/RePlay`)  `[~]` (built and running on the Amiga; fixes awaiting test)

window.class + layout.gadget front end on player.gadget / playback.gadget:
menus, keys, playlist (M3U / PLS), Media Information, preferences, ARexx
port `REPLAY`, AppWindow drops, iconify, ILBM snapshots. See
`Source/RePlay/README.md`. Not done yet:
- **Play rates.** Fast Forward / Rewind set `PLAYER_PlayRate` (2x / -2x),
  but the engine stores `FFMT_PlayRate` without acting on it, so they do
  nothing visible. No speed submenu until the engine honours rates.
- **Playback while iconified.** `[~]` implemented, awaiting Amiga test.
  New `PLAYER_Detached` (player.gadget) and engine detach/reattach
  (`FFMovieApplyTarget`, `FFT_Detach`, `p_TargetLock`): while iconified,
  video is decoded and paced, then dropped, and the visualiser skips
  drawing; both reattach to the new window on uniconify. RePlay falls
  back to suspend/reopen with an older gadget. The black visualiser
  background (gadget painted `PLAYER_Background` pen 1 over the scope
  while stopped) is fixed. Known gaps: scope level bars can be missing
  after a gadget repaint until the next layout; if the screen changes
  while iconified and the sink refuses it, video stays off.
- **Visualiser size and screen title** `[~]` awaiting test: with the
  visualiser on, an audio-only file opens with the player collapsed to
  `RP_VIS_H` but the band now grows with the window (scope.visual draws
  up to 2048 px wide, height from the box). The screen title is
  "FastForward RePlay - file - Artist: Title - codecs - duration" (Play:
  "FastForward Play - ..."), set on open/close only.
- **Awaiting test:** video resizing with the window, mute, the visualiser
  in the player box, the double-seek guard.
- **Snapshots on deep screens.** The ILBM snapshot copies the video area
  from the window, so it works only on screens of 256 colours or fewer.
  Needs a frame grab from the engine (or a 24-bit `PDTA_BitMap` path).
- **Locale.** All strings are in `replay_strings.h` behind `RP_STR()`;
  add a catalog (`GetCatalogStr`) and a `.cd` file.
- **Track selection.** Video / Audio / Subtitles switch whole kinds; no
  per-stream choice (audio language, subtitle stream) yet.
- **Full screen** (window on its own screen) and a seek preview are open.
- AHI unit and plugin drawer changes apply at the next start
  (`PLAYER_AHIUnit` / `PLAYER_PluginDir` are OM_NEW-only).

## Next: format coverage

Gaps an Amiga user in 2026 would notice, in priority order. Everyday files
already play: MP3/MP2, AAC and HE-AAC, FLAC, Vorbis, Opus, ALAC, WMA, AC-3,
WAV/AIFF/8SVX/AU; MP4/MKV with H.264, MPEG-1/2 (VOB, TS), AVI/MOV with
Xvid/DivX 4+, the classic QuickTime/AVI codecs, CDXL; Shoutcast/Icecast
streams, M3U/PLS playlists, SRT subtitles.

- `[ ]` **IFF ANIM** (ANIM-5, ANIM-7, ANIM-8, plus ANIM-J/ANIM-32 if cheap):
  the Amiga's own animation format. A demuxer for FORM ANIM and a codec for
  the delta modes, output as planar/chunky frames with the ILBM palette and
  CAMG mode (HAM, EHB) honoured.
- `[ ]` **System datatype** (`FastForwardDT/`, empty): an
  animation.datatype / sound.datatype subclass over fastforward.library so
  MultiView and datatype-aware applications play everything FastForward
  can.
- `[ ]` **Tracker modules** (MOD, MED/OctaMED, XM, S3M, IT): a demuxer +
  codec pair, probably wrapping libxmp (MIT licence) with output to the
  audio chain; Paula-native MOD replay as a later option.
- `[ ]` **Internet radio titles**: `http-live.source` strips the ICY
  metadata blocks but throws away `StreamTitle`; parse it and post it as
  an FFMETA_Title change event so RePlay can show "now playing".
- `[ ]` **DivX 3 / MS-MPEG4 v1-v3** (`DIV3`, `MP43`, `MP42`): common in old
  AVI collections. Needs a decoder (FFmpeg-derived code is LGPL).
- `[ ]` **MJPEG** (`MJPG`, `jpeg`, AVI1): camera and phone clips in AVI and
  MOV. A baseline JPEG decoder per frame.
- `[ ]` **HLS** (`.m3u8`): playlist and segment fetching over the existing
  TS demuxer, for current radio and video streams.
- `[ ]` **E-AC-3 and DTS**: common audio tracks in modern MKV/MP4 rips;
  liba52 decodes plain AC-3 only.
- `[ ]` **3GP phone video**: H.263 video and AMR-NB audio (`s263`, `samr`).
- `[ ]` **VP8/VP9** (WebM): `mkv.demux` reads WebM but nothing decodes the
  video. Realistic only on PiStorm/Emu68-class CPUs or as a WARP Wasm
  build. HEVC and AV1 are out of reach on 68k.
- `[ ]` **Gapless playback and ReplayGain**: `mpegaudio.codec` now skips the
  Xing/LAME frame but ignores its encoder delay, padding and ReplayGain
  fields; FLAC/Vorbis/Opus carry ReplayGain tags too.
- `[ ]` **Bitmap subtitles** (VobSub, PGS) in MKV/MP4/VOB.
- `[ ]` **Licences of two imported cores**: the RAPlay RealAudio 14.4/28.8
  decoders and the AMP Cinepak decoder have no licence statement in their
  released sources. Contact the authors or replace them with clean
  rewrites.

## Later: full task-mode adoption across built-in plugins

The BeOS-Media-Kit-on-Amiga concurrency model is in place
(`FFE_RunMode`, `FFE_SyncToConductor`, `FFBufferPool`, `ff_task.c`,
`ff_pool.c`) but every built-in plugin currently runs in
`FFER_INLINE` mode for compatibility with the v0 audio MVP path.
The next pass:

- Mark `file.source` as `FFER_PROCESS` (it makes `dos.library`
  calls) and let it produce buffers ahead of the demuxer.
- Mark `pcm.demux` and `pcm.codec` as `FFER_TASK` with
  `FFE_SyncToConductor` so the codec wakes at frame boundaries
  rather than spinning.
- Mark `ahi.sink` as `FFER_PROCESS` (wants `OpenDevice`) and have
  it pull from its input port whenever the AHI sound-func callback
  fires.
- Add a real video sink plugin that uses the blitter for
  chunky-to-planar and the copper for double-buffer flips, both
  feeding from a Chip-RAM `FFBufferPool` (`FFBM_CHIP`).
- Add a generic "tee" filter element so demuxers can fan out to
  multiple consumers using the existing `fb_RefCount` machinery.

The audio MVP path stays single-thread until each piece is migrated
individually; nothing breaks during the transition because
`FFER_INLINE` is still the default.

## Later: migrate string-returning APIs to counted `FFString`

The `FFString` / `FFData` counted-buffer types and inline helpers in
`<libraries/fastforward.h>` / `<fastforward/ff_string.h>` are in
place but only the *new* surface uses them so far. The next
incremental safety pass:

- Add `FFMETA_FFString` / `FFMETA_FFData` tag selectors alongside the
  existing `FFMETA_String` / `FFMETA_Long` so apps can request the
  counted form. Internal storage in `ff_metadata.c` already keeps a
  length; only the getter needs the alternate path.
- Add `mi_TitleStr`, `mi_DemuxerNameStr` etc. as borrowed-view
  `FFString` companions in `FFMediaInfo` for callers that want the
  encoding tag without parsing the string themselves.
- ~~Rework `FFErrorInfo.ei_Message[128]` to a counted `FFString`~~:
  done in ABI v1 (per-client, 512-byte copy, `FFSF_TRUNCATED`).
- Plumb counted-byte forms through plugin metadata return paths
  (`p_QueryFormat` tag values) so codec private data never has to
  pretend to be a C string.

None of this is required for the v0 ABI - the counted types are
*additive*. The migration happens API-by-API and old callers keep
compiling.

## Later: mediatypes.library integration

The current build identifies media kinds with two hand-rolled fallbacks:

- `FF_MIME_*` string constants in `Source/include/libraries/ffplugin.h`
- the small header/extension table in `Source/library/ff_sniff.c`

Both are placeholders. The permanent home for MIME / media-type
identification is the sibling AmigaZen project `mediatypes.library`
(designed alongside FastForward, see `github/MediaTypes/`). When that
library ships:

- `FastForwardBase.fb_MediaTypesBase` will be opened lazily on first
  probe via `OpenLibrary("mediatypes.library", ...)`. The field is
  already in place; only the call site needs wiring.
- `FFProbe.fp_MediaTypesId` becomes the canonical identifier and
  takes precedence over `fp_Mime` for plugin matching in
  `ff_registry.c`.
- `ff_sniff.c` collapses to a thin shim that calls
  `MatchMediaType()` / `SniffMediaType()` on a sniff buffer, with the
  current hand-rolled signatures retained only as a last-resort
  fallback when `mediatypes.library` is not installed.
- The `FF_MIME_*` string constants stay declared but become
  documentation-only aliases; new types must be added to the
  mediatypes registry, not to this header.
- Plugin authors advertise the media types they handle by ID returned
  from `ObtainMediaType("audio/wav")` etc. at plugin init time, so
  the `p_HandledTypes` table contains stable numeric IDs.

The directory discovery rework (`FFLoaderResolveDir`,
`ENV: FastForward/Plugins`, `FastForward:` assign) is already in;
this remaining work is purely about *what* the registry matches on,
not where it loads from.

## Wasm builds (WARP)

`h264video.codec` has an alternative build, `plugins/wasm/h264video.codec`,
whose libavc core runs as a WARP Wasm kernel through `warp.library` V50
(on the host PC under FS-UAE), decoding asynchronously while
the video process sleeps. See `Docs/WASM_BUILDS.md`. The pieces to reuse
are `plugins/ff_warp.c`/`.h` (library/module/context handling, async
calls, logging), `Source/wasm/rt` + `shim` (kernel heap and libc
headers), `Source/wasm/Makefile.host` and
`Source/tools/build-wasm-on-linux.sh`. Pattern per codec: a kernel
exporting the codec core's existing front-end API (one decoder per
context), a `*_kabi.h` contract, a 68k `*_warp.c` that implements the
same API over `ff_warp`, a vasm incbin `.s`, and a `wasm/` smakefile
target that links the unchanged plugin object.

- `[x]` **WARP: let `WA_MaxPages` raise the 16 MiB cap.** Done in WARP's core
  (`Wasm_SetInstanceMaxPages`, up to 1 GiB) and used by the native library,
  the FS-UAE plugin and WinUAE. Viva (856×480) now decodes. Needs rebuilt
  `warp.library` / FS-UAE plugin / WinUAE.
- `[x]` **WARP JIT** for FS-UAE: the FS-UAE WARP plugin compiles kernels
  with Wasmtime (Cranelift); `WARP_JIT=0` falls back to the interpreter,
  which decoded H.264 at about 3 fps on an M1. H.264 is visibly faster
  on target with the JIT.
- `[x]` AAC (`plugins-gpl` `aac.codec`, faad2): `plugins-gpl/wasm/aac.codec`,
  kernel `plugins-gpl/wasm/aac.wasm`. `aac_codec.c` now reaches FAAD2 only
  through `ff_aacdec.h` (native `ff_aacdec.c`, Wasm `ff_aacdec_warp.c`,
  shared `ff_aacdec_core.h`). Bit-exact with the native path on the host
  (He-Man, Murphy's, aacaudio.mov HE-AAC, P6040064a; ADTS; all three
  decimation steps). See `Docs/WASM_BUILDS.md`.
- `[x]` MPEG-1/2 video (`mpegvideo.codec`, mpeg2decode):
  `plugins/wasm/mpegvideo.codec`, kernel `wasm/mpv.wasm`. The kernel runs
  `mpegvideo_adapter.c` and the MSSG core unchanged (`mpegdec/` not
  touched). `mpegvideo_dec.h` gained `MpvDecoderInit`/`SetOutput`/
  `CopyFrame` (Wasm `mpegvideo_warp.c`). Host-verified bit-exact (original
  plugin = native = JIT = interpreter) on test.mpg, Bill-Pie, cyclocross,
  sintel and WARP's MPEG-2 clips (ntsc/pal/dvd), with seek. See
  `Docs/WASM_BUILDS.md`.
- `[x]` MPEG audio (`mpegaudio.codec`): `plugins/wasm/mpegaudio.codec`,
  kernel `wasm/mpa.wasm`, using minimp3 (CC0, `3rdparty/minimp3`) because
  `mpega.library` is closed. `mpegaudio_codec.c` now reaches the decoder
  only through `ff_mpadec.h` (native `ff_mpadec.c` over mpega, Wasm
  `ff_mpadec_warp.c`). Host: native kernel = JIT = interpreter = minimp3's
  own loop on MP3 and MP2 at all three rates; within 2 LSB of CoreAudio.
  See `Docs/WASM_BUILDS.md`.
- `[x]` MPEG-4 ASP (`plugins-gpl` `mpeg4video.codec`, xvidcore):
  `plugins-gpl/wasm/mpeg4video.codec`, kernel `plugins-gpl/wasm/m4v.wasm`.
  `mpeg4video_codec.c` now reaches xvid only through `ff_m4vdec.h` (native
  `ff_m4vdec.c` with `ff_xvid_fast.c`, Wasm `ff_m4vdec_warp.c`; xvid
  built with `FF_XVID_NO_FAST` in the kernel). Host-verified bit-exact
  (original plugin = native = JIT = interpreter) on P6040064a, FL32,
  rtrace2 and 3000 frames of an Xvid AVI, with hurry and seek. See
  `Docs/WASM_BUILDS.md`.
- `[x]` Colour conversion kernel for `planar.sink`: `plugins/wasm/planar.sink`,
  kernel `wasm/vsink.wasm`. One pass does the sampling (off-screen fit and
  RTG crop/stretch), the I420/RGB24/chunky 8 to pen lookup and C2P, straight
  into the interleaved off-screen planes. `planar_sink.c` reaches it through
  `vsink_render.h` (native `vsink_render.c`, Wasm `vsink_render_warp.c`).
  Bit-exact with the original on the host in 37 cases (depths 3 to 8, fit,
  odd sizes, RTG). It takes about 0.5 ms per 640×480 frame with the JIT. See
  `Docs/WASM_BUILDS.md`.
- `[ ]` `ham.sink` Wasm build (HAM encode + C2P in a kernel). First fix
  `library/ff_ham_enc.c`. With no palette (`pal_count` 0, the normal case
  for RGB24 video), every pixel comes out as code 0 / index 0 and
  `palette_rgb[0]` is read through NULL. It also never uses the held
  colour (`r`/`g`/`b` are set but never read), so it does not really
  encode HAM. After that, add a `VSK_FMT_HAM`-style kernel path and check
  it bit-exact against the fixed encoder.
- `[ ]` Colour conversion in the `fastforward.library` helpers
  (`FFQuantFrame` etc.) for other sinks, so a Wasm codec's output is not
  then converted on the 68k.
- `[~]` On-target test of `wasm/h264video.codec` under FS-UAE: plays and
  is faster than native (He-Man). Still to check: seeking (reset), EOF
  flush, two streams at once.
- `[ ]` On-target test of `plugins-gpl/wasm/aac.codec` under FS-UAE
  together with `wasm/h264video.codec` (He-Man): A/V sync, seeking
  (reset + backlog drop), Paula rate (SBR skip + decimation).
- `[ ]` On-target test of `plugins-gpl/wasm/mpeg4video.codec` under FS-UAE:
  an Xvid/DivX AVI with B-frames (packed bitstream) and an MP4 `mp4v`
  (VOL from the esds); seeking, `FFBF_HURRY` B-VOP skipping, EOF flush,
  and with `wasm/aac.codec` for A/V sync. Also rebuild and recheck the
  native `mpeg4video.codec` (now linked with `ff_m4vdec.o`).
- `[ ]` On-target test of `wasm/mpegvideo.codec` and `wasm/mpegaudio.codec`
  under FS-UAE: test.mpg, Bill-Pie, an MPEG-1 PS with MP2 sound
  (cyclocross) and an MP3 at Paula rate; seeking, `FFBF_HURRY`, EOF
  flush; the Open log without `warp.library`. Also rebuild and recheck the
  native `mpegaudio.codec` (now linked with `ff_mpadec.o`; not runnable on
  the host) and native `mpegvideo.codec`.
- `[ ]` On-target test of `wasm/planar.sink` under FS-UAE: AGA 8-plane
  window (the one-pass path), OCS/ECS shallower screens (depths 3 to 6),
  player.gadget scaling (`BitMapScale`), He-Man (fit to 640×421), and
  the log when `warp.library` is missing. (RTG screens now go to
  `rtg.sink`.)
- `[x]` `rtg.sink`: video sink for RTG screens (CyberGraphX / Picasso96),
  split out of `planar.sink`, which now declines RTG targets in
  `Configure` (`FFERR_NOTSUPPORTED`; the engine then opens the next
  "FastForward video sink", `library/ff_pipeline.c`). Truecolour frames are
  converted to the screen's own `PIXFMT` (all 13) and copied into a locked
  friend bitmap, then `BltBitMapRastPort`; fallback ARGB32 +
  `WritePixelArray`; without `cybergraphics.library`, pens +
  `WritePixelArray8`. Scales to `FFMT_Dest*` both ways. Converter
  `plugins/rtg_conv.c` is shared by the native build and the Wasm kernel
  (`wasm/rtg.sink`, `wasm/rtg.wasm`). Host-verified: 43 cases, 102 frames,
  native = Wasm JIT = Wasm interpreter byte for byte, and every frame
  matches an independent reference. See `Docs/WASM_BUILDS.md`.
- `[ ]` On-target test of `rtg.sink` and `wasm/rtg.sink` under FS-UAE
  (uaegfx): 16-bit (RGB16PC) and 32-bit (BGRA32 / ARGB32) Workbench,
  8-bit RTG screen, a window partly covered by another (layer clipping
  of the blit), player.gadget resize (Dest-only retarget), RePlay, and
  that an AGA screen still gets `planar.sink` with both installed.
- `[ ]` `rtg.sink` native speed: the converter does byte stores only;
  a 68k path with longword stores for ARGB32 / 16-bit formats, and
  converting straight into the locked bitmap, would save a pass.
- `[ ]` `rtg.sink` colour: truecolour uses BT.601 studio range; the pen
  tables (8-bit screens, and `planar.sink`) still use the older
  full-range formula. Make them agree.

## Later: PowerPC acceleration in plugins

- Allow performance-critical plugins, especially codecs, to use WarpOS / PowerPC code for inner loops while keeping the public FastForward plugin ABI 68k and LoadSeg-based.
- Treat PPC support as a plugin implementation detail where possible: one plugin file such as `mpeg2.codec` or `a52.codec` should contain or load both 68k fallback code and PPC hot paths.
- Prefer lazy, shared host support for `powerpc.library` if multiple codecs need it: open on first use, refcount across plugin instances, close when the final user goes away.
- Keep plugin filenames architecture-neutral. Do not create separate `ppc` filename extensions for the classic AmigaOS install; runtime detection should choose PPC or 68k paths.
- Use the existing PPC-oriented example sources as porting references, especially AMP/Frogger/mpeg2decode/aramp-style critical sections.

## Later: RTG zero-copy video sink (FFBM_VRAM)

The plugin ABI now reserves `FFBM_VRAM` (`<libraries/ffplugin.h>`)
as a memory-class hint for buffers that should live in graphics-card
local memory rather than crossing the Zorro bus twice on every
frame. Today `ff_buffer.c::FFBufferMemFlags()` falls the class back
to `FFBM_FAST` because the engine has no RTG-aware allocator wired
into the host vtable yet. The deferred work:

- Add `fh_AllocVRAM(host, size, tags)` and `fh_FreeVRAM(host, ptr)`
  to `FFHost`. Internally these open Picasso96 (`p96Picasso96Base`,
  `p96AllocBitMap`) or CyberGraphX (`AllocCardMem`) on first call,
  refcount the open across plugin instances, and close on the last
  release. If neither RTG library is installed the call returns
  whatever `FFBM_FAST` would, so plugins that ask for VRAM do not
  need a separate fallback path.
- Teach `FFBufferAllocClass(host, size, FFBM_VRAM)` to route through
  `fh_AllocVRAM` instead of `MEMF_FAST`. The buffer struct itself
  still lives in Fast (small, frequently touched); only `fb_Data`
  goes to VRAM.
- A real video sink plugin (working name `cgx.sink` / `p96.sink`)
  decodes directly into a card-local bitmap. The decoder upstream
  asks for `FFBM_VRAM`, gets card memory if available, and the
  graph saves one full-frame copy across the expansion bus per
  frame. On AGA the same path falls back to `FFBM_CHIP` plus a
  blitter-driven C2P.
- Document the new vtable members in `Docs/API.md` §plugin host
  services and add an RTG / AGA decision-tree note to
  `Docs/ARCHITECTURE.md` next to the existing memory-class
  cardinal-rule paragraph.

Reserving the constant now means plugins written against today's
ABI keep working when the allocator lands; nothing has to be
rebuilt against a newer header.

## Later: lowlevel.library hooks

`lowlevel.library` (V40+) gives us interrupt-grade hooks that are
cheaper than `timer.device` and that drop straight into the BeOS-
on-Amiga concurrency model. None of these are MVP-blocking, but
each one buys measurable latency or accuracy when wired up.

### `AddVBlankInt` / `RemVBlankInt` for the video sink

A video sink that calls `AddVBlankInt(int_func, user_data)` gets
woken once per vertical blank, in interrupt context. That is
exactly the right boundary for double-buffer flips through the
copper: the int-handler signals the sink's task (`Signal`, no
allocation), the task swaps the playfield bitplane pointers, the
copper picks up the new pointers next frame. The producer task is
already paced by its own `realtime.library` Player slaved to the
graph's master Conductor; the VBlank int just wakes the sink at
the right phase.

Plumbing sketch:

```c
static __interrupt __saveds void
ff_planar_sink_vblank(void *user_data)
{
    struct FFElement *e = user_data;
    Signal((struct Task *)e->fe_Task, 1UL << e->fe_VBlankSig);
}
```

`fe_VBlankSig` is allocated in the sink's setup hook with
`AllocSignal`, registered with `AddVBlankInt`, and folded into
the wait mask in `ff_task.c`'s element loop alongside `fe_AlarmSig`
and `fe_QuitSig`. Interrupt safety: the handler must only `Signal`
(or `PutMsg` to a port that lives in shared memory); never touch
DOS, never allocate.

### `AddTimerInt` / `StartTimerInt` / `StopTimerInt` for sub-VBlank pacing

Some pipelines want a tighter cadence than 50 / 60 Hz - a SMPTE
follower at 100 Hz, a plug-in mixer running at audio block rate,
a scope visualiser. `AddTimerInt(slot, period, int_func, data)`
gives us a CIA-backed periodic interrupt on one of the four
shared lowlevel.library slots, with `StartTimerInt(slot, period)`
to (re)arm it.

In the FastForward model this becomes an alternative source for
`fe_AlarmSig` when an element doesn't want the realtime.library
Player overhead: the Player is the right answer for graphs that
share tempo with CAMD or OctaMED, but a standalone audio analyser
just wants 'wake me every 5 ms'. Set `FFE_TimerIntPeriod` (new
tag, slots into `FFElement` next to `fe_SyncToConductor`) and the
element opts into a CIA timer instead of a Player.

### `ElapsedTime` for a high-precision FFClock backend

`ElapsedTime(struct EClockVal *)` returns the difference between
the current EClock and the value passed in, in EClock ticks
(709379 Hz on PAL, 715909 Hz on NTSC). This is what
`ReadEClock` already gives us - except `ElapsedTime` does the
subtraction inline and is documented to be cheaper than the full
`ReadEClock` round-trip.

Wire it into `ff_clock.c` as the new fast path for `FFCK_TIMER`:

```c
ULONG
FFClockGetTime(struct FFClock *c)
{
    struct EClockVal now = c->fc_LastEClock;
    ULONG dt_eclock_ticks = ElapsedTime(&now);
    /* fold dt into c->fc_PositionUsec via the precomputed
     * eclock-rate-to-microseconds Q16.16 reciprocal */
    ...
}
```

This is a pure performance win - no API change, no new tags,
existing callers just get tighter clock reads.

### `SystemControlA` for full-screen player modes

`SystemControlA` is the canonical way to ask the OS to suspend
input handlers, hide the cursor, take over the keyboard, switch
joypad mode, and so on. A FastForward video player that wants
"true" full-screen (kbd grabbed, no Workbench mouse, gameport
joypad mapped to navigation) wraps its play loop with
`SystemControlA(SCON_TakeOverSys, TRUE, ...)` / restore.

This is application-level concern, not engine, so the hook should
land as a helper in the public header or the player example app
rather than the library itself - but document it here so player
authors find it.

### `ReadJoyPort` for transport / scrub control

A full-screen player or NLE jog-shuttle wheel naturally maps onto
`ReadJoyPort`. This is also application-level; the engine just
needs to keep `EjectFFMovie` / `RewindFFMovie` / etc. cheap enough
that hooking them to a controller poll loop is fine.

## Later: comprehensive debug and diagnostics solution

### Done: one logging standard `[~]` (implemented, awaiting Amiga build)

See `Docs/LOGGING.md`.

- **One writer.** `library/ff_log.c` formats every line into one
  buffer and writes it with a single `FPuts` + `Flush` under the public
  log semaphore. Lines have the form
  `[   12.345] D movie  pipeline: seek to=258130ms rc=0`: EClock time,
  level letter, task, component, then `key=value` fields.
- **Levels.** `FFLOG_TRACE` (5) is new, below DEBUG. Per-buffer lines
  and breadcrumbs went to TRACE or were deleted. Lifecycle events stay
  DEBUG. Real failures are WARN or ERROR, and repeated warnings are
  rate-limited.
- **Engine.** `FFLogError/Warn/Info/Debug(base, comp, ...)`,
  `FF_TRACE((...))` and `FF_LOG_ON()`. The level check costs one
  compare (`fb_LogMax`).
- **Plugins.** The new FFHost member `fh_LogV` (FFHOST_VERSION 2) and
  one shared header, `<fastforward/ff_log.h>`, provide
  `FFPLog*(host, ...)` and `FF_PTRACE((...))`. Every per-plugin
  `*_TRACE*` family and static host or handle cache is gone. The
  engine-wide host given to `p_Probe` logs too.
- **Applications and classes.** New LVO `VLogFF` (-354), with the SAS/C
  varargs form `LogFF`. player.gadget, playback.gadget, Play and RePlay
  use it. Their `[PG]`/`[PB]`/`DEBUG Play:` lines and their plain
  console output are gone. Play and RePlay gained a `TRACE` switch.
- **Release builds.** `FF_LOG_NO_TRACE` strips TRACE calls at compile
  time.
- **Not converted: vendored code.** `plugins/mpegdec` (printf), and the
  `ERROR h264video.codec:` prefix in
  `3rdparty/libavc/common/ff_avcdec_warp.c`, which now prints twice.

Still open below: routing to other channels, the ring buffer, the
structured event log, performance counters and hang diagnostics.

### Multi-channel routing

- `SetFFLogChannel(channel, target)` LVO with channels
  `FFLOGC_SHELL` (default, Output() BPTR), `FFLOGC_FILE` (open a
  log file lazily, append, close on `SetFFLogLevel(FFLOG_NONE)`),
  `FFLOGC_RAW` (`KPrintF` via `RawPutChar` for cases where DOS is
  unsafe - early init, supervisor mode, interrupt context),
  `FFLOGC_SERIAL` (write to `SER:` so the trace survives a hard
  hang). Targets are independent: an investigator can mirror traces
  into both the shell and `SER:` simultaneously.
- A small in-library ring buffer (`FFLogRing`) of the last N
  formatted lines so an app crash handler can dump recent
  diagnostics into the crash report. Size configurable through
  `SetFFLogRingSize`.

### Structured event log

- Replace one-shot `Printf` lines in `FFRunAudioChain` with a
  structured event record (`{ frame, time_us, stage_id,
  event_code, value1, value2 }`) appended to a per-graph circular
  buffer. The text formatter is just one consumer; an event-driven
  GUI ("FastForward Inspector") can attach via a host-level call
  and stream the records live.
- Plugin authors emit events with `FFEventEmit(host, code, v1, v2)`,
  zero allocations on the hot path, so leaving diagnostics enabled
  in release builds is cheap.

### Performance counters

- A small `FFStats` struct on each pipeline node tracking pushes,
  pulls, bytes, late frames, dropped frames, EWMA call duration.
  Public `GetFFNodeStats(node, *stats)` LVO so the player app can
  draw a stage HUD without parsing log strings.
- Wire `EClock` deltas through `ElapsedTime()` (see the
  `lowlevel.library` section above) so the timings are cycle-
  accurate, not `timer.device`-quantised.

### Hang / crash diagnostics

- Hook a tiny `Alert(AT_DeadEnd | ...)` wrapper that flushes the
  ring buffer to `SER:` before the system Guru, so a privilege
  violation in a plugin still produces an actionable trace.
- A `FF_CHECKPOINT(name)` macro that pokes the last value into a
  fixed slot in `FastForwardBase` so a stuck pipeline can be
  identified post-mortem by reading the slot from a debugger.

**Next step (requested):** remove the plain console output from Play and
RePlay (and the `[PG]` / `[PB]` gadget traces from normal runs) and put
all debug output on one standard: one logging call with a level and a
component, one line format, release builds without the step-by-step
breadcrumbs.

None of this is MVP-blocking - the FPrintf / cached-BPTR scaffold
already lets us debug end-to-end. This task is about making
diagnostics a first-class part of the ABI rather than something
each new plugin reinvents.

## Later: C2P assembly and blitter backends (`ff_c2p.asm`)

`Source/library/ff_c2p.c` now selects between a register-pack C backend
for 68020+ and the Morten Eriksen bitspread-table fallback for
68000/68010. That is the most useful CPU-based split without adding an
assembler source yet: fast CPUs avoid lookup-table traffic, old CPUs keep
the compact LUT path.

Next step: add `Source/library/ff_c2p.asm` with CPU-specific inner loops
that take the same `struct FFC2PRequest` + pre-resolved plane pointers
from `struct FFC2PContextImpl`. Keep the C paths as correctness
references and fallbacks.

Planned backend dispatch:
- 68060: scheduled register-transpose asm, avoiding `movem` patterns
  that pair badly on the 060.
- 68040/68030/68020: generic register-transpose asm.
- 68000/68010: bitspread C fallback.
- Optional manual/video-sink hint: blitter scatter for modes where the
  CPU is busy decoding and the bitmap geometry gives the blitter enough
  available Chip-RAM slots to win.
- Interleaved-bitmap support via `FFC2PT_Interleaved`.
- Optional `double-buffer` tag that pre-resolves two plane sets for
  copperlist page-flip without re-creating the context each frame.

## Phase 2: single demuxer + stream router (implemented, awaiting Amiga test)

- [x] One demuxer per file; the audio chain routes packets by `fb_Stream`, and video goes to the video Process through `FFPacketQueue`.
- [x] `mpeg.demux` accepts raw MPEG-1/2 video elementary streams (16 KB chunks).
- [x] `mpegvideo.codec` reassembles whole pictures, stamps them by frame rate, sets `FFBF_MORE`, and drains on EOF (`FFC_DRAIN`).
- [x] Adapter fix: the sequence frame number now advances, so the decoder outputs frames.
- [ ] Play's track list still uses the legacy API (phase 4).
- [ ] Drop the placeholder audio codec for video-only files.
- [ ] Audio stutter while video plays.

## Decode budget: sink limits, CPU profile, playback feedback

Codecs should not guess what the output can play or what the CPU can afford. Three layers, each optional for a plugin (an unknown tag is ignored):

### 1. Sink output limits `[~]` (implemented, awaiting Amiga test)

- [x] New tags in `<libraries/fastforward.h>`: `FFT_AudioSinkMaxRate` / `FFT_AudioSinkMaxChannels` (out, asked of the audio sink in `p_Configure`) and `FFT_DecodeMaxRate` / `FFT_DecodeMaxChannels` (in, passed to the audio codec's `p_Configure`). 0 means no limit.
- [x] `FFConfigureAudioOut()` in `ff_pipeline.c` does both steps for the file and memory pipelines.
- [x] `audio.sink` (Paula) answers 22050 Hz, 2 channels; `ahi.sink` answers nothing (no limit).
- [x] `mpegaudio.codec`: the mpega `freq_div` comes from the limit; the fixed 24 kHz cap is gone.
- [x] `aac.codec`: skips HE-AAC SBR below 32 kHz (about 5x less CPU) and halves the output while the halved rate still reaches the limit.
- [ ] Other audio codecs that resample or decimate on their own.
- [ ] `ahi.sink`: report the AHI mode's real maximum rate.
- [ ] Video equivalent beyond `FFT_VideoSinkCaps`: maximum useful width/height and depth, so codecs can decode at reduced resolution (for example, a DC-only IDCT for 1/8 size).

### 2. CPU profile `[ ]`

- [ ] At library open, run a short benchmark (a few ms of integer multiply-accumulate, like decoder inner loops) and cache the result in `ENV:FastForward/CPUScore`. `AttnFlags` is not enough: emulators and accelerators make the CPU type meaningless as a speed guide.
- [ ] Map the score to `FFT_DecodeQuality` (`FFQ_FULL` .. `FFQ_MINIMAL`), passed to codecs. Each codec maps a level to its cheap paths: AAC (skip SBR, mono, half-rate IMDCT), mpega (quality, divider), MPEG video (skip B-frames, fast IDCT, grey only).
- [ ] A user override (Play preferences / tooltype) for the quality level.

### 3. Playback feedback (QoS) `[~]` (video part implemented, awaiting Amiga test)

- [x] Video chain (`FFRunVideoChain`) measures how late each frame reaches the sink (`vLag`) and sheds decode work itself, since decoding, not drawing, is the 68k bottleneck:
  - over 80 ms (`FF_VQOS_HURRY_US`): packets carry the new `FFBF_HURRY` flag; a codec may skip pictures nothing references. `mpegvideo.codec` skips B-pictures (its timestamps still advance).
  - over 250 ms (`FF_VQOS_DROP_US`), on a stream whose demuxer marks `FFBF_KEYFRAME`: packets are dropped before the codec until a keyframe that is not itself too late.
  - over 250 ms without keyframe marks: frames carry `FFBF_RENDER_OPTIONAL`. `planar_sink` now drops only frames so marked; it used to drop every late frame, which showed one decoded frame in four once decoding fell behind.
  - `mov.demux` marks sync samples from `stss` (every sample when there is no `stss`).
  - Debug `vprof` log lines report `lag`, `qosdrop` and `hurry`.
- [x] `mpeg4video.codec`: skip B-VOPs under `FFBF_HURRY` (xvid `XVID_FF_SKIPB`; host-verified on a DivX AVI).
- [~] `h264video.codec`: under `FFBF_HURRY`, drop packets whose first slice is a non-reference B slice (before libavc; its own SKIP_B is broken upstream). Awaiting Amiga test.
- [ ] `mpeg.demux`, `ts.demux`: mark keyframes (I-pictures) so MPEG streams can drop to a keyframe too.
- [ ] Sinks report underruns (audio) and late/dropped frames (video; `planar_sink` already counts late frames) as a new event.
- [ ] The engine lowers `FFT_DecodeQuality` while playing when the reports exceed a threshold and raises it carefully after a quiet period. Codecs must accept a quality change between packets.

### Subtitles  `[~]`
- Done: text subtitles (MKV S_TEXT/UTF8, ASS/SSA, MP4 tx3g, sidecar .srt)
  via `ff_subtitle.c`, `FFMT_SubtitleText`, Play band + menu + `t` key.
- Open: test on Amiga with real MKV/MP4 subtitle files (none in
  `testfiles/`); after a seek the cue already running is lost until
  the next one (demuxer restarts at the keyframe cluster); Play only
  refreshes the band on IntuiTicks / movie signals, so it can lag
  while the window is inactive; bitmap subs (PGS/VobSub) not decoded;
  subtitle-track choice (first stream only).
