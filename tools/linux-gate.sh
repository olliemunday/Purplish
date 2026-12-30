#!/bin/bash
# Regression gate for the Linux core. From the Mac (or inside Linux):
#   tools/linux-gate.sh [-n NAME] [--no-build]
# Builds (~/build/NAME in the VM, default "gate"), runs the port tests, the guest tests against the Mac's saved
# results and one boot with GL off and one with GL on. Ends with PASS or FAIL and the list of failures; exit 0 or 1.
# About 6 minutes with the core already built, plus the wait for the boot lock.
# The guest and boot parts start from the baseline folder (not in git: inputs/ with the guest programs and the boots'
# overlay, mac/ with the expected results). Without it they are skipped, and the last line says so: never a bare PASS.
# Env: PURPLISH_BASELINE (~/Developer/ios-linux-baseline), PURPLISH_LINUX_VM, JOBS (4), GATE_PART (all, or any of
#      "port guest boot"). Sanitizer, damaged-input and stress runs are not part of the gate.
set -u
ROOT=$(cd "$(dirname "$0")/.." && pwd)
VM=${PURPLISH_LINUX_VM:-purplish-linux}
PARTS=${GATE_PART:-port guest boot}

# --- known differences ----------------------------------------------------------------------------------------
# Guest programs that fail on the Mac as well (mac/tests/results.tsv). Anything else that fails, crashes or times
# out fails the gate, nettest included.
KNOWN_GUEST_FAIL="
notifytest-alone    needs a booted system (no notifyd runs): fails on the Mac too
notifytest-launch2  iOS 6 notifyd exits with 'launchd checkin failed', so there is no server: as on the Mac
"
# Lines kqueue_test prints on Linux that differ from plat/tests/kqueue_test.macos.txt (inotify and epoll limits).
KNOWN_KQUEUE='  poll kq drained, before kevent: not readable
  truncate longer: 1 {v VNODE ADD|CLEAR ff=WRITE|EXTEND data=0 ud=1}
  replaced: 1 {t VNODE ADD|CLEAR ff=DELETE|LINK data=0 ud=1}
  pipe drained: 0
  poll outer: not readable'

TESTS="alias_test guest_mem_test jit_test jitmem_test meminfo_test file_abi_test events_test kqueue_test seed_test
plist_file_test plist_test servers_test install_queue_test net_test sock_abi_test xattr_test names_test siri_test apptapp_test pty_test
thread_test ipsw_test h264_test aac_test services_test crypto_test errno_test hostinfo_test http_test
gles_regex_test gles_scenes gles_pvrtc gles_surface_hold gles_keep host_logic_test host_out_test sdl_demo
camera_host_test host_in_test api_input_test overlay_import gfx_turn"

# --- inside Linux ---------------------------------------------------------------------------------------------
fail() { echo "FAIL $1" >> "$W/failures"; echo "  FAIL $1"; }
skip() { echo "$1" >> "$W/skips"; echo "  SKIP $1 part skipped: $2"; }   # skip <part> <why>
has_baseline() {   # has_baseline <part> <what it needs in the baseline folder...>
    local part=$1 f
    shift
    [ -d "$BASE" ] || { skip "$part" "no baseline folder ($BASE)"; return 1; }
    for f in "$@"; do
        [ -e "$BASE/$f" ] || { skip "$part" "no $f in the baseline folder ($BASE)"; return 1; }
    done
}

run() {   # run <name> <limit s> <command...>: one port test in its own empty folder, $T
    local name=$1 limit=$2; shift 2
    local T=$W/t/$name s=$SECONDS
    mkdir -p "$T/w" "$T/tmp"
    local cmd=() a
    for a in "$@"; do cmd+=("${a//@T@/$T/w}"); done
    (cd "$B" && TMPDIR=$T/tmp timeout "$limit" "${cmd[@]}") > "$W/logs/$name.log" 2>&1
    local rc=$?
    chmod -R u+rwx "$T" 2>/dev/null; rm -rf "$T"
    printf '  %-12s %3ss rc=%d\n' "$name" $((SECONDS - s)) $rc
    [ $rc = 0 ] || fail "port: $name (rc=$rc, $W/logs/$name.log)"
}

