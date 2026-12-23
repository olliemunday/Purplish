#!/bin/sh
# UNBUILT / UNTESTED: written without an Android SDK, emulator or Gradle on the machine.
# Builds the rulecheck APK, installs it on the connected device or running emulator, launches it and saves the log.
#
# Needs: ANDROID_HOME pointing at an SDK (platform 35, platform-tools, NDK 28.2, CMake 3.22.1), JDK 17+, and
# `gradle` 8.11.1+ on PATH (or app/gradlew). Start the emulator first; pick one of several with ANDROID_SERIAL.
# Usage: ./run-emulator.sh [threads]
set -eu
cd "$(dirname "$0")"
THREADS=${1:-1000}
: "${ANDROID_HOME:?set ANDROID_HOME to the Android SDK}"
ADB="$ANDROID_HOME/platform-tools/adb"
PKG=org.purplish.rulecheck

if [ -x app/gradlew ]; then GRADLE="$PWD/app/gradlew"; else GRADLE=gradle; fi
"$GRADLE" -p app assembleDebug
APK=$(find app/build/outputs/apk/debug -name '*.apk' | head -n 1)

"$ADB" wait-for-device
"$ADB" install -r "$APK"
"$ADB" shell am force-stop $PKG
"$ADB" logcat -c
"$ADB" shell am start -W -n $PKG/.MainActivity --ei threads "$THREADS"

i=0
until "$ADB" logcat -d -v raw -s rulecheck:I | grep -q '^rulecheck DONE'; do
    i=$((i + 1))
    if [ $i -gt 300 ]; then
        echo "no 'rulecheck DONE' after 5 minutes; last lines and any crash:" >&2
        "$ADB" logcat -d -v raw -s rulecheck:I | tail -n 5 >&2
        "$ADB" logcat -d -b crash | tail -n 40 >&2
        exit 1
    fi
    sleep 1
done

OUT="results-$("$ADB" shell getprop ro.build.version.sdk | tr -d '\r')-$("$ADB" shell getconf PAGE_SIZE | tr -d '\r').txt"
{
    echo "# $("$ADB" shell getprop ro.product.model | tr -d '\r'), $("$ADB" shell getprop ro.build.fingerprint | tr -d '\r')"
    "$ADB" logcat -d -v raw -s rulecheck:I
} > "$OUT"
cat "$OUT"
echo "saved $PWD/$OUT"
