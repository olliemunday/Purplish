#!/bin/bash
# android-device.sh: the Android emulators of the port, and firmware on them.
#
#   tools/android-device.sh avd <30|36|36-16k>            create the AVD (start does it when it is missing)
#   tools/android-device.sh start <30|36|36-16k> [--gpu host|swiftshader_indirect] [--memory MB]
#   tools/android-device.sh stop                          the emulator this script started on PORT
#   tools/android-device.sh status
#   tools/android-device.sh install <apk>                 adb install -r; never uninstalls
#   tools/android-device.sh stub                          a tiny debuggable org.purplish.app, if none is installed
#   tools/android-device.sh firmware <profile> <source dir> [--app] [--shell] [--verify] [--force] [--no-guest-modes]
#   tools/android-device.sh overlay <name> [--gl] [--app] [--shell]
#                                                         a fresh 6.1.4 overlay that boots to Home without Setup
#   tools/android-device.sh pull-log [dir]                logcat and the app's files/log
#   tools/android-device.sh shot [file.png]
#
# <profile> is ios6.1.4:n41ap (or ios6.1.4-n41ap). <source dir> holds rootfs/, DeviceTree.bin and
# rootfs.manifest.tsv; only those three names are opened, and only what the manifest lists goes to the device.
#   --app    into the app's files/fw/<profile>-<board>/ through run-as (default)
#   --shell  into /data/local/tmp/purplish/fw/<profile>-<board>/, owner uid 2000, for runs with 'su 2000'
#   --verify compare every file with the source even when the copy is skipped
#   --force  copy even when the device already has this firmware
# The copy is skipped when the device has the same firmware (type, mode, size, mtime, link target of every
# entry, the contents of DeviceTree.bin and the manifest, and the number of entries on the device).
# Owner read and write (and search, for folders) is added to every mode: rule 9 of section 3 of the port plan.
# The source's mode goes into the guest attribute of those entries (kern/gattr.h, put there by overlay_import) and
# the rootfs folder is marked, so that the guest still sees it. --no-guest-modes leaves both out.
#
# Env: PORT (console port, default 5620; every command but avd works on emulator-$PORT), AVD (another AVD name,
# default purplish<30|36|36-16k>: one AVD can only run once. Any AVD that exists is taken; only names that start with
# 'purplish' are created), OUT (default ~/Developer/ios-android-t62),
# EMU_MAX (emulators at once on this computer, default 2), EMU_WAIT (s to wait for a free slot, default 900),
# WINDOW=1 (show the emulator's window),
# SHELL_BASE (default /data/local/tmp/purplish/fw).
#
# Taking turns: with EMU_NEXT=<file> and TASK=<name>, start also waits while the file names another task (an empty
# or missing file: anyone may start).
#
# overlay: --app writes files/ov/<name>/, --shell the folder ov/<name>/ next to the shell firmware. --gl adds the
# guest OpenGLES override and enable-dylibs-to-override-cache that GL needs; without it neither is there. It comes
# from the Linux gate's inputs (OVERLAY_INPUTS, default ~/Developer/ios-linux-baseline/inputs): overlay-base-n41ap614
# with the guest owners and modes of overlay-attrs.tsv, put back on the device by native/plat/tests/overlay_import.
# PURPLISH_GLES=<file> takes another OpenGLES, OVERLAY_IMPORT=<program> an overlay_import built elsewhere.
set -u
set -o pipefail

PORT=${PORT:-5620}
OUT=${OUT:-$HOME/Developer/ios-android-t62}
EMU_WAIT=${EMU_WAIT:-900}
EMU_MAX=${EMU_MAX:-2}
SHELL_BASE=${SHELL_BASE:-/data/local/tmp/purplish/fw}
PKG=org.purplish.app
S="emulator-$PORT"

die() { echo "android-device: $*" >&2; exit 1; }
usage() { sed -n '2,/^set -u/p' "$0" | sed '$d' >&2; exit 2; }
limit() { perl -e 'alarm shift; exec @ARGV' "$@"; }   # macOS has no timeout(1)
SELF=$(cd "$(dirname "$0")" && pwd)

[ -n "${ANDROID_NDK_HOME:-}" ] && [ -n "${JAVA_HOME:-}" ] || . /Volumes/Android/env.sh >/dev/null || die "no /Volumes/Android/env.sh"
ADB="$ANDROID_HOME/platform-tools/adb"
adbs() { "$ADB" -s "$S" "$@"; }
prop() { adbs shell getprop "$1" </dev/null 2>/dev/null | tr -d '\r'; }
running() { "$ADB" devices 2>/dev/null | grep -q "^$S[[:space:]]"; }
need_device() { running || die "$S is not running (start it, or set PORT)"; }
mkdir -p "$OUT" || die "cannot make $OUT"

