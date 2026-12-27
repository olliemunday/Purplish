#!/usr/bin/env bash
# Builds sysbench, an ARMv7 iOS program that times what guests ask of the core: system calls, messages, semaphores,
# threads, files, memory. No iOS SDK needed. About 10 s a run; the first process (no launchd), so no boot.
#   tools/sysbench/build.sh <out dir>      then put <out dir>/sysbench in an overlay's /usr/local/bin and run
#   ios-user --root ... --overlay ... --profile ios6.1.4:n41ap --net off --headless /usr/local/bin/sysbench
# It prints "sysbench <operation> <best ns> <median ns>". Compare two logs: tools/sysbench/compare.py <a> <b>
set -e
[ $# = 1 ] || { echo "usage: $0 <out dir>" >&2; exit 2; }
here=$(cd "$(dirname "$0")" && pwd)
guest=$(cd "$here/../../apprt/ios/guest" && pwd)
mkdir -p "$1"
xcrun -sdk iphoneos clang -target armv7-apple-ios5.0 -isysroot /dev/null -nostdlib -O1 -fno-builtin \
    -fno-stack-protector -w -mno-thumb "$here/sysbench.c" "$guest/start.s" -L"$guest" -lSystem \
    -Wl,-undefined,dynamic_lookup -Wl,-e,start -o "$1/sysbench"
ldid -S "$1/sysbench"
