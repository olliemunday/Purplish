#!/bin/bash
# The service's life cycle with the stand-in core (build.sh without --core), driven by `adb shell am start`: the test
# screen reaches the core through ICore alone. Needs the app installed with `adb install -g -r` on a device or emulator.
#   apprt/android/test/lifecycle.sh [adb serial [part...]]      (default emulator-5610, every part)
# Parts, about a minute each: start ends record kill restart away ui screen host shutdown plan tool secrets.
# Not in the default list: late (5 minutes: a guest restart long after the app was left), real (the real core,
# build.sh --core, with its firmware on the device; take tools/bootlock.sh).
# Uses $ANDROID_HOME/platform-tools/adb. Exit status 1 if a check failed.
set -u
S=${1:-emulator-5610}
[ $# -gt 0 ] && shift
PARTS=${*:-start ends record kill restart away ui screen host shutdown plan tool secrets}
adbs() { "${ANDROID_HOME:?}/platform-tools/adb" -s "$S" "$@"; }
sh_() { adbs shell "$@" </dev/null; }
PKG=org.purplish.app
API="--api 127.0.0.1:7341"
fails=0
fail() { echo "FAIL $*"; fails=$((fails + 1)); }
pass() { echo "ok   $*"; }
sdk=$(sh_ getprop ro.build.version.sdk | tr -d '\r')

start() {   # start <am extras...>
    adbs shell "am start -n $PKG/.MainActivity $*" >/dev/null 2>&1 </dev/null
}
run() {   # run <core arguments>
    start "--ez start true --es args '$1'"
}
ask() {   # ask <do>: what the test screen then asks of the binder
    start "--es do '$1'"
}
# A mark, not `logcat -c`: on Android 11 cleared lines can come back.
mark() { sh_ log -t purplish LIFECYCLE-MARK; }
said() {
    adbs logcat -d -s purplish:I </dev/null | sed -n 's/.*purplish: //p' |
        awk '/LIFECYCLE-MARK/ { out = ""; next } { out = out $0 "\n" } END { printf "%s", out }'
}
corepid() { sh_ ps -A -o PID,NAME | awk -v n="$PKG:core" '$2 == n {print $1}'; }
uipid() { sh_ pidof $PKG | tr -d '\r'; }
expect() {   # expect <name> <extended regex> [seconds]
    local n=0
    until said | grep -qE "$2"; do
        n=$((n + 1))
        if [ $n -gt $((${3:-20} * 2)) ]; then
            fail "$1: no line like '$2'; said:"
            said | tail -6 | cut -c1-200
            return 1
        fi
        sleep 0.5
    done
    pass "$1: $(said | grep -E "$2" | tail -1 | cut -c1-150)"
}
corelog() { sh_ run-as $PKG cat files/log/core.log; }
logged() {   # logged <name> <extended regex> [count] [seconds]: at least that many such lines in core.log
    local n=0 want=${3:-1}
    until [ "$(corelog | grep -cE "$2")" -ge "$want" ]; do
        n=$((n + 1))
        [ $n -le $((${4:-20} * 2)) ] || { fail "$1: not in core.log $want times: $2"; return 1; }
        sleep 0.5
    done
    pass "$1: $(corelog | grep -E "$2" | tail -1 | cut -c1-150)"
}
count() { corelog | grep -cE "$1"; }
status() {   # status: what ICore.status() says now, as JSON (without "log")
    mark
    ask status
    local n=0
    until said | grep -q 'activity: binder status'; do
        n=$((n + 1))
        [ $n -le 40 ] || break
        sleep 0.25
    done
    said | grep 'activity: binder status' | tail -1 | sed 's/.*binder status //'
}
has() {   # has <name> <json> <extended regex>
    echo "$2" | grep -qE "$3" && pass "$1" || fail "$1: $(echo "$2" | cut -c1-300)"
}
fresh() {
    sh_ am force-stop $PKG
    sh_ input keyevent KEYCODE_WAKEUP
    sh_ wm dismiss-keyguard >/dev/null 2>&1
    mark
}
running() {   # running <name> <core arguments>: a fresh app with a running core
    fresh
    run "$2"
    expect "$1" "activity: running, pid [0-9]+"
}
home() { sh_ input keyevent KEYCODE_HOME; }
# Android 11 lets run-as send no signal: the emulator's su does it there.
signal() { sh_ "run-as $PKG kill $* 2>/dev/null || su 0 kill $*"; }
kill_ui() { signal "$(uipid)"; }
# The centre of the first node of `uiautomator dump` whose attributes match; the node's bounds into $bounds.
uinode() {   # uinode <extended regex>
    local n=0 line
    while [ $n -lt 5 ]; do
        sh_ uiautomator dump /sdcard/purplish-ui.xml >/dev/null 2>&1
        line=$(sh_ cat /sdcard/purplish-ui.xml | tr '>' '\n' | grep -E "$1" | head -1)
        [ -n "$line" ] && break
        n=$((n + 1))
        sleep 1
    done
    bounds=$(echo "$line" | sed -n 's/.*bounds="\[\([0-9]*\),\([0-9]*\)\]\[\([0-9]*\),\([0-9]*\)\]".*/\1 \2 \3 \4/p')
    [ -n "$bounds" ] || return 1
    set -- $bounds
    cx=$((($1 + $3) / 2)) cy=$((($2 + $4) / 2))
}

part_start() {
    running "start" "$API"
    first=$(corepid)
    mark
    run "$API"
    expect "start while running" "running already, pid $first"
    mark
    start --ez stop true
    expect "stop through the binder" "stopped: exit status 0"
    mark
    run "$API"
    expect "start again" "activity: running, pid [0-9]+"
    [ -n "$(corepid)" ] && [ "$(corepid)" != "$first" ] && pass "a new process: $(corepid), was $first" ||
        fail "core pid '$(corepid)', was $first"

    # As a person starts it: no API, no token, no --headless.
    fresh
    start "--ez start true --ez api false --es fw dummy9.9-x1ap"
    expect "start without the API" "activity: running, pid [0-9]+, no API"
    logged "  the plan's arguments" "argv\\[[0-9]+\\] = --root"
    [ "$(count 'argv\[[0-9]+\] = (--headless|--api)$')" = 0 ] && pass "  neither --headless nor --api" ||
        fail "  --headless or --api given: $(corelog | grep -E 'argv.*(--headless|--api)')"
    sh_ run-as $PKG ls files/api.token >/dev/null 2>&1 && fail "  an API token file is left" || pass "  no token file"
    logged "  before_boot came first" "dummy: before boot, overlay /nowhere/overlay, package /nowhere, work /.*/files$"
}

part_ends() {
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
    run "$API --exit 5 --after 6"
    expect "start" "activity: running"
    home
    sleep 8
    start
    expect "ended while the activity was away" "core ended: exit status 5"
}

part_record() {
    # A run record with no exit record behind it: what a reboot or a flat battery leaves, and the worst case.
    record() {   # record <since, in ms>
        printf '{"pid":999999,"since":%s,"options":{}}' "$1" | adbs shell "run-as $PKG sh -c 'cat >files/run.json'"
    }
    for when in "just now|$(sh_ date +%s | tr -d '\r')000|3" "before the phone started|1000|3"; do
        IFS='|' read -r name since limit <<<"$when"
        fresh
        sh_ run-as $PKG mkdir -p files
        record "$since"
        mark
        run "$API"
        expect "a run record from $name: start returns" "activity: starting" "$limit"
        expect "  and iOS runs" "activity: running, pid" 25
    done
}

part_kill() {
    # What the next process says of a run that was killed under it. `run-as kill` is what the system's low memory
    # killer does, but Android records it as a signal, not as a lack of memory.
    running "start" "$API"
    mark
    signal -9 "$(corepid)"
    expect "killed with the app in front" "core ended: killed by signal 9" 30
    mark
    run "$API --heartbeat 5"
    expect "  and it starts again" "activity: running, pid [0-9]+"
    pid=$(corepid)
    home
    sleep 2
    mark
    signal -9 "$pid"
    expect "killed with the app away" "core: the last run: killed by signal 9" 40
    sleep 3
    [ "$(corelog | grep -c 'dummy: pid')" = 1 ] && pass "  no iOS is booted again" || fail "  the core ran again"
    start
    expect "  the app says so when it is back" "core ended: killed by signal 9"
    running "start" "$API"
    sh_ am force-stop $PKG
    sleep 2
    mark
    start
    expect "after a force stop" "not running; last run: (stopped from the system's settings|killed by signal 9|reason 10|reason 11)"
}

part_restart() {
    running "start" "$API --exit 3 --after 14"
    pid=$(corepid)
    expect "exit 3 (iOS restart)" "core ended: exit status 3" 40
    logged "  booted again by itself" "dummy: IOSUSER_RESTARTED=1" 1 40
    [ -n "$(corepid)" ] && [ "$(corepid)" != "$pid" ] && pass "  in a new process: $(corepid), was $pid" ||
        fail "  core pid '$(corepid)', was $pid"
    expect "  and the screen follows it" "activity: running, pid $(corepid)"
    logged "  the screen has its window again" "dummy: first frame in the window"
    expect "  the status said restarting in between" "activity: status phase=.* restarting"
    has "  and not once booted" "$(status)" '"restarting":false'

    fresh
    run "$API --exit 3 --after 3"
    expect "exit 3 after 3 s" "core ended: exit status 3" 30
    sleep 4
    [ "$(corelog | grep -c 'IOSUSER_RESTARTED=1')" = 0 ] && pass "  too soon: not booted again" ||
        fail "  booted again after 3 s"
    has "  nor said to be restarting" "$(status)" '"restarting":false'

    # "more" is for one boot: the restart leaves it out.
    fresh
    start "--ez start true --es fw dummy9.9-x1ap --es more '--exit 3 --after 14'"
    expect "boot with more arguments" "activity: running, pid [0-9]+"
    logged "  which the core gets" "argv\\[[0-9]+\\] = --exit"
    logged "  restarted on exit 3" "dummy: IOSUSER_RESTARTED=1" 1 40
    corelog | grep -qE "argv\\[[0-9]+\\] = --exit" && fail "  the restarted core got them again" || pass "  without them"
}

part_away() {
    # A guest restart while nobody looks: Android must start the process and let it into the foreground.
    for how in home ui-dead screen-off; do
        running "start ($how)" "$API --exit 3 --after 16"
        pid=$(corepid)
        case $how in
        home) home ;;
        ui-dead) home; sleep 1; kill_ui ;;
        screen-off) sh_ input keyevent KEYCODE_SLEEP ;;
        esac
        mark
        logged "  booted again ($how)" "dummy: IOSUSER_RESTARTED=1" 1 60
        sleep 2
        new=$(corepid)
        [ -n "$new" ] && [ "$new" != "$pid" ] && pass "  in a new process: $new" || fail "  core pid '$new', was $pid"
        sh_ dumpsys activity services $PKG/.CoreService | grep -q 'isForeground=true' &&
            pass "  in the foreground" || fail "  not a foreground service ($how)"
        said | grep -q 'refuses the foreground' && fail "  Android refused the foreground ($how)"
        [ "$how" = ui-dead ] && { [ -z "$(uipid)" ] && pass "  with no UI process" || fail "  a UI process came back"; }
        logged "  and not in front" "dummy: active 0"
        sh_ input keyevent KEYCODE_WAKEUP
        sh_ wm dismiss-keyguard >/dev/null 2>&1
    done
}

