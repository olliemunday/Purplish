#!/bin/bash
# The Android app as a signed APK, in one command:
#
#   source /Volumes/Android/env.sh
#   tools/android-app.sh                                 builds the core (tools/android-core.sh) and the app
#   tools/android-app.sh --core <libpurplish.so>         with a core already built
#   tools/android-app.sh --dummy                         with the stand-in core (apprt/android/dummy)
#   ... --debug                                          the debug build: the stand-in screens (--es fake <name>)
#   ... --online                                         Gradle may download the app's libraries (the first build)
#
# Everything it writes is under PURPLISH_APP_OUT (default ~/Developer/ios-android-apk), outside the repository; the
# APK is purplish.apk there, or purplish-debug.apk. The native parts (launchers, core, guest helpers) are put together
# by apprt/android/build.sh into native/build there, and Gradle takes them from that folder. Gradle runs offline unless told otherwise.
# Env: PURPLISH_APP_OUT, CORE_NAME (the core is built in ~/Developer/ios-android-<name>, default core), JOBS (3),
# GRADLE (default /Volumes/Android/gradle-9.9.4/bin/gradle), KEYSTORE (default the Android debug key, which build.sh
# signs with too: an update signed with another key cannot be installed without deleting the app's firmware),
# PURPLISH_ANDROID_SIGNING (a release build's own key: BUILDING-ANDROID.md), PURPLISH_GUEST_PREBUILT (see build.sh).
# The release, checked and named: apprt/android/release.sh.
set -euo pipefail
ROOT=$(cd "$(dirname "$0")/.." && pwd)
core= dummy= offline=--offline variant=Release apk=purplish.apk
while [ $# -gt 0 ]; do
    case "$1" in
        --core) core=${2:?--core needs a path}; shift 2 ;;
        --dummy) dummy=1; shift ;;
        --debug) variant=Debug apk=purplish-debug.apk; shift ;;
        --online) offline=; shift ;;
        -h | --help) sed -n '2,19p' "$0"; exit 0 ;;
        *) echo "usage: tools/android-app.sh [--core <libpurplish.so> | --dummy] [--debug] [--online]" >&2; exit 2 ;;
    esac
done
: "${ANDROID_HOME:?source the Android env.sh first}" "${ANDROID_NDK_HOME:?}" "${JAVA_HOME:?}" "${GRADLE_USER_HOME:?}"
OUT=${PURPLISH_APP_OUT:-$HOME/Developer/ios-android-apk}
mkdir -p "$OUT"
OUT=$(cd "$OUT" && pwd)
case "$OUT/" in "$ROOT"/*) echo "PURPLISH_APP_OUT must be outside the repository" >&2; exit 2 ;; esac
JOBS=${JOBS:-3}
GRADLE=${GRADLE:-/Volumes/Android/gradle-9.9.4/bin/gradle}

if [ -z "$core" ] && [ -z "$dummy" ]; then
    name=${CORE_NAME:-core}
    JOBS=$JOBS nice -n 10 "$ROOT/tools/android-core.sh" -n "$name" libpurplish.so
    core=$HOME/Developer/ios-android-$name/libpurplish.so
fi
# build.sh makes an APK of its own on the way; only its staging folder is used here.
OUT="$OUT/native" nice -n 10 "$ROOT/apprt/android/build.sh" ${core:+--core "$core"} >"$OUT/native.log" 2>&1 ||
    { tail -20 "$OUT/native.log" >&2; exit 1; }
grep -h 'no guest helpers' "$OUT/native.log" >&2 || true

PURPLISH_APP_OUT=$OUT nice -n 10 "$GRADLE" $offline --max-workers="$JOBS" --console=plain -q \
    -p "$ROOT/apprt/android" --project-cache-dir "$OUT/project-cache" \
    -Pkotlin.project.persistent.dir="$OUT/kotlin" ":assemble$variant"
built=$OUT/gradle/outputs/apk/$(echo "$variant" | tr 'DR' 'dr')
cp "$built"/*.apk "$OUT/$apk"
echo "$OUT/$apk ($(du -h "$OUT/$apk" | cut -f1 | tr -d ' '), core: ${core:-dummy})"
