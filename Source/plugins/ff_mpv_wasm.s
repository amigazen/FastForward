; ff_mpv_wasm.s - the MSSG MPEG-1/2 video Wasm kernel, embedded in
; wasm/mpegvideo.codec. Assembled with vasmm68k_mot.
;
; mpv.wasm comes from Source/wasm/Makefile.host, normally built by
; Source/tools/build-wasm-on-linux.sh, which puts it in Source/wasm/ (and,
; if the build host has vasm, assembles this file there too). The
; smakefile assembles it with -I/wasm so the incbin finds the module.
;
; As plugins/ff_avc_wasm.s: the image goes in a code section, not data;
; the bytes are only read, and mpegvideo_warp.c references them __far
; (32-bit absolute), so no small-data base or merged data hunk is
; involved. Keep this object last on the link line.

	section	ffmpvwasm,code

	xdef	_FFMpvWasmImage
	xdef	_FFMpvWasmBytes

	cnop	0,4
_FFMpvWasmImage:
	incbin	"mpv.wasm"
_FFMpvWasmEnd:

	cnop	0,4
_FFMpvWasmBytes:
	dc.l	_FFMpvWasmEnd-_FFMpvWasmImage
