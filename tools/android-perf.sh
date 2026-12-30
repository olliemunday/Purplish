#!/usr/bin/env bash
# android-perf.sh: how fast iOS moves in the Android app, on an emulator or a phone over adb. It takes a device
# that already runs the app with iOS at Home, and reports per scenario and repeat: frames per second while
# something moves, the time between frames (50th, 95th, 99th percentile and longest, in ms), the CPU use of the
# core process and of its busiest threads (100 = one CPU).
#
#   tools/android-perf.sh [-s <serial>] [--label <name>] [--out <dir>] [--runs 3] [--profile] [home|settings|app ...]
#
#   home       swipes between the first two Home pages
#   settings   flicks up and down Settings' list
#   app        opens Settings from Home and goes back to Home
#
# It wakes and unlocks iOS itself, waits until the core is idle, and looks at a picture to see that Home (a dock
# of four, as iOS 6 has on an iPhone or iPod touch) is really shown before each repeat. A scenario that shows too
# few frames (an iOS that sleeps gives 0 or 1) is an error, not a result.
# Frames are the ones SurfaceFlinger showed of the app's surface (dumpsys SurfaceFlinger --latency). "Moving" is
# a run of frames with no gap over 500 ms (one gesture's); shorter runs than 5 frames are not counted, and fps is
# intervals over time within the runs.
# --profile adds one repeat of each scenario under simpleperf, which needs adb root (an emulator; not a phone
# with a release build: it says so and goes on). Symbols come from PURPLISH_SYMBOLS (default the folder of
# ~/Developer/ios-android-core/libpurplish.so) when the library there is the one in the app.
# Without root everything else works.
#
# Env: ANDROID_SERIAL (or PORT, a console port), OUT (default ~/Developer/ios-android-perf), and in iOS's own
# pixels (640x960) PERF_SETTINGS="x y", where Settings' icon is on the first Home page.
set -u
set -o pipefail

SELF=$(cd "$(dirname "$0")" && pwd)/$(basename "$0")
PKG=org.purplish.app
SERIAL=${ANDROID_SERIAL:-${PORT:+emulator-$PORT}}
LABEL=run
OUT=${OUT:-$HOME/Developer/ios-android-perf}
RUNS=3
PROFILE=0
SCENARIOS=()
usage() { sed -n '2,/^set -u/p' "$SELF" | sed '$d' >&2; exit 2; }
while [ $# -gt 0 ]; do
    case $1 in
    -s) SERIAL=${2:?}; shift ;;
    --label) LABEL=${2:?}; shift ;;
    --out) OUT=${2:?}; shift ;;
    --runs) RUNS=${2:?}; shift ;;
    --profile) PROFILE=1 ;;
    home | settings | app) SCENARIOS+=("$1") ;;
    *) usage ;;
    esac
    shift
