; ff_m4v_wasm.s - the xvidcore MPEG-4 ASP Wasm kernel, embedded in
; wasm/mpeg4video.codec. Assembled with vasmm68k_mot.
; SPDX-License-Identifier: GPL-2.0
;
; m4v.wasm comes from plugins-gpl/wasm/Makefile.host, normally built by
; Source/tools/build-wasm-on-linux.sh, which puts it in plugins-gpl/wasm/
; (and, if the build host has vasm, assembles this file there too). The
; smakefile assembles it with -Iwasm so the incbin finds the module.
;
; As ff_aac_wasm.s: the image goes in a code section, not data; the
; bytes are only read, and ff_m4vdec_warp.c references them __far
; (32-bit absolute), so no small-data base or merged data hunk is
; involved. Keep this object last on the link line.

	section	ffm4vwasm,code

	xdef	_FFM4vWasmImage
	xdef	_FFM4vWasmBytes

	cnop	0,4
_FFM4vWasmImage:
	incbin	"m4v.wasm"
_FFM4vWasmEnd:

	cnop	0,4
_FFM4vWasmBytes:
	dc.l	_FFM4vWasmEnd-_FFM4vWasmImage
