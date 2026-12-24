#!/bin/bash
# android-gate.sh: PASS or FAIL for the Android build, in an emulator.
#
#   tools/android-gate.sh [--api 30|36|36-16k] [part...]      parts (default all): tests guest boot
#
#   tests   the port tests, tools/android-tests.sh
#   guest   the guest test programs of the baseline, with the NDK ios-user from adb shell
#   boot    6.1.4 to Home inside the app, GL off and on, the picture against the baseline's, then idle CPU
# A part that lacks something that does not exist yet (a script, a library, a baseline) is skipped with a line that
# says so. FAIL if a part fails, or if nothing ran at all. The emulator is started with tools/android-device.sh
# (which takes turns: EMU_NEXT, TASK) and stopped at the end if this script started it. A guest boot holds
# tools/bootlock.sh.
# Env: PORT (5620), OUT (~/Developer/ios-android-gate), BASELINE (~/Developer/ios-linux-baseline),
# FIRMWARE (the 6.1.4 n41ap folder with rootfs/, DeviceTree.bin, rootfs.manifest.tsv), CORE_ARGS (-D... for
# tools/android-core.sh; by default the .a libraries of DEPS, ~/Developer/ios-android-deps), HOME_WAIT (s to reach Home, 420), IDLE_MAX (% of a
# core at Home, 30), KEEP=1 (leave the emulator running).
set -u
set -o pipefail
here=$(cd "$(dirname "$0")" && pwd)
repo=$(cd "$here/.." && pwd)
PORT=${PORT:-5620}
OUT=${OUT:-$HOME/Developer/ios-android-gate}
BASELINE=${BASELINE:-$HOME/Developer/ios-linux-baseline}
FIRMWARE=${FIRMWARE:-"/Volumes/Extreme Pro/Projects/Purplish/devices/n41ap-10B350/root"}
HOME_WAIT=${HOME_WAIT:-420}
IDLE_MAX=${IDLE_MAX:-30}
export PORT OUT
S="emulator-$PORT"
PROFILE=ios6.1.4:n41ap
BUILD="gate-$(basename "$repo")"   # a build folder per worktree: CMake refuses one configured from other sources
FW=ios6.1.4-n41ap
PKG=org.purplish.app
API_LOCAL=$((PORT + 1800))
DEV=/data/local/tmp/purplish
KNOWN_GUEST_FAIL="
notifytest-alone    needs a booted system (no notifyd runs): fails on the Mac too
notifytest-launch2  iOS 6 notifyd exits with 'launchd checkin failed', so there is no server: as on the Mac
"

api=30 parts=()
while [ $# -gt 0 ]; do
    case $1 in
    --api) api=${2:?}; shift ;;
    tests | guest | boot) parts+=("$1") ;;
    *) sed -n '2,19p' "$0" >&2; exit 2 ;;
    esac
    shift
done
[ ${#parts[@]} -gt 0 ] || parts=(tests guest boot)
case $api in 30 | 36 | 36-16k) ;; *) echo "--api is 30, 36 or 36-16k" >&2; exit 2 ;; esac
[ -n "${ANDROID_NDK_HOME:-}" ] && [ -n "${JAVA_HOME:-}" ] || . /Volumes/Android/env.sh >/dev/null || exit 2
ADB="$ANDROID_HOME/platform-tools/adb"
adbs() { "$ADB" -s "$S" "$@"; }
limit() { perl -e 'alarm shift; exec @ARGV' "$@"; }

R="$OUT/api$api"
rm -rf "${R:?}"
mkdir -p "$R" || exit 2
failed=0 ran=0 skipped=0
fail() { echo "FAIL  $*"; failed=$((failed + 1)); }
pass() { echo "PASS  $*"; ran=$((ran + 1)); }
skip() { echo "SKIP  $*"; skipped=$((skipped + 1)); }
wanted() { local p; for p in "${parts[@]}"; do [ "$p" = "$1" ] && return 0; done; return 1; }

