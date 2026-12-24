#!/bin/bash
# The core for Android (arm64, API 30, 16 KB aligned), built on the Mac with the NDK.
#
#   tools/android-core.sh [-n <name>] [-D...] [target ...]     into ~/Developer/ios-android-<name> (default "core")
#
# Targets (default: all three): ios-user (a program for adb shell), libpurplish.so (for the app, exports only
# purplish_core_main: native/plat/android/entry.h) and purplish (the package tool).
# Needs: the NDK (/Volumes/Android/env.sh), Homebrew's cmake, ninja, boost and nlohmann-json (headers only).
# Env: ANDROID_NDK_HOME, JOBS (4), PURPLISH_GUEST_PREBUILT (tools/prebuild-guest.sh), BOOST_INCLUDE_DIR.
# Libraries the NDK lacks are stand-ins unless given: -DPURPLISH_CURL_DIR=, _FFMPEG_DIR, _SQLITE_DIR, _BZIP2_DIR
# (native/cmake/android.cmake).
set -euo pipefail

ROOT=$(cd "$(dirname "$0")/.." && pwd)
NAME=core
ARGS=()
TARGETS=()
while [ $# -gt 0 ]; do
    case $1 in
    -n) NAME=$2; shift ;;
    -h | --help) sed -n '2,12p' "$0"; exit 0 ;;
    -D*) ARGS+=("$1") ;;
    libpurplish.so) TARGETS+=(purplish_core) ;;
    -*) echo "unknown option $1" >&2; exit 2 ;;
    *) TARGETS+=("$1") ;;
    esac
    shift
done
[ ${#TARGETS[@]} -gt 0 ] || TARGETS=(ios-user purplish_core purplish)

if [ -z "${ANDROID_NDK_HOME:-}" ] && [ -f /Volumes/Android/env.sh ]; then
    set +u; . /Volumes/Android/env.sh >/dev/null; set -u
fi
[ -d "${ANDROID_NDK_HOME:-/nonexistent}" ] || { echo "no Android NDK (ANDROID_NDK_HOME)" >&2; exit 1; }

B="$HOME/Developer/ios-android-$NAME"
PREBUILT=${PURPLISH_GUEST_PREBUILT:-$HOME/Developer/ios-linux-guest-prebuilt}
[ -f "$PREBUILT/inc/purplishvd.inc" ] && ARGS=("-DIOS_USER_GUEST_PREBUILT=$PREBUILT" ${ARGS[@]+"${ARGS[@]}"})

cmake -S "$ROOT/native" -B "$B" -G Ninja -DCMAKE_EXPORT_COMPILE_COMMANDS=ON \
    -DCMAKE_TOOLCHAIN_FILE="$ANDROID_NDK_HOME/build/cmake/android.toolchain.cmake" \
    -DANDROID_ABI=arm64-v8a -DANDROID_PLATFORM=android-30 -DANDROID_STL=c++_static -DCMAKE_BUILD_TYPE=Release \
    -DBoost_INCLUDE_DIR="${BOOST_INCLUDE_DIR:-$(brew --prefix boost)/include}" -DCMAKE_POLICY_DEFAULT_CMP0167=OLD \
    -DNLOHMANN_DIR="$(brew --prefix nlohmann-json)/include/nlohmann" \
    -DIOS_USER_SOFTMEM=ON -DIOS_USER_DUAL_MAP=ON -DIOS_USER_GLES_MINIGLIB=ON ${ARGS[@]+"${ARGS[@]}"} >/dev/null
ninja -C "$B" -j"${JOBS:-4}" "${TARGETS[@]}"