port_tests() {
    echo "== port tests"
    local D=$ROOT/native/plat/tests/data FW
    FW=$(readlink -f "$FIRMWARE")
    # These measure time or wake-ups: one at a time.
    run events 120 ./events_test
    run kqueue 120 ./kqueue_test
    run kqueue_linux 120 ./kqueue_test --linux
    run thread 60 ./thread_test
    run meminfo 60 ./meminfo_test
    local got
    # A repeating timer may have fired twice by the time a busy machine reads it.
    got=$(diff <(grep -v '^#' "$W/logs/kqueue.log" | sed '/^  first expiry: /s/ data=2 / data=1 /') "$ROOT/native/plat/tests/kqueue_test.macos.txt" | sed -n 's/^< //p')
    [ "$got" = "$KNOWN_KQUEUE" ] || fail "port: kqueue log differs from the Mac's beyond the known lines ($W/logs/kqueue.log)"
    # The rest, four at a time.
    par() { while [ "$(jobs -rp | wc -l)" -ge 4 ]; do wait -n; done; run "$@" & }
    par services 300 ./services_test
    par ipsw 300 ./ipsw_test @T@/d
    par plist 200 ./plist_test
    par servers 200 ./servers_test
    par install-queue 120 ./install_queue_test
    par http 200 python3 "$ROOT/native/plat/tests/http_test_server.py" "$B/http_test"
    par xattr 200 ./xattr_test @T@ 4 4 4000
    par gfx_turn 60 ./gfx_turn
    par names 120 ./names_test @T@ 10 10
    par names_hl 120 env IOSUSER_HARDLINKS=1 ./names_test @T@ 10 10
    par siri 200 ./siri_test "$D"
    par apptapp 100 ./apptapp_test "$D"
    par alias 100 ./alias_test @T@
    par guest_mem 100 ./guest_mem_test @T@
    par jit 100 ./jit_test
    par jitmem 100 ./jitmem_test
    par file_abi 60 ./file_abi_test @T@
    par seed 100 ./seed_test seed auto "$FW/rootfs" "$FW/DeviceTree.bin" @T@/ov
    par plist_file 60 ./plist_file_test
    par net 100 ./net_test
    par sock_abi 100 ./sock_abi_test
    par pty 100 ./pty_test
    par h264 100 ./h264_test "$D"
    par aac 100 ./aac_test "$D"
    par crypto 100 ./crypto_test
    par errno 60 ./errno_test
    par hostinfo 60 ./hostinfo_test
    par gles_regex 60 ./gles_regex_test
    par gles_scenes 100 "$ROOT/native/plat/tests/gles_scenes.sh" ./gles_scenes "$D" @T@
    par gles_pvrtc 100 ./gles_pvrtc --budget
    par gles_surface_hold 60 ./gles_surface_hold
    par gles_keep 100 ./gles_keep
    par guestfs 120 ./guestfs_test
    par host_logic 200 ./host_logic_test
    par host_out 60 ./host_out_test
    par host_in 60 ./host_in_test
    par camera 100 ./camera_host_test
    par api_input 60 ./api_input_test
    par sdl 100 ./sdl_demo --selfcheck @T@    # says so and passes in a build without SDL
    par sdl_nodisplay 30 ./sdl_demo --nodisplay
    wait
}

