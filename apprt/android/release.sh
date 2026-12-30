#!/bin/bash
# The Android release: apprt/android/release.sh [--test-key] [--online] [out-dir]
#                                                        (default out-dir ~/Developer/purplish-release-<version>)
#   Purplish-<v>.apk             signed with the release key in signing/ (git ignores that folder)
#   Purplish-<v>-testkey.apk     --test-key: signed with this Mac's Android debug key, for trying it out
#
# Every part is brought up to date first: the libraries, the guest helpers, the core, then the app. The version is the
# iPhone app's (apprt/ios/Info.plist). BUILDING-ANDROID.md says what has to be installed and how to make the key.
#   --online   let Gradle download the app's libraries (the first build on a computer)
# Env: PURPLISH_ANDROID_SIGNING   the file that describes the key: storeFile (from that file's folder), storePassword,
#                                 keyAlias, keyPassword (default signing/android.properties)
#      PURPLISH_ANDROID_BUILD     folder for the app's build output (default ~/Developer/ios-android-release)
#      CORE_NAME                  the core is built in ~/Developer/ios-android-<name> (default release)
#      JOBS (4), PURPLISH_ANDROID_DEPS, PURPLISH_GUEST_PREBUILT, MODELS, FILAMENT, GRADLE: see tools/android-*.sh
set -euo pipefail
ROOT=$(cd "$(dirname "$0")/../.." && pwd)
key=release online= out=
while [ $# -gt 0 ]; do
    case "$1" in
        --test-key) key=test ;;
        --online) online=--online ;;
        -h | --help) sed -n '2,16p' "$0"; exit 0 ;;
        -*) echo "usage: release.sh [--test-key] [--online] [out-dir]" >&2; exit 2 ;;
        *) out=$1 ;;
    esac
    shift
done
[ -n "${ANDROID_HOME:-}" ] || { [ ! -f /Volumes/Android/env.sh ] || . /Volumes/Android/env.sh; }
: "${ANDROID_HOME:=}" "${ANDROID_NDK_HOME:=}" "${JAVA_HOME:=}" "${GRADLE_USER_HOME:=}"
export PURPLISH_ANDROID_SIGNING=${PURPLISH_ANDROID_SIGNING:-$ROOT/signing/android.properties}

# What is missing, all of it at once.
bad=0
need() { eval "$2" >/dev/null 2>&1 || { echo "missing: $1" >&2; bad=1; }; }
need "Android SDK platform 36 (ANDROID_HOME)" '[ -f "$ANDROID_HOME/platforms/android-36/android.jar" ]'
need "Android build tools 36.1.0 (ANDROID_HOME)" '[ -x "$ANDROID_HOME/build-tools/36.1.0/aapt2" ]'
need "Android NDK (ANDROID_NDK_HOME)" '[ -f "$ANDROID_NDK_HOME/build/cmake/android.toolchain.cmake" ]'
need "JDK 21 (JAVA_HOME)" '[ -x "$JAVA_HOME/bin/javac" ]'
need "GRADLE_USER_HOME, a folder for Gradle's downloads" '[ -n "$GRADLE_USER_HOME" ]'
need "Gradle 9.9.4 (GRADLE)" '[ -x "${GRADLE:-/Volumes/Android/gradle-9.9.4/bin/gradle}" ]'
need "Filament 1.82.0 (FILAMENT)" '[ -f "${FILAMENT:-/Volumes/Android/filament-1.82.0}/filament-android-1.82.0.aar" ]'
need "Xcode's iPhone SDK" 'xcrun --sdk iphoneos --show-sdk-path'
for t in cmake ninja ldid python3; do need "$t" "command -v $t"; done
for p in boost nlohmann-json; do need "Homebrew's $p" "[ -d \"\$(brew --prefix $p)/include\" ]"; done
need "submodules and archives (tools/fetch-external-sources.sh)" \
    '[ -f "$ROOT/external-sources/dynarmic/CMakeLists.txt" ] && [ -f "$ROOT/external-sources/mbedtls/CMakeLists.txt" ] && ls "$ROOT"/external-sources/archives/ffmpeg-*.tar.xz'
if [ $key = release ]; then
    need "the release key ($PURPLISH_ANDROID_SIGNING), or use --test-key" '[ -f "$PURPLISH_ANDROID_SIGNING" ]'
else
    unset PURPLISH_ANDROID_SIGNING
fi
[ $bad = 0 ] || { echo "release.sh: see BUILDING-ANDROID.md" >&2; exit 1; }

V=$(plutil -extract CFBundleShortVersionString raw "$ROOT/apprt/ios/Info.plist")
CODE=$(plutil -extract CFBundleVersion raw "$ROOT/apprt/ios/Info.plist")
out=${out:-$HOME/Developer/purplish-release-$V}
mkdir -p "$out"; out=$(cd "$out" && pwd)
export JOBS=${JOBS:-4} CORE_NAME=${CORE_NAME:-release}
export PURPLISH_GUEST_PREBUILT=${PURPLISH_GUEST_PREBUILT:-$HOME/Developer/ios-linux-guest-prebuilt}
export PURPLISH_APP_OUT=${PURPLISH_ANDROID_BUILD:-$HOME/Developer/ios-android-release}

echo "== libraries (bzip2, SQLite, curl, FFmpeg)"
"$ROOT/tools/android-deps.sh"
echo "== guest helpers"
mkdir -p "$PURPLISH_APP_OUT"
"$ROOT/tools/prebuild-guest.sh" "$PURPLISH_GUEST_PREBUILT" >"$PURPLISH_APP_OUT/guest.log" 2>&1 ||
    { tail -20 "$PURPLISH_APP_OUT/guest.log" >&2; exit 1; }
echo "== core and app, $V ($CODE)"
"$ROOT/tools/android-app.sh" $online

echo "== check"
apk=$PURPLISH_APP_OUT/purplish.apk BT=$ANDROID_HOME/build-tools/36.1.0
info=$("$BT/aapt2" dump badging "$apk")
grep -q "versionCode='$CODE' versionName='$V'" <<<"$info" || { echo "release.sh: the APK is not $V ($CODE)" >&2; exit 1; }
! grep -q application-debuggable <<<"$info" || { echo "release.sh: the APK is a debug build" >&2; exit 1; }
"$BT/zipalign" -c -P 16 4 "$apk"
files=$(unzip -Z1 "$apk")
for f in lib/arm64-v8a/{libpurplish,libcorelaunch,libtoollaunch,libavcodec,libavutil}.so assets/guest/OpenGLES.guest \
         assets/legal/THIRD_PARTY_NOTICES.md assets/3d/studio_ibl.ktx; do
    grep -qx "$f" <<<"$files" || { echo "release.sh: the APK has no $f" >&2; exit 1; }
done
cert=$("$BT/apksigner" verify --print-certs "$apk" | sed -n 's/^.*certificate DN: //p;s/^.*certificate SHA-256 digest: /SHA-256 /p')
if [ $key = release ]; then
    ! grep -q 'CN=Android Debug' <<<"$cert" || { echo "release.sh: signed with the debug key" >&2; exit 1; }
    to=$out/Purplish-$V.apk
else
    to=$out/Purplish-$V-testkey.apk
fi
cp "$apk" "$to"
echo "$to ($(du -h "$to" | cut -f1 | tr -d ' '))"
echo "$cert"
shasum -a 256 "$to"
