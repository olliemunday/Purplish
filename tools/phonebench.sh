#!/bin/zsh
# phonebench.sh: repeatable A/B CPU bench ON THE USB iPhone (not the Mac), same binary, env switches only.
#
#   tools/phonebench.sh <workload> <setA> <setB> [pairs=4]     ABBA-interleaved pairs, then a summary
#   tools/phonebench.sh <workload> <set> once                  one run (calibration: BENCH_PNG=1 adds PNG checkpoints)
#
# Workloads (packages the app built from IPSWs, already primed past Setup; overlay is the user's, kept across runs):
#   ios6-boot   ios6.1.4:n41ap (A32, 640x1136): wake, slide to unlock, Home, idle; quit at 90 s
#   a64-ios9    ios9.3.5:n71ap (A64, 750x1334): wake, slide to unlock, Home, idle; quit at 80 s
# Env sets (IOSUSER_* go in the devicectl launch env: several are read at image init, before purplish.env):
#   A / on       defaults (this round on)
#   off          every switch of the PERF-PLAN round set to old behaviour (R2 R3 R5 R6a R6c R9)
#   r2-off r3-off r5-off r6a-off r6c-off r6-off r9-off   one item (r6-off = R6a + R6c) old
# Metric: the guest's own "ios-user: script quit after W s wall, C s cpu, F frames" line (getrusage of the whole app
# process from the emulator's start to the fixed quit time: JIT, kernel, GL, UI). Wall is fixed by the script, so CPU s
# is the signal (heat / battery). Also logged: thermal state at launch and any change (run.log), footprint at quit.
#
# Needs: the app installed (apprt/ios/run.sh, STIK=1 is enough), the phone on USB, UNLOCKED, screen on. The app is
# launched with PURPLISH_KEEP_AWAKE=1 (no auto-lock while it lives) and the parked app (after the quit) holds the
# screen on through the cool-down; the next launch replaces it. If the phone is locked before a run the bench stops.
# Documents/purplish.env is backed up, replaced by a bench one (profile only: no VSYNC_HZ / FRAMEGEN, app defaults)
# and restored on exit (also on ^C).
#
# Env: BENCH_JIT=builtin over Wi-Fi (default lldb, needs USB), BENCH_OUT (default ~/Developer/ios-jit-baseline/phonebench), COOL_S cool-down between runs (default 60),
#      MARGIN_S extra wait after the quit time (default 20), BENCH_PNG=1 PNG checkpoints, BENCH_POOL_MB (default: app
#      auto size), DEVICECTL_ID / LLDB_DEVICE_ID / BUNDLE_ID like apprt/ios/run.sh.
set -u
WL=${1:?usage: phonebench.sh <workload> <setA> <setB> [pairs] | <workload> <set> once}
SA=${2:?set}
SB=${3:-once}
PAIRS=${4:-4}
REPO=${0:A:h:h}
DEV=${DEVICECTL_ID:-00008140-001604A910A2201C}
LDEV=${LLDB_DEVICE_ID:-8B64A2AB-8D78-5F5E-AC51-27FFC178AE52}
BID=${BUNDLE_ID:-dev.purplish.emu}
COOL_S=${COOL_S:-60}
MARGIN_S=${MARGIN_S:-20}
OUT=${BENCH_OUT:-$HOME/Developer/ios-jit-baseline/phonebench}/$WL/$(date +%Y%m%d-%H%M%S)
mkdir -p $OUT
RES=$OUT/results.tsv

case $WL in
  ios6-boot) PROFILE=ios6.1.4:n41ap; QUIT=90 ;;
  a64-ios9)  PROFILE=ios9.3.5:n71ap; QUIT=80 ;;
  *) echo "phonebench: unknown workload $WL"; exit 2 ;;
esac

write_script() {   # $1 file
  local P=${BENCH_PNG:-0}
  case $WL in
    ios6-boot)
      { echo "18 button home"; [[ $P == 1 ]] && echo "19.5 png pb-1-lock"
        echo "20 swipe 115 1039 600 1039 400"; [[ $P == 1 ]] && { echo "30 png pb-2-after-unlock"; echo "45 png pb-3-home"; }
        echo "85 png pb-4-end"; echo "$QUIT quit"; } > $1 ;;
    a64-ios9)
      { [[ $P == 1 ]] && echo "38 png pb-1-lock"
        echo "40 button home"; echo "42 swipe 90 1170 650 1170 400"; [[ $P == 1 ]] && echo "55 png pb-2-home"
        echo "75 png pb-4-end"; echo "$QUIT quit"; } > $1 ;;
  esac
}

