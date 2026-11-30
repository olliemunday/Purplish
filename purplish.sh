#!/bin/bash
# Build and run the macOS emulator.
#   ./purplish.sh build [cmake args]   e.g. -DIOS_USER_GLES=OFF
#   ./purplish.sh run <ios-user args>  e.g. --root <rootfs> --devicetree <DeviceTree.bin> --profile ios6.1.3
# Needs cmake, ninja, Xcode clang, Boost headers (brew install boost), Homebrew glib (GLES),
# and dynarmic in external-sources/dynarmic with its submodules initialised.
set -euo pipefail
ROOT="$(cd "$(dirname "$0")" && pwd)"
BUILD="${BUILD_DIR:-$ROOT/build}"

case "${1:-}" in
  build)
    shift
    cmake -S "$ROOT/native" -B "$BUILD" -G Ninja -DCMAKE_BUILD_TYPE=Release "$@"
    ninja -C "$BUILD" ios-user
    ;;
  run)
    shift
    exec "$BUILD/ios-user" "$@"
    ;;
  *)
    echo "usage: $0 build [cmake args] | run <ios-user args>" >&2
    exit 1
    ;;
esac
