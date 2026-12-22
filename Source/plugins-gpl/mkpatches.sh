#!/bin/sh
# Regenerate the FastForward patches against the pristine upstream
# sources (host tool; run from Source/plugins-gpl after any change to a
# vendored tree). The pristine trees live in FastForward/upstream/
# (never edit them); see upstream/README.md for what each one is.
#
# Each patch is written next to its vendored tree as FASTFORWARD.patch,
# with both sides named <name>/<file>, so applying it with
#   patch -p1 -d <copy of the upstream tree>
# reproduces the vendored copy exactly. Upstream files that were not
# vendored (build files, docs, ...) are left out of the comparison.
UPSTREAM=${UPSTREAM:-../../upstream}
X='--exclude=*.o --exclude=*.lnk --exclude=*.q --exclude=*.q.* --exclude=*.gst --exclude=FASTFORWARD.patch --exclude=FASTFORWARD_CHANGES.md'

tmp=$(mktemp -d)
TAB=$(printf '\t')
out=""

# mkpatch NAME VENDORED_DIR UPSTREAM_PATH...
#   Copies each UPSTREAM_PATH (a directory given as dir/. or a file)
#   into a scratch tree NAME, drops files the vendored copy does not
#   have, and diffs the two.
mkpatch() {
    name=$1
    vend=$2
    shift 2
    mkdir "$tmp/$name"
    for src in "$@"; do
        cp -R "$src" "$tmp/$name/" 2>/dev/null
    done
    vabs=$(cd "$vend" && pwd)
    ( cd "$tmp/$name" && find . -type f | while read -r f; do
        [ -e "$vabs/$f" ] || rm "$f"
      done )
    # The timestamps diff writes on the ---/+++ lines are dropped, so a
    # rerun only changes a patch when the code changes.
    ( cd "$tmp" && diff -ruN $X "$name" "$vabs" ) |
        sed -e "s|$vabs|$name|g" -e "s/^\(--- [^$TAB]*\)$TAB.*$/\1/" \
            -e "s/^\(+++ [^$TAB]*\)$TAB.*$/\1/" > "$vend/FASTFORWARD.patch"
    out="$out $vend/FASTFORWARD.patch"
}

# FAAD2 2.7: libfaad plus the two public headers and the licence
# (COPYING, with Nero AG's terms), laid out as vendored.
mkpatch faad2 faad2 "$UPSTREAM/faad2-2.7/libfaad/." \
    "$UPSTREAM/faad2-2.7/include/neaacdec.h" \
    "$UPSTREAM/faad2-2.7/include/faad.h" \
    "$UPSTREAM/faad2-2.7/COPYING"
# xvidcore 1.2.2: src/ plus the licence.
mkpatch xvid xvid "$UPSTREAM/xvidcore-1.2.2/src/." \
    "$UPSTREAM/xvidcore-1.2.2/LICENSE"
# a52dec 0.7.4: liba52/ plus the public headers and COPYING.
mkpatch a52dec a52dec "$UPSTREAM/a52dec-0.7.4/liba52/." \
    "$UPSTREAM/a52dec-0.7.4/include/." \
    "$UPSTREAM/a52dec-0.7.4/COPYING"
# MSSG mpeg2decode 1.2.
mkpatch mpegdec ../plugins/mpegdec "$UPSTREAM/mssg-mpeg2dec-1.2/."
# RAPlay RealAudio 14.4/28.8 decoder cores.
mkpatch raplay ../plugins/raplay "$UPSTREAM/raplay/src/."
# Tremor as shipped with VorbisPlayer.
mkpatch tremor ../3rdparty/tremor "$UPSTREAM/tremor-vorbisplayer/."
# Android libavc (H.264 decoder): common/ and decoder/ plus LICENSE/NOTICE.
mkpatch libavc ../3rdparty/libavc "$UPSTREAM/libavc/."
# libopus 1.3.1 (decoder only), flattened: celt/, silk/, silk/fixed/,
# src/ and include/ all land in one folder, plus COPYING.
mkpatch libopus ../3rdparty/libopus "$UPSTREAM/opus-1.3.1/celt/." \
    "$UPSTREAM/opus-1.3.1/silk/." "$UPSTREAM/opus-1.3.1/silk/fixed/." \
    "$UPSTREAM/opus-1.3.1/src/." "$UPSTREAM/opus-1.3.1/include/." \
    "$UPSTREAM/opus-1.3.1/COPYING"
# libFLAC 1.3.4: src/libFLAC and include/FLAC, flattened into one
# directory, plus COPYING.Xiph.
mkpatch libFLAC ../3rdparty/libFLAC "$UPSTREAM/flac-1.3.4/src/libFLAC/." \
    "$UPSTREAM/flac-1.3.4/include/FLAC/." \
    "$UPSTREAM/flac-1.3.4/COPYING.Xiph"
# Rockbox libwma (commit 55ab13a2): codecs/{libwma,lib,libasf} subset
# plus COPYING, directory layout kept.
mkpatch libwma libwma "$UPSTREAM/rockbox-libwma/."

rm -rf "$tmp"
wc -l $out