# ---- emulator
started=0
stop_all() {
    local d
    for d in "$R"/lock-*; do [ ! -d "$d" ] || touch "$d/done"; done   # let a boot lock holder go
    "$ADB" -s "$S" forward --remove "tcp:$API_LOCAL" >/dev/null 2>&1
    [ $started = 0 ] || [ "${KEEP:-}" = 1 ] || "$here/android-device.sh" stop
}
trap stop_all EXIT
trap 'exit 1' INT TERM HUP
if "$ADB" devices | grep -q "^$S[[:space:]]"; then
    echo "using the emulator that runs on port $PORT"
else
    "$here/android-device.sh" start "$api" >"$R/emulator.log" 2>&1 || { cat "$R/emulator.log"; echo "FAIL  no emulator"; exit 1; }
    started=1
fi
sdk=$(adbs shell getprop ro.build.version.sdk </dev/null | tr -d '\r')
page=$(adbs shell getconf PAGE_SIZE </dev/null | tr -d '\r')
want_page=4096
[ "$api" = 36-16k ] && want_page=16384
[ "$sdk" = "${api%-16k}" ] && [ "$page" = "$want_page" ] ||
    { echo "FAIL  the emulator on port $PORT is API $sdk with $page byte pages, not $api"; exit 1; }
echo "emulator: API $sdk, $page byte pages"

# ---- the build (for guest and boot)
B="" CORE=""
# Without CORE_ARGS: the real libraries in DEPS that are there as .a files, copied to a prefix of their own, because
# headers of a library without its .a (FFmpeg as .so only) would be compiled against and then fail to link.
default_core_args() {
    local d=${DEPS:-$HOME/Developer/ios-android-deps} p="$OUT/deps" a=""
    [ -d "$d/lib" ] || return 0
    rm -rf "${p:?}"
    mkdir -p "$p/include" "$p/lib"
    if [ -f "$d/lib/libcurl.a" ]; then
        cp -R "$d/include/curl" "$p/include/" && cp "$d/lib/libcurl.a" "$p/lib/" && a="$a -DPURPLISH_CURL_DIR=$p"
    fi
    if [ -f "$d/lib/libsqlite3.a" ]; then
        cp "$d"/include/sqlite3*.h "$p/include/" && cp "$d/lib/libsqlite3.a" "$p/lib/" && a="$a -DPURPLISH_SQLITE_DIR=$p"
    fi
    if [ -f "$d/lib/libbz2.a" ]; then
        cp "$d/include/bzlib.h" "$p/include/" && cp "$d/lib/libbz2.a" "$p/lib/" && a="$a -DPURPLISH_BZIP2_DIR=$p"
    fi
    if [ -f "$d/lib/libavcodec.a" ] && [ -f "$d/lib/libavutil.a" ]; then
        a="$a -DPURPLISH_FFMPEG_DIR=$d"
    else
        a="$a -DPURPLISH_FFMPEG_DIR="
    fi
    echo "$a"
}
build_core() {
    [ -f "$here/android-core.sh" ] || { skip "build: no tools/android-core.sh yet"; return 1; }
    local args=${CORE_ARGS-$(default_core_args)}
    # shellcheck disable=SC2086
    "$here/android-core.sh" -n "$BUILD" $args ios-user libpurplish.so >"$R/build.log" 2>&1 ||
        { fail "build: tools/android-core.sh ($R/build.log)"; return 1; }
    B="$HOME/Developer/ios-android-$BUILD"
    CORE="$B/libpurplish.so"
    [ -x "$B/ios-user" ] && [ -f "$CORE" ] || { fail "build: ios-user or libpurplish.so missing in $B"; return 1; }
    pass "build: ios-user and libpurplish.so"
}
if wanted guest || wanted boot; then build_core; fi

# ---- port tests
if wanted tests; then
    if [ ! -f "$here/android-tests.sh" ]; then
        skip "tests: no tools/android-tests.sh"
    elif REUSE=1 OUT="$R/tests" "$here/android-tests.sh" --api "${api%-16k}" >"$R/tests.log" 2>&1; then
        pass "tests: $(grep -c . "$R/tests.log") lines of output, all passed ($R/tests.log)"
    else
        fail "tests: tools/android-tests.sh ($R/tests.log)"
        grep -E 'FAIL|SIG[0-9]|TIMEOUT|NOT BUILT|APP-DIED' "$R/tests.log" | head -8 | cut -c1-160
    fi
