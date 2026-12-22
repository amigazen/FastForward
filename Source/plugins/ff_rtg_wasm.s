; ff_rtg_wasm.s - the rtg.sink Wasm kernel, embedded in
; wasm/rtg.sink. Assembled with vasmm68k_mot.
;
; rtg.wasm comes from Source/wasm/Makefile.host, normally built by
; Source/tools/build-wasm-on-linux.sh, which puts it in Source/wasm/
; (and, if the build host has vasm, assembles this file there too). The
; smakefile assembles it with -I/wasm so the incbin finds the module.
;
; As ff_avc_wasm.s: a code section, referenced __far from
; rtg_render_warp.c. Keep this object last on the link line.

	section	ffrtgwasm,code

	xdef	_FFRtgWasmImage
	xdef	_FFRtgWasmBytes

	cnop	0,4
_FFRtgWasmImage:
	incbin	"rtg.wasm"
_FFRtgWasmEnd:

	cnop	0,4
_FFRtgWasmBytes:
	dc.l	_FFRtgWasmEnd-_FFRtgWasmImage
