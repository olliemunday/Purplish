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

corelog() { adbs shell run-as $PKG cat files/log/core.log </dev/null; }
logged() {   # logged <name> <extended regex>
    local n=0
    until corelog | grep -qE "$2"; do
        n=$((n + 1))
        [ $n -le 40 ] || { echo "FAIL $1: not in core.log: $2"; fails=$((fails + 1)); return; }
        sleep 0.5
    done
    echo "ok   $1: $(corelog | grep -E "$2" | tail -1 | cut -c1-150)"
}

fresh
run "$API"
expect "start" "activity: running"
adbs shell svc wifi disable </dev/null
logged "a network change reaches the core" "dummy: network changed"
adbs shell svc wifi enable </dev/null

# The API token: a new one for every start, and never in logcat.
token() { adbs shell run-as $PKG cat files/api.token </dev/null; }
fresh
run "$API"
expect "start" "activity: running"
t1=$(token)
start --ez stop true
expect "stop" "stopped:"
mark
run "$API"
expect "start" "activity: running"
t2=$(token)
[ ${#t1} = 32 ] && [ ${#t2} = 32 ] && [ "$t1" != "$t2" ] && echo "ok   a new API token for every start" ||
    { echo "FAIL tokens: ${#t1} and ${#t2} characters, equal: $([ "$t1" = "$t2" ] && echo yes || echo no)"; fails=$((fails + 1)); }
n=$(adbs logcat -b all -d </dev/null | grep -cE "$t1|$t2")
[ "$n" = 0 ] && echo "ok   neither token in logcat" || { echo "FAIL a token is in $n logcat lines"; fails=$((fails + 1)); }

# Only the activity's process dies; the next activity has to get the core's arguments from the service.
fresh
run "$API --exit 3 --after 25"
expect "start" "activity: running"
pid=$(corepid)
adbs shell input keyevent KEYCODE_HOME </dev/null
sleep 1
adbs shell run-as $PKG kill "$(adbs shell pidof $PKG </dev/null | tr -d '\r')" </dev/null
sleep 1
mark
start
expect "a new activity finds the core" "activity: running, pid $pid"
expect "  and restarts it on exit 3" "core ended: exit status 3" 40
logged "  marked as a restart" "dummy: IOSUSER_RESTARTED=1"
logged "  with the first arguments" "argv\\[[0-9]+\\] = --exit"
[ -n "$(corepid)" ] && [ "$(corepid)" != "$pid" ] && echo "ok     in a new process: $(corepid)" ||
    { echo "FAIL core pid '$(corepid)', was $pid"; fails=$((fails + 1)); }

# The package tool: a job in a foreground service, its end shown by the activity.
fresh
start "--esa tool fake,6,0"
expect "tool job" "activity: tool: starting fake 6 0"
sleep 2
adbs shell dumpsys activity services $PKG/.ToolService </dev/null | grep -q 'isForeground=true' &&
    echo "ok     in the foreground" || { echo "FAIL the tool service is not in the foreground"; fails=$((fails + 1)); }
expect "  and its result" "activity: tool: exit 0 after [0-9.]+ s, peak [0-9]+ MB" 30
mark
start "--esa tool fake,1,7"
expect "tool job that fails" "activity: tool: exit 7 "

# A package in files/state: the core gets what the shared logic planned (BootPlan, here the dummy's).
lockis() {   # lockis <held|free> <name>
    local is
    # flock's descriptor is opened on the command: Android's shell does not hand on one opened with exec. A flock that
    # complains is neither answer.
    is=$(adbs shell "run-as $PKG sh -c 'e=\$(flock -n 9 9<files/state/dummy.lock 2>&1); r=\$?; if [ \$r = 0 ]; then echo free; elif [ -z \"\$e\" ]; then echo held; else echo \"\$e\"; fi'" </dev/null | tr -d '\r')
    [ "$is" = "$1" ] && echo "ok     $2" || { echo "FAIL $2: the lock is '$is'"; fails=$((fails + 1)); }
}
fresh
start "--ez start true --es fw dummy9.9-x1ap --es gl off"
expect "plan boot" "activity: running, pid [0-9]+"
logged "  the plan's device" "argv\\[[0-9]+\\] = dummy9.9:x1ap"
logged "  the app's arguments after it" "argv\\[[0-9]+\\] = --on-reboot"
logged "  the plan's environment" "PURPLISH_DUMMY_PLAN=dummy9.9:x1ap"
logged "  the setting it was given" "PURPLISH_GL=off"
lockis held "the package lock is held"
fresh
sleep 1
lockis free "and free once the core ended"
start "--ez start true --es fw none-x"
logged "plan that fails" "core: cannot start: .*unknown device"

# The plan holds the lock from before the package is read, so a second starter is told, never both.
planned="--ez start true --es fw dummy9.9-x1ap"
fresh
start "--esa tool hold,8"
expect "a job holds the lock" "activity: tool: starting hold 8"
sleep 1
mark
start "$planned"
logged "a start under a held lock is refused" "core: cannot start: .*dummy9.9:x1ap is in use"
[ -z "$(corepid)" ] && echo "ok     and no core is left" || { echo "FAIL a core is running"; fails=$((fails + 1)); }
expect "  the job ends" "activity: tool: exit 0 " 30
fresh
start "$planned"
expect "plan boot again" "activity: running, pid [0-9]+"
mark
start "--esa tool hold,1"
expect "a job while iOS runs is refused" "activity: tool: exit 1 "
# Both at once: exactly one of them gets it.
for round in 1 2 3; do
    fresh
    adbs shell "am start -n $PKG/.MainActivity --esa tool hold,6 >/dev/null; am start -n $PKG/.MainActivity $planned >/dev/null" </dev/null
    sleep 4
    refused=0
    corelog | grep -q 'cannot start: .*is in use' && refused=$((refused + 1))
    adbs shell run-as $PKG cat files/log/tool.log.res </dev/null 2>/dev/null | grep -q '^1 ' && refused=$((refused + 1))
    [ $refused = 1 ] && echo "ok   a race, round $round: one of the two is refused" ||
        { echo "FAIL race round $round: $refused refused"; fails=$((fails + 1)); }
    sleep 4
done

# "more" is for one boot: the restart leaves it out, whether the activity lived or was made anew.
for how in "alive" "made anew"; do
    fresh
    start "$planned --es more '--exit 3 --after 25'"
    expect "boot with more arguments, activity $how" "activity: running, pid [0-9]+"
    logged "  which the core gets" "argv\\[[0-9]+\\] = --exit"
    pid=$(corepid)
    if [ "$how" != alive ]; then
        adbs shell input keyevent KEYCODE_HOME </dev/null
        sleep 1
        adbs shell run-as $PKG kill "$(adbs shell pidof $PKG </dev/null | tr -d '\r')" </dev/null
        sleep 1
        mark
        start
        expect "  a new activity finds the core" "activity: running, pid $pid"
    fi
    expect "  restarted on exit 3" "core ended: exit status 3" 40
    logged "  marked as a restart" "dummy: IOSUSER_RESTARTED=1"
    corelog | grep -qE "argv\\[[0-9]+\\] = --exit" &&
        { echo "FAIL   the restarted core got them again"; fails=$((fails + 1)); } || echo "ok     without them"
done

n=$(adbs shell run-as $PKG ls files/log </dev/null | grep -c '^core')
[ "$n" = 5 ] && echo "ok   5 logs kept" || { echo "FAIL logs kept: $n"; fails=$((fails + 1)); }

# A start from an extra reaches the core whatever became of the notification question (API 33 and later).
perm=android.permission.POST_NOTIFICATIONS
asked() { adbs shell dumpsys activity activities </dev/null | grep -m1 ResumedActivity | grep -q permissioncontroller; }
unasked() {   # the permission taken back and never answered, the app stopped, no question left over
    local n=0
    while asked && [ $n -lt 5 ]; do
        adbs shell input keyevent KEYCODE_BACK </dev/null
        sleep 1
        n=$((n + 1))
    done
    adbs shell pm revoke $PKG $perm </dev/null
    adbs shell pm clear-permission-flags $PKG $perm user-set user-fixed </dev/null
    fresh
}
question() {   # question <name>: open the app and wait until it has asked
    local n=0
    unasked
    start
    until asked; do
        n=$((n + 1))
        [ $n -gt 20 ] && { echo "FAIL $1: the question did not show"; fails=$((fails + 1)); return 1; }
        sleep 0.5
    done
    sleep 1
    mark
}
reaches() {   # reaches <name>: a start with extras, and the core it must bring
    run "$API"
    expect "$1" "activity: running, pid [0-9]+"
}
if [ "$(adbs shell getprop ro.build.version.sdk </dev/null | tr -d '\r')" -ge 33 ]; then
    question "question open" && reaches "a start while the question is open"
    if question "question left"; then
        adbs shell am force-stop $PKG </dev/null
        sleep 1
        asked || echo "note the question did not outlive the force-stop"
        mark
        reaches "a start after a stop with the question open"
    fi
    unasked
    adbs shell pm set-permission-flags $PKG $perm user-set user-fixed </dev/null
    mark
    reaches "a start after the question was refused"
    adbs shell am force-stop $PKG </dev/null
    adbs shell pm clear-permission-flags $PKG $perm user-set user-fixed </dev/null
    adbs shell pm grant $PKG $perm </dev/null   # as `adb install -g` left it
else
    echo "skip the notification question: before API 33"
fi
fresh
echo "$fails failed"
[ $fails = 0 ]