done
[ ${#SCENARIOS[@]} -gt 0 ] || SCENARIOS=(home settings app)

die() { echo "android-perf: $*" >&2; exit 1; }
command -v adb >/dev/null || { [ -f /Volumes/Android/env.sh ] && . /Volumes/Android/env.sh >/dev/null; }
command -v adb >/dev/null || die "no adb (source the Android SDK's environment)"
[ -n "$SERIAL" ] || { [ "$(adb devices | grep -c 'device$')" = 1 ] || die "say which device: -s <serial>"; SERIAL=$(adb devices | awk '/device$/ { print $1; exit }'); }
A() { adb -s "$SERIAL" "$@"; }
sh_() { A shell "$@" </dev/null | tr -d '\r'; }
WORK=$OUT/$LABEL
mkdir -p "$WORK" || die "cannot make $WORK"
TSV=$WORK/results.tsv

CORE=$(sh_ pidof $PKG:core)
[ -n "$CORE" ] || die "the app does not run iOS on $SERIAL (no $PKG:core)"

# ---- the app's screen
sh_ input keyevent KEYCODE_WAKEUP
ui() { sh_ uiautomator dump /data/local/tmp/perf-ui.xml >/dev/null 2>&1; sh_ cat /data/local/tmp/perf-ui.xml | tr '>' '\n'; }
XML=$(ui)
node() {   # node <label> -> "x1 y1 x2 y2"
    echo "$XML" | grep -m1 -E "(text|content-desc)=\"$1\"" | grep -o 'bounds="\[[0-9,]*\]\[[0-9,]*\]"' |
        grep -o '[0-9]*' | tr '\n' ' '
}
read -r GX1 GY1 GX2 GY2 <<<"$(node 'iOS screen')"
[ "${GX2:-0}" -gt 0 ] || die "the app's iOS screen is not in front"
read -r x1 y1 x2 y2 <<<"$(node Home)"
[ "${x2:-0}" -gt 0 ] || die "the app has no Home button on screen"
HOME_X=$(((x1 + x2) / 2)) HOME_Y=$(((y1 + y2) / 2))
GW=640 GH=960
sx() { echo $((GX1 + $1 * (GX2 - GX1) / GW)); }
sy() { echo $((GY1 + $1 * (GY2 - GY1) / GH)); }
# the device-side commands of a tap, a swipe (in iOS's pixels) and the app's Home button
c_tap() { echo "input tap $(sx "$1") $(sy "$2")"; }
c_swipe() { echo "input swipe $(sx "$1") $(sy "$2") $(sx "$3") $(sy "$4") ${5:-250}"; }
C_HOME="input tap $HOME_X $HOME_Y"

# ---- what iOS shows: "dark", "home" or "other"
look() {   # look <name>
    A exec-out screencap >"$WORK/$1.raw" 2>/dev/null || die "no screenshot"
    python3 -I - "$WORK/$1.raw" $GX1 $GY1 $GX2 $GY2 <<'EOF'
import struct, sys
b = open(sys.argv[1], 'rb').read()
w, h = struct.unpack_from('<II', b)
px = b[len(b) - w * h * 4:]
x1, y1, x2, y2 = map(int, sys.argv[2:6])
def lum(gx, gy):   # in iOS's pixels
    i = ((y1 + gy * (y2 - y1) // 960) * w + x1 + gx * (x2 - x1) // 640) * 4
    return (px[i] * 3 + px[i + 1] * 6 + px[i + 2]) // 10
def values(cx, cy, rx, ry, step):
    return [lum(x, y) for y in range(cy - ry, cy + ry + 1, step) for x in range(cx - rx, cx + rx + 1, step)]
def white(cx, cy, rx, ry):
    v = values(cx, cy, rx, ry, 2)
    return sum(a > 225 for a in v) / len(v)
screen = values(320, 480, 300, 460, 5)
if sum(screen) / len(screen) < 8:
    print('dark')
else:   # a dock of four: the white of a label under each of its icons, none between them
    labels = [white(x, 936, 40, 10) for x in (91, 243, 397, 548)]
    between = [white(x, 936, 8, 10) for x in (167, 320, 474)]
    print('home' if min(labels) > .06 and max(between) < .02 else 'other')
EOF
}
# Home, awake and unlocked, on whichever page. An awake Home page takes no Home press (it would go to search).
ensure_home() {
    local state n
    for n in 1 2 3 4 5; do
        state=$(look home)
        case $state in
        home) return 0 ;;
        dark) sh_ "$C_HOME; sleep 1.5; $(c_swipe 105 880 600 880 250)"; sleep 1.5 ;;
        *) sh_ "$(c_swipe 105 880 600 880 250)"; sleep 1.2
           [ "$(look home)" = home ] && return 0
           sh_ "$C_HOME"; sleep 2 ;;
        esac
    done
    die "iOS does not show Home (see $WORK/home.raw)"
}

ticks() { sh_ "cat /proc/$CORE/task/*/stat 2>/dev/null"; }
busy() {   # percent of one CPU the core used over 2 s
    sh_ "a=\$(awk '{print \$14+\$15}' /proc/$CORE/stat); sleep 2; b=\$(awk '{print \$14+\$15}' /proc/$CORE/stat); echo \$(((b - a) / 2))"
}
settle() {
    local n pct=999
    for n in $(seq 1 30); do
        pct=$(busy)
        [ "${pct:-999}" -lt 60 ] && return 0
        ensure_home
    done
    echo "android-perf: iOS does not settle (core still at $pct% of a CPU); measuring anyway"
}

layer() {
    sh_ dumpsys SurfaceFlinger --list | grep "SurfaceView\[$PKG/" | grep 'BLAST' | tail -1 |
        sed -e 's/^RequestedLayerState{//' -e 's/ parentId=.*//' -e 's/}$//'
}

# The device-side script of one repeat. It reads the frame times after each gesture: SurfaceFlinger keeps 127.
gestures() {   # gestures <scenario>
    local i L="dumpsys SurfaceFlinger --latency '$LAYER'"
    case $1 in
    home)
        for i in 1 2 3; do
            echo "$(c_swipe 560 500 80 500 250); sleep 1.1; $L"
            echo "$(c_swipe 80 500 560 500 250); sleep 1.1; $L"
        done ;;
    settings)
        for i in 1 2 3; do
            echo "$(c_swipe 320 760 320 240 200); sleep 1.6; $L"
            echo "$(c_swipe 320 240 320 760 200); sleep 1.6; $L"
        done ;;
    app)
        for i in 1 2 3; do
            echo "$(c_tap $SET_X $SET_Y); sleep 1.8; $L"
            echo "$C_HOME; sleep 1.8; $L"
        done ;;
    esac
}

