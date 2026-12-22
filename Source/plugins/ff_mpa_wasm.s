; ff_mpa_wasm.s - the minimp3 MPEG audio Wasm kernel, embedded in
; wasm/mpegaudio.codec. Assembled with vasmm68k_mot.
;
; mpa.wasm comes from Source/wasm/Makefile.host, normally built by
; Source/tools/build-wasm-on-linux.sh, which puts it in Source/wasm/ (and,
; if the build host has vasm, assembles this file there too). The
; smakefile assembles it with -I/wasm so the incbin finds the module.
;
; As plugins/ff_avc_wasm.s: the image goes in a code section, not data;
; the bytes are only read, and ff_mpadec_warp.c references them __far
; (32-bit absolute), so no small-data base or merged data hunk is
; involved. Keep this object last on the link line.

	section	ffmpawasm,code

	xdef	_FFMpaWasmImage
	xdef	_FFMpaWasmBytes

	cnop	0,4
_FFMpaWasmImage:
	incbin	"mpa.wasm"
_FFMpaWasmEnd:

	cnop	0,4
_FFMpaWasmBytes:
	dc.l	_FFMpaWasmEnd-_FFMpaWasmImage
