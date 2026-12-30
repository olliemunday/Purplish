#!/usr/bin/env bash
# android-app-test.sh: the release app used the way a person uses it, on one emulator, a PASS or FAIL line per check:
# pick an IPSW in the system's picker, build, Power On, Setup, Shut Down, Power On, touch, two fingers, Home, lock,
# volume, sound, no Location switch for an iPod, the camera, Install App, background, rotation, the core dying.
#
#   tools/android-app-test.sh <30|36|36-16k> [--apk <release apk>] [--ipsw <iPod4,1 6.1.6 file>] [--keep] [--flat]
#
# The app's data on that emulator is cleared, so it has an AVD of its own (purplish-apptest-<kind>). Nothing is
# downloaded: the emulator's network is off, the download button is never pressed, and PURPLISH_URL_PREFIX points
# the tool at a closed local port.
# The guest boots run under tools/bootlock.sh. The pictures and logs stay in OUT; look at them.
# --flat runs all of it with the flat view (Settings > Interface > Adaptive) and not the phone in 3D.
# --phase build stops when iOS is built, before anything boots (with --keep, to go on by hand).
#
# Env: PORT (default 5660), AVD, OUT (default ~/Developer/ios-android-apptest), and tools/android-device.sh's
# EMU_MAX, EMU_NEXT, TASK. --keep leaves the emulator running.
set -u
set -o pipefail

ROOT=$(cd "$(dirname "$0")/.." && pwd)
SELF=$ROOT/tools/android-app-test.sh
PKG=org.purplish.app
DATA=/data/data/$PKG
NAME=iPod4,1_6.1.6_10B500_Restore.ipsw
usage() { sed -n '2,16p' "$SELF" >&2; exit 2; }

KIND= APK= IPSW= KEEP=0 PHASE= FLAT=0
while [ $# -gt 0 ]; do
    case $1 in
    30 | 36 | 36-16k) KIND=$1 ;;
    --apk) APK=${2:?}; shift ;;
    --ipsw) IPSW=${2:?}; shift ;;
    --keep) KEEP=1 ;;
    --flat) FLAT=1 ;;
    --phase) PHASE=${2:?}; shift ;;
    *) usage ;;
    esac
    shift
done
[ -n "$KIND" ] || usage
[ -z "$IPSW" ] || NAME=$(basename "$IPSW")

export PORT=${PORT:-5660} AVD=${AVD:-purplish-apptest-$KIND}
export OUT=${OUT:-$HOME/Developer/ios-android-apptest}
S=emulator-$PORT
SHOTS=$OUT/$KIND
mkdir -p "$SHOTS" || exit 1
# shellcheck disable=SC1091
[ -f /Volumes/Android/env.sh ] && source /Volumes/Android/env.sh
command -v adb >/dev/null || { echo "no adb (source the Android SDK's environment)" >&2; exit 2; }

FAILS=0
pass() { echo "PASS $1"; }
fail() { echo "FAIL $1${2:+: $2}"; FAILS=$((FAILS + 1)); }
result() { local what=$1; shift; if "$@"; then pass "$what"; else fail "$what"; fi; }
not() { ! "$@"; }
die() { fail "$1" "${2:-}"; exit 1; }

A() { adb -s "$S" "$@"; }
sh_() { A shell "$@" </dev/null | tr -d '\r'; }

# ---- the Android screen, by its labels
ui() { sh_ uiautomator dump /data/local/tmp/ui.xml >/dev/null 2>&1; sh_ cat /data/local/tmp/ui.xml | tr '>' '\n'; }
# node <regex for a whole text or label>: "x1 y1 x2 y2" of the first one
node() {
    ui | grep -m1 -E "(text|content-desc)=\"($1)\"" | grep -o 'bounds="\[[0-9,]*\]\[[0-9,]*\]"' |
        grep -o '[0-9]*' | tr '\n' ' '
}
has() { [ -n "$(node "$1")" ]; }
tap_xy() { sh_ input tap "$1" "$2"; }
# tap <regex> [seconds to wait for it]
tap() {
    local b x1 y1 x2 y2 end=$((SECONDS + ${2:-10}))
    while :; do
        b=$(node "$1")
        [ -n "$b" ] && break
        [ $SECONDS -lt $end ] || return 1
        sleep 1
    done
    read -r x1 y1 x2 y2 <<<"$b"
    tap_xy $(((x1 + x2) / 2)) $(((y1 + y2) / 2))
    sleep 1
}
wait_for() { local end=$((SECONDS + $2)); while ! has "$1"; do [ $SECONDS -lt $end ] || return 1; sleep 2; done; }

