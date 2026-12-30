#!/bin/bash
# Builds and runs the file manager test (guestfs_test.cpp): kern/guestfs.cpp + kern/vfs.cpp on a made-up rootfs.
set -euo pipefail
N="$(cd "$(dirname "$0")/../.." && pwd)"
OUT="${TMPDIR:-/tmp}/guestfs-test-build"
mkdir -p "$OUT"
xcrun clang++ -std=c++20 -O1 -I"$N" "$N/tools/guestfs/guestfs_test.cpp" "$N/kern/guestfs.cpp" "$N/kern/vfs.cpp" \
  "$N/kern/guest_files.cpp" "$N/plat/darwin/plist.cpp" -framework CoreFoundation "$N/profile/profile.cpp" -o "$OUT/guestfs_test"
"$OUT/guestfs_test"
