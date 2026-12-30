#!/bin/bash
# android-gate.sh: PASS or FAIL for the Android build, in an emulator.
#
#   tools/android-gate.sh [--api 30|36|36-16k] [part...]      parts (default all): tests guest boot
#
#   tests   the port tests, tools/android-tests.sh --app (in an app, where Android's rules apply); its two
#           benchmarks are left out
#   guest   the guest test programs (tools/gate/runner.py), with the NDK ios-user from adb shell
#   boot    6.1.4 inside the app, where Android's rules apply, GL off and on: lock screen, unlock, Home (checked
#           against tools/picture-refs before anything is measured), then idle CPU of the whole app process; the
#           Android screen itself (screencap) is checked too, when the app shows the guest in a SurfaceView
#   shellboot   not in "all" and not counted: the same boot from adb shell (tools/android-gate/bootdrive.py),
#           to tell a fault of the core from one of the app
# A part that lacks something (a script, a library, the baseline folder) is skipped with a line that says so, and
# the last line names it: never a bare PASS. FAIL if a part fails, or if nothing ran at all. The emulator is started with tools/android-device.sh
# (which takes turns: EMU_NEXT, TASK; another AVD: AVD=) and stopped at the end if this script started it. A guest
# boot holds tools/bootlock.sh.
# Env: PORT (5620), OUT (~/Developer/ios-android-gate), BASELINE or PURPLISH_BASELINE (~/Developer/ios-linux-baseline,
# not in git: inputs/ with the guest programs and the overlay the boots start from, mac/ with the expected results),
# PICTURE_REFS (tools/picture-refs), FIRMWARE (the 6.1.4 n41ap folder with rootfs/, DeviceTree.bin,
# rootfs.manifest.tsv), CORE_ARGS (more arguments for tools/android-core.sh), IDLE_MAX (% of a core at Home, 30),
# KEEP=1 (leave the emulator running).
set -u
set -o pipefail
here=$(cd "$(dirname "$0")" && pwd)
repo=$(cd "$here/.." && pwd)
PORT=${PORT:-5620}
OUT=${OUT:-$HOME/Developer/ios-android-gate}
BASELINE=${BASELINE:-${PURPLISH_BASELINE:-$HOME/Developer/ios-linux-baseline}}
export PURPLISH_BASELINE=$BASELINE OVERLAY_INPUTS=${OVERLAY_INPUTS:-$BASELINE/inputs}
FIRMWARE=${FIRMWARE:-"/Volumes/Extreme Pro/Projects/Purplish/devices/n41ap-10B350/root"}
PICTURE_REFS=${PICTURE_REFS:-$repo/tools/picture-refs}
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
    tests | guest | boot | shellboot) parts+=("$1") ;;
    *) sed -n '2,24p' "$0" >&2; exit 2 ;;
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
failed=0 ran=0 skipped=0 skips=""
fail() { echo "FAIL  $*"; failed=$((failed + 1)); }
pass() { echo "PASS  $*"; ran=$((ran + 1)); }
skip() { echo "SKIP  $1 part skipped: $2"; skipped=$((skipped + 1)); skips="$skips $1"; }   # skip <part> <why>
has_baseline() {   # has_baseline <part> <what it needs in the baseline folder...>
    local part=$1 f
    shift
    [ -d "$BASELINE" ] || { skip "$part" "no baseline folder ($BASELINE)"; return 1; }
    for f in "$@"; do
        [ -e "$BASELINE/$f" ] || { skip "$part" "no $f in the baseline folder ($BASELINE)"; return 1; }
    done
}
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
build_core() {
    [ -f "$here/android-core.sh" ] || { skip build "no tools/android-core.sh yet"; return 1; }
    # shellcheck disable=SC2086
    "$here/android-core.sh" -n "$BUILD" ${CORE_ARGS:-} ios-user libpurplish.so >"$R/build.log" 2>&1 ||
        { fail "build: tools/android-core.sh ($R/build.log)"; return 1; }
    B="$HOME/Developer/ios-android-$BUILD"
    CORE="$B/libpurplish.so"
    [ -x "$B/ios-user" ] && [ -f "$CORE" ] || { fail "build: ios-user or libpurplish.so missing in $B"; return 1; }
    pass "build: ios-user and libpurplish.so"
}
if wanted guest || wanted boot || wanted shellboot; then build_core; fi

