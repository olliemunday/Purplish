#!/bin/bash
# The core for Android (arm64, API 30, 16 KB aligned), built on the Mac with the NDK.
#
#   tools/android-core.sh [-n <name>] [-D...] [target ...]     into ~/Developer/ios-android-<name> (default "core")
#
# Targets (default: all three): ios-user (a program for adb shell), libpurplish.so (for the app; it exports
# purplish_core_main, purplish_core_network_changed and purplish_tool_main: native/plat/android/entry.h) and purplish
# (the package tool).
# Needs: the NDK (/Volumes/Android/env.sh), Homebrew's cmake, ninja, boost and nlohmann-json (headers only).
# Env: ANDROID_NDK_HOME, JOBS (4), PURPLISH_GUEST_PREBUILT (tools/prebuild-guest.sh), BOOST_INCLUDE_DIR,
#      PURPLISH_ANDROID_DEPS (~/Developer/ios-android-deps).
# curl, FFmpeg, SQLite and bzip2, which the NDK lacks, are those of tools/android-deps.sh when they are there, else
# stand-ins (native/cmake/android.cmake); -DPURPLISH_CURL_DIR=, _FFMPEG_DIR, _SQLITE_DIR, _BZIP2_DIR override. The
# FFmpeg libraries are copied next to what is built: ios-user and libpurplish.so need libavcodec.so and libavutil.so.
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

DEPS=${PURPLISH_ANDROID_DEPS:-$HOME/Developer/ios-android-deps}
DEPARGS=()
use_dep() {   # use_dep <NAME> <file in the prefix> [more -D...]: sets PURPLISH_<NAME>_DIR, empty without the file
    local name=$1 file=$2
    shift 2
    if [ -f "$DEPS/lib/$file" ]; then
        DEPARGS+=("-DPURPLISH_${name}_DIR=$DEPS" "$@")
    else
        DEPARGS+=("-DPURPLISH_${name}_DIR=")
        echo "android-core: no $DEPS/lib/$file (tools/android-deps.sh): a stand-in" >&2
    fi
}
use_dep CURL libcurl.a
use_dep FFMPEG libavcodec.so
use_dep SQLITE libsqlite3.a -DIOS_USER_ROOTCA=ON
use_dep BZIP2 libbz2.a
ARGS=("${DEPARGS[@]}" ${ARGS[@]+"${ARGS[@]}"})

cmake -S "$ROOT/native" -B "$B" -G Ninja -DCMAKE_EXPORT_COMPILE_COMMANDS=ON \
    -DCMAKE_TOOLCHAIN_FILE="$ANDROID_NDK_HOME/build/cmake/android.toolchain.cmake" \
    -DANDROID_ABI=arm64-v8a -DANDROID_PLATFORM=android-30 -DANDROID_STL=c++_static -DCMAKE_BUILD_TYPE=Release \
    -DBoost_INCLUDE_DIR="${BOOST_INCLUDE_DIR:-$(brew --prefix boost)/include}" -DCMAKE_POLICY_DEFAULT_CMP0167=OLD \
    -DNLOHMANN_DIR="$(brew --prefix nlohmann-json)/include/nlohmann" \
    -DIOS_USER_SOFTMEM=ON -DIOS_USER_DUAL_MAP=ON -DIOS_USER_GLES_MINIGLIB=ON ${ARGS[@]+"${ARGS[@]}"} >/dev/null
ninja -C "$B" -j"${JOBS:-4}" "${TARGETS[@]}"
# the shared libraries the programs load, from the prefix this build was configured with
ffmpeg=$(sed -n 's/^PURPLISH_FFMPEG_DIR:[A-Z]*=//p' "$B/CMakeCache.txt")
[ -z "$ffmpeg" ] || cp "$ffmpeg/lib/libavcodec.so" "$ffmpeg/lib/libavutil.so" "$B/"
