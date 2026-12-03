#!/bin/sh
# Builds the guest helpers for IPA installs (armv7, iOS 5.0 target = LC_UNIXTHREAD, stub libSystem; no iOS SDK needed)
# into <out>: appinstalld (signed with installd's allowedSPI entitlement, needs ldid), syslogd-wrap and appcompat.dylib.
set -e
here=$(cd "$(dirname "$0")" && pwd)
out=${1:?usage: build.sh <out dir>}
mkdir -p "$out"
for t in appinstalld syslogd-wrap; do
  xcrun -sdk iphoneos clang -target armv7-apple-ios5.0 -isysroot /dev/null -nostdlib -mno-thumb -O1 -w -fblocks \
    "$here/$t.c" "$here/start.s" -L"$here" -lSystem -lobjc -Wl,-e,start -o "$out/$t"
done
# appcompat.dylib: per-app fixes, inserted into user apps (see appcompat.c)
xcrun -sdk iphoneos clang -target armv7-apple-ios5.0 -isysroot /dev/null -nostdlib -mno-thumb -O1 -w -dynamiclib \
  -install_name /usr/lib/purplish/appcompat.dylib "$here/appcompat.c" -L"$here" -lSystem -lobjc -o "$out/appcompat.dylib"
command -v ldid >/dev/null || { echo "build.sh: ldid not found (brew install ldid): appinstalld needs its entitlement" >&2; exit 1; }
ldid -S"$here/appinstalld.entitlements" "$out/appinstalld"
ldid -S "$out/appcompat.dylib"