# ---- AVDs
image_of() {
    case $1 in
    30) echo "system-images;android-30;default;arm64-v8a" ;;
    36) echo "system-images;android-36;default;arm64-v8a" ;;
    36-16k) echo "system-images;android-36;google_apis_ps16k;arm64-v8a" ;;
    *) return 1 ;;
    esac
}
ini_set() {   # ini_set <file> <key> <value>
    { grep -v "^$2[ ]*=" "$1"; echo "$2=$3"; } >"$1.new" && mv "$1.new" "$1"
}
make_avd() {   # make_avd <30|36|36-16k> <name>
    local image ini
    image=$(image_of "$1") || die "unknown image '$1' (30, 36 or 36-16k)"
    ini="$ANDROID_AVD_HOME/$2.avd/config.ini"
    [ -f "$ini" ] && return 0
    case $2 in purplish*) ;; *) die "no AVD '$2', and this script creates only names that start with 'purplish'" ;; esac
    [ -d "$ANDROID_HOME/$(echo "$image" | tr ';' '/')" ] || die "image not installed: $image"
    echo no | avdmanager create avd -n "$2" -k "$image" >"$OUT/avd-$2.log" 2>&1 || die "avdmanager failed, see $OUT/avd-$2.log"
    [ -f "$ini" ] || die "no $ini"
    ini_set "$ini" hw.ramSize 5120
    ini_set "$ini" hw.cpu.ncore 6
    ini_set "$ini" disk.dataPartition.size 16G
    ini_set "$ini" hw.lcd.width 1080
    ini_set "$ini" hw.lcd.height 2400
    ini_set "$ini" hw.lcd.density 420
    ini_set "$ini" skin.name 1080x2400
    ini_set "$ini" skin.path 1080x2400
    ini_set "$ini" vm.heapSize 512
    ini_set "$ini" hw.keyboard yes
    ini_set "$ini" showDeviceFrame no
    echo "created AVD $2 ($image)"
}

# ---- start, stop
# By the executable, not by any text in a command line (a shell that only mentions qemu is not an emulator).
emulators_up() { ps -axo comm= 2>/dev/null | grep -c '/qemu-system'; }
avd_in_use() {   # avd_in_use <name>: the pid of a running emulator with this AVD
    ps -axo pid=,command= | awk -v n="$1" '$2 ~ /(\/qemu-system[^\/]*|\/emulator)$/ {
        for (i = 3; i < NF; i++) if ($i == "-avd" && $(i + 1) == n) { print $1; exit } }'
}
free_to_start() {   # free_to_start <avd>: the port and the AVD are still unused
    local pid
    running && die "$S is already in use: set another PORT"
    pid=$(avd_in_use "$1")
    [ -z "$pid" ] || die "AVD $1 already runs (pid $pid) and can only run once: set AVD=<another AVD>"
}
next_task() { [ -n "${EMU_NEXT:-}" ] && [ -f "$EMU_NEXT" ] && tr -d '[:space:]' <"$EMU_NEXT"; }
my_turn() { local t; t=$(next_task); [ -z "$t" ] || [ "$t" = "${TASK:-}" ]; }
PIDFILE="$OUT/emulator-$PORT.pid"
ours() {   # sets EPID, EAVD; true if the pidfile's process is still the emulator this script started on PORT
    EPID= EAVD=
    [ -f "$PIDFILE" ] || return 1
    read -r EPID EAVD <"$PIDFILE" || return 1
    ps -p "$EPID" -o command= 2>/dev/null | grep -q -- "-avd $EAVD -port $PORT "
}
device_facts() {
    echo "API $(prop ro.build.version.sdk), page size $(adbs shell getconf PAGE_SIZE </dev/null | tr -d '\r')," \
        "cpus $(adbs shell nproc </dev/null | tr -d '\r'), $(adbs shell grep MemTotal /proc/meminfo </dev/null | tr -d '\r' | tr -s ' ')," \
        "$(adbs shell wm size </dev/null | tr -d '\r')"
    echo "/data: $(adbs shell df -h /data </dev/null | tr -d '\r' | tail -1 | tr -s ' ')"
}
cmd_start() {
    local kind=${1:-} gpu=swiftshader_indirect memory=5120 avd t0 n=0 pid=
    [ -n "$kind" ] || usage
    shift
    while [ $# -gt 0 ]; do
        case $1 in
        --gpu) gpu=${2:?}; shift ;;
        --memory) memory=${2:?}; shift ;;
        *) usage ;;
        esac
        shift
    done
    case $gpu in host | swiftshader_indirect) ;; *) die "--gpu is host or swiftshader_indirect" ;; esac
    case $memory in "" | *[!0-9]*) die "--memory is in MB" ;; esac
    [ "$memory" -ge 1024 ] && [ "$memory" -le 5120 ] || die "--memory is 1024 to 5120 MB"
    image_of "$kind" >/dev/null || die "start takes 30, 36 or 36-16k"
    [ -z "${EMU_NEXT:-}" ] || [ -n "${TASK:-}" ] || die "EMU_NEXT is set: say who you are with TASK=<name>"
    avd=${AVD:-purplish$kind}
    if running; then
        ours && [ "$EAVD" = "$avd" ] && { echo "$S already runs $avd (pid $EPID)"; device_facts; return 0; }
        die "$S is already in use: set another PORT"
    fi
    make_avd "$kind" "$avd"
    free_to_start "$avd"
    local why said=
    while :; do
        why=
        if [ "$(emulators_up)" -ge "$EMU_MAX" ]; then why="$EMU_MAX emulators are up"
        elif ! my_turn; then why="the next slot is $(next_task)'s"
        fi
        [ -n "$why" ] || break
        [ $n -lt "$EMU_WAIT" ] || die "$why: still so after $EMU_WAIT s"
        [ "$why" = "$said" ] || echo "$why: waiting (at most $EMU_WAIT s)"
        said=$why
        sleep 10
        n=$((n + 10))
    done
    free_to_start "$avd"   # the wait may have been long
    local window=-no-window
    [ "${WINDOW:-}" = 1 ] && window=
    t0=$SECONDS
    # A session of its own, so that it outlives the shell that started it.
    pid=$(python3 -I -c 'import subprocess, sys
p = subprocess.Popen(sys.argv[2:], stdin=subprocess.DEVNULL, stdout=open(sys.argv[1], "wb"),
                     stderr=subprocess.STDOUT, start_new_session=True)
print(p.pid)' "$OUT/emulator-$PORT.log" "$ANDROID_HOME/emulator/emulator" -avd "$avd" -port "$PORT" $window \
        -no-audio -no-boot-anim -no-snapshot -no-metrics -memory "$memory" -cores 6 -gpu "$gpu") || die "cannot start the emulator"
    echo "$pid $avd" >"$PIDFILE"
    until [ "$(limit 10 "$ADB" -s "$S" shell getprop sys.boot_completed </dev/null 2>/dev/null | tr -d '\r')" = 1 ]; do
        kill -0 "$pid" 2>/dev/null || { tail -n 15 "$OUT/emulator-$PORT.log" >&2; rm -f "$PIDFILE"; die "the emulator exited"; }
        [ $((SECONDS - t0)) -le 420 ] || die "no boot after 420 s (pid $pid, see $OUT/emulator-$PORT.log; 'stop' ends it)"
        sleep 2
    done
    echo "booted $S (AVD $avd, gpu $gpu, pid $pid) in $((SECONDS - t0)) s"
    device_facts
}
cmd_stop() {
    if ! ours; then
        rm -f "$PIDFILE"
        running && die "$S runs, but this script did not start it (OUT=$OUT): not touching it"
        echo "nothing of ours runs on port $PORT"
        return 0
    fi
    local n=0
    limit 30 "$ADB" -s "$S" shell sync </dev/null >/dev/null 2>&1
    limit 15 "$ADB" -s "$S" emu kill </dev/null >/dev/null 2>&1
    while kill -0 "$EPID" 2>/dev/null && [ $n -lt 60 ]; do sleep 1; n=$((n + 1)); done
    kill -0 "$EPID" 2>/dev/null && { echo "still up after 60 s: kill $EPID"; kill "$EPID"; }
    n=0
    while running && [ $n -lt 30 ]; do sleep 1; n=$((n + 1)); done
    rm -f "$PIDFILE"
    echo "stopped $S ($EAVD)"
}
cmd_status() {
    ours && echo "ours on port $PORT: $EAVD, pid $EPID" || echo "nothing of ours on port $PORT"
    echo "emulators on this Mac: $(emulators_up)"
    running && device_facts
    return 0
}

