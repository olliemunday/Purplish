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
# iPhone OS 1/2 (armv6, pre-LC_DYLD_INFO dyld): <name>.armv6. ld no longer links armv6, so armv6 objects are linked
# as armv7 and fixed up after (armv6fix.py). r9 is reserved there (the thread pointer): -ffixed-r9.
o6=$(mktemp -d)
xcrun -sdk iphoneos clang -target armv6-apple-ios3.0 -c "$here/start6.s" -o "$o6/start.o"
for t in appinstalld syslogd-wrap; do
  xcrun -sdk iphoneos clang -target armv6-apple-ios3.0 -isysroot /dev/null -mno-thumb -ffixed-r9 -O1 -w -fblocks \
    -fno-stack-protector -c "$here/$t.c" -o "$o6/$t.o"
  python3 "$here/armv6fix.py" obj "$o6/$t.o" "$o6/start.o"
  xcrun -sdk iphoneos clang -target armv7-apple-ios5.0 -isysroot /dev/null -nostdlib -Wl,-no_pie \
    "$o6/$t.o" "$o6/start.o" -L"$here" -lSystem -lobjc -Wl,-e,start -o "$out/$t.armv6"
  python3 "$here/armv6fix.py" bin "$out/$t.armv6"
done
rm -r "$o6"
# appcompat.dylib: per-app fixes, inserted into user apps (see appcompat.c)
xcrun -sdk iphoneos clang -target armv7-apple-ios5.0 -isysroot /dev/null -nostdlib -mno-thumb -O1 -w -dynamiclib \
  -install_name /usr/lib/purplish/appcompat.dylib "$here/appcompat.c" -L"$here" -lSystem -lobjc -o "$out/appcompat.dylib"
command -v ldid >/dev/null || { echo "build.sh: ldid not found (brew install ldid): appinstalld needs its entitlement" >&2; exit 1; }
ldid -S"$here/appinstalld.entitlements" "$out/appinstalld"
ldid -S "$out/appcompat.dylib"