guest_tests() {
    echo "== guest tests"
    local s=$SECONDS
    SCRATCH=$W/ov python3 -B "$ROOT/tools/gate/runner.py" tests "$B/ios-user" "$W/out" --runs 1 > "$W/logs/guest.log" 2>&1 ||
        fail "guest: runner.py did not finish ($W/logs/guest.log)"
    sed -n 's/^network:/  network:/p' "$W/logs/guest.log"
    python3 -B "$ROOT/tools/gate/compare.py" "$BASE/mac" "$W/out" > "$W/logs/compare-tests.log" 2>&1
    local line
    while IFS= read -r line; do fail "guest: ${line#PROBLEM: }"; done < <(grep '^PROBLEM: tests' "$W/logs/compare-tests.log")
    # A crash of compare.py also exits 1: only its last line says that it compared.
    grep -q '^compare: ' "$W/logs/compare-tests.log" || fail "guest: compare.py failed ($W/logs/compare-tests.log)"
    local name k code verdict rest
    while IFS=$'\t' read -r name k code verdict rest; do
        case $verdict in
        fail|crash|timeout)
            grep -q "^$name " <<< "$KNOWN_GUEST_FAIL" || fail "guest: $name $verdict (exit $code, $W/out/tests/$name/run$k.log)" ;;
        esac
    done < "$W/out/tests/results.tsv"
    [ -s "$W/out/tests/results.tsv" ] || fail "guest: no results"
    echo "  $(cut -f1 "$W/out/tests/results.tsv" 2>/dev/null | wc -l) programs, $((SECONDS - s)) s"
}

# The saved screens against tools/picture-refs, on the check that tools/android-gate.sh uses too.
pictures() {
    local gl screen out
    for gl in off on; do
        for screen in home lock; do
            out=$(python3 "$ROOT/tools/picture_check.py" "$screen" "$W/out/boot/gl-$gl/png/$screen.png" \
                "$ROOT/tools/picture-refs/ios6.1.4-n41ap-$screen-gl-$gl.txt" 2>&1) ||
                fail "boot: GL $gl $screen.png is not the expected picture ($out)"
            echo "  GL $gl $out"
        done
    done
}

boots() {
    echo "== boots"
    local base=$W/overlay-base gl s
    cp -a "$BASE/inputs/overlay-base-n41ap614" "$base"
    "$B/overlay_import" "$base" "$BASE/inputs/overlay-attrs.tsv" > "$W/logs/overlay.log" 2>&1 ||
        fail "boot: overlay_import ($W/logs/overlay.log)"
    for gl in off on; do
        s=$SECONDS
        SCRATCH=$W/ov OVERLAY_BASE=$base LOCK_TIMEOUT=120 SETTLE=5 IDLE=5 \
            python3 -B "$ROOT/tools/gate/boot.py" "$B/ios-user" "$W/out/boot/gl-$gl" --gl $gl > "$W/logs/boot-$gl.log" 2>&1 ||
            fail "boot: GL $gl did not reach Home ($W/logs/boot-$gl.log)"
        echo "  GL $gl: $((SECONDS - s)) s"
    done
    pictures

}

folders() {
    B=$HOME/build/$1
    W=$HOME/gate/$1
    FIRMWARE=${FIRMWARE:-"/Volumes/Extreme Pro/Projects/Purplish/devices/n41ap-10B350/root"}
    export FIRMWARE
}

locked() {   # under tools/bootlock.sh
    folders "$1"
    case " $PARTS " in *" guest "*) guest_tests ;; esac
    case " $PARTS " in *" boot "*) boots ;; esac
}