fi

# ---- guest test programs
# runner.py runs "<binary> --root R --overlay DIR --devicetree D ... prog": this stands for the binary, sends the
# overlay to the device and runs ios-user there.
make_wrapper() {
    cat >"$R/ios-user-adb" <<EOF
#!/bin/bash
args=() secs=60
while [ \$# -gt 0 ]; do
    case \$1 in
    --root) args+=(--root $DEV/fw/$FW/rootfs); shift ;;
    --devicetree) args+=(--devicetree $DEV/fw/$FW/DeviceTree.bin); shift ;;
    --overlay) ov=\$2; args+=(--overlay $DEV/gate/ov); shift ;;
    --seconds) secs=\$2; args+=(--seconds "\$2"); shift ;;
    *) args+=("\$1") ;;
    esac
    shift
done
A="$ADB -s $S"
\$A shell "rm -rf $DEV/gate/ov && mkdir -p $DEV/gate/ov" </dev/null || exit 97
(cd "\$ov" && COPYFILE_DISABLE=1 tar -c -f - .) | \$A shell -T "tar -x -f - -C $DEV/gate/ov" || exit 97
q=
for a in "\${args[@]}"; do q="\$q '\$a'"; done
\$A shell -T "cd $DEV/gate && PURPLISH_DNS=10.0.2.3 PURPLISH_TZ=Europe/London TMPDIR=$DEV/gate timeout \$((secs + 50)) ./ios-user \$q" </dev/null
EOF
    chmod +x "$R/ios-user-adb"
}
guest_part() {
    [ -n "$B" ] || { skip "guest: no ios-user"; return; }
    [ -f "$BASELINE/runner.py" ] && [ -f "$BASELINE/compare.py" ] || { skip "guest: no runner.py and compare.py in $BASELINE"; return; }
    "$here/android-device.sh" firmware "$PROFILE" "$FIRMWARE" --shell >"$R/firmware-shell.log" 2>&1 ||
        { fail "guest: firmware ($R/firmware-shell.log)"; return; }
    adbs shell "mkdir -p $DEV/gate" </dev/null
    adbs push "$B/ios-user" "$DEV/gate/ios-user" >/dev/null </dev/null && adbs shell "chmod 755 $DEV/gate/ios-user" </dev/null ||
        { fail "guest: cannot push ios-user"; return; }
    make_wrapper
    local before=$failed name k code verdict rest line
    FIRMWARE="$FIRMWARE" "$repo/tools/bootlock.sh" python3 "$BASELINE/runner.py" tests "$R/ios-user-adb" "$R/out" --runs 1 \
        >"$R/guest.log" 2>&1 || fail "guest: runner.py did not finish ($R/guest.log)"
    [ -s "$R/out/tests/results.tsv" ] || { fail "guest: no results"; return; }
    python3 "$BASELINE/compare.py" "$BASELINE/mac" "$R/out" >"$R/compare-tests.log" 2>&1
    grep -q '^compare: ' "$R/compare-tests.log" || fail "guest: compare.py failed ($R/compare-tests.log)"
    while IFS= read -r line; do fail "guest: ${line#PROBLEM: }"; done < <(grep '^PROBLEM: tests' "$R/compare-tests.log")
    while IFS=$'\t' read -r name k code verdict rest; do
        case $verdict in
        fail | crash | timeout)
            grep -q "^$name " <<<"$KNOWN_GUEST_FAIL" || fail "guest: $name $verdict (exit $code, $R/out/tests/$name/run$k.log)" ;;
        esac
    done <"$R/out/tests/results.tsv"
    [ $failed != $before ] || pass "guest: $(wc -l <"$R/out/tests/results.tsv" | tr -d ' ') programs"
}
wanted guest && guest_part