set_env() {   # $1 set name -> IOSUSER_* lines on stdout
  local r2="IOSUSER_JIT_VERIFY=1" r3="IOSUSER_A64_CODE_PAGES=0" r5="IOSUSER_JIT_RA_TRIM=0" \
        r6a="IOSUSER_KEYED_RECHECK_MS=500" r6c="IOSUSER_TARGETED_WAKE=0" r9="IOSUSER_JIT_A64_LC_SMALL=0"
  case $1 in
    A|A2|on) ;;
    off|B) print -l $r2 $r3 $r5 $r6a $r6c $r9 ;;
    r2-off) print $r2 ;; r3-off) print $r3 ;; r5-off) print $r5 ;; r9-off) print $r9 ;;
    r6a-off) print $r6a ;; r6c-off) print $r6c ;; r6-off) print -l $r6a $r6c ;;
    *) echo "phonebench: unknown set $1" >&2; return 1 ;;
  esac
}
set_env $SA >/dev/null || exit 2
[[ $SB == once ]] || set_env $SB >/dev/null || exit 2

dc() { xcrun devicectl "$@"; }
copy_to()   { dc device copy to   --device $DEV --domain-type appDataContainer --domain-identifier $BID --source "$1" --destination "$2" >/dev/null 2>&1; }
copy_from() { dc device copy from --device $DEV --domain-type appDataContainer --domain-identifier $BID --source "$1" --destination "$2" >/dev/null 2>&1; }

# purplish.env: back up once, restore on exit.
ENV_BAK=$OUT/purplish.env.user
copy_from Documents/purplish.env $ENV_BAK || { echo "phonebench: cannot read Documents/purplish.env (device locked or not connected?)"; exit 1; }
LAST_PID=
restore() {
  [[ -n $LAST_PID ]] && dc device process signal --device $DEV --pid $LAST_PID --signal SIGKILL >/dev/null 2>&1
  if copy_to $ENV_BAK Documents/purplish.env; then echo "== purplish.env restored: $(tr '\n' ' ' < $ENV_BAK)"
  else echo "!! purplish.env NOT restored; copy $ENV_BAK to Documents/purplish.env by hand"; fi
}
trap restore EXIT
trap 'exit 130' INT TERM
print "PURPLISH_PROFILE=$PROFILE" > $OUT/bench.env
copy_to $OUT/bench.env Documents/purplish.env || { echo "phonebench: cannot write purplish.env"; exit 1; }
write_script $OUT/phonebench.script
copy_to $OUT/phonebench.script Documents/phonebench.script || { echo "phonebench: cannot push script"; exit 1; }
echo "== $WL ($PROFILE), quit at $QUIT s, cool-down $COOL_S s; out $OUT"
print -l "# set\trun\twall_s\tcpu_s\tframes\tthermal_launch\tthermal_changes\tfootprint_mb\tstatus" > $RES

unlocked() {
  local J=$OUT/lock.json
  dc device info lockState --device $DEV --json-output $J >/dev/null 2>&1 || return 1
  python3 -c 'import json,sys;sys.exit(0 if not json.load(open(sys.argv[1]))["result"]["passcodeRequired"] else 1)' $J
}