# ---- port tests
if wanted tests; then
    if [ ! -f "$here/android-tests.sh" ]; then
        skip tests "no tools/android-tests.sh"
    elif SKIP="${SKIP:-jit:speed kqueue:bench}" REUSE=1 OUT="$R/tests" "$here/android-tests.sh" --api "${api%-16k}" \
        --app --page "$want_page" >"$R/tests.log" 2>&1; then
        pass "tests: $(grep -c ' code=' "$R/tests.log") rows, all passed ($R/tests.log)"
    else
        fail "tests: tools/android-tests.sh ($R/tests.log)"
        grep -E 'FAIL|SIG[0-9]|TIMEOUT|NOT BUILT|APP-DIED' "$R/tests.log" | head -8 | cut -c1-160
    fi
fi

# ---- what runs from adb shell
# The firmware and ios-user (with the FFmpeg libraries it loads from its own folder) under /data/local/tmp.
shell_ready() {   # shell_ready <part>
    [ -n "$B" ] || { skip "$1" "no ios-user"; return 1; }
    "$here/android-device.sh" firmware "$PROFILE" "$FIRMWARE" --shell >"$R/firmware-shell.log" 2>&1 ||
        { fail "$1: firmware ($R/firmware-shell.log)"; return 1; }
    adbs shell "mkdir -p $DEV/gate" </dev/null
    local f
    for f in "$B/ios-user" "$B/libavcodec.so" "$B/libavutil.so"; do
        [ -f "$f" ] || [ "$f" = "$B/ios-user" ] || continue   # a build without FFmpeg
        adbs push "$f" "$DEV/gate/" >>"$R/push.log" 2>&1 </dev/null || { fail "$1: cannot push $f"; return 1; }
    done
    adbs shell "chmod 755 $DEV/gate/ios-user" </dev/null || { fail "$1: cannot push ios-user"; return 1; }
}
locked() {   # under tools/bootlock.sh, unless the caller holds it already
    if [ "${PURPLISH_GATE_LOCKED:-}" = 1 ]; then "$@"; else "$repo/tools/bootlock.sh" "$@"; fi
}

guest_part() {
    has_baseline guest inputs/guest mac/tests || return
    shell_ready guest || return
    local before=$failed name k code verdict rest
    ANDROID_HOME="$ANDROID_HOME" FIRMWARE="$FIRMWARE" locked python3 -B "$here/android-gate/guesttests.py" \
        --serial "$S" --work "$DEV/gate/work" --bin "$DEV/gate/ios-user" --firmware "$DEV/fw/$FW" \
        --baseline "$BASELINE" --out "$R/guest" >"$R/guest.log" 2>&1 ||
        fail "guest: $(grep -m3 '^PROBLEM\|Error' "$R/guest.log" | tr '\n' ' ' | cut -c1-200) ($R/guest.log)"
    grep '^network:' "$R/guest.log"
    [ -s "$R/guest/tests/results.tsv" ] || { fail "guest: no results ($R/guest.log)"; return; }
    while IFS=$'\t' read -r name k code verdict rest; do
        case $verdict in
        fail | crash | timeout)
            grep -q "^$name " <<<"$KNOWN_GUEST_FAIL" || fail "guest: $name $verdict (exit $code, $R/guest/tests/$name/run$k.log)" ;;
        esac
    done <"$R/guest/tests/results.tsv"
    [ $failed != $before ] || pass "guest: $(wc -l <"$R/guest/tests/results.tsv" | tr -d ' ') programs"
}
wanted guest && guest_part