part_ui() {
    running "start" "$API"
    pid=$(corepid)
    logged "the screen's window reaches the core" "dummy: window [0-9]+x[0-9]+"
    logged "  and is drawn into" "dummy: first frame in the window"
    logged "  the app is in front" "dummy: active 1"
    expect "the listener hears of the phase" "activity: status phase=running lit=true 640x1136"
    uinode 'class="android.view.SurfaceView"' || fail "no SurfaceView on the screen"
    set -- $bounds
    w=$(($3 - $1)) h=$(($4 - $2))
    [ $((w * 1136 / h)) -ge 636 ] && [ $((w * 1136 / h)) -le 644 ] && pass "  in the guest's shape: ${w}x$h" ||
        fail "  the view is ${w}x$h"
    sh_ input tap $cx $cy
    logged "a touch reaches the core in guest pixels" "dummy: app touch 0 0 (31[89]|32[012]),(56[6-9]|570)"
    logged "  and lifts" "dummy: app touch 0 2 "
    has "  the status echoes it" "$(status)" '"touch":"2 (31[89]|32[012]),'
    sh_ input swipe $((cx - 100)) $cy $((cx + 100)) $cy 300
    logged "  a swipe moves" "dummy: app touch 0 1 "
    uinode 'text="(HOME|Home)"' && sh_ input tap $cx $cy
    logged "the Home button" "dummy: app button 0 0"
    ask button:1
    logged "the power button" "dummy: app button 1 0"

    # The activity is closed, then the UI's process is killed: the iOS runs on, and a new screen finds it.
    mark
    sh_ input keyevent KEYCODE_BACK
    expect "BACK: no client is left" "core: no client is left"
    start
    expect "  opened again" "activity: running, pid $pid"
    mark
    sh_ input keyevent KEYCODE_BACK
    expect "  and BACK is told again" "core: no client is left"
    start
    expect "  opened again" "activity: running, pid $pid"
    n=$(count 'dummy: window taken away')
    sh_ input keyevent KEYCODE_BACK
    logged "BACK takes the window away" "dummy: window taken away" $((n + 1))
    mark
    start
    expect "a new activity finds the core" "activity: running, pid $pid"
    n=$(count 'dummy: first frame')
    home
    sleep 1
    kill_ui
    sleep 2
    [ "$(corepid)" = "$pid" ] && pass "the UI's process is killed, iOS runs on" || fail "core pid '$(corepid)', was $pid"
    mark
    start
    expect "  a new UI process binds to it" "activity: running, pid $pid"
    logged "  and is drawn into again" "dummy: first frame" $((n + 1))
    has "  in front, with a window" "$(status)" '"active":true,"window":"[0-9]+x[0-9]+"'

    # Swiped away from the recent apps.
    task=$(sh_ am stack list | sed -n "s/.*taskId=\([0-9]*\): $PKG\/.*/\1/p" | head -1)
    home
    sleep 1
    sh_ am stack remove "$task" >/dev/null
    sleep 2
    [ -n "$task" ] && [ "$(corepid)" = "$pid" ] && sh_ dumpsys activity services $PKG/.CoreService | grep -q 'isForeground=true' &&
        pass "the task is removed from Recents, iOS runs on" || fail "task '$task' removed: core pid '$(corepid)', was $pid"
    mark
    start
    expect "  a new one finds it" "activity: running, pid $pid"

    # Killed while in front: no onStop, no surfaceDestroyed. The death of its listener has to say it.
    n=$(count 'dummy: active 0')
    mark
    kill_ui
    expect "the UI dies in front: the core is told" "core: the UI's process is gone"
    logged "  not in front any more" "dummy: active 0" $((n + 1))
    [ "$(corepid)" = "$pid" ] && pass "  iOS runs on" || fail "  core pid '$(corepid)', was $pid"
}