RUNNO=0
run_one() {   # $1 set
  local S=$1 D J ENVJ PID T0 i
  RUNNO=$((RUNNO+1)); D=$OUT/run$RUNNO-$S; mkdir -p $D
  unlocked || { echo "!! phone is locked: unlock it (and keep the screen on), then rerun"; exit 3; }
  ENVJ=$(set_env $S | python3 -c '
import json,sys
e={"PURPLISH_ARGS":"","PURPLISH_IDLE_S":"0","PURPLISH_GL":"on","PURPLISH_PERF":"0","PURPLISH_SCRIPT":"phonebench.script",
   "PURPLISH_ROOTFS":"ipsw","PURPLISH_KEEP_AWAKE":"1"}
if sys.argv[1]: e["PURPLISH_POOL_MB"]=sys.argv[1]
for l in sys.stdin:
    l=l.strip()
    if l: k,v=l.split("=",1); e[k]=v
print(json.dumps(e))' "${BENCH_POOL_MB:-}")
  print -r -- $ENVJ > $D/launch-env.json
  J=$D/launch.json
  # Blank the previous run's log, so a launch that never gets going can't be scored from a stale quit line.
  : > $D/empty.log
  copy_to $D/empty.log Documents/run.log || { echo "!! cannot clear run.log"; print "$S\t$RUNNO\t-\t-\t-\t-\t-\t-\tclear-failed" >> $RES; return 1; }
  dc device process launch --device $DEV --terminate-existing -e "$ENVJ" --json-output $J $BID >/dev/null 2>&1 \
    || { echo "!! launch failed (see $J)"; print "$S\t$RUNNO\t-\t-\t-\t-\t-\t-\tlaunch-failed" >> $RES; return 1; }
  PID=$(python3 -c 'import json,sys;print(json.load(open(sys.argv[1]))["result"]["process"]["processIdentifier"])' $J)
  LAST_PID=$PID; T0=$SECONDS
  # BENCH_JIT=lldb (default): jit26 over lldb (USB). Over Wi-Fi on iOS 27 it hung after attach (likely the shared cache
  # being read from the phone with no iOS DeviceSupport symbols; not proven). BENCH_JIT=builtin: no debugger from the
  # Mac, the app's built-in StikJIT helper attaches (pairing file + LocalDevVPN on the phone); use this over Wi-Fi.
  if [[ ${BENCH_JIT:-lldb} == lldb ]]; then
    xcrun lldb -b -o "command script import '$REPO/tools/ios-jit-probe/jit26.py'" -o "jit26 $LDEV $PID" > $D/jit26.log 2>&1
    grep -q '\[jit26\].*detach' $D/jit26.log || echo "   (jit26: no detach line; see $D/jit26.log)"
  fi
  # The guest's clock starts after the JIT pool is ready; wait for the quit line instead of guessing.
  sleep $((QUIT + 5))
  local ok=0
  for i in {1..12}; do
    rm -f $D/run.log
    if copy_from Documents/run.log $D/run.log && grep -q 'ios-user: script quit after' $D/run.log; then ok=1; break; fi
    (( SECONDS - T0 > QUIT + 60 + MARGIN_S + 60 )) && break
    sleep 5
  done
  copy_from Documents/footprint.log $D/footprint.log
  [[ ${BENCH_PNG:-0} == 1 ]] && copy_from Documents/png $D/png
  python3 - "$D" "$S" "$RUNNO" "$ok" >> $RES <<'EOF'
import re,sys
d,s,n,ok=sys.argv[1:]
try: log=open(d+"/run.log",errors="replace").read()
except OSError: log=""
m=re.search(r"ios-user: script quit after ([\d.]+) s wall, ([\d.]+) s cpu \(\d+% of one core\), (\d+) frames",log)
th=re.search(r"host thermal=(\w+)",log); ch=re.findall(r"host thermal -> (\w+)",log)
fp="-"
try:
    for l in open(d+"/footprint.log",errors="replace"):
        if "script quit" in l or "fatal" in l:
            f=re.search(r"footprint[= ]([\d.]+) ?MB",l) or re.search(r"([\d.]+) MB",l)
            if f: fp=f.group(1); break
except OSError: pass
st="ok" if (ok=="1" and m) else "no-quit-line"
if m and "[jit] pool check" not in log and "IOSUSER_JIT_VERIFY" in open(d+"/launch-env.json").read(): st="env-not-seen"
print("\t".join([s,n]+(list(m.groups()) if m else ["-","-","-"])+[th.group(1) if th else "-",",".join(ch) or "-",fp,st]))
EOF
  tail -1 $RES | awk -F'\t' '{printf "   run %s %-8s wall %s  cpu %s  frames %s  thermal %s (%s)  fp %s  %s\n",$2,$1,$3,$4,$5,$6,$7,$8,$9}'
}

if [[ $SB == once ]]; then
  run_one $SA
else
  for p in $(seq 1 $PAIRS); do
    if (( p % 2 )); then run_one $SA; sleep $COOL_S; run_one $SB; else run_one $SB; sleep $COOL_S; run_one $SA; fi
    (( p < PAIRS )) && sleep $COOL_S
  done
  python3 - $RES $SA $SB <<'EOF'
import sys,statistics as st
rows=[l.rstrip("\n").split("\t") for l in open(sys.argv[1]) if not l.startswith("#")]
a,b=sys.argv[2],sys.argv[3]
ok=[r for r in rows if r[8]=="ok"]
ca=[float(r[3]) for r in ok if r[0]==a]; cb=[float(r[3]) for r in ok if r[0]==b]
# pairs in run order: runs 2k-1, 2k
by={int(r[1]):r for r in rows}
d=[];fr=[]
for k in range(1,len(rows)//2+1):
    x,y=by.get(2*k-1),by.get(2*k)
    if not x or not y or x[8]!="ok" or y[8]!="ok": continue
    ra,rb=(x,y) if x[0]==a else (y,x)
    d.append((float(rb[3])-float(ra[3]))/float(ra[3])*100); fr.append((int(ra[4]),int(rb[4])))
def s(v): return "n=%d mean %.2f min %.2f max %.2f sd %.2f"%(len(v),st.mean(v),min(v),max(v),st.pstdev(v)) if v else "n=0"
print("== summary CPU s  %s: %s"%(a,s(ca))); print("                  %s: %s"%(b,s(cb)))
if d:
    print("   %s vs %s per pair (+ = %s costs more): %s"%(b,a,b," ".join("%+.1f%%"%x for x in d)))
    print("   mean %+.2f%%  median %+.2f%%  %s higher in %d/%d pairs"%(st.mean(d),st.median(d),b,sum(x>0 for x in d),len(d)))
    print("   frames (A,B): %s"%fr)
EOF
fi