inside() {
    export BASE PURPLISH_BASELINE=$BASE
    folders "$1"
    chmod -R u+rwx "$W" 2>/dev/null
    rm -rf "$W"
    mkdir -p "$W/logs" "$W/t"
    : > "$W/failures"
    : > "$W/skips"
    case " $PARTS " in *" guest "*) has_baseline guest inputs/guest mac/tests || PARTS=${PARTS//guest/} ;; esac
    case " $PARTS " in *" boot "*)
        has_baseline boot inputs/overlay-base-n41ap614 inputs/overlay-attrs.tsv || PARTS=${PARTS//boot/} ;;
    esac
    # guestfs_test is not a CMake target.
    local N=$ROOT/native
    case " $PARTS " in *" port "*)
        clang++ -std=c++20 -O1 -I"$N" -I"$N/plat/linux/compat" "$N/tools/guestfs/guestfs_test.cpp" "$N/kern/guestfs.cpp" \
            "$N/kern/guest_files.cpp" "$N/kern/vfs.cpp" "$N/profile/profile.cpp" "$B/libpurplish_plat.a" "$B/libpurplish_mbedtls.a" -lpthread -lz \
            -o "$B/guestfs_test" > "$W/logs/guestfs-build.log" 2>&1 || fail "build: guestfs_test ($W/logs/guestfs-build.log)"
        port_tests ;;
    esac
    case " $PARTS " in
    *" guest "* | *" boot "*)
        local s=$SECONDS
        GATE_PART="$PARTS" "$ROOT/tools/bootlock.sh" bash "$ROOT/tools/linux-gate.sh" --locked "$1" ||
            fail "guest and boot parts did not finish"
        echo "  guest and boot parts: $((SECONDS - s)) s with the lock wait" ;;
    esac
    rm -rf "$W/ov" "$W/overlay-base" "$W/t"
}

case ${1:-} in
--inside) BASE=${BASE:?}; inside "$2"; exit 0 ;;
--locked) BASE=${BASE:?}; locked "$2"; exit 0 ;;
esac

# --- outside ----------------------------------------------------------------------------------------------------
NAME=gate BUILD=1
while [ $# -gt 0 ]; do
    case $1 in
    -n) NAME=$2; shift ;;
    --no-build) BUILD=0 ;;
    *) echo "usage: tools/linux-gate.sh [-n NAME] [--no-build]" >&2; exit 2 ;;
    esac
    shift
done
START=$SECONDS
if [ "$(uname)" = Linux ]; then
    BASE=${PURPLISH_BASELINE:-/Users/$(id -un)/Developer/ios-linux-baseline}
else
    BASE=${PURPLISH_BASELINE:-$HOME/Developer/ios-linux-baseline}
fi
if [ $BUILD = 1 ]; then
    echo "== build"
    LOG=$(mktemp)
    # shellcheck disable=SC2086
    if ! JOBS=${JOBS:-4} "$ROOT/tools/linux-core.sh" -n "$NAME" ios-user $TESTS > "$LOG" 2>&1; then
        grep -m10 -E 'error|FAILED' "$LOG"
        echo "FAIL"
        echo "  build ($LOG)"
        exit 1
    fi
    rm -f "$LOG"
    echo "  $((SECONDS - START)) s"
fi
ARGS=$(printf '%q ' env "BASE=$BASE" "FIRMWARE=${FIRMWARE:-}" "GATE_PART=$PARTS" bash "$ROOT/tools/linux-gate.sh" --inside "$NAME")
N=$(printf %q "$NAME")
LIST="cd ~ && $ARGS && cat ~/gate/$N/failures > /tmp/gate-$N.failures && cat ~/gate/$N/skips > /tmp/gate-$N.skips"
if [ "$(uname)" = Linux ]; then
    bash -c "$LIST"; RC=$?
    FAILS=$(cat "/tmp/gate-$NAME.failures" 2>/dev/null)
    SKIPS=$(cat "/tmp/gate-$NAME.skips" 2>/dev/null)
else
    orb -m "$VM" bash -c "$LIST"; RC=$?
    FAILS=$(orb -m "$VM" cat "/tmp/gate-$NAME.failures" 2>/dev/null)
    SKIPS=$(orb -m "$VM" cat "/tmp/gate-$NAME.skips" 2>/dev/null)
fi
echo "== $((SECONDS - START)) s"
NOT=${SKIPS:+, but skipped: $(echo $SKIPS)}
if [ $RC = 0 ] && [ -z "$FAILS" ]; then
    echo "PASS$NOT"
    exit 0
fi
echo "FAIL$NOT"
[ $RC = 0 ] || echo "  the run inside Linux ended with $RC"
[ -z "$FAILS" ] || sed 's/^FAIL /  /' <<< "$FAILS"
exit 1
