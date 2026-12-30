#!/bin/bash
# Builds native/plat/tests with the NDK (arm64, API 30) and runs them in the Android emulator.
#
#   tools/android-tests.sh [options] [test...]        a test is a label (--list) or its part before ':'
#     --api 30|36     image rulecheck<api> (default: both)
#     --avd NAME      another AVD of the one --api names; with --page 16384, the run stops unless its pages are 16 KB
#     --page BYTES
#     --app           run inside an installed app (untrusted_app domain and filter) instead of as adb shell
#     --asan          AddressSanitizer build, the NDK's runtime next to the programs. Use --api 30: on the API 36
#                     image any ASan program dies of SIGILL when it starts a thread (NDK r29)
#     --src DIR       build the tests of another checkout (which is only read)
#     --work DIR      shell mode: folder on the device that holds the tests' files (default /data/local/tmp/pt)
#     --su            shell mode as 'su 2000': a normal uid in the permissive su domain, to tell what SELinux refuses
#     --tmpfs         as --su, with the tests' files on a tmpfs mounted for the run
#     --keep          leave the emulator running (the next call needs REUSE=1)
#     --build-only    no emulator
#     --list          print the tests
#     SKIP="jit:speed kqueue:bench"   rows to leave out (these two are benchmarks: tools/bootlock.sh)
# Env: OUT (build and logs, default ~/Developer/ios-android-tests), PORT (emulator console port, default 5590),
#      PURPLISH_ANDROID_DEPS (what tools/android-deps.sh built, default ~/Developer/ios-android-deps),
#      HTTP_PUBLIC=1 (the http test also asks a public site, with the certificates the core has by default),
#      DEVICE_ENV ("A=1 B=2": set on the device for every test), REUSE=1 (use the emulator already on PORT, and leave it running), KEEPMASK=1 (app mode: keep the signal
#      mask the app hands its children).
# The test "certs" sends one request to a public site and only runs when it is named.
# Needs tools/android-deps.sh, the SDK, NDK and AVDs of /Volumes/Android/env.sh and Homebrew's cmake, ninja, boost and nlohmann-json.
# The emulator runs headless and -read-only, so the images stay clean. Exit status 1 if any test failed.
set -u
here=$(cd "$(dirname "$0")" && pwd)
repo=$(cd "$here/.." && pwd)
OUT=${OUT:-$HOME/Developer/ios-android-tests}
PORT=${PORT:-5590}
export PURPLISH_ANDROID_DEPS=${PURPLISH_ANDROID_DEPS:-$HOME/Developer/ios-android-deps}

# label | limit (s) | environment | program and arguments (@T@: an empty folder on the device)
TESTS='aaudio:cycle|120||aaudio_test cycle
aaudio:lost|120||aaudio_test lost
aaudio:idle|180||aaudio_test idle
alias|120||alias_test @T@
alias:memfd|120|PURPLISH_ALIAS=memfd|alias_test @T@
crypto|120||crypto_test
errno|60||errno_test
events|120||events_test
file_abi|120||file_abi_test @T@
gles_regex|60||gles_regex_test
gles_scenes|120||gles_scenes @T@
gles_keep|120||gles_keep
guest_mem|120||guest_mem_test @T@
guest_mem:memfd|120|PURPLISH_ALIAS=memfd|guest_mem_test @T@
host_out|60||host_out_test
hostinfo|60||hostinfo_test
ipsw|900||ipsw_test @T@/d
jit|120||jit_test
jit:speed|120||jit_test speed
jit:stress|300||jit_test stress
jit:governor|120||jit_test governor
jit_fastmem|120||jit_fastmem_test
jitmem|120||jitmem_test
kqueue|120||kqueue_test
kqueue:linux|120||kqueue_test --linux
kqueue:stress|120||kqueue_test --stress 10
kqueue:bench|120||kqueue_test --bench
meminfo|60||meminfo_test
net|120||net_test
plist|120||plist_test
plist_file|120||plist_file_test
pty|120||pty_test
sock_abi|180||sock_abi_test
thread|120||thread_test
xattr|300||xattr_test @T@ 30 30 30000
names|300||names_test @T@ 30 30
names:hardlinks|300|IOSUSER_HARDLINKS=1|names_test @T@ 30 30
guestfs|120||guestfs_test @T@
aac|300||aac_test @D@
camera_host|300||camera_host_test @T@
h264|600||h264_test @D@
http|900||http_test
http:cafolder|300||ca_folder_test
apptapp|300||apptapp_test
siri|300||siri_test
seed|300||seed_test seed ios6.1.4:n41ap /nonexistent - @T@
servers|600||servers_test
services|600|PURPLISH_ZONEINFO=/apex/com.android.tzdata/etc/tz/tzdata|services_test
certs|120||certs_test https://example.com/ /apex/com.android.conscrypt/cacerts /system/etc/security/cacerts'

