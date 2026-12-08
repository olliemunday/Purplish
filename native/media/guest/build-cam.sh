#!/bin/sh
# Builds the iOS 6 guest camera plugin (purplishcam.c) and writes it as a C array to <out.inc> for kern/seed.cpp.
set -e
here=$(cd "$(dirname "$0")" && pwd)
out=${1:?usage: build-cam.sh <out.inc>}
t=$(mktemp -d)
trap 'rm -rf "$t"' EXIT
xcrun -sdk iphoneos clang -target armv7-apple-ios6.0 -isysroot /dev/null -Os -fno-stack-protector -fno-builtin -fvisibility=hidden \
  -nostdlib -dynamiclib -Wall -Wno-unused-function -install_name /System/Library/MediaCapture/H1ISP.mediacapture \
  "$here/purplishcam.c" -L"$here" -lSystem -o "$t/purplishcam.dylib"
python3 -I "$here/fixup.py" inc "$t/purplishcam.dylib" "$out" kPurplishCam
