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
# iOS 9 (arm64, iPhone 6s): the H6ISP stand-in. current_version 9999 so dyld prefers it over the shared-cache copy.
xcrun -sdk iphoneos clang -target arm64-apple-ios9.0 -isysroot /dev/null -Os -fno-stack-protector -fno-builtin -fvisibility=hidden \
  -nostdlib -dynamiclib -Wall -Wno-unused-function -DCAM_ISP=6 -current_version 9999 -compatibility_version 1.0.0 \
  -install_name /System/Library/MediaCapture/H6ISP.mediacapture \
  "$here/purplishcam.c" -L"$here" -lSystem -o "$t/purplishcam9.dylib"
python3 -I "$here/fixup.py" inc "$t/purplishcam9.dylib" "$t/cam9.inc" kPurplishCam9
tail -n +2 "$t/cam9.inc" >> "$out"
