#!/bin/bash
# Builds the Android app (org.purplish.app) with the SDK's own tools, without Gradle.
#
#   source /Volumes/Android/env.sh
#   apprt/android/build.sh                              with the stand-in core (dummy/)
#   apprt/android/build.sh --core <libpurplish.so>      with the real core (tools/android-core.sh)
#
# Env: PURPLISH_GUEST_PREBUILT (default ~/Developer/ios-linux-guest-prebuilt, from tools/prebuild-guest.sh;
# its guest/ folder goes into the APK as assets, for installing apps in the guest), OUT (default ~/Developer/ios-android-app). The APK is $OUT/purplish.apk. KEYSTORE (default
# $ANDROID_USER_HOME/debug.keystore, the usual Android debug key, made if missing) signs it: the device
# refuses an update signed with another key, and uninstalling the app deletes its firmware.
# Sources are laid out as Gradle expects them (src/main/...).
set -euo pipefail
here=$(cd "$(dirname "$0")" && pwd)
native=$(cd "$here/../../native" && pwd)
OUT=${OUT:-$HOME/Developer/ios-android-app}
core=
while [ $# -gt 0 ]; do
    case "$1" in
        --core) core=${2:?--core needs a path}; shift 2 ;;
        *) echo "usage: build.sh [--core <libpurplish.so>]" >&2; exit 2 ;;
    esac
done
: "${ANDROID_HOME:?source the Android env.sh first}" "${ANDROID_NDK_HOME:?}" "${JAVA_HOME:?}"
BT="$ANDROID_HOME/build-tools/36.1.0" JAR="$ANDROID_HOME/platforms/android-36/android.jar"
NDK="$ANDROID_NDK_HOME/toolchains/llvm/prebuilt/darwin-x86_64"
CC="$NDK/bin/aarch64-linux-android30-clang" CXX="$NDK/bin/aarch64-linux-android30-clang++"
PATH="$JAVA_HOME/bin:$PATH"
[ -z "$core" ] || [ -f "$core" ] || { echo "no such file: $core" >&2; exit 2; }

B="$OUT/build" L="$OUT/build/apk/lib/arm64-v8a"
rm -rf "${B:?}"
mkdir -p "$L" "$B/classes" "$B/dex" "$B/obj"
so=(-shared -fPIC -O2 -g0 -Wall -Wl,-z,max-page-size=16384 -Wl,--exclude-libs,ALL -Wl,--no-undefined)

"$CC" "${so[@]}" -Wextra -fvisibility=hidden -s -I"$native" "$here/src/main/cpp/launcher.c" -o "$L/libcorelaunch.so" \
    -llog -ldl -landroid
"$CC" "${so[@]}" -Wextra -fvisibility=hidden -D_GNU_SOURCE -s "$here/src/main/cpp/toollaunch.c" -o "$L/libtoollaunch.so" -llog -ldl
if [ -n "$core" ]; then
    "$NDK/bin/llvm-strip" --strip-unneeded -o "$L/libpurplish.so" "$core"
    # The FFmpeg libraries are shared (LGPL). tools/android-core.sh copies them next to the core; the ones the
    # core needs go beside it in the APK, where its $ORIGIN runpath looks.
    for lib in $("$NDK/bin/llvm-readelf" -d "$core" | sed -n 's/.*(NEEDED).*\[\(libav[a-z]*\.so\)\].*/\1/p'); do
        dep="$(dirname "$core")/$lib"
        [ -f "$dep" ] || { echo "the core needs $lib, and there is no $dep (tools/android-core.sh copies it)" >&2; exit 1; }
        "$NDK/bin/llvm-strip" --strip-unneeded -o "$L/$lib" "$dep"
    done
else
    "$CC" -c -fPIC -O2 -Wall -fvisibility=hidden "$here/dummy/probe.c" -o "$B/obj/probe.o"
    "$CXX" "${so[@]}" -std=c++20 -fvisibility=hidden -static-libstdc++ -s -I"$native" -I"$native/plat/linux/compat" \
        "$here/dummy/dummy.cpp" "$native/host/api.cpp" "$native/plat/linux/kqueue.cpp" "$B/obj/probe.o" \
        -o "$L/libpurplish.so" -llog -landroid
fi
mkdir -p "$B/assets"
"$here/../../tools/android-3d.sh" "$B/assets/3d" "$B/filament" "$L"   # Filament's libraries, and what the 3D view shows
if "$NDK/bin/llvm-readelf" -d "$L/libpurplish.so" | grep -q 'libc++_shared\.so'; then
    cp "$NDK/sysroot/usr/lib/aarch64-linux-android/libc++_shared.so" "$L/"