report() {   # report <scenario> <rep>: one line from the frame times and the CPU ticks
    python3 -I - "$WORK" "$LABEL" "$1" "$2" "$TSV" <<'EOF'
import sys
work, label, scenario, rep, tsv = sys.argv[1:6]
stamps = set()
for line in open(work + '/frames.txt'):
    p = line.split()
    if len(p) == 3 and p[1].isdigit() and 0 < int(p[1]) < 2**62:
        stamps.add(int(p[1]))
stamps = sorted(stamps)
runs, run = [], []
for t in stamps:
    if run and t - run[-1] > 500e6:
        runs.append(run); run = []
    run.append(t)
runs.append(run)
runs = [r for r in runs if len(r) >= 5]
gaps = sorted((b - a) / 1e6 for r in runs for a, b in zip(r, r[1:]))
moving = sum(r[-1] - r[0] for r in runs) / 1e9
if len(gaps) < 20:
    print('android-perf: %s: only %d frames in motion: not a result (is iOS awake?)' % (scenario, len(gaps)), file=sys.stderr)
    sys.exit(1)
def pct(q):
    return gaps[min(len(gaps) - 1, int(q * len(gaps)))]
def ticks(name):
    d = {}
    for line in open('%s/%s' % (work, name)):
        head, _, tail = line.rpartition(')')
        if not head: continue
        tid, _, comm = head.partition(' (')
        f = tail.split()
        d[tid] = (comm, int(f[11]) + int(f[12]))
    return d
a, b = ticks('ticks.a'), ticks('ticks.b')
wall = float(open(work + '/wall').read())   # seconds
use = sorted(((t - a.get(k, ('', 0))[1], c, k) for k, (c, t) in b.items()), reverse=True)
cpu = sum(u for u, _, _ in use) / wall   # ticks of 10 ms: percent of one CPU
top = ', '.join('%s/%s %.0f%%' % (c, k, u / wall) for u, c, k in use[:3])
fps = len(gaps) / moving
row = [label, scenario, rep, '%d' % len(gaps), '%.2f' % moving, '%.1f' % fps, '%.1f' % pct(.5), '%.1f' % pct(.95),
       '%.1f' % pct(.99), '%.1f' % gaps[-1], '%.0f' % cpu, top]
open(tsv, 'a').write('\t'.join(row) + '\n')
print('%-8s %s: %5.1f fps (%3d frames, %4.1f s moving)  frame ms p50 %5.1f p95 %5.1f p99 %5.1f max %5.1f  core %3.0f%%  %s' %
      (scenario, rep, fps, len(gaps), moving, pct(.5), pct(.95), pct(.99), gaps[-1], cpu, top))
EOF
}

# ---- Settings, for two of the scenarios
read -r SET_X SET_Y <<<"${PERF_SETTINGS:-548 652}"
open_settings() {
    ensure_home
    sh_ "$(c_tap $SET_X $SET_Y)"; sleep 2.5
    [ "$(look app)" = other ] || die "Settings does not open (PERF_SETTINGS=\"x y\" is its icon; see $WORK/app.raw)"
}
first_home_page() { ensure_home; sh_ "$C_HOME"; sleep 1.2; [ "$(look home)" = home ] || { sh_ "$C_HOME"; sleep 1.2; }; ensure_home; }
prepare() {   # prepare <scenario>
    case $1 in
    settings) first_home_page; open_settings ;;
    *) first_home_page ;;
    esac
}
leave() { [ "$1" != settings ] || { sh_ "$C_HOME"; sleep 2; }; }

