#!/bin/bash
# Start, stop, crash and restart of the app with the stand-in core (build.sh without --core), driven by
# `adb shell am start`. Needs the app installed with `adb install -g -r` on a device or emulator.
#   apprt/android/test/lifecycle.sh [adb serial]        (default emulator-5610)
# Uses $ANDROID_HOME/platform-tools/adb. Exit status 1 if a check failed.
set -u
S=${1:-emulator-5610}
adbs() { "${ANDROID_HOME:?}/platform-tools/adb" -s "$S" "$@"; }
PKG=org.purplish.app
API="--api 127.0.0.1:7341"
fails=0

start() {   # start <am extras...>
    adbs shell "am start -n $PKG/.MainActivity $*" >/dev/null 2>&1 </dev/null
}
run() {   # run <core arguments>
    start "--ez start true --es args '$1'"
}
# A mark, not `logcat -c`: on Android 11 cleared lines can come back.
mark() { adbs shell log -t purplish LIFECYCLE-MARK </dev/null; }
said() {
    adbs logcat -d -s purplish:I </dev/null | sed -n 's/.*purplish: //p' |
        awk '/LIFECYCLE-MARK/ { out = ""; next } { out = out $0 "\n" } END { printf "%s", out }'
}
corepid() { adbs shell ps -A -o PID,NAME </dev/null | awk -v n="$PKG:core" '$2 == n {print $1}'; }
expect() {   # expect <name> <extended regex> [seconds]
    local n=0
    until said | grep -qE "$2"; do
        n=$((n + 1))
        if [ $n -gt $((${3:-20} * 2)) ]; then
            echo "FAIL $1: no line like '$2'; said:"
            said | tail -6 | cut -c1-200
            fails=$((fails + 1))
            return 1
        fi
        sleep 0.5
    done
    echo "ok   $1: $(said | grep -E "$2" | tail -1 | cut -c1-150)"
}
fresh() {
    adbs shell am force-stop $PKG </dev/null
    mark
}

fresh
run "$API"
expect "start" "activity: running, pid [0-9]+"
first=$(corepid)
mark
run "$API"
expect "start while running" "running already, pid $first"

mark
start --ez stop true
expect "stop through the API" "stopped: exit status 0"

mark
run "$API"
expect "start again" "activity: running, pid [0-9]+" && sleep 1
[ -n "$(corepid)" ] && [ "$(corepid)" != "$first" ] && echo "ok   a new process: $(corepid), was $first" ||
    { echo "FAIL core pid '$(corepid)', was $first"; fails=$((fails + 1)); }

fresh
start "--ez start true --ez view false --es args '$API'"
sleep 3
start --ez stop true
expect "stop with no API client" "stopped: killed by signal 9"

for case in "clean exit|--exit 0 --after 3|core ended: exit status 0" \
            "exit code|--exit 7 --after 3|core ended: exit status 7" \
            "core returns|--return 1|core ended: exit status 1" \
            "segfault|--segv --after 3|core ended: native crash, signal 11" \
            "abort|--abort --after 3|core ended: native crash, signal 6"; do
    IFS='|' read -r name args want <<<"$case"
    fresh
    run "$API $args"
    expect "$name" "$want"
done

fresh
run "$API --segv --after 2"
expect "crash 1 of 2" "core ended: native crash"
mark
run "$API --segv --after 2"
expect "crash 2 of 2" "core ended: native crash"
mark
run "$API"
expect "start after two quick crashes" "activity: running, pid [0-9]+"

fresh
run "$API --exit 3 --after 14"
expect "exit 3 (iOS restart)" "core ended: exit status 3" 30
expect "  started again by itself" "activity: running, pid [0-9]+.*" 10
sleep 1
[ "$(said | grep -c 'core: started')" -ge 2 ] && echo "ok   two processes started" || { echo "FAIL no second start"; fails=$((fails + 1)); }

fresh
run "$API --exit 5 --after 6"
expect "start" "activity: running"
adbs shell input keyevent KEYCODE_HOME </dev/null
sleep 8
start
expect "ended while the activity was away" "core ended: exit status 5"

fresh
run "$API"
expect "start" "activity: running"
pid=$(corepid)
adbs shell input keyevent KEYCODE_BACK </dev/null
sleep 2
mark
start
expect "reopened activity finds the core" "activity: running, pid $pid"

n=$(adbs shell run-as $PKG ls files/log </dev/null | grep -c '^core')
[ "$n" = 5 ] && echo "ok   5 logs kept" || { echo "FAIL logs kept: $n"; fails=$((fails + 1)); }
fresh
echo "$fails failed"
[ $fails = 0 ]
