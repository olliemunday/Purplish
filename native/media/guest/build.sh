#!/bin/sh
# Builds the guest video decoder plugin (purplishvd.c) and writes it as a C array to <out.inc> for kern/seed.cpp.
# armv6, for iPhone OS 1.x-3.x (armv7 devices run it too). ld no longer links armv6, so the object is compiled for
# armv6, marked armv7, linked as an armv7 dylib and fixed up after (fixup.py): cpusubtype armv6, LC_DYLD_INFO_ONLY
# made optional (old dyld binds from the classic symbol tables), lazy pointers made non-lazy (bound at load, so the
# stub helper's dyld_stub_binder, defined in stub.s, is never reached). r9 is the thread pointer there: -ffixed-r9.
set -e
here=$(cd "$(dirname "$0")" && pwd)
out=${1:?usage: build.sh <out.inc>}
t=$(mktemp -d)
trap 'rm -rf "$t"' EXIT
xcrun -sdk iphoneos clang -target armv6-apple-ios3.0 -isysroot /dev/null -mno-thumb -ffixed-r9 -Os -fno-stack-protector \
  -fno-builtin -Wall -Wno-unused-function -c "$here/purplishvd.c" -o "$t/vd.o"
xcrun -sdk iphoneos clang -target armv6-apple-ios3.0 -c "$here/stub.s" -o "$t/stub.o"
python3 -I "$here/fixup.py" obj "$t/vd.o" "$t/stub.o"
xcrun -sdk iphoneos clang -target armv7-apple-ios5.0 -isysroot /dev/null -nostdlib -dynamiclib \
  -install_name /usr/lib/purplish/purplishvd.dylib "$t/vd.o" "$t/stub.o" -L"$here" -lSystem -o "$t/purplishvd.dylib"
python3 -I "$here/fixup.py" bin "$t/purplishvd.dylib"
python3 -I "$here/fixup.py" inc "$t/purplishvd.dylib" "$out"