run_one() {   # run_one <scenario>: leaves frames.txt, ticks.a, ticks.b and wall in WORK
    local script t0 t1
    script=$(gestures "$1")
    sh_ "dumpsys SurfaceFlinger --latency-clear '$LAYER'" >/dev/null
    ticks >"$WORK/ticks.a"
    t0=$(sh_ cat /proc/uptime | awk '{print $1}')
    sh_ "$script" >"$WORK/frames.txt"
    t1=$(sh_ cat /proc/uptime | awk '{print $1}')
    ticks >"$WORK/ticks.b"
    echo "$t0 $t1" | awk '{print $2 - $1}' >"$WORK/wall"
}

# ---- simpleperf
ROOTED=0
if [ $PROFILE = 1 ]; then
    A root >/dev/null 2>&1; A wait-for-device
    [ "$(sh_ id -u)" = 0 ] && ROOTED=1 || echo "android-perf: no adb root on this device: the profile is skipped"
fi
profile_one() {   # profile_one <scenario>
    local ndk=${ANDROID_NDK_HOME:?} sym=${PURPLISH_SYMBOLS:-$HOME/Developer/ios-android-core} tid comm
    A push "$ndk/simpleperf/bin/android/arm64/simpleperf" /data/local/tmp/simpleperf >/dev/null || return 1
    sh_ chmod 755 /data/local/tmp/simpleperf
    sh_ "/data/local/tmp/simpleperf record -p $CORE -e cpu-clock -f 2000 --call-graph fp -o /data/local/tmp/perf.data --duration 40" >"$WORK/record.log" 2>&1 &
    local job=$!
    sleep 1
    run_one "$1"
    sh_ 'pkill -INT simpleperf' >/dev/null
    wait $job
    A pull /data/local/tmp/perf.data "$WORK/$1.perf.data" >/dev/null || return 1
    local host
    host=$(ls "$ndk"/simpleperf/bin/darwin/*/simpleperf "$ndk"/simpleperf/bin/linux/*/simpleperf 2>/dev/null | head -1)
    "$host" report -i "$WORK/$1.perf.data" --symdir "$sym" --sort tid,comm >"$WORK/$1.threads.txt" 2>/dev/null
    "$host" report -i "$WORK/$1.perf.data" --symdir "$sym" --sort dso,symbol >"$WORK/$1.symbols.txt" 2>/dev/null
    read -r tid comm <<<"$(awk '$NF ~ /backboardd/ { print $(NF - 1), $NF; exit }' "$WORK/$1.threads.txt")"
    echo "profile $1: busiest threads (share of the core's CPU time)"
    grep -E '^[0-9.]+%' "$WORK/$1.threads.txt" | head -6
    if [ -n "${tid:-}" ]; then
        "$host" report -i "$WORK/$1.perf.data" --symdir "$sym" --tids "$tid" --sort dso >"$WORK/$1.backboardd-dso.txt" 2>/dev/null
        "$host" report -i "$WORK/$1.perf.data" --symdir "$sym" --tids "$tid" --children --sort dso,symbol >"$WORK/$1.backboardd.txt" 2>/dev/null
        echo "  backboardd thread $tid, by library:"
        grep -E '^[0-9.]+%' "$WORK/$1.backboardd-dso.txt" | head -6
        echo "  its symbols with their callees: $WORK/$1.backboardd.txt"
    fi
}

ensure_home
settle
first_home_page
LAYER=$(layer)
[ -n "$LAYER" ] || die "no SurfaceView layer of $PKG"
echo "android-perf: $SERIAL, $(sh_ getprop ro.hardware.egl) EGL, $(sh_ wm size | tail -1), load on this computer:$(uptime | sed 's/.*averages*://')"
[ -s "$TSV" ] || printf 'label\tscenario\trun\tframes\tmoving_s\tfps\tp50_ms\tp95_ms\tp99_ms\tmax_ms\tcore_cpu\ttop_threads\n' >"$TSV"
FAILS=0
for s in "${SCENARIOS[@]}"; do
    prepare "$s"
    for r in $(seq 1 "$RUNS"); do
        # one repeat starts from where the scenario does
        case $s in settings) [ "$(look app)" = other ] || open_settings ;; *) ensure_home ;; esac
        run_one "$s"
        report "$s" "$r" || FAILS=$((FAILS + 1))
    done
    if [ $ROOTED = 1 ]; then
        case $s in settings) ;; *) ensure_home ;; esac
        profile_one "$s" || FAILS=$((FAILS + 1))
    fi
    leave "$s"
done
rm -f "$WORK"/*.raw
echo "android-perf: $FAILS failed; $TSV"
[ $FAILS = 0 ]
