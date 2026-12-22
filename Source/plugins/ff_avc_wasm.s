; ff_avc_wasm.s - the libavc H.264 Wasm kernel, embedded in
; wasm/h264video.codec. Assembled with vasmm68k_mot.
;
; avc.wasm comes from Source/wasm/Makefile.host, normally built by
; Source/tools/build-wasm-on-linux.sh, which puts it in Source/wasm/ (and,
; if the build host has vasm, assembles this file there too). The
; smakefile assembles it with -I/wasm so the incbin finds the module.
;
; As in WARP's examples/mpega/mpega_wasm.s, the image goes in a code
; section, not data: the bytes are only read, and ff_avcdec_warp.c
; references them __far (32-bit absolute), so no small-data base or
; merged data hunk is involved. Keep this object last on the link line.

	section	ffavcwasm,code

	xdef	_FFAvcWasmImage
	xdef	_FFAvcWasmBytes

	cnop	0,4
_FFAvcWasmImage:
	incbin	"avc.wasm"
_FFAvcWasmEnd:

	cnop	0,4
_FFAvcWasmBytes:
	dc.l	_FFAvcWasmEnd-_FFAvcWasmImage
