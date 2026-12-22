; ff_vsink_wasm.s - the planar.sink Wasm kernel, embedded in
; wasm/planar.sink. Assembled with vasmm68k_mot.
;
; vsink.wasm comes from Source/wasm/Makefile.host, normally built by
; Source/tools/build-wasm-on-linux.sh, which puts it in Source/wasm/
; (and, if the build host has vasm, assembles this file there too). The
; smakefile assembles it with -I/wasm so the incbin finds the module.
;
; As ff_avc_wasm.s: a code section, referenced __far from
; vsink_render_warp.c. Keep this object last on the link line.

	section	ffvsinkwasm,code

	xdef	_FFVsinkWasmImage
	xdef	_FFVsinkWasmBytes

	cnop	0,4
_FFVsinkWasmImage:
	incbin	"vsink.wasm"
_FFVsinkWasmEnd:

	cnop	0,4
_FFVsinkWasmBytes:
	dc.l	_FFVsinkWasmEnd-_FFVsinkWasmImage
