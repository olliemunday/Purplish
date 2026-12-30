#!/bin/sh
# Builds rulecheck for Android (NDK clang + aapt2/javac/d8/apksigner, no Gradle), boots a headless emulator, runs it,
# saves the output to build/results-<api>-<mode>.txt and shuts the emulator down.
#
#   ./run-emulator.sh <api> [app] [shell]      api: 30 or 36. Default mode: app.
#     app    the installed APK, i.e. inside an untrusted_app process. These are the results that count.
#     shell  the same checks as a program run by `adb shell`, for contrast (its rules are looser).
#
# Needs ANDROID_HOME, ANDROID_NDK_HOME, ANDROID_AVD_HOME and JAVA_HOME (on this Mac: source /Volumes/Android/env.sh),
# build-tools 36.1.0, platform android-36 and the system image android-<api>/default/arm64-v8a.
# Env: THREADS (default 1000), PORT (emulator console port, default 5580), BUILD_ONLY=1.
set -eu
cd "$(dirname "$0")"
API=${1:?usage: $0 <api> [app] [shell]}
shift
MODES=${*:-app}
THREADS=${THREADS:-1000}
PORT=${PORT:-5580}
: "${ANDROID_HOME:?}" "${ANDROID_NDK_HOME:?}" "${ANDROID_AVD_HOME:?}" "${JAVA_HOME:?}"

PKG=org.purplish.rulecheck
BT="$ANDROID_HOME/build-tools/36.1.0"
JAR="$ANDROID_HOME/platforms/android-36/android.jar"
CC="$(echo "$ANDROID_NDK_HOME"/toolchains/llvm/prebuilt/*/bin/aarch64-linux-android30-clang)"
CFLAGS="-std=c11 -O2 -Wall -Wextra -Werror -fsigned-char -Wl,-z,max-page-size=16384"
B=build
export PATH="$JAVA_HOME/bin:$PATH"

# ---- build
rm -rf $B/apk $B/classes $B/dex
mkdir -p $B/apk/lib/arm64-v8a $B/classes $B/dex
"$CC" $CFLAGS -shared -fPIC -DRULECHECK_NO_MAIN -I. rulecheck.c app/src/main/cpp/jni.c -llog \
    -o $B/apk/lib/arm64-v8a/librulecheck.so
"$CC" $CFLAGS -pthread rulecheck.c -o $B/rulecheck
javac --release 11 -classpath "$JAR" -d $B/classes app/src/main/java/org/purplish/rulecheck/MainActivity.java
"$BT/d8" --release --min-api 30 --lib "$JAR" --output $B/dex $(find $B/classes -name '*.class')
"$BT/aapt2" link -o $B/unsigned.apk --manifest app/src/main/AndroidManifest.xml -I "$JAR" \
    --min-sdk-version 30 --target-sdk-version 36
(cd $B/dex && zip -q ../unsigned.apk classes.dex)
(cd $B/apk && zip -q -0 -r ../unsigned.apk lib)
"$BT/zipalign" -f -P 16 4 $B/unsigned.apk $B/aligned.apk
# A throwaway debug key with the conventional password, only for installing on an emulator.
[ -f $B/debug.keystore ] || keytool -genkeypair -keystore $B/debug.keystore -storepass android -keypass android \
    -alias debug -keyalg RSA -keysize 2048 -validity 10000 -dname "CN=rulecheck debug" >/dev/null 2>&1
"$BT/apksigner" sign --ks $B/debug.keystore --ks-pass pass:android --out $B/rulecheck.apk $B/aligned.apk
echo "built $B/rulecheck.apk"
[ "${BUILD_ONLY:-}" = 1 ] && exit 0

# ---- emulator
AVD="rulecheck$API"
if [ ! -d "$ANDROID_AVD_HOME/$AVD.avd" ]; then
    echo no | "$ANDROID_HOME/cmdline-tools/latest/bin/avdmanager" create avd -n "$AVD" \
        -k "system-images;android-$API;default;arm64-v8a" >/dev/null
    CFG="$ANDROID_AVD_HOME/$AVD.avd/config.ini"
    grep -v -E '^(hw.ramSize|hw.cpu.ncore)' "$CFG" > "$CFG.new"
    printf 'hw.ramSize=2048\nhw.cpu.ncore=4\n' >> "$CFG.new"
    mv "$CFG.new" "$CFG"