# ---- pictures: screencap's raw form, read with nothing but Python's own library
shot() { A exec-out screencap -p >"$SHOTS/$1.png" 2>/dev/null; A exec-out screencap >"$SHOTS/$1.raw" 2>/dev/null; }
# pixels stats <name> x1 y1 x2 y2 -> "mean colours" ; pixels changed <name> <name> x1 y1 x2 y2 -> percent
# pixels find <name> r g b x1 y1 x2 y2 -> "x y percent" of the middle of that colour there ("0 0 0": none)
pixels() {
    python3 -I - "$SHOTS" "$@" <<'EOF'
import struct, sys
d, what, a = sys.argv[1], sys.argv[2], sys.argv[3:]
def load(n):
    b = open('%s/%s.raw' % (d, n), 'rb').read()
    w, h = struct.unpack_from('<II', b)
    return w, b[len(b) - w * h * 4:]
def points(img, box):
    w, px = img
    x1, y1, x2, y2 = box
    for y in range(y1 + 3, y2 - 2, 7):
        for x in range(x1 + 3, x2 - 2, 7):
            i = (y * w + x) * 4
            yield px[i], px[i + 1], px[i + 2]
if what == 'stats':
    p = list(points(load(a[0]), list(map(int, a[1:]))))
    print(sum(map(sum, p)) // (3 * len(p)), len({(r >> 4, g >> 4, b >> 4) for r, g, b in p}))
elif what == 'find':
    colour, box = list(map(int, a[1:4])), list(map(int, a[4:]))
    w, px = load(a[0])
    at, all_ = [], 0
    for y in range(box[1] + 3, box[3] - 2, 7):
        for x in range(box[0] + 3, box[2] - 2, 7):
            all_ += 1
            if all(abs(px[(y * w + x) * 4 + c] - colour[c]) < 12 for c in range(3)):
                at.append((x, y))
    n = len(at)
    print(sum(x for x, y in at) // n if n else 0, sum(y for x, y in at) // n if n else 0, 100 * n // all_)
else:
    box = list(map(int, a[2:]))
    p, q = list(points(load(a[0]), box)), list(points(load(a[1]), box))
    print(100 * sum(sum(abs(u - v) for u, v in zip(s, t)) > 48 for s, t in zip(p, q)) // len(p))
EOF
}

upright() {   # upright <name>: the whole picture is taller than wide, as the display was when it was taken
    python3 -I -c 'import struct, sys; w, h = struct.unpack("<II", open(sys.argv[1], "rb").read(8)); sys.exit(w >= h)' \
        "$SHOTS/$1.raw"
}

# ---- the guest, in its own pixels (640x960), through the app's "iOS screen" view
GW=640 GH=960 GX1=0 GY1=0 GX2=0 GY2=0
find_guest() { read -r GX1 GY1 GX2 GY2 <<<"$(node 'iOS screen')"; [ "${GX2:-0}" -gt 0 ]; }
sx() { echo $((GX1 + $1 * (GX2 - GX1) / GW)); }
sy() { echo $((GY1 + $1 * (GY2 - GY1) / GH)); }
gtap() { tap_xy "$(sx "$1")" "$(sy "$2")"; }
gswipe() { sh_ input swipe "$(sx "$1")" "$(sy "$2")" "$(sx "$3")" "$(sy "$4")" "${5:-300}"; }
guest_stats() { pixels stats "$1" "$GX1" "$GY1" "$GX2" "$GY2"; }
guest_changed() { pixels changed "$1" "$2" "$GX1" "$GY1" "$GX2" "$GY2"; }
# something is shown: not black, and more than a plain colour or a logo
lit() { local mean colours; read -r mean colours <<<"$(guest_stats "$1")"; [ "$mean" -gt 12 ] && [ "$colours" -gt 8 ]; }
dark() { local mean colours; read -r mean colours <<<"$(guest_stats "$1")"; [ "$mean" -lt 8 ]; }
# A tap on the guest that should open something: again if the picture stays as it was (a tap can be lost).
open_by_tap() {   # open_by_tap <x> <y>
    local n
    shot closed
    for n in 1 2 3; do
        gtap "$1" "$2"; sleep 4; shot opened
        [ "$(guest_changed closed opened)" -ge 10 ] && return 0
    done
    return 1
}
# iOS turns its screen off by itself after about 10 s on the lock screen, so every look wakes it first.
wake() { tap Home; sleep 1; }
wait_lit() {   # wait_lit <name> <seconds>
    local end=$((SECONDS + $2))
    while :; do
        wake
        shot "$1"; lit "$1" && return 0
        [ $SECONDS -lt $end ] || return 1
        sleep 4
    done
}
changed_by() {   # changed_by <what> <name> <name> <percent of the guest's picture at least>
    local n
    n=$(guest_changed "$2" "$3")
    [ "$n" -ge "$4" ] && pass "$1" || fail "$1" "$n% of the picture changed"
}

# ---- two fingers: raw events, since "input" has one finger only
TOUCH= TMAX=32767
find_touch() {
    local out
    out=$(sh_ getevent -lp)
    # the emulator has one per possible display, listed in any order: the first display's is number 1
    TOUCH=$(echo "$out" | awk '/add device/ { d = $NF } /name:/ { n = $NF } /ABS_MT_POSITION_X/ { if (!f) f = d
        if (n ~ /multi_touch_1"$/) { f = d; exit } } END { print f }')
    TMAX=$(echo "$out" | awk '/ABS_MT_POSITION_X/ { for (i = 1; i < NF; i++) if ($i == "max") { print $(i + 1) + 0; exit } }')
    [ -n "$TOUCH" ] && [ "${TMAX:-0}" -gt 0 ]
}
# two x1 y1 x2 y2 x3 y3 x4 y4 (screen pixels): finger one from 1 to 3, finger two from 2 to 4
# raw_map: sets what finger() needs, in the function that calls it (pw ph sc ox oy)
raw_map() {
    local lw lh
    read -r pw ph lw lh <<<"$(sh_ wm size | awk -F': ' '/Physical/ { split($2, p, "x") } /Override/ { split($2, o, "x") }
        END { if (!o[1]) { o[1] = p[1]; o[2] = p[2] } print p[1], p[2], o[1], o[2] }')"
    sc=$((pw * 100000 / lw))
    [ $((ph * 100000 / lh)) -lt $sc ] && sc=$((ph * 100000 / lh))
    ox=$(((pw - lw * sc / 100000) / 2)) oy=$(((ph - lh * sc / 100000) / 2))
}
# finger <slot> <x> <y>: the events that put it there
finger() {
    echo "s 3 47 $1; s 3 53 $(((ox + $2 * sc / 100000) * TMAX / pw)); s 3 54 $(((oy + $3 * sc / 100000) * TMAX / ph)); s 3 58 50"
}
play() {   # play: runs on the device the events read from stdin
    { echo "s() { sendevent $TOUCH \$1 \$2 \$3; }"; cat; } >"$SHOTS/touch.sh"
    A push "$SHOTS/touch.sh" /data/local/tmp/touch.sh >/dev/null && sh_ sh /data/local/tmp/touch.sh
}
# two x1 y1 x2 y2 x3 y3 x4 y4 (screen pixels): finger one from 1 to 3, finger two from 2 to 4
two() {
    local pw ph sc ox oy i
    raw_map
    {
        echo "s 3 47 0; s 3 57 100; s 1 330 1"; finger 0 "$1" "$2"; echo "s 0 0 0"
        echo "s 3 47 1; s 3 57 101"; finger 1 "$3" "$4"; echo "s 0 0 0; sleep 0.2"
        # A chord of two keys is a short press: fingers that stay put are not moved, which takes a second.
        [ "$1 $2 $3 $4" = "$5 $6 $7 $8" ] || for i in 1 2 3 4 5 6 7 8; do
            finger 0 $(($1 + ($5 - $1) * i / 8)) $(($2 + ($6 - $2) * i / 8))
            finger 1 $(($3 + ($7 - $3) * i / 8)) $(($4 + ($8 - $4) * i / 8))
            echo "s 0 0 0"
        done
        echo "sleep 0.1; s 3 47 0; s 3 57 -1; s 3 47 1; s 3 57 -1; s 1 330 0; s 0 0 0"
    } | play
}
# A real finger's tap on what has this text. "input tap" names no kind of pointer before API 33 or so, and the
# rows of the system's file picker take only a finger or a mouse.
finger_tap() {   # finger_tap <regex> [seconds]
    local b pw ph sc ox oy x1 y1 x2 y2 end=$((SECONDS + ${2:-10}))
    while :; do
        b=$(node "$1")
        [ -n "$b" ] && break
        [ $SECONDS -lt $end ] || return 1
        sleep 1
    done
    read -r x1 y1 x2 y2 <<<"$b"
    raw_map
    {
        echo "s 3 47 0; s 3 57 100; s 1 330 1"; finger 0 $(((x1 + x2) / 2)) $(((y1 + y2) / 2)); echo "s 0 0 0"
        echo "s 3 57 -1; s 1 330 0; s 0 0 0"
    } | play
    sleep 1
}
centre() { local x1 y1 x2 y2; read -r x1 y1 x2 y2 <<<"$(node "$1")"; echo "$(((x1 + x2) / 2)) $(((y1 + y2) / 2))"; }
granted() { sh_ dumpsys package $PKG | grep -q "android.permission.$1: granted=true"; }
WHILE_USING='While using the app|WHILE USING THE APP'
wait_screenshot() {
    local end=$((SECONDS + $1))
    while ! sh_ "ls $DATA/files/state/*/overlay/private/var/mobile/Media/DCIM/*/*.PNG 2>/dev/null" | grep -q 'PNG$'; do
        [ $SECONDS -lt $end ] || return 1
        sleep 2
    done
}
# the core's process has started an AAudio stream (the stream stops again when iOS is silent)
sound_started() { A logcat -d --pid="$(sh_ pidof $PKG:core)" </dev/null | grep -q 'AAudioStream_requestStart.*returned 0'; }

# Menu, Install App, and that file in the system's picker.
pick_file() {   # pick_file <name>
    tap Menu && tap 'Install App' || return 1
    finger_tap "$1" 5 || { tap 'Show roots' 5 && tap 'Downloads' 5 && finger_tap "$1" 10; }
}
# From Home's first page: tools/android-app-test-ipa.sh's app (a magenta icon, a green screen) is installed, found
# and opened, and a file that is no app is refused in words.
install_checks() {
    local n x y part
    result "install: the system's picker gives the app an IPA" pick_file 'Test App.ipa'
    sleep 8
    for n in 1 2 3; do
        shot installed
        read -r x y part <<<"$(pixels find installed 255 0 255 "$GX1" "$GY1" "$GX2" "$GY2")"
        [ "$part" -gt 0 ] && break
        gswipe 560 500 80 500 200; sleep 3   # (no Home here: on an awake Home it goes to search)
    done
    [ "$part" -gt 0 ] && pass "install: the app's icon is on Home" || { fail "install: the app's icon is on Home"; return; }
    tap_xy "$x" "$y"; sleep 6; shot app
    read -r x y part <<<"$(pixels find app 0 255 0 "$GX1" "$GY1" "$GX2" "$GY2")"
    [ "$part" -ge 80 ] && pass "install: the app opens" || fail "install: the app opens" "see $SHOTS/app.png"
    tap Home; sleep 2
    pick_file 'Not an App.ipa' || fail "install: the picker shows the file that is no app"
    result "install: a file that is no app is refused in words" wait_for 'This is not an iOS app file.*' 15
    shot refused
    tap OK; tap Home; sleep 2
}

# ---- the checks that need a running guest (under tools/bootlock.sh)
start_guest() {   # start_guest <what>
    tap 'Power On' 15 || die "$1: there is a Power On button"
    tap 'Allow|ALLOW' 2 >/dev/null 2>&1
    wait_for 'iOS screen' 30 && find_guest || die "$1: the phone screen opens"
    wait_lit boot 600 || die "$1: iOS shows a picture" "see $SHOTS/boot.png"
    pass "$1: iOS shows a picture"
    sleep 5
}
shut_down() {   # shut_down <what>
    tap Menu && tap 'Shut Down'
    result "$1: Shut Down goes back to the list" wait_for 'Power On' 90
}
# A fresh iOS starts in its Setup. The checks that need a Home screen skip it the way the other tests do, by
# writing its "done" file into the guest's data, which needs adb root.
skip_setup() {
    local f=$DATA/files/state/ios6.1.6-ipsw-n81ap/overlay/private/var/mobile/Library/Preferences/com.apple.purplebuddy.plist
    echo '<?xml version="1.0" encoding="UTF-8"?><plist version="1.0"><dict><key>SetupDone</key><true/><key>SetupFinishedAllSteps</key><true/><key>SetupVersion</key><integer>100</integer></dict></plist>' >"$SHOTS/buddy.plist"
    A push "$SHOTS/buddy.plist" /data/local/tmp/buddy.plist >/dev/null &&
        sh_ "test -f $f && cat /data/local/tmp/buddy.plist > $f && echo ok" | grep -q ok
}

# The file from Android's picker; the restore starts at once. It takes seconds on a fast Mac.
restore() {
    tap 'Restore from IPSW File' || die "the picker opens"
    find_touch || fail "the emulator's touchscreen is found"
    if ! finger_tap "$NAME" 5; then
        tap 'Show roots' 5 && tap 'Downloads' 5 && finger_tap "$NAME" 10
    fi
    result "the picked IPSW is recognised, and the restore shows on its device" wait_for 'Restoring iOS 6.1.6.*|Adding iOS.*' 30
    shot 04-restoring
}
job_ended() {   # job_ended <seconds>: true when it went well
    local end=$((SECONDS + $1)) said=
    while [ $SECONDS -lt $end ]; do
        said=$(A logcat -d -s purplish-tool | grep -o 'job ended: .*' | tail -1)
        [ -z "$said" ] || break
        sleep 2
    done
    case $said in *' done'*) ;; *) return 1 ;; esac
}

boot_checks() {
    restore
    result "the restore ends well" job_ended 1800
    wait_for 'iOS screen' 60 && find_guest || die "iOS starts by itself after the restore"
    wait_lit boot 600 || die "first start: iOS shows a picture" "see $SHOTS/boot.png"
    pass "first start: iOS shows a picture"
    sleep 5
    wake; shot setup; gswipe 105 861 610 861 300; sleep 5; shot language
    changed_by "touch: slide to set up" setup language 20
    shut_down "first start"

    result "Setup is marked done (a test shortcut)" skip_setup
    start_guest "second start"
    wake; shot locked
    gswipe 105 880 600 880 250; sleep 3; shot home
    changed_by "touch: slide to unlock" locked home 20

    # iOS's volume picture comes and goes in a second or two, sooner or later with the Mac's load: no looking for
    # the button between a tap and its pictures, and more than one of each
    local vx vy n
    read -r vx vy <<<"$(centre 'Volume up')"
    for n in 1 2 3; do
        tap_xy "$vx" "$vy"; sleep 0.3; shot volume
        [ "$(guest_changed home volume)" -ge 1 ] && break
        sleep 0.6; shot volume
        [ "$(guest_changed home volume)" -ge 1 ] && break
    done
    changed_by "volume: iOS shows its volume" home volume 1
    sleep 4

    # Two fingers: Home and the power button together is iOS's screenshot, and a pinch then zooms it in Photos.
    local hx hy px py
    read -r hx hy <<<"$(centre Home)"
    read -r px py <<<"$(centre 'Sleep/Wake')"
    two "$hx" "$hy" "$px" "$py" "$hx" "$hy" "$px" "$py"
    result "two fingers: Home and the power button together take a screenshot in iOS" wait_screenshot 30
    sleep 3
    open_by_tap 396 124; open_by_tap 320 182; open_by_tap 80 210   # Photos, Camera Roll, the picture
    sleep 3; shot photo
    two "$(sx 267)" "$(sy 420)" "$(sx 373)" "$(sy 540)" "$(sx 119)" "$(sy 215)" "$(sx 521)" "$(sy 745)"; sleep 3; shot pinched
    changed_by "two fingers: a pinch zooms the screenshot just taken" photo pinched 20

    sh_ input keyevent BACK; sleep 1
    if wait_for 'Shut Down' 10 && ! has 'Back to .*'; then pass "Back: the menu, and no way off the running device"
    else fail "Back: the menu, and no way off the running device"; fi
    sh_ input keyevent BACK; sleep 1

    # An iPod touch has no GPS: Settings has no Location switch then.
    tap Menu; tap Settings
    if wait_for 'Interface' 10 && ! has 'Location'; then pass "location: no switch for an iPod touch"
    else fail "location: no switch for an iPod touch"; fi
    sh_ input keyevent BACK; sleep 1

    tap Home; sleep 2; gtap 548 124
    result "camera: asked when iOS opens Camera" tap "$WHILE_USING" 30
    tap "$WHILE_USING" 4 >/dev/null 2>&1   # the microphone, if Camera wants it too
    sleep 8; shot camera
    result "camera: iOS shows a picture from it" lit camera
    # iOS's own question, whether Camera may use the location, would stay over Home: "Don't Allow"
    gtap 184 628; sleep 2
    tap Home; sleep 2
    install_checks

    tap 'Sleep/Wake'; sleep 1
    result "sound: iOS's sounds start an AAudio stream" sound_started
    sleep 3; shot off
    result "lock: the power button turns the screen off" dark off
    wake; shot woken
    result "Home: wakes to the lock screen" lit woken

    sh_ input keyevent HOME; sleep 4
    sh_ monkey -p $PKG -c android.intent.category.LAUNCHER 1 >/dev/null 2>&1
    wait_for 'iOS screen' 30 && find_guest && wait_lit back 60
    result "back from the background: the picture returns" lit back
    sh_ settings put system accelerometer_rotation 0
    sh_ settings put system user_rotation 1; sleep 4; find_guest; wake; shot sideways
    result "turned sideways: the phone screen stays upright" upright sideways
    sh_ settings put system user_rotation 0; sleep 4; find_guest

    # iOS can open the microphone at any time (a Home press held by a busy Mac is its Voice Control), and
    # Android's question then covers the app: answer it, before and after.
    tap "$WHILE_USING" 1 >/dev/null 2>&1
    sh_ kill -9 "$(sh_ pidof $PKG:core)"
    tap "$WHILE_USING" 3 >/dev/null 2>&1
    result "the core dies: the app says so" wait_for 'iOS stopped unexpectedly' 30
    shot died
    tap 'Back to Devices'
    result "the core dies: back to the list" wait_for 'Power On' 30
}

if [ "$PHASE" = boot ]; then
    boot_checks
    exit $FAILS
fi

# ---- everything else
[ -n "$APK" ] || APK=${PURPLISH_APP_OUT:-$HOME/Developer/ios-android-apk}/purplish.apk
[ -f "$APK" ] || die "there is a release APK" "no $APK: run tools/android-app.sh, or give --apk"
# devices/ is not in git: it lives in the main working tree
[ -n "$IPSW" ] || IPSW=$(dirname "$(git -C "$ROOT" rev-parse --path-format=absolute --git-common-dir)")/devices/ipsw-dl/$NAME
[ -f "$IPSW" ] || die "there is an IPSW" "no $IPSW: give --ipsw"
NAME=$(basename "$IPSW")

"$ROOT/tools/android-device.sh" start "$KIND" >"$SHOTS/emulator.log" 2>&1 || die "the emulator starts" "$SHOTS/emulator.log"
trap '[ $KEEP = 1 ] || "$ROOT/tools/android-device.sh" stop >/dev/null 2>&1' EXIT
A root >/dev/null 2>&1; A wait-for-device
sh_ wm size 1080x2400; sh_ wm density 420
sh_ settings put system screen_off_timeout 1800000
sh_ settings put secure immersive_mode_confirmations confirmed
for k in window_animation_scale transition_animation_scale animator_duration_scale; do sh_ settings put global $k 0; done
# iOS has servers of its own to talk to (Apple's): the emulator is offline for the whole run. adb needs no network.
sh_ svc wifi disable; sh_ svc data disable; sleep 3
case $(sh_ ping -c 1 -W 2 8.8.8.8 2>&1) in *unreachable*) ;; *) die "the emulator is offline" ;; esac

sh_ pm clear $PKG >/dev/null 2>&1
A install -r -d "$APK" >"$SHOTS/install.log" 2>&1 || die "the APK installs" "$SHOTS/install.log"
sh_ pm clear $PKG >/dev/null
A logcat -c
sh_ monkey -p $PKG -c android.intent.category.LAUNCHER 1 >/dev/null 2>&1
result "first run: the note" wait_for Continue 30
# The second lock against a download, in the app's own folder, before anything can ask.
sh_ "mkdir -p $DATA/files/state && echo PURPLISH_URL_PREFIX=http://127.0.0.1:9/ > $DATA/files/state/purplish.env &&
     chown \$(stat -c %u:%g $DATA) $DATA/files $DATA/files/state $DATA/files/state/purplish.env &&
     restorecon -R $DATA/files" >/dev/null 2>&1
[ "$(sh_ cat $DATA/files/state/purplish.env)" = PURPLISH_URL_PREFIX=http://127.0.0.1:9/ ] ||
    die "downloads are pointed away from Apple" "not an image that allows adb root?"
shot 01-first-run
tap Continue
if [ "$(sh_ getprop ro.build.version.sdk)" -ge 33 ]; then
    result "notifications are asked for after the first page" tap 'Allow|ALLOW' 10
fi
result "the devices are there to pick from" wait_for 'Restore iOS 6.*' 30
shot 01-picker
if [ $FLAT = 1 ]; then
    tap Settings && tap Interface && tap Adaptive || fail "the flat view is chosen in Settings"
    sh_ input keyevent BACK; sleep 1; sh_ input keyevent BACK; sleep 1
fi
tap Settings && tap Storage
result "a file can be restored from in Settings > Storage" wait_for 'Restore from IPSW File' 30
result "nothing is installed yet" wait_for 'No iOS is installed.*' 5
shot 02-storage

size=$(wc -c <"$IPSW" | tr -d ' ')
[ "$(sh_ stat -c %s "/sdcard/Download/$NAME" 2>/dev/null)" = "$size" ] || A push "$IPSW" "/sdcard/Download/$NAME" >/dev/null ||
    die "the IPSW goes into Download"
sh_ am broadcast -a android.intent.action.MEDIA_SCANNER_SCAN_FILE -d "file:///sdcard/Download/$NAME" >/dev/null

"$ROOT/tools/android-app-test-ipa.sh" "$SHOTS/Test App.ipa" || die "the test IPA builds" "it needs Xcode's clang and ldid"
echo 'not an app' >"$SHOTS/Not an App.ipa"
for f in 'Test App.ipa' 'Not an App.ipa'; do
    A push "$SHOTS/$f" "/sdcard/Download/$f" >/dev/null || die "the test IPA goes into Download"
done

if [ "$PHASE" = build ]; then
    restore
    sh_ input keyevent HOME   # from behind the app does not start iOS at the end
    result "the restore ends well" job_ended 1800
    sh_ monkey -p $PKG -c android.intent.category.LAUNCHER 1 >/dev/null 2>&1
    echo "$KIND: $FAILS failed, built and not booted"; exit $((FAILS > 0))
fi

"$ROOT/tools/bootlock.sh" "$SELF" "$KIND" --ipsw "$IPSW" --phase boot
FAILS=$((FAILS + $?))

if A logcat -d | grep -E "FATAL EXCEPTION|ANR in $PKG" >"$SHOTS/crashes.log"; then
    fail "no crash or ANR in the log" "$SHOTS/crashes.log"
else
    pass "no crash or ANR in the log"
fi
rm -f "$SHOTS"/*.raw "$SHOTS/touch.sh" "$SHOTS/buddy.plist"
echo "$KIND: $FAILS failed; pictures in $SHOTS"
[ $FAILS = 0 ]
