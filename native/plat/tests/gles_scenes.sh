#!/usr/bin/env bash
# gles_scenes.sh <gles_scenes> <data dir> <empty work dir>: draws the scenes and compares them with the Mac's
# (data/gles_scenes.mac.tar.gz). The ES 1.1 scenes go through the layer of gles/src/es1_*.cpp.
# Allowed: the last step of a 5 or 6 bit colour (8), and 4 for the ES 1.1 scenes, all 8 bit.
# New or changed scenes: on a Mac, "gles_scenes <dir>", then tar and gzip that folder's *.pix as the reference.
set -eu
scenes=$1 data=$2 work=$3
mkdir -p "$work/mac" "$work/here"
tar -xzf "$data/gles_scenes.mac.tar.gz" -C "$work/mac"
PURPLISH_GL_ES1=${PURPLISH_GL_ES1:-layer} "$scenes" "$work/here"
"$scenes" --compare "$work/mac" "$work/here" | tee "$work/table"
awk -v want="$(ls "$work/mac" | wc -l)" '
    NR == 1 { next }
    { n++; limit = $1 ~ /^es1_/ ? 4 : 8 }
    NF != 5 || $3 !~ /^[0-9]+$/ || $3 > limit { print "FAIL " $0; bad = 1 }
    END { if (n != want) { print "FAIL " n " scenes compared, not " want; bad = 1 } exit bad }' "$work/table"