# ---- apps
cmd_install() {
    [ $# = 1 ] && [ -f "$1" ] || die "install <apk>"
    need_device
    local out
    out=$(adbs install -r -t "$1" 2>&1 </dev/null) && { echo "installed $1"; return 0; }
    echo "$out" >&2
    case $out in
    *INSTALL_FAILED_UPDATE_INCOMPATIBLE*)
        echo "The installed app has another signing key. Uninstalling it ('adb -s $S uninstall <id>') also deletes its" \
            "files, the firmware with them. This script does not do that." >&2 ;;
    esac
    exit 1
}
have_pkg() { adbs shell pm path "$PKG" </dev/null 2>/dev/null | grep -q '^package:'; }
# The stand-in until the real app is installed: no code, only debuggable, so that run-as reaches its folder.
# Signed with the SDK's usual debug key (the one Gradle uses), so a debug build of the app installs over it.
cmd_stub() {
    need_device
    have_pkg && { echo "$PKG is installed"; return 0; }
    local B="$OUT/stub" BT KS="$ANDROID_USER_HOME/debug.keystore"
    BT=$(ls -d "$ANDROID_HOME"/build-tools/* | tail -1)
    mkdir -p "$B"
    cat >"$B/AndroidManifest.xml" <<EOF
<?xml version="1.0" encoding="utf-8"?>
<manifest xmlns:android="http://schemas.android.com/apk/res/android" package="$PKG">
    <application android:label="purplish stub" android:debuggable="true" android:hasCode="false" />
</manifest>
EOF
    [ -f "$KS" ] || keytool -genkeypair -keystore "$KS" -storepass android -keypass android -alias androiddebugkey \
        -keyalg RSA -keysize 2048 -validity 10000 -dname "CN=Android Debug,O=Android,C=US" >/dev/null 2>&1 ||
        die "cannot make $KS"
    "$BT/aapt2" link -o "$B/unsigned.apk" --manifest "$B/AndroidManifest.xml" \
        -I "$ANDROID_HOME/platforms/android-36/android.jar" --min-sdk-version 30 --target-sdk-version 36 \
        --version-code 1 --version-name stub || die "aapt2 failed"
    "$BT/zipalign" -f 4 "$B/unsigned.apk" "$B/aligned.apk" || die "zipalign failed"
    "$BT/apksigner" sign --ks "$KS" --ks-pass pass:android --ks-key-alias androiddebugkey --out "$B/stub.apk" "$B/aligned.apk" ||
        die "apksigner failed"
    cmd_install "$B/stub.apk"
}

# ---- firmware
# The Mac side: what goes into the archive, the archive itself, and the check of what the device has.
read -r -d '' FWPY <<'PYEOF'
import hashlib, json, os, stat, struct, sys, tarfile

def die(msg):
    sys.exit("android-device: " + msg)

def sha_file(path):
    h = hashlib.sha256()
    with open(path, "rb") as f:
        for b in iter(lambda: f.read(1 << 20), b""):
            h.update(b)
    return h.hexdigest()

def safe(name):
    return (not name.startswith("/") and not any(c in name for c in "\n\r\t\0")
            and all(p not in ("", ".", "..") for p in name.split("/")))

# Only these three names of the source folder are opened; it is never listed.
def scan(src, plan_path):
    dt, man, root = (src + "/" + n for n in ("DeviceTree.bin", "rootfs.manifest.tsv", "rootfs"))
    for p, want in ((dt, stat.S_ISREG), (man, stat.S_ISREG), (root, stat.S_ISDIR)):
        try:
            st = os.lstat(p)
        except OSError as e:
            die("source: %s: %s" % (p, e.strerror))
        if not want(st.st_mode):
            die("source: %s is not a plain %s" % (p, "folder" if want is stat.S_ISDIR else "file"))
    listed = {}
    with open(man, encoding="utf-8", errors="surrogateescape", newline="\n") as f:
        for line in f:
            name, mode = line.rstrip("\n").split("\t")[:2]
            if not safe(name):
                die("manifest: unsafe path %r" % name)
            listed[name] = int(mode, 8)
    records, seen, skipped, widened, attrs = [], set(), [], [], []

    def add(arc, path, st, rel):
        kind = "d" if stat.S_ISDIR(st.st_mode) else "f" if stat.S_ISREG(st.st_mode) else "l"
        mode, size, target = stat.S_IMODE(st.st_mode), 0, ""
        if kind == "l":
            mode, target = 0o777, os.readlink(path)
            if any(c in target for c in "\n\r\t\0"):
                die("link target of %r has a control character" % arc)
        else:
            need = 0o700 if kind == "d" else 0o600
            if mode & need != need:
                widened.append("%s %o->%o" % (rel, mode, mode | need))
                if arc.startswith("rootfs/"):   # uid 0, gid 0, the source's mode: kern/gattr.h
                    attrs.append("%s\t%s\n" % (rel, struct.pack("<III", 0, 0, mode).hex()))
            mode |= need
            if kind == "f":
                size = st.st_size
        records.append([arc, kind, mode, size, int(st.st_mtime // 1), target])

    def walk(rel):
        with os.scandir(root + ("/" + rel if rel else "")) as it:
            entries = sorted(it, key=lambda e: e.name)
        for e in entries:
            r = rel + "/" + e.name if rel else e.name
            st = e.stat(follow_symlinks=False)
            if r not in listed:
                skipped.append(r)
                continue
            if not (stat.S_ISDIR(st.st_mode) or stat.S_ISREG(st.st_mode) or stat.S_ISLNK(st.st_mode)):
                die("rootfs/%s is a special file" % r)
            if stat.S_IFMT(st.st_mode) != stat.S_IFMT(listed[r]):
                die("rootfs/%s: its type differs from the manifest" % r)
            seen.add(r)
            add("rootfs/" + r, root + "/" + r, st, r)
            if stat.S_ISDIR(st.st_mode):
                walk(r)

    add("rootfs", root, os.lstat(root), ".")
    walk("")
    add("DeviceTree.bin", dt, os.lstat(dt), "DeviceTree.bin")
    add("rootfs.manifest.tsv", man, os.lstat(man), "rootfs.manifest.tsv")
    h = hashlib.sha256()
    h.update(json.dumps(records).encode())
    h.update((sha_file(dt) + sha_file(man)).encode())
    h.update("".join(attrs).encode())
    missing = sorted(set(listed) - seen)
    with open(plan_path, "w") as f:
        json.dump({"records": records, "digest": h.hexdigest()}, f)
    total = sum(r[3] for r in records)
    with open(plan_path + ".attrs", "w", errors="surrogateescape") as f:
        f.write("".join(attrs))
    with open(plan_path + ".notes", "w") as f:
        for title, lst in (("in the manifest, not in the source", missing),
                           ("in the source, not in the manifest (not copied)", skipped),
                           ("owner bits added", widened)):
            f.write("# %s: %d\n%s" % (title, len(lst), "".join(x + "\n" for x in lst)))
    print(h.hexdigest(), len(records), total, len(missing), len(skipped), len(widened))

class Hashing:
    def __init__(self, f):
        self.f, self.h = f, hashlib.sha256()

    def read(self, n=-1):
        b = self.f.read(n)
        self.h.update(b)
        return b

# Writes the archive to stdout (or nowhere) and the listing the device must match.
def archive(src, plan_path, expect_path, out_path):
    plan = json.load(open(plan_path))
    out = sys.stdout.buffer if out_path == "-" else open(out_path, "wb")
    with tarfile.open(fileobj=out, mode="w|", format=tarfile.GNU_FORMAT, bufsize=1 << 20) as tar, \
            open(expect_path, "w", errors="surrogateescape") as expect:
        for arc, kind, mode, size, mtime, target in plan["records"]:
            t = tarfile.TarInfo(arc)
            t.mode, t.mtime, t.uid, t.gid, t.uname, t.gname = mode, mtime, 0, 0, "", ""
            extra = target
            if kind == "d":
                t.type = tarfile.DIRTYPE
                tar.addfile(t)
            elif kind == "l":
                t.type, t.linkname = tarfile.SYMTYPE, target
                tar.addfile(t)
            else:
                t.size = size
                # An empty file is not opened: there is nothing to read, and iOS has one with mode 0 (/.file).
                with (os.fdopen(os.open(src + "/" + arc, os.O_RDONLY | os.O_NOFOLLOW), "rb") if size
                      else open(os.devnull, "rb")) as f:
                    if size and os.fstat(f.fileno()).st_size != size:
                        die("%s changed while copying" % arc)
                    r = Hashing(f)
                    tar.addfile(t, r)
                    extra = r.h.hexdigest()
            expect.write("%s\t%o\t%d\t%d\t%s\t%s\n" % (kind, mode, size, mtime, extra, arc))
    out.flush()

def compare(expect_path, actual_path):
    want, have = {}, {}
    for line in open(expect_path, errors="surrogateescape", newline="\n"):
        kind, mode, size, mtime, extra, name = line.rstrip("\n").split("\t")
        want[name] = [kind, mode, int(size), int(mtime), extra]
    links, sums = {}, {}
    for line in open(actual_path, errors="surrogateescape", newline="\n"):
        line = line.rstrip("\n")
        if line.startswith("M\t"):
            _, ftype, mode, size, mtime, name = line.split("\t", 5)
            kind = {"directory": "d", "symbolic link": "l", "regular file": "f", "regular empty file": "f"}.get(ftype, "?")
            have[name[2:]] = [kind, mode, int(size) if kind == "f" else 0, int(mtime)]
        elif line.startswith("L\t"):
            _, name, target = line.split("\t", 2)
            links[name[2:]] = target
        elif len(line) > 66 and line[64:66] == "  ":
            sums[line[68:]] = line[:64]
        elif line:
            die("device listing: unexpected line %r" % line[:200])
    bad = []
    for name in sorted(set(want) - set(have)):
        bad.append("missing: " + name)
    for name in sorted(set(have) - set(want)):
        bad.append("extra: " + name)
    for name in sorted(set(want) & set(have)):
        kind, mode, size, mtime, extra = want[name]
        k, m, s, t = have[name]
        got = links.get(name) if k == "l" else sums.get(name, "") if k == "f" else ""
        diffs = []
        if k != kind:
            diffs.append("type %s, want %s" % (k, kind))
        else:
            if kind != "l" and m != mode:
                diffs.append("mode %s, want %s" % (m, mode))
            if s != size:
                diffs.append("size %d, want %d" % (s, size))
            if t != mtime:
                diffs.append("mtime %d, want %d" % (t, mtime))
            if got != extra:
                diffs.append("contents differ" if kind == "f" else "link target %r, want %r" % (got, extra))
        if diffs:
            bad.append("%s: %s" % (name, "; ".join(diffs)))
    if bad:
        print("VERIFY FAIL: %d differences, the first:" % len(bad))
        for b in bad[:12]:
            print("  " + b)
        sys.exit(1)
    files = sum(1 for v in want.values() if v[0] == "f")
    print("verify ok: %d entries (%d files by SHA-256, %d links)" % (len(want), files, len(links)))

{"scan": scan, "archive": archive, "compare": compare}[sys.argv[1]](*sys.argv[2:])
PYEOF
fwpy() { python3 -I -c "$FWPY" "$@"; }

AS=
dev_sh() { adbs shell -T $AS sh; }   # the script on stdin, run as the owner of the firmware
# What the device has under <base>/<folder>: one line per entry, link targets, file hashes.
device_listing() {   # device_listing <base> <folder> <out file>
    dev_sh >"$3" <<EOF
cd "$1/$2" || exit 1
TAB=\$(printf '\t')
# (toybox's "find -exec ... +" overflows the argument list on a tree this size: xargs with a fixed count.)
find . -mindepth 1 -print0 | xargs -0 -n 500 stat -c "M\$TAB%F\$TAB%a\$TAB%s\$TAB%Y\$TAB%n" || exit 1
find . -type l -print0 | xargs -0 -n 500 sh -c 'for f; do printf "L\t%s\t%s\n" "\$f" "\$(readlink "\$f")"; done' sh || exit 1
find . -type f -print0 | xargs -0 -n 200 sha256sum || exit 1
EOF
}
# The attributes the copy must have: the mark on rootfs/, one attribute for each entry of the list.
check_attrs() {   # check_attrs <base> <folder> <list>: the mark and every listed guest attribute, read on the device
    [ -s "$3" ] || return 0
    local work
    work=$(dirname "$1")   # <base>/.. holds .ov-tools
    build_import_tool
    push_attrs "$work" "$3"
    echo "$work/.ov-tools/overlay_import --check \"$1/$2/rootfs\" $work/.ov-tools/attrs.tsv" | dev_sh ||
        { echo "VERIFY FAIL: guest attributes"; return 1; }
    echo "verify ok: guest attributes and the mark"
}
put_firmware() {   # put_firmware <app|shell> <name> <src> <plan> <digest> <entries> <bytes> <verify> <force>
    local where=$1 name=$2 src=$3 plan=$4 digest=$5 entries=$6 bytes=$7 verify=$8 force=$9 base t0 t1 t2 free have
    local expect="$OUT/fw/$name.$where.expect" actual="$OUT/fw/$name.$where.actual" list="$plan.attrs" work
    [ "$GUEST_MODES" = 1 ] || list=/dev/null
    if [ "$where" = app ]; then
        have_pkg || cmd_stub || exit 1
        AS="run-as $PKG"
        base=files/fw
        echo 'pwd' | dev_sh >/dev/null 2>&1 || die "run-as $PKG fails: is the installed app debuggable?"
    else
        AS=
        [ "$(adbs shell id -u </dev/null | tr -d '\r')" = 2000 ] || AS="su 2000"
        base=$SHELL_BASE
    fi
    work=$(dirname "$base")   # files, or /data/local/tmp/purplish: .ov-tools is <base>/../.ov-tools
    echo "mkdir -p \"$base\"" | dev_sh || die "cannot make $base on the device"
    have=$(echo "cat \"$base/.$name.stamp\" 2>/dev/null; [ -d \"$base/$name\" ] && find \"$base/$name\" -mindepth 1 | wc -l" |
        dev_sh | tr -d '\r' | tr '\n' ' ' | tr -s ' ')
    if [ "$force" = 0 ] && [ "${have% }" = "$digest $entries" ]; then
        echo "$where: $base/$name already has this firmware ($entries entries): not copied"
        [ "$verify" = 1 ] || return 0
        fwpy archive "$src" "$plan" "$expect" /dev/null || exit 1
        device_listing "$base" "$name" "$actual" || die "cannot list the device's copy"
        fwpy compare "$expect" "$actual" && check_attrs "$base" "$name" "$list" && return 0
        echo "rm -f \"$base/.$name.stamp\"" | dev_sh   # not the firmware it claims to be
        exit 1
    fi
    echo "chmod -R u+rwx \"$base/.$name.part\" 2>/dev/null; rm -rf \"$base/.$name.part\"; rm -f \"$base/.$name.stamp\"; mkdir \"$base/.$name.part\"" |
        dev_sh || die "cannot prepare $base/.$name.part"
    free=$(echo "df -k \"$base\" | tail -1" | dev_sh | awk '{print $4}')
    [ "${free:-0}" -gt $((bytes / 1024 + 200000)) ] || die "not enough room on the device: $((${free:-0} / 1024)) MB free, $((bytes / 1048576)) MB needed"
    echo "$where: copying $entries entries, $((bytes / 1048576)) MB, to $base/$name"
    t0=$(date +%s)
    # One archive, unpacked as the owner. umask 0 and -p: the modes of the archive are the modes on the device.
    fwpy archive "$src" "$plan" "$expect" - |
        adbs shell -T $AS sh -c "'umask 0; tar -x -p -f - -C $base/.$name.part'" || die "copy failed (archive or tar)"
    t1=$(date +%s)
    if [ -s "$list" ]; then
        build_import_tool
        import_attrs "$work" "$base/.$name.part/rootfs" "$list" --mark >/dev/null
    fi
    device_listing "$base" ".$name.part" "$actual" || die "cannot list the device's copy"
    fwpy compare "$expect" "$actual" || exit 1
    check_attrs "$base" ".$name.part" "$list" || exit 1
    t2=$(date +%s)
    # The stamp is written last: a copy that was cut off is copied again.
    dev_sh <<EOF || die "cannot move the copy into place"
cd "$base" || exit 1
chmod -R u+rwx "$name" 2>/dev/null
rm -rf "$name" && mv ".$name.part" "$name" && sync && echo "$digest" >".$name.stamp" && sync
EOF
    echo "$where: copied in $((t1 - t0)) s, checked in $((t2 - t1)) s"
}
GUEST_MODES=1
cmd_firmware() {
    local profile=${1:-} src=${2:-} app=0 shell=0 verify=0 force=0 name plan info digest entries bytes missing skipped widened
    [ -n "$profile" ] && [ -n "$src" ] || usage
    shift 2
    while [ $# -gt 0 ]; do
        case $1 in
        --app) app=1 ;;
        --shell) shell=1 ;;
        --verify) verify=1 ;;
        --force) force=1 ;;
        --no-guest-modes) GUEST_MODES=0 ;;
        *) usage ;;
        esac
        shift
    done
    [ $app = 1 ] || [ $shell = 1 ] || app=1
    echo "$profile" | grep -Eq '^ios[0-9]+(\.[0-9]+)*[:-][a-z][0-9]+[a-z]*ap$' || die "profile is like ios6.1.4:n41ap"
    name=$(echo "$profile" | tr ':' '-')
    [ -d "$src" ] || die "no source folder $src"
    need_device
    mkdir -p "$OUT/fw"
    plan="$OUT/fw/$name.plan"
    info=$(fwpy scan "$src" "$plan") || exit 1
    read -r digest entries bytes missing skipped widened <<<"$info"
    [ "$GUEST_MODES" = 1 ] || digest="$digest-plain"
    echo "source: $entries entries, $((bytes / 1048576)) MB; in the manifest only: $missing; not copied: $skipped;" \
        "owner bits added: $widened (lists in $plan.notes)"
    [ $app = 0 ] || put_firmware app "$name" "$src" "$plan" "$digest" "$entries" "$bytes" $verify $force
    [ $shell = 0 ] || put_firmware shell "$name" "$src" "$plan" "$digest" "$entries" "$bytes" $verify $force
}

# ---- overlays
read -r -d '' OVPY <<'PYEOF'
import io, os, stat, sys, tarfile
base, gl, gles = sys.argv[1], sys.argv[2] == "1", sys.argv[3]
GLES_DIR = "System/Library/Frameworks/OpenGLES.framework"
FLAG = "System/Library/Caches/com.apple.dyld/enable-dylibs-to-override-cache"
with tarfile.open(fileobj=sys.stdout.buffer, mode="w|", format=tarfile.GNU_FORMAT, bufsize=1 << 20) as tar:
    def add(rel):
        with os.scandir(base + ("/" + rel if rel else "")) as it:
            entries = sorted(it, key=lambda e: e.name)
        for e in entries:
            r = rel + "/" + e.name if rel else e.name
            st = e.stat(follow_symlinks=False)
            if e.name == ".DS_Store" or e.name.startswith("._") or (not gl and r in (GLES_DIR, FLAG)):
                continue
            t = tarfile.TarInfo(r)
            t.mtime, t.uid, t.gid = int(st.st_mtime), 0, 0
            if stat.S_ISDIR(st.st_mode):
                t.type, t.mode = tarfile.DIRTYPE, stat.S_IMODE(st.st_mode) | 0o700
                tar.addfile(t)
                add(r)
            elif stat.S_ISLNK(st.st_mode):
                t.type, t.mode, t.linkname = tarfile.SYMTYPE, 0o777, os.readlink(e.path)
                tar.addfile(t)
            elif stat.S_ISREG(st.st_mode):
                path = gles if gl and gles and r == GLES_DIR + "/OpenGLES" else e.path
                with open(path, "rb") as f:
                    data = f.read()
                t.size, t.mode = len(data), stat.S_IMODE(st.st_mode) | 0o600
                tar.addfile(t, io.BytesIO(data))
    add("")
PYEOF
cmd_overlay() {
    local name=${1:-} gl=0 app=0 shell=0 in base attrs tool
    [ -n "$name" ] || usage
    shift
    while [ $# -gt 0 ]; do
        case $1 in
        --gl) gl=1 ;;
        --app) app=1 ;;
        --shell) shell=1 ;;
        *) usage ;;
        esac
        shift
    done
    [ $app = 1 ] || [ $shell = 1 ] || app=1
    echo "$name" | grep -Eq '^[A-Za-z0-9_][A-Za-z0-9._-]*$' || die "overlay name: letters, digits, . _ -"
    in=${OVERLAY_INPUTS:-$HOME/Developer/ios-linux-baseline/inputs}
    base="$in/overlay-base-n41ap614" attrs="$in/overlay-attrs.tsv"
    [ -d "$base" ] && [ -f "$attrs" ] || die "no overlay-base-n41ap614 and overlay-attrs.tsv in $in (OVERLAY_INPUTS)"
    [ -z "${PURPLISH_GLES:-}" ] || [ -f "$PURPLISH_GLES" ] || die "no $PURPLISH_GLES"
    need_device
    build_import_tool
    [ $app = 0 ] || put_overlay app "$name" $gl "$base" "$attrs"
    [ $shell = 0 ] || put_overlay shell "$name" $gl "$base" "$attrs"
}
TOOL=
build_import_tool() {   # sets TOOL: overlay_import for the device, stripped
    # A build folder per worktree: CMake refuses a folder that was configured from other sources.
    local name; name="device-tools-$(basename "$(dirname "$SELF")")"
    local tool=${OVERLAY_IMPORT:-$HOME/Developer/ios-android-$name/overlay_import} nb
    [ -z "$TOOL" ] || return 0
    mkdir -p "$OUT"
    if [ -z "${OVERLAY_IMPORT:-}" ]; then
        "$SELF/android-core.sh" -n "$name" overlay_import >"$OUT/overlay_import.log" 2>&1 ||
            die "overlay_import did not build, see $OUT/overlay_import.log"
    fi
    [ -x "$tool" ] || die "no $tool"
    nb=$(echo "$ANDROID_NDK_HOME"/toolchains/llvm/prebuilt/*/bin)
    TOOL="$OUT/overlay_import.stripped"
    "$nb/llvm-strip" "$tool" -o "$TOOL" || die "cannot strip $tool"
}
# <root>/.ov-tools on the device gets overlay_import and the list of guest owners and modes.
push_attrs() {   # push_attrs <root> <list>
    echo "mkdir -p \"$1/.ov-tools\"" | dev_sh || die "cannot make $1/.ov-tools"
    adbs shell -T $AS sh -c "'cat > $1/.ov-tools/overlay_import && chmod 700 $1/.ov-tools/overlay_import'" <"$TOOL" ||
        die "cannot copy overlay_import"
    adbs shell -T $AS sh -c "'cat > $1/.ov-tools/attrs.tsv'" <"$2" || die "cannot copy the attributes"
}
import_attrs() {   # import_attrs <root> <dir> <list> [--mark]: puts them on <dir>
    push_attrs "$1" "$3"
    echo "$1/.ov-tools/overlay_import ${4:-} $2 $1/.ov-tools/attrs.tsv && sync" | dev_sh || die "overlay_import failed on the device"
}
put_overlay() {   # put_overlay <app|shell> <name> <gl> <base> <attrs>
    local where=$1 name=$2 gl=$3 base=$4 attrs=$5 root
    if [ "$where" = app ]; then
        have_pkg || cmd_stub || exit 1
        AS="run-as $PKG"
        root=files
    else
        AS=
        [ "$(adbs shell id -u </dev/null | tr -d '\r')" = 2000 ] || AS="su 2000"
        root=$(dirname "$SHELL_BASE")
    fi
    dev_sh <<EOF || die "cannot prepare $root/ov/$name"
mkdir -p "$root/ov" "$root/.ov-tools" || exit 1
# A run under 'su 2000' leaves sockets that only that domain may delete.
[ "$where" = shell ] && su 2000 rm -rf "$root/ov/$name" 2>/dev/null
chmod -R u+rwx "$root/ov/$name" 2>/dev/null
rm -rf "$root/ov/$name" && mkdir "$root/ov/$name"
EOF
    python3 -I -c "$OVPY" "$base" "$gl" "${PURPLISH_GLES:-}" |
        adbs shell -T $AS sh -c "'umask 0; tar -x -p -f - -C $root/ov/$name'" || die "copying the overlay failed"
    import_attrs "$root" "$root/ov/$name" "$attrs"
    echo "$where: fresh overlay in $root/ov/$name (GL files: $([ "$gl" = 1 ] && echo yes || echo no))"
}