part_screen() {
    running "start" "$API"
    pid=$(corepid)
    logged "a window" "dummy: first frame in the window"
    n=$(count 'dummy: active 0') w=$(count 'dummy: window taken away')
    home
    logged "to the background: not active" "dummy: active 0" $((n + 1))
    logged "  and the window is taken away" "dummy: window taken away" $((w + 1))
    logged "  memory is trimmed after 30 s" "dummy: trim memory 20" 1 45
    a=$(count 'dummy: active 1') f=$(count 'dummy: first frame')
    start
    logged "back: active" "dummy: active 1" $((a + 1))
    logged "  and drawn into" "dummy: first frame" $((f + 1))

    n=$(count 'dummy: active 0') f=$(count 'dummy: first frame')
    sh_ input keyevent KEYCODE_SLEEP
    logged "screen off: not active" "dummy: active 0" $((n + 1))
    sleep 2
    sh_ input keyevent KEYCODE_WAKEUP
    sh_ wm dismiss-keyguard >/dev/null 2>&1
    logged "screen on again: drawn into" "dummy: first frame" $((f + 1))
    has "  and active" "$(status)" '"active":true,"window":"[0-9]'

    auto=$(sh_ settings get system accelerometer_rotation | tr -d '\r')
    sh_ settings put system accelerometer_rotation 0
    f=$(count 'dummy: window [0-9]')
    sh_ settings put system user_rotation 1
    logged "turned to landscape: the window is handed over again" "dummy: window [0-9]" $((f + 1))
    sleep 1
    uinode 'class="android.view.SurfaceView"'
    set -- $bounds
    w=$(($3 - $1)) h=$(($4 - $2))
    [ $((w * 1136 / h)) -ge 630 ] && [ $((w * 1136 / h)) -le 650 ] && pass "  still in the guest's shape: ${w}x$h" ||
        fail "  the view is ${w}x$h"
    sh_ settings put system user_rotation 0
    sh_ settings put system accelerometer_rotation "${auto:-1}"
    [ "$(corepid)" = "$pid" ] && pass "  the same iOS through all of it" || fail "  core pid '$(corepid)', was $pid"
}