fi
ADB="$ANDROID_HOME/platform-tools/adb"
S="emulator-$PORT"
if "$ADB" devices | grep -q "^$S"; then
    echo "$S is already running; not touching it" >&2
    exit 1
fi
"$ANDROID_HOME/emulator/emulator" -avd "$AVD" -port "$PORT" -no-window -no-audio -no-boot-anim -no-snapshot \
    -no-metrics -memory 2048 -cores 4 -gpu swiftshader_indirect >$B/emulator-$API.log 2>&1 &
EMU=$!
stop_emulator() {
    "$ADB" -s "$S" emu kill >/dev/null 2>&1 || true
    n=0
    while kill -0 $EMU 2>/dev/null && [ $n -lt 60 ]; do sleep 1; n=$((n + 1)); done
    kill $EMU 2>/dev/null || true
}
trap stop_emulator EXIT
trap 'exit 1' INT TERM HUP

n=0
until [ "$("$ADB" -s "$S" shell getprop sys.boot_completed 2>/dev/null | tr -d '\r')" = 1 ]; do
    n=$((n + 1))
    kill -0 $EMU 2>/dev/null || { echo "emulator exited:" >&2; tail -n 20 $B/emulator-$API.log >&2; exit 1; }
    [ $n -le 300 ] || { echo "no boot after 300 s" >&2; exit 1; }
    sleep 1
done
echo "booted in about $n s"
adbs() { "$ADB" -s "$S" "$@"; }
prop() { adbs shell getprop "$1" | tr -d '\r'; }

header() {
    echo "# mode: $1"
    echo "# API $(prop ro.build.version.sdk), $(prop ro.build.fingerprint)"
    echo "# kernel $(adbs shell uname -r | tr -d '\r'), page size $(adbs shell getconf PAGE_SIZE | tr -d '\r')," \
        "getenforce $(adbs shell getenforce | tr -d '\r')"
}

for MODE in $MODES; do
    OUT="$B/results-$API-$MODE.txt"
    header "$MODE" > "$OUT"
    case $MODE in
    app)
        adbs install -r $B/rulecheck.apk >/dev/null
        adbs shell input keyevent KEYCODE_WAKEUP
        adbs shell wm dismiss-keyguard
        sleep 5
        adbs shell am force-stop $PKG
        adbs logcat -G 4M
        adbs logcat -c
        adbs shell am start -W -n $PKG/.MainActivity --ei threads "$THREADS" >/dev/null
        n=0
        until adbs logcat -d -v raw -s rulecheck:I | grep -q '^rulecheck DONE'; do
            n=$((n + 1))
            if [ $n -gt 180 ] || { [ $n -gt 5 ] && ! adbs shell pidof $PKG >/dev/null; }; then
                echo "the app stopped or hung before 'rulecheck DONE'" >&2
                adbs logcat -d -b crash | tail -n 40 >&2
                break
            fi
            sleep 1
        done
        # (kernel audit lines carry the thread name, "rulecheck", as their tag: they are listed separately below)
        adbs logcat -d -v raw -s rulecheck:I | grep -v -E '^(--------- beginning|type=)' >> "$OUT"
        # SELinux refusals logged for the app
        adbs logcat -d -b all | grep -E 'avc: +denied.*(rulecheck|untrusted_app)' | sed 's/^.*avc:/# avc:/' \
            | sed -E 's/(pid|ino)=[0-9]+ //g; s/comm="[^"]*" //; s/#[0-9]+/#tmpfile/' | sort -u >> "$OUT" || true
        ;;
    shell)
        adbs push $B/rulecheck /data/local/tmp/rulecheck >/dev/null
        adbs shell "rm -rf /data/local/tmp/rc; mkdir /data/local/tmp/rc; chmod 755 /data/local/tmp/rulecheck"
        adbs shell "/data/local/tmp/rulecheck /data/local/tmp/rc $THREADS" | tr -d '\r' >> "$OUT" || true
        adbs shell "rm -rf /data/local/tmp/rc /data/local/tmp/rulecheck"
        ;;
    *) echo "unknown mode $MODE" >&2; exit 1 ;;
    esac
    cat "$OUT"
done