fi
"$NDK/bin/llvm-nm" -D --defined-only "$L/libpurplish.so" | grep -q ' T purplish_core_main$' ||
    { echo "libpurplish.so does not export purplish_core_main" >&2; exit 1; }
for f in "$L"/*.so; do   # 16 KB page devices load segments aligned to 16 KB only
    "$NDK/bin/llvm-readelf" -lW "$f" | awk -v f="${f##*/}" '
        $1 == "LOAD" && $NF != "0x4000" && $NF != "0x10000" { print f ": LOAD segment aligned " $NF; bad = 1 }
        END { exit bad }' >&2
done

mkdir -p "$B/aidl"
(cd "$here/src/main/aidl" && find org -name '*.aidl') | while IFS= read -r f; do   # one at a time: a second name is its output
    "$BT/aidl" -I"$here/src/main/aidl" -p"$ANDROID_HOME/platforms/android-36/framework.aidl" -o"$B/aidl" \
        "$here/src/main/aidl/$f"
done
find "$here/src/main/java" "$B/aidl" -name '*.java' -print0 |
    xargs -0 javac -Xlint:all -Xlint:-options --release 11 -classpath "$JAR" -d "$B/classes"
(cd "$B/classes" && find . -name '*.class' -print0 | xargs -0 "$BT/d8" --min-api 30 --lib "$JAR" --output "$B/dex")
GUEST=${PURPLISH_GUEST_PREBUILT:-$HOME/Developer/ios-linux-guest-prebuilt}/guest
mkdir -p "$B/assets/legal"   # Settings > About
mkdir -p "$B/assets/boot"    # the Apple logo on the phone while iOS starts or is restored
cp "$here"/../../ui/{boot.jpeg,boot7.png} "$B/assets/boot/"
cp "$native"/../{THIRD_PARTY_NOTICES.md,LICENSE,native/gles/vendor/COPYING,legal/*.txt} "$B/assets/legal/"
if [ -d "$GUEST" ]; then
    mkdir -p "$B/assets/guest"
    cp "$GUEST"/* "$B/assets/guest/"
    cp "$native"/tools/ios6/GSCapabilities*.plist "$B/assets/guest/"   # the package tool needs them for iOS 5 and 6
    (cd "$B/assets/guest" && shasum -a 256 -- *) >"$B/assets/guest.stamp"   # the app unpacks again when this differs
else
    echo "no guest helpers at $GUEST: the APK has none (tools/prebuild-guest.sh makes them)" >&2
fi
version() { plutil -extract "$1" raw "$here/../ios/Info.plist"; }   # one version for every Purplish app
"$BT/aapt2" link -o "$B/unsigned.apk" --manifest "$here/src/main/AndroidManifest.xml" -I "$JAR" -A "$B/assets" \
    --min-sdk-version 30 --target-sdk-version 36 --debug-mode \
    --version-code "$(version CFBundleVersion)" --version-name "$(version CFBundleShortVersionString)"
(cd "$B/dex" && zip -q "$B/unsigned.apk" classes*.dex)
(cd "$B/apk" && zip -q -0 -r "$B/unsigned.apk" lib)   # stored, so that either extractNativeLibs setting loads
"$BT/zipalign" -f -P 16 4 "$B/unsigned.apk" "$B/aligned.apk"
"$BT/zipalign" -c -P 16 4 "$B/aligned.apk"
KEYSTORE=${KEYSTORE:-${ANDROID_USER_HOME:-$HOME/.android}/debug.keystore}
if [ ! -f "$KEYSTORE" ]; then
    mkdir -p "$(dirname "$KEYSTORE")"
    keytool -genkeypair -keystore "$KEYSTORE" -storepass android -keypass android -alias androiddebugkey \
        -keyalg RSA -keysize 2048 -validity 10000 -dname "CN=Android Debug,O=Android,C=US" >/dev/null 2>&1
fi
"$BT/apksigner" sign --ks "$KEYSTORE" --ks-key-alias androiddebugkey --ks-pass pass:android \
    --out "$OUT/purplish.apk" "$B/aligned.apk"
echo "$OUT/purplish.apk ($(du -h "$OUT/purplish.apk" | cut -f1 | tr -d ' '), core: ${core:-dummy})"