# ---- boot inside the app
# Compares a screen picture with the baseline's: pnglite.py reads both, then per cell of its grid the mean of each
# of R, G and B, from a row downwards (3: below the status bar; 13: below the lock screen's clock). Prints the mean
# difference and the percentage of cells that differ by more than 30 in some channel. compare.py's own measure is
# not used: it sums the channels, and lets a blank dock or a blank row of icons pass.
picdiff() {   # picdiff <png> <baseline png> <first row>
    python3 -I - "$BASELINE" "$1" "$2" "$3" <<'EOF'
import sys
sys.path.insert(0, sys.argv[1])
import pnglite

def cells(path, first):
    w, h, ch, rows = pnglite.read(path)
    out = []
    for gy in range(first, pnglite.GH):
        for gx in range(pnglite.GW):
            s = [0, 0, 0]
            for dy in (0.2, 0.5, 0.8):
                row = rows[int((gy + dy) * h / pnglite.GH)]
                for dx in (0.2, 0.5, 0.8):
                    i = int((gx + dx) * w / pnglite.GW) * ch
                    for c in range(3):
                        s[c] += row[i + min(c, ch - 1)]
            out.append([v / 9 for v in s])
    return (w, h), out

try:
    size_a, a = cells(sys.argv[2], int(sys.argv[4]))
    size_b, b = cells(sys.argv[3], int(sys.argv[4]))
    if size_a != size_b:
        print("999 100 size %dx%d, not %dx%d" % (size_a + size_b))
    else:
        d = [[abs(x - y) for x, y in zip(p, q)] for p, q in zip(a, b)]
        print("%.1f %.1f" % (sum(map(sum, d)) / (3 * len(d)), 100 * sum(max(c) > 30 for c in d) / len(d)))
except Exception as e:
    print("999 100 " + str(e))
EOF
}
near() {   # near "<mean> <percent> ..."
    awk -v d="$1" 'BEGIN { split(d, v, " "); exit !(d != "" && v[1] <= 3 && v[2] <= 1.2) }'
}
cpu_ticks() {   # utime + stime of a process
    adbs shell su 0 cat "/proc/$1/stat" </dev/null 2>/dev/null | sed 's/.*) //' | awk '{ print $12 + $13 }'
}
boot_one() {   # boot_one <off|on>
    local gl=$1 d="$R/boot-$1" base="$BASELINE/mac/boot/gl-$1/png" token url t0 d_home d_lock swiped=0 pid a b pct
    mkdir -p "$d"
    [ -f "$base/home.png" ] || { fail "boot GL $gl: the baseline has no $base/home.png"; return; }
    adbs shell am force-stop "$PKG" </dev/null
    local glflag=
    [ "$gl" = on ] && glflag=--gl
    "$here/android-device.sh" overlay "$FW" $glflag --app >"$d/overlay.log" 2>&1 || { fail "boot GL $gl: overlay ($d/overlay.log)"; return; }
    adbs logcat -c </dev/null 2>/dev/null
    adbs shell am start -n "$PKG/.MainActivity" --ez start true --es fw "$FW" --es gl "$gl" </dev/null >"$d/am.log" 2>&1
    adbs forward "tcp:$API_LOCAL" tcp:7341 >/dev/null </dev/null
    t0=$SECONDS
    while :; do
        sleep 4
        token=$(adbs shell run-as "$PKG" cat files/api.token </dev/null 2>/dev/null | tr -d '\r\n')
        url="ws://127.0.0.1:$API_LOCAL/?token=$token"
        rm -f "$d/now.png"
        limit 40 node "$repo/apprt/android/test/check.mjs" "$url" --png "$d/now.png" >"$d/check.log" 2>&1
        if [ -s "$d/now.png" ]; then
            d_home=$(picdiff "$d/now.png" "$base/home.png" 3)
            near "$d_home" && break
            cp "$d/now.png" "$d/last.png"
            d_lock=$(picdiff "$d/now.png" "$base/lock.png" 13)
            if near "$d_lock" && [ $((SECONDS - swiped)) -gt 25 ]; then
                swiped=$SECONDS
                limit 60 node "$repo/apprt/android/test/check.mjs" "$url" --swipe 115,1039,600,1039 >>"$d/check.log" 2>&1
            fi
        fi
        if [ $((SECONDS - t0)) -gt "$HOME_WAIT" ]; then
            fail "boot GL $gl: no Home after $HOME_WAIT s (last picture $d/last.png, difference ${d_home:-none}; $d/check.log)"
            "$here/android-device.sh" pull-log "$d/logs" >/dev/null 2>&1
            adbs shell am force-stop "$PKG" </dev/null
            return
        fi
    done
    pass "boot GL $gl: Home after $((SECONDS - t0)) s; mean difference and % of cells off the baseline: $d_home"
    sleep 10
    pid=$(adbs shell pidof "$PKG:core" </dev/null | tr -d '\r')
    a=$(cpu_ticks "$pid") && sleep 20 && b=$(cpu_ticks "$pid")
    if [ -z "$pid" ] || [ -z "${a:-}" ] || [ -z "${b:-}" ]; then
        fail "boot GL $gl: the core is gone, or its CPU time cannot be read"
    else
        pct=$(((b - a) * 100 / (20 * 100)))
        [ "$pct" -le "$IDLE_MAX" ] && pass "boot GL $gl: idle at Home $pct% of a core" ||
            fail "boot GL $gl: idle at Home $pct% of a core (limit $IDLE_MAX%)"
    fi
    "$here/android-device.sh" pull-log "$d/logs" >/dev/null 2>&1
    adbs shell am force-stop "$PKG" </dev/null
}
boot_part() {
    [ -n "$CORE" ] || { skip "boot: no libpurplish.so"; return; }
    [ -f "$repo/apprt/android/build.sh" ] || { skip "boot: no app yet (apprt/android)"; return; }
    [ -f "$repo/apprt/android/test/check.mjs" ] && command -v node >/dev/null ||
        { skip "boot: no apprt/android/test/check.mjs, or no node"; return; }
    [ -f "$BASELINE/pnglite.py" ] && [ -d "$BASELINE/mac/boot" ] || { skip "boot: no baseline pictures in $BASELINE"; return; }
    OUT="$R/app" bash "$repo/apprt/android/build.sh" --core "$CORE" >"$R/app-build.log" 2>&1 ||
        { fail "boot: the app does not build ($R/app-build.log)"; return; }
    "$here/android-device.sh" install "$R/app/purplish.apk" >"$R/install.log" 2>&1 ||
        { fail "boot: install ($R/install.log)"; return; }
    "$here/android-device.sh" firmware "$PROFILE" "$FIRMWARE" --app >"$R/firmware-app.log" 2>&1 ||
        { fail "boot: firmware ($R/firmware-app.log)"; return; }
    local gl
    for gl in off on; do
        if [ "${PURPLISH_GATE_LOCKED:-}" = 1 ]; then boot_one "$gl"; else
            # One boot at a time on this Mac: hold the lock while this one runs.
            local lockdir="$R/lock-$gl" holder n=0
            mkdir -p "$lockdir"
            "$repo/tools/bootlock.sh" sh -c 'touch "$1/held"; while [ ! -f "$1/done" ]; do sleep 1; done' x "$lockdir" &
            holder=$!
            while [ ! -f "$lockdir/held" ] && [ $n -lt 1800 ]; do sleep 1; n=$((n + 1)); done
            [ -f "$lockdir/held" ] || { fail "boot GL $gl: no boot lock after 30 min"; kill $holder 2>/dev/null; continue; }
            boot_one "$gl"
            touch "$lockdir/done"
            wait $holder
        fi
    done
}
wanted boot && boot_part

[ $ran -gt 0 ] || fail "nothing ran"
if [ $failed = 0 ]; then echo "PASS ($ran checks, $skipped skipped, API $api)"; else echo "FAIL ($failed failed, $ran passed, $skipped skipped, API $api)"; fi
[ $failed = 0 ]