part_host() {
    running "start" "$API"
    logged "the battery is told at the start" "dummy: battery [0-9]+%"
    sh_ dumpsys battery unplug
    sh_ dumpsys battery set status 3
    sh_ dumpsys battery set level 42
    logged "  unplugged at 42%" "dummy: battery 42% charging 0 external 0"
    sh_ dumpsys battery set ac 1
    sh_ dumpsys battery set status 2
    logged "  and plugged in" "dummy: battery 42% charging 1 external 1"
    sh_ dumpsys battery reset
    n=$(count 'dummy: network changed')
    sh_ svc wifi disable
    logged "a network change reaches the core" "dummy: network changed" $((n + 1))
    sh_ svc wifi enable
    sh_ am send-trim-memory $PKG:core RUNNING_CRITICAL
    logged "low memory reaches the core" "dummy: trim memory 15"

    sh_ run-as $PKG sh -c "'echo abc >files/test.ipa; echo abc >files/refuse.ipa'"
    mark
    ask install:@files@/test.ipa
    expect "install an app through the binder" "activity: install: queued"
    logged "  the core takes the copy, by its name" "dummy: install test.ipa, 4 bytes"
    mark
    ask install:@files@/refuse.ipa
    expect "  a refusal gives the reason" "activity: install: the dummy refuses refuse.ipa"
    # A name that is not ASCII and goes beyond 16 bits, to the core, back in a reason and in the status.
    sh_ run-as $PKG sh -c "'echo abc >files/Café🎮.ipa; echo abc >files/refuse🎮.ipa'"
    mark
    ask 'install:@files@/Café🎮.ipa'
    expect "an emoji in the name: queued" "activity: install: queued"
    logged "  the core gets that name" "dummy: install Café🎮.ipa, 4 bytes"
    mark
    ask 'install:@files@/refuse🎮.ipa'
    expect "  and in a reason" "activity: install: the dummy refuses refuse🎮.ipa"
    has "  and in the status" "$(status)" '"install":\{"waiting":0,"now":"","done":2,"failed":2,"last":"Café🎮"'
    [ -z "$(sh_ run-as $PKG ls cache/ipa)" ] && pass "  no copy is left" || fail "  copies left in cache/ipa"
}