# ---- logs and pictures
cmd_pull_log() {
    need_device
    local dir=${1:-$OUT/logs/$(date +%Y%m%d-%H%M%S)}
    mkdir -p "$dir" || die "cannot make $dir"
    adbs logcat -d -b main,system,crash </dev/null >"$dir/logcat.txt" 2>&1
    if have_pkg && adbs shell "run-as $PKG test -d files/log" </dev/null 2>/dev/null; then
        # Only plain files of files/log, by their base names: nothing from the device picks a path on the Mac.
        adbs exec-out "run-as $PKG tar -c -f - -C files/log ." </dev/null |
            python3 -I -c 'import os, sys, tarfile
with tarfile.open(fileobj=sys.stdin.buffer, mode="r|") as t:
    for m in t:
        n = os.path.basename(m.name)
        if m.isreg() and n not in ("", ".", "..", "logcat.txt"):
            open(os.path.join(sys.argv[1], n), "wb").write(t.extractfile(m).read())' "$dir" || echo "files/log: copy failed" >&2
    else
        echo "no files/log in $PKG"
    fi
    echo "$dir: $(ls "$dir" | tr '\n' ' ')"
}
cmd_shot() {
    need_device
    local f=${1:-$OUT/shot-$(date +%Y%m%d-%H%M%S).png}
    adbs exec-out screencap -p </dev/null >"$f" && [ -s "$f" ] || die "screencap failed"
    echo "$f"
}

cmd=${1:-}
[ -n "$cmd" ] && shift
case $cmd in
avd) [ $# = 1 ] || usage; make_avd "$1" "${AVD:-purplish$1}" ;;
start) cmd_start "$@" ;;
stop) cmd_stop ;;
status) cmd_status ;;
install) cmd_install "$@" ;;
stub) cmd_stub ;;
firmware) cmd_firmware "$@" ;;
overlay) cmd_overlay "$@" ;;
pull-log) cmd_pull_log "$@" ;;
shot) cmd_shot "$@" ;;
*) usage ;;
esac
