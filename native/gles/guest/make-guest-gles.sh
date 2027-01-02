#!/bin/bash
# The guest OpenGLES override the apps seed into iOS packages (fat armv6+armv7+arm64), built from this repo only:
# prebuilt/OpenGLES-armv6-armv7 (qemu-ios contrib/gles-public, GPL-2; sources in gles-public/, sha1
# cc7126e78c24b6d8a27b59e890683863cdeecd4c, see native/gles/README.md; changed in place since: the lock mark in
# it-gles/mbxshim.c's GLESPresentView, and fe_find's loop in fe_getString, whose code is at 0x3f00 of each slice; now sha1
# cf90258fb3c98cc6f8fb7b0f238b16ed7bbe1b2e) plus the arm64 slice from build-arm64.sh.
#
#   make-guest-gles.sh OUT     builds OUT when it is missing or older than its inputs; prints OUT
set -eu
HERE="$(cd "$(dirname "$0")" && pwd)"
OUT="$1"
BASE="$HERE/prebuilt/OpenGLES-armv6-armv7"
if [ -f "$OUT" ] && [ -z "$(find "$BASE" "$HERE/build-arm64.sh" "$HERE/gles-public" "$HERE/it-gles" -newer "$OUT" 2>/dev/null | head -1)" ]; then
    echo "$OUT"; exit 0
fi
bash "$HERE/build-arm64.sh" "$BASE" "$OUT" >&2
echo "$OUT"