# The app's notifications that are up now (the dump also has an archive of old ones).
posted() { sh_ dumpsys notification --noredact | grep -cE "NotificationRecord\(0x[0-9a-f]+: pkg=$PKG "; }

# A guest restart minutes after the app was left, the UI's process gone and the screen off: past any grace Android
# gives a service of an app that was just in front.
part_late() {
    running "start" "$API --exit 3 --after 300"
    pid=$(corepid)
    home
    sleep 1
    kill_ui
    sh_ input keyevent KEYCODE_SLEEP
    mark
    sleep 290
    [ "$(corepid)" = "$pid" ] && pass "still the first run after 290 s" || fail "core pid '$(corepid)', was $pid"
    logged "booted again" "dummy: IOSUSER_RESTARTED=1" 1 60
    sleep 3
    new=$(corepid)
    [ -n "$new" ] && [ "$new" != "$pid" ] && pass "  in a new process: $new" || fail "  core pid '$new', was $pid"
    sh_ dumpsys activity services $PKG/.CoreService | grep -q 'isForeground=true' &&
        pass "  in the foreground" || fail "  not a foreground service"
    said | grep -q 'refuses the foreground' && fail "  Android refused the foreground"
    [ -z "$(uipid)" ] && pass "  with no UI process" || fail "  a UI process came back"
    sh_ input keyevent KEYCODE_WAKEUP
    sh_ wm dismiss-keyguard >/dev/null 2>&1
}