# ---- boot inside the app
idle_cpu() {   # idle_cpu <metrics.json>: percent of a core over the idle window, whole process
    python3 -I -c 'import json, sys; print(json.load(open(sys.argv[1]))["idle"]["first"]["cpu_pct"])' "$1" 2>/dev/null
}
lock_picture() {   # lock_picture <metrics.json>
    python3 -I -c 'import json, sys; m = json.load(open(sys.argv[1]))["marks"]; print(m["lock_text"]); sys.exit(not m["lock_ok"])' "$1" 2>/dev/null
}
boot_one() {   # boot_one <off|on>
    local gl=$1 d="$R/boot-$1" glflag="" pct text
    mkdir -p "$d"
    [ "$gl" = on ] && glflag=--gl
    adbs shell am force-stop "$PKG" </dev/null
    "$here/android-device.sh" overlay "$FW" $glflag --app >"$d/overlay.log" 2>&1 || { fail "boot GL $gl: overlay ($d/overlay.log)"; return; }
    if ANDROID_HOME="$ANDROID_HOME" locked python3 -B "$here/android-gate/appboot.py" --serial "$S" --fw "$FW" \
        --gl "$gl" --out "$d" --refs "$PICTURE_REFS" --api-port "$API_LOCAL" >"$d/boot.log" 2>&1; then
        pass "boot GL $gl: $(grep -m1 '^Home: ' "$d/boot.log")"
    else
        fail "boot GL $gl: $({ grep -m1 '^ERROR' "$d/boot.log" || tail -1 "$d/boot.log"; } | cut -c1-220) ($d/boot.log)"
        "$here/android-device.sh" pull-log "$d/logs" >/dev/null 2>&1
    fi
    text=$(grep -m1 '^Screen: ' "$d/boot.log" | cut -c9-220)
    case $text in
    "ok "*) pass "boot GL $gl: the Android screen shows Home: ${text#ok }" ;;
    "not checked"*) skip "screen-gl-$gl" "${text#not checked, }" ;;
    "") ;;   # Home was not reached: already a failure above
    *) fail "boot GL $gl: the picture on the Android screen: ${text#FAIL } ($d/screen.png)" ;;
    esac
    if text=$(lock_picture "$d/metrics.json"); then pass "boot GL $gl: lock screen: $text"
    else fail "boot GL $gl: lock screen picture: ${text:-none taken}"; fi
    pct=$(idle_cpu "$d/metrics.json")
    if [ -z "$pct" ]; then fail "boot GL $gl: idle CPU not measured"
    elif awk -v p="$pct" -v m="$IDLE_MAX" 'BEGIN { exit !(p <= m) }'; then pass "boot GL $gl: idle at Home $pct% of a core"
    else fail "boot GL $gl: idle at Home $pct% of a core (limit $IDLE_MAX%)"; fi
}
boot_part() {
    has_baseline boot inputs/overlay-base-n41ap614 inputs/overlay-attrs.tsv || return
    [ -n "$CORE" ] || { skip boot "no libpurplish.so"; return; }
    [ -f "$repo/apprt/android/build.sh" ] || { skip boot "no app yet (apprt/android)"; return; }
    command -v node >/dev/null || { skip boot "no node (it drives the app through its API)"; return; }
    OUT="$R/app" bash "$repo/apprt/android/build.sh" --core "$CORE" >"$R/app-build.log" 2>&1 ||
        { fail "boot: the app does not build ($R/app-build.log)"; return; }
    "$here/android-device.sh" install "$R/app/purplish.apk" >"$R/install.log" 2>&1 ||
        { fail "boot: install ($R/install.log)"; return; }
    "$here/android-device.sh" firmware "$PROFILE" "$FIRMWARE" --app >"$R/firmware-app.log" 2>&1 ||
        { fail "boot: firmware ($R/firmware-app.log)"; return; }
    boot_one off
    boot_one on
}
wanted boot && boot_part

# ---- the same boot from adb shell, for debugging: reported, never counted
shell_boot_part() {
    has_baseline shellboot inputs/overlay-base-n41ap614 inputs/overlay-attrs.tsv || return
    shell_ready shellboot || return
    local gl glflag
    for gl in off on; do
        glflag=""
        [ "$gl" = on ] && glflag=--gl
        "$here/android-device.sh" overlay "$FW" $glflag --shell >"$R/shell-overlay-$gl.log" 2>&1 ||
            { echo "NOTE  shellboot GL $gl: overlay ($R/shell-overlay-$gl.log)"; continue; }
        if ANDROID_HOME="$ANDROID_HOME" locked python3 -B "$here/android-gate/bootdrive.py" --serial "$S" \
            --work "$DEV/gate/boot" --bin "$DEV/gate/ios-user" --firmware "$DEV/fw/$FW" --overlay "$DEV/ov/$FW" \
            --gl "$gl" --out "$R/shellboot-$gl" >"$R/shellboot-$gl.log" 2>&1; then
            echo "NOTE  shellboot GL $gl: reached Home ($R/shellboot-$gl)"
        else
            echo "NOTE  shellboot GL $gl: did not finish ($R/shellboot-$gl.log)"
        fi
    done
}
wanted shellboot && shell_boot_part

[ $ran -gt 0 ] || fail "nothing ran"
not=${skips:+, but skipped:$skips}
if [ $failed = 0 ]; then echo "PASS$not ($ran checks, $skipped skipped, API $api)"; else echo "FAIL$not ($failed failed, $ran passed, $skipped skipped, API $api)"; fi
[ $failed = 0 ]