apis="30 36" app=0 asan=0 src=$repo work=/data/local/tmp/pt keep=0 buildonly=0 pick=() su=0 tmpfs=0 avd= page=
while [ $# -gt 0 ]; do
    case $1 in
    --api) apis=${2:?}; shift ;;
    --avd) avd=${2:?}; shift ;;
    --page) page=${2:?}; shift ;;
    --app) app=1 ;;
    --asan) asan=1 ;;
    --src) src=$(cd "${2:?}" && pwd) || exit 2; shift ;;
    --work) work=${2:?}; shift ;;
    --keep) keep=1 ;;
    --su) su=1 ;;
    --tmpfs) su=1 tmpfs=1 work=/data/local/tmp/pt/tmpfs ;;
    --build-only) buildonly=1 ;;
    --list) echo "$TESTS"; exit 0 ;;
    -*) sed -n '2,24p' "$0" >&2; exit 2 ;;
    *) pick+=("$1") ;;
    esac
    shift
done

[ -n "${ANDROID_NDK_HOME:-}" ] || . /Volumes/Android/env.sh >/dev/null || exit 2
ADB="$ANDROID_HOME/platform-tools/adb"
NDKBIN=$(echo "$ANDROID_NDK_HOME"/toolchains/llvm/prebuilt/*/bin)

# ---- which tests
wanted() {   # wanted <label>
    [ ${#pick[@]} = 0 ] && return 0
    local p
    for p in "${pick[@]}"; do
        if [ "$p" = "$1" ] || [ "$p" = "${1%%:*}" ]; then return 0; fi
    done
    return 1
}
source_of() {
    if [ "$1" = certs_test ]; then echo "$here/android-tests/certs_test.c"; return; fi
    if [ "$1" = ca_folder_test ]; then echo "$here/android-tests/ca_folder_test.cpp"; return; fi
    # guestfs_test needs the ported kern/vfs.cpp, which arrives together with names_test.
    if [ "$1" = guestfs_test ]; then
        [ -f "$src/native/plat/tests/names_test.cpp" ] && echo "$src/native/tools/guestfs/guestfs_test.cpp"
    else echo "$src/native/plat/tests/$1.cpp"; fi
}
sel=() progs=" "
while IFS='|' read -r label limit env cmd; do
    wanted "$label" || continue
    case " ${SKIP:-} " in *" $label "*) continue ;; esac
    [ "$label" != certs ] || [ ${#pick[@]} != 0 ] || continue
    p=${cmd%% *}
    [ -f "$(source_of "$p")" ] || { [ ${#pick[@]} = 0 ] || echo "no source for $label in $src"; continue; }
    case $p in
    apptapp_test | siri_test)   # Android has no /tmp
        grep -q TMPDIR "$(source_of "$p")" || { echo "skipped $p: it makes its folder in /tmp, which Android lacks"; continue; } ;;
    esac
    sel+=("$label|$limit|$env${DEVICE_ENV:+${env:+ }$DEVICE_ENV}|$cmd")
    case $progs in *" $p "*) ;; *) progs="$progs$p " ;; esac
done <<<"$TESTS"
[ ${#sel[@]} -gt 0 ] || { echo "no tests selected" >&2; exit 2; }
# Programs in the tree that are not run, and why.
for f in "$src"/native/plat/tests/*.cpp; do
    case $(basename "$f" .cpp) in
    sdl_demo) echo "skipped sdl_demo: needs SDL" ;;
    esac
done

# ---- build
variant=plain
[ $asan = 1 ] && variant=asan
B="$OUT/build/$(basename "$src" | tr ' ' _)-$variant"
mkdir -p "$B"
flags=()
[ $asan = 1 ] && flags=(-DCMAKE_C_FLAGS="-fsanitize=address -fno-omit-frame-pointer -g"
    -DCMAKE_CXX_FLAGS="-fsanitize=address -fno-omit-frame-pointer -g" -DCMAKE_EXE_LINKER_FLAGS=-fsanitize=address)
testdir=/data/local/tmp/pt   # holds data/ on the device
[ $app = 0 ] || testdir=/data/data/org.purplish.tests/files
cmake -S "$here/android-tests" -B "$B" -G Ninja \
    -DCMAKE_TOOLCHAIN_FILE="$ANDROID_NDK_HOME/build/cmake/android.toolchain.cmake" \
    -DANDROID_ABI=arm64-v8a -DANDROID_PLATFORM=android-30 -DANDROID_STL=c++_static -DCMAKE_BUILD_TYPE=Release \
    -DPURPLISH_SRC="$src" -DPURPLISH_EXT="$repo/external-sources" -DPURPLISH_ANDROID_DEPS="$PURPLISH_ANDROID_DEPS" \
    -DPURPLISH_TEST_DIR="$testdir" \
    -DBoost_INCLUDE_DIR="${BOOST_INCLUDE_DIR:-$(brew --prefix boost)/include}" -DCMAKE_POLICY_DEFAULT_CMP0167=OLD \
    -DNLOHMANN_DIR="$(brew --prefix nlohmann-json)/include/nlohmann" ${flags[@]+"${flags[@]}"} >"$B/configure.log" 2>&1 ||
    { tail -n 30 "$B/configure.log"; echo "cmake failed: $B/configure.log" >&2; exit 2; }
# shellcheck disable=SC2086
ninja -C "$B" -j4 -k 0 runner $progs >"$B/build.log" 2>&1 || grep -m5 -E 'error:|FAILED' "$B/build.log" >&2
strip_to() { "$NDKBIN/llvm-strip" --strip-debug "$1" -o "$2"; }
if [ $buildonly = 1 ]; then
    for p in runner $progs; do
        if [ -x "$B/$p" ]; then echo "built $p"; else echo "NOT BUILT $p"; fi
    done
    exit 0
fi
asanlib=$(echo "$ANDROID_NDK_HOME"/toolchains/llvm/prebuilt/*/lib/clang/*/lib/linux/libclang_rt.asan-aarch64-android.so)

# ---- the APK (app mode)
if [ $app = 1 ]; then
    A="$B/app" BT="$ANDROID_HOME/build-tools/36.1.0" JAR="$ANDROID_HOME/platforms/android-36/android.jar"
    rm -rf "${A:?}/apk" "${A:?}/classes" "${A:?}/dex"
    rm -f "${A:?}/unsigned.apk" "${A:?}/aligned.apk" "${A:?}/tests.apk"
    mkdir -p "$A/apk/lib/arm64-v8a" "$A/classes" "$A/dex"
    for p in runner $progs; do [ -x "$B/$p" ] && strip_to "$B/$p" "$A/apk/lib/arm64-v8a/lib$p.so"; done
    cp "$PURPLISH_ANDROID_DEPS"/lib/*.so "$A/apk/lib/arm64-v8a/"
    [ $asan = 1 ] && cp "$asanlib" "$A/apk/lib/arm64-v8a/"
    (
        set -e
        javac --release 11 -classpath "$JAR" -d "$A/classes" \
            "$here/android-tests/app/java/org/purplish/tests/MainActivity.java"
        cd "$A/classes"
        "$BT/d8" --release --min-api 30 --lib "$JAR" --output "$A/dex" $(find . -name '*.class')
        "$BT/aapt2" link -o "$A/unsigned.apk" --manifest "$here/android-tests/app/AndroidManifest.xml" -I "$JAR" \
            --min-sdk-version 30 --target-sdk-version 36
        cd "$A/dex" && zip -q ../unsigned.apk classes.dex
        cd "$A/apk" && zip -q -r ../unsigned.apk lib
        "$BT/zipalign" -f -P 16 4 "$A/unsigned.apk" "$A/aligned.apk"
        [ -f "$B/debug.keystore" ] || keytool -genkeypair -keystore "$B/debug.keystore" -storepass android \
            -keypass android -alias debug -keyalg RSA -keysize 2048 -validity 10000 -dname "CN=ptests debug" >/dev/null 2>&1
        "$BT/apksigner" sign --ks "$B/debug.keystore" --ks-pass pass:android --out "$A/tests.apk" "$A/aligned.apk"
    ) || { echo "APK build failed" >&2; exit 2; }
fi

# ---- emulator (only the one this script started is ever stopped)
S="emulator-$PORT" EMU=
# One run per port: two would share the files on the device.
lock="${TMPDIR:-/tmp}/purplish-android-tests-$PORT.lock"
if ! mkdir "$lock" 2>/dev/null; then
    kill -0 "$(cat "$lock/pid" 2>/dev/null)" 2>/dev/null && { echo "another run uses port $PORT (pid $(cat "$lock/pid"))" >&2; exit 2; }
fi
echo $$ >"$lock/pid"
adbs() { "$ADB" -s "$S" "$@"; }
stop_emulator() {
    [ -n "$EMU" ] || return 0
    "$ADB" -s "$S" emu kill >/dev/null 2>&1
    local n=0
    while kill -0 "$EMU" 2>/dev/null && [ $n -lt 60 ]; do sleep 1; n=$((n + 1)); done
    kill "$EMU" 2>/dev/null
    n=0   # adb lists it as offline for a while, and the next image starts on the same port
    while "$ADB" devices | grep -q "^$S" && [ $n -lt 30 ]; do sleep 1; n=$((n + 1)); done
    EMU=
}
trap 'stop_emulator; rm -f "${lock:?}/pid"; rmdir "${lock:?}"' EXIT
trap 'exit 1' INT TERM HUP
start_emulator() {   # start_emulator <api>
    if "$ADB" devices | grep -q "^$S"; then
        [ "${REUSE:-}" = 1 ] || { echo "$S is already running: REUSE=1 if it is yours, else another PORT" >&2; exit 2; }
        [ "$(adbs shell getprop ro.build.version.sdk </dev/null | tr -d '\r')" = "$1" ] || { echo "$S is not API $1" >&2; exit 2; }
        return
    fi
    mkdir -p "$OUT"
    nohup "$ANDROID_HOME/emulator/emulator" -avd "${avd:-rulecheck$1}" -port "$PORT" -read-only -no-window -no-audio \
        -no-boot-anim -no-snapshot -no-metrics -memory 4096 -cores 4 -gpu swiftshader_indirect >"$OUT/emulator-$1.log" 2>&1 &
    EMU=$!
    local n=0
    until [ "$(adbs shell getprop sys.boot_completed 2>/dev/null </dev/null | tr -d '\r')" = 1 ]; do
        n=$((n + 1))
        kill -0 $EMU 2>/dev/null || { echo "emulator exited:" >&2; tail -n 20 "$OUT/emulator-$1.log" >&2; exit 2; }
        [ $n -le 400 ] || { echo "no boot after 400 s" >&2; exit 2; }
        sleep 1
    done
    echo "booted $S (API $1, pid $EMU) in about $n s"
}

# ---- files the tests read
DATA=/data/local/tmp/pt/data APPFILES=/data/data/org.purplish.tests/files
[ $app = 0 ] || DATA=$APPFILES/data
to_device() {   # to_device <file or folder/.> <name under $DATA>
    local tmp=/data/local/tmp/pt/data
    adbs shell "mkdir -p $tmp" </dev/null
    adbs push "$1" "$tmp/$2" >/dev/null 2>&1 </dev/null
    [ $app = 1 ] || return 0
    local own="stat -c %u:%g ${APPFILES%/files}" ctx="stat -c %C ${APPFILES%/files}"
    adbs shell "su 0 sh -c 'mkdir -p $DATA && cp -R $tmp/. $DATA/ && chown -R \$($own) $APPFILES && chcon -R \$($ctx) $APPFILES'" </dev/null
}

# http_test.cpp (and ca_folder_test.cpp) talks to servers that native/plat/tests/http_test_server.py runs here, on this Mac. The script starts
# the "test program" it is given with their ports and its CA file: that is a wrapper which forwards the ports
# (adb reverse, so that 127.0.0.1 and "localhost" stay true on the device) and runs the program in the emulator.
# The Mac's port number can be taken on the device: then another one is used there, and the program is given that.
http_on_device() {   # http_on_device <http_test_server.py's arguments>
    local args= p got try ports=()
    while [ $# -gt 0 ]; do
        case $1 in
        --http | --https)
            # Not tcp:0 (the device picks): after two of those this adb's server forgets the first, and it ends
            # itself ("disallowed connect") when the device connects to it.
            got=
            for try in "$2" $((20000 + RANDOM % 12000)) $((20000 + RANDOM % 12000)) $((20000 + RANDOM % 12000)); do
                if adbs reverse --no-rebind "tcp:$try" "tcp:$2" >/dev/null; then got=$try; break; fi
            done
            [ -n "$got" ] || { echo "no device port for tcp:$2" >&2; echo "1 0 0" >"$log.res"; return 1; }
            ports+=("$got"); args="$args $1 $got"; shift ;;
        --ca) to_device "$2" ca.pem; args="$args --ca $DATA/ca.pem"; shift ;;
        --tmp) args="$args --tmp @T@"; shift ;;
        *) args="$args $1" ;;
        esac
        shift
    done
    cmd="$prog$args"
    if [ $app = 1 ]; then run_app; else run_shell; fi
    for p in "${ports[@]}"; do adbs reverse --remove "tcp:$p" >/dev/null; done
    echo "$res" >"$log.res"
    [ "${res%% *}" = 0 ]
}
run_http() {   # like run_shell and run_app
    local w="$B/http-device.sh" public=
    {
        echo '#!/bin/bash'
        declare -p ADB S work su app DATA APPFILES limit env log id prog KEEPMASK 2>/dev/null
        declare -f adbs to_device run_shell run_app http_on_device
        echo 'http_on_device "$@"'
    } >"$w"
    chmod +x "$w"
    [ "${HTTP_PUBLIC:-}" = 1 ] && public=--public
    rm -f "${log:?}.res"
    python3 -I "$src/native/plat/tests/http_test_server.py" "$w" $public >/dev/null 2>"$log.server"
    res=$(cat "$log.res" 2>/dev/null)
    [ -n "$res" ] || res="NO-RESULT 0 0"
}

# ---- run
run_shell() {   # run_shell: $limit $env $cmd $work -> $log, $res
    local T="$work/t" D=/data/local/tmp/pt as=
    [ $su = 1 ] && as='su 2000'
    adbs logcat -b all -c </dev/null 2>/dev/null
    echo "[ -d '${T:?}' ] && chmod -R u+rwx '${T:?}' 2>/dev/null; rm -rf '${T:?}' $D/res; mkdir -p '$T' && cd '$T' &&
        TMPDIR='$T' LD_LIBRARY_PATH=$D/bin $env $D/bin/runner $limit $D/res $D/bin/${cmd//@T@/$T} >$D/log 2>&1" |
        adbs shell "cat >$D/job.sh"
    adbs shell $as sh $D/job.sh </dev/null
    adbs shell cat $D/log </dev/null | tr -d '\r' >"$log"
    res=$(adbs shell cat $D/res </dev/null 2>/dev/null | tr -d '\r')
    [ -n "$res" ] || res="NO-RESULT 0 0"
}
run_app() {   # run_app: $id $limit $env $cmd -> $log, $res
    local PKG=org.purplish.tests F=/data/data/org.purplish.tests/files n=0 keepflag=
    [ "${KEEPMASK:-}" = 1 ] && keepflag='--ez keepmask true'
    adbs logcat -b all -c </dev/null 2>/dev/null
    adbs shell su 0 rm -f "$F/out/$id.res" "$F/out/$id.log" </dev/null
    adbs shell "am start -S -n $PKG/.MainActivity --es id $id --es args '$cmd' --ei limit $limit" \
        "${env:+--es env '$env'}" "$keepflag" >/dev/null </dev/null
    until adbs shell su 0 test -f "$F/out/$id.res" </dev/null; do
        sleep 1
        n=$((n + 1))
        [ $n -gt $((limit + 30)) ] && break
        [ $n -gt 5 ] && ! adbs shell pidof $PKG >/dev/null </dev/null && break
    done
    adbs shell su 0 cat "$F/out/$id.log" </dev/null | tr -d '\r' >"$log"
    res=$(adbs shell su 0 cat "$F/out/$id.res" </dev/null 2>/dev/null | tr -d '\r')
    [ -n "$res" ] || res="APP-DIED $n 0"
}

failed=0
mode=shell
[ $app = 1 ] && mode=app
for api in $apis; do
    start_emulator "$api"
    pagesize=$(adbs shell getconf PAGE_SIZE </dev/null | tr -d '\r')
    [ -z "$page" ] || [ "$pagesize" = "$page" ] || { echo "$S has pages of $pagesize bytes, not $page" >&2; exit 2; }
    R="$OUT/results/api$api-$mode"
    [ "$pagesize" = 4096 ] || R="$R-page$pagesize"
    [ $asan = 1 ] && R="$R-asan"
    [ "$src" = "$repo" ] || R="$R-$(basename "$src")"
    [ "$work" = /data/local/tmp/pt ] || R="$R-$(basename "$work")"
    [ $su = 1 ] && R="$R-su"
    mkdir -p "$R"
    {
        echo "# API $api, $mode, $variant, source $src"
        echo "# kernel $(adbs shell uname -r </dev/null | tr -d '\r'), page size $(adbs shell getconf PAGE_SIZE </dev/null | tr -d '\r')," \
            "getenforce $(adbs shell getenforce </dev/null | tr -d '\r')"
    } | tee "$R/env.txt"
    if [ $app = 1 ]; then
        adbs uninstall org.purplish.tests >/dev/null 2>&1
        adbs install "$B/app/tests.apk" >/dev/null || exit 2
        adbs shell 'svc power stayon true; input keyevent KEYCODE_WAKEUP; wm dismiss-keyguard' </dev/null
        sleep 3
        adbs shell su 0 id </dev/null | grep -q uid=0 || { echo "no 'su 0' on this image: cannot read the app's logs" >&2; exit 2; }
    else
        adbs shell "mkdir -p /data/local/tmp/pt/bin '$work'" </dev/null
        for p in runner $progs; do
            [ -x "$B/$p" ] || continue
            strip_to "$B/$p" "$B/$p.stripped"
            adbs push "$B/$p.stripped" "/data/local/tmp/pt/bin/$p" >/dev/null 2>&1 </dev/null
        done
        for p in "$PURPLISH_ANDROID_DEPS"/lib/*.so; do adbs push "$p" /data/local/tmp/pt/bin/ >/dev/null 2>&1 </dev/null; done
        [ $asan = 1 ] && adbs push "$asanlib" /data/local/tmp/pt/bin/ >/dev/null 2>&1 </dev/null
        adbs shell "chmod 755 /data/local/tmp/pt/bin/*" </dev/null
        if [ $tmpfs = 1 ]; then
            adbs shell "mkdir -p $work; su 0 mount -t tmpfs -o mode=0777,uid=2000,gid=2000 tmpfs $work" </dev/null
        fi
        # the type of the file system that holds $work: the longest mount point above it
        echo "# files in $work: $(adbs shell cat /proc/mounts </dev/null | awk -v d="$work/" \
            '{m = $2; sub("/$", "", m); if (index(d, m "/") == 1 && length(m) >= n) {n = length(m); t = $3}} END {print t}')" |
            tee -a "$R/env.txt"
    fi
    case " ${sel[*]} " in *@D@* | *apptapp_test* | *siri_test*) to_device "$src/native/plat/tests/data/." . ;; esac
    : >"$R/summary.txt"
    for t in "${sel[@]}"; do
        IFS='|' read -r label limit env cmd <<<"$t"
        p=${cmd%% *} id=${label//:/-}
        log="$R/$id.log" res=
        rm -f "${R:?}/$id.log" "${R:?}/$id.logcat"
        if [ ! -x "$B/$p" ]; then
            res="NOT-BUILT 0 0"
            grep -m3 -E 'error:' "$B/build.log" >"$log"
        elif [ "$p" = http_test ] || [ "$p" = ca_folder_test ]; then
            prog=$p
            run_http
        elif [ $app = 1 ]; then
            cmd=${cmd//@D@/$DATA}
            run_app
        else
            cmd=${cmd//@D@/$DATA}
            run_shell
        fi
        read -r code secs rss <<<"$res"
        last=$(grep -v -E '^(#|$)' "$log" | tail -n 1 | cut -c1-110)
        if [ "$label" = kqueue ] && [ "$code" = 0 ]; then
            last="$(grep -v -E '^(#|WARNING: linker)' "$log" | diff - "$src/native/plat/tests/kqueue_test.macos.txt" | grep -c '^<') lines differ from the macOS log"
        fi
        if [ "$code" != 0 ]; then
            failed=1
            adbs logcat -d -b all </dev/null 2>/dev/null |
                grep -i -E 'avc: +denied|seccomp|SIGSYS|phantom|lowmemorykiller|F DEBUG' | head -n 60 >"$R/$id.logcat"
        fi
        printf '%-16s api%s %-5s code=%-9s %6ss %5sMB  %s\n' "$label" "$api" "$mode" "$code" "$secs" "$rss" "$last" |
            tee -a "$R/summary.txt"
    done
    [ $tmpfs = 1 ] && adbs shell su 0 umount $work </dev/null
    echo "logs: $R"
    [ $keep = 1 ] && EMU=
    stop_emulator
done
exit $failed