part_shutdown() {
    running "start" "$API"
    [ "$(posted)" = 1 ] && pass "one notification is up" || fail "notifications up: $(posted)"
    note=$(sh_ dumpsys notification --noredact | grep -A40 "pkg=$PKG ")
    echo "$note" | grep -q '"Open"' && echo "$note" | grep -q '"Shut Down"' &&
        pass "the notification has Open and Shut Down" || fail "notification actions"
    sh_ dumpsys activity services $PKG/.CoreService | grep -qE 'types=0x40000000|foregroundServiceType=0x40000000|isForeground=true' &&
        pass "  a foreground service" || fail "  not in the foreground"
    home
    sleep 1
    mark
    sh_ cmd statusbar expand-notifications
    sleep 1
    if uinode 'text="(Shut Down|SHUT DOWN)"' || { uinode 'text="Purplish"' && sh_ input swipe $cx $cy $cx $((cy + 500)) 200 &&
            uinode 'text="(Shut Down|SHUT DOWN)"'; }; then
        sh_ input tap $cx $cy
        expect "Shut Down in the notification" "core: the last run: exit status 0, as asked" 40
    else
        fail "no Shut Down button in the shade"
    fi
    sh_ cmd statusbar collapse
    sleep 2
    [ "$(posted)" = 0 ] && pass "  the notification is gone" || fail "  a notification is left"
    start
    expect "  the app says it was asked" "stopped: exit status 0"

    running "a core that cannot be asked" "$API --no-shutdown"
    mark
    start --ez stop true
    expect "  is forced" "stopped: exit status 0"
    logged "  by the host" "dummy: shut down asked, force 1"

    running "a guest that does not listen" "$API --deaf"
    mark
    start --ez stop true
    logged "  is forced after 20 s" "dummy: shut down asked, force 1" 1 30
    expect "  and killed after 25 s" "stopped: killed by signal 9" 20
}

part_plan() {
    corefile() { sh_ run-as $PKG cat "files/$1"; }
    lockis() {   # lockis <held|free> <name>
        local is
        # flock's descriptor is opened on the command: Android's shell does not hand on one opened with exec. A flock that
        # complains is neither answer.
        is=$(adbs shell "run-as $PKG sh -c 'e=\$(flock -n 9 9<files/state/dummy.lock 2>&1); r=\$?; if [ \$r = 0 ]; then echo free; elif [ -z \"\$e\" ]; then echo held; else echo \"\$e\"; fi'" </dev/null | tr -d '\r')
        [ "$is" = "$1" ] && pass "  $2" || fail "  $2: the lock is '$is'"
    }
    fresh
    start "--ez start true --es fw dummy9.9-x1ap --es gl off"
    expect "plan boot" "activity: running, pid [0-9]+"
    logged "  the plan's device" "argv\\[[0-9]+\\] = dummy9.9:x1ap"
    logged "  the app's arguments after it" "argv\\[[0-9]+\\] = --on-reboot"
    logged "  --headless stays with the API" "argv\\[[0-9]+\\] = --headless"
    logged "  the plan's environment" "PURPLISH_DUMMY_PLAN=dummy9.9:x1ap"
    logged "  the setting it was given" "PURPLISH_GL=off"
    lockis held "the package lock is held"
    fresh
    sleep 1
    lockis free "and free once the core ended"
    start "--ez start true --es fw none-x"
    logged "plan that fails" "core: cannot start: .*unknown device"
    expect "  and the screen says so" "core ended: cannot start: .*unknown device"

    # The plan holds the lock from before the package is read, so a second starter is told, never both.
    planned="--ez start true --es fw dummy9.9-x1ap"
    fresh
    start "--esa tool hold,8"
    expect "a job holds the lock" "activity: tool: starting hold 8"
    sleep 1
    mark
    start "$planned"
    logged "a start under a held lock is refused" "core: cannot start: .*dummy9.9:x1ap is in use"
    expect "  the job ends" "activity: tool: exit 0 " 30
    has "  and no iOS runs" "$(status)" '"running":false'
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
        sh_ run-as $PKG cat files/log/tool.log.res 2>/dev/null | grep -q '^1 ' && refused=$((refused + 1))
        [ $refused = 1 ] && pass "  a race, round $round: one of the two is refused" ||
            fail "  race round $round: $refused refused"
        sleep 4
    done
}

