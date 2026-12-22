; ff_aac_wasm.s - the FAAD2 AAC Wasm kernel, embedded in wasm/aac.codec.
; Assembled with vasmm68k_mot. SPDX-License-Identifier: GPL-2.0
;
; aac.wasm comes from plugins-gpl/wasm/Makefile.host, normally built by
; Source/tools/build-wasm-on-linux.sh, which puts it in plugins-gpl/wasm/
; (and, if the build host has vasm, assembles this file there too). The
; smakefile assembles it with -Iwasm so the incbin finds the module.
;
; As plugins/ff_avc_wasm.s: the image goes in a code section, not data;
; the bytes are only read, and ff_aacdec_warp.c references them __far
; (32-bit absolute), so no small-data base or merged data hunk is
; involved. Keep this object last on the link line.

	section	ffaacwasm,code

	xdef	_FFAacWasmImage
	xdef	_FFAacWasmBytes

	cnop	0,4
_FFAacWasmImage:
	incbin	"aac.wasm"
_FFAacWasmEnd:

	cnop	0,4
_FFAacWasmBytes:
	dc.l	_FFAacWasmEnd-_FFAacWasmImage