part_tool() {
    # The package tool: a job in a foreground service, its end shown by the activity.
    fresh
    start "--esa tool fake,6,0"
    expect "tool job" "activity: tool: starting fake 6 0"
    sleep 2
    adbs shell dumpsys activity services $PKG/.ToolService </dev/null | grep -q 'isForeground=true' &&
        pass "  in the foreground" || fail "the tool service is not in the foreground"
    expect "  and its result" "activity: tool: exit 0 after [0-9.]+ s, peak [0-9]+ MB" 30
    mark
    start "--esa tool fake,1,7"
    expect "tool job that fails" "activity: tool: exit 7 "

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
            [ $n -gt 20 ] && { fail "$1: the question did not show"; return 1; }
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
}

part_secrets() {
    token() { sh_ run-as $PKG cat files/api.token; }
    mark
    running "start" "$API"
    t1=$(token)
    start --ez stop true
    expect "stop" "stopped:"
    mark
    run "$API"
    expect "start" "activity: running, pid"
    t2=$(token)
    [ ${#t1} = 32 ] && [ ${#t2} = 32 ] && [ "$t1" != "$t2" ] && pass "a new API token for every start" ||
        fail "tokens: ${#t1} and ${#t2} characters, equal: $([ "$t1" = "$t2" ] && echo yes || echo no)"
    n=$(adbs logcat -b all -d </dev/null | grep -cE "$t1|$t2")
    [ "$n" = 0 ] && pass "neither token in logcat" || fail "a token is in $n logcat lines"
    # What the app itself logged, over every part that ran before: no file of the app's or the user's, no address but
    # the API's own.
    lines=$(adbs logcat -d -s purplish:V </dev/null)
    n=$(echo "$lines" | grep -cE '/data/|/sdcard/|/storage/')
    [ "$n" = 0 ] && pass "no path of the app's or the user's in its lines" ||
        fail "$n lines with a path: $(echo "$lines" | grep -E '/data/|/sdcard/|/storage/' | tail -2 | cut -c1-200)"
    n=$(echo "$lines" | grep -E '([0-9]{1,3}\.){3}[0-9]{1,3}|[0-9a-f]{1,4}(:[0-9a-f]{0,4}){3,}' | grep -vc '127\.0\.0\.1:7341')
    [ "$n" = 0 ] && pass "no address in them" || fail "$n lines with an address"
    n=$(sh_ run-as $PKG ls files/log | grep -c '^core')
    [ "$n" = 5 ] && pass "5 logs kept" || fail "logs kept: $n"
}

# The real core once: build.sh --core's APK installed, ios6.1.4-n41ap in files/fw and a fresh overlay
# (tools/android-device.sh firmware, overlay --gl). Takes a frame over the API (Node 22+). Run it under tools/bootlock.sh.
# Boots three times, and resets the guest's settings.
part_real() {
    # By its exit status: check.mjs ends with process.exit, which loses what it wrote to a pipe.
    frame() {   # frame <check.mjs options>
        command node "$(dirname "$0")/check.mjs" "ws://127.0.0.1:7740/?token=$(sh_ run-as $PKG cat files/api.token)" "$@" \
            >/dev/null 2>&1
    }
    lit() {   # a lit screen from a core that may not serve its API yet; then time for iOS to settle
        local n=0
        until frame --lit 150 --wake; do n=$((n + 1)); [ $n -lt 30 ] || return 1; sleep 5; done
        sleep 10
    }
    fresh
    adbs forward tcp:7740 tcp:7341 >/dev/null
    start "--ez start true --es fw ios6.1.4-n41ap --es gl on"
    expect "the real core starts" "activity: running, pid [0-9]+" 40 || return
    pid=$(corepid)
    sleep 5
    frame --lit 150 --wake && pass "  and its screen lights up" || fail "  no lit frame (check.mjs by hand says why)"
    logged "  before_boot set the installer up" "ipa-server. listening" 1 30
    home
    sleep 10
    start
    sleep 3
    [ "$(corepid)" = "$pid" ] && pass "  to the background and back: the same iOS" || fail "  core pid '$(corepid)', was $pid"
    frame --home && pass "  which still draws" || fail "  no frame after the return"
    # A restart of iOS's own with the screen off right after: the guest's GL calls must still return, or launchd waits
    # for the jobs that sit in one. Settings > General > Reset > Reset All Settings, in iOS 6.1.4's points on 640x1136.
    frame --swipe 80,1080,600,1080
    for step in "--tap 84,827" "--tap 170,718" "--swipe 320,900,320,200" "--tap 320,1028" "--tap 318,193" \
        "--tap 318,912"; do
        sleep 2
        frame $step
    done
    sleep 2
    mark
    frame --tap 318,912 || fail "  no tap on the second Reset All Settings"
    sh_ input keyevent KEYCODE_SLEEP
    expect "  iOS restarts itself with the screen off" "core: iOS restarted, booting it again" 30
    sh_ input keyevent KEYCODE_WAKEUP
    sh_ wm dismiss-keyguard >/dev/null 2>&1
    lit && pass "  and comes up again" || fail "  no lit frame after the restart"
    # Shut Down in the notification after more than the 30 s grace, when the guest's GL calls wait.
    home
    logged "  away for 30 s, the guest's GL calls wait" "the guest's GL calls wait" 1 45
    mark
    sh_ cmd statusbar expand-notifications
    sleep 1
    if uinode 'text="(Shut Down|SHUT DOWN)"' || { uinode 'text="Purplish"' && sh_ input swipe $cx $cy $cx $((cy + 500)) 200 &&
            uinode 'text="(Shut Down|SHUT DOWN)"'; }; then
        sh_ input tap $cx $cy
        expect "  Shut Down in the notification while away" "core: the last run: exit status 0, as asked" 40
        corelog | grep -q 'iOS still up' && fail "  iOS was powered off, it had not shut down" || pass "  by iOS itself"
    else
        fail "no Shut Down button in the shade"
    fi
    sh_ cmd statusbar collapse
    start "--ez start true --es fw ios6.1.4-n41ap --es gl on"
    lit && pass "  started again" || fail "  no lit frame after the second start"
    # Just after boot AppleIDAuthAgent holds a transaction and iOS is powered off instead of shutting down
    # (ios_user_request_shutdown in native/main.cpp).
    sleep 20
    mark
    start --ez stop true
    # A kill and the core's own power off after 5 s both look like a stop: the exit and the log have to agree.
    expect "  stop through the binder, a clean shutdown" "stopped: exit status 0" 40
    corelog | grep -q 'iOS still up' && fail "  iOS was powered off, it had not shut down" || pass "  by iOS itself"
    has "  and no iOS is left running" "$(status)" '"running":false'
    adbs forward --remove tcp:7740
}

for part in $PARTS; do
    echo "== $part"
    began=$SECONDS
    "part_$part"
    echo "   ($((SECONDS - began)) s)"
done
fresh
echo "$fails failed"
[ $fails = 0 ]
