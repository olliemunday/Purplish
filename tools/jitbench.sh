#!/bin/bash
# jitbench.sh: repeatable headless JIT bench (fixed scripted input, fresh overlay per run, no stats, no pcache).
#
#   tools/jitbench.sh <ios-user binary> <workload> [N=3]
#
# Workloads: ios6-boot ios6-sbscroll a64-ios8 a64-ios9      (see the case block below)
#            compute-a32 compute-t32 compute-a64             fixed-work guest CPU kernels (native/tests/jitbench), per-kernel
#            times; BENCH_ARGS="<kernel|all> [scale%]" passes through to cpubench
# One line per run: workload, run number, wall s, CPU s, frames; then mean / min / max / stddev and noise band.
# Wall and CPU come from the guest run's own "ios-user: script quit after W s wall, C s cpu, F frames" line.
# Every workload ends with a fixed-time `quit` script line, so WALL IS NOMINALLY CONSTANT; the signal is CPU s
# (total host CPU to reach the fixed point: boot work + the scripted input) and frames. Pick quit times
# after the guest has gone idle, so CPU measures work done and not time spent waiting.
# Logs, scripts and a few PNG checkpoints: ~/Developer/ios-jit-baseline/bench/<workload>/run<K>/
# Env: BENCH_OUT (default ~/Developer/ios-jit-baseline/bench), KEEPOV=1 keeps the run overlay (default: deleted).
#      BENCH_SEED=0 skips the NOSETUP seeding (debug only).
# compute-*: cpubench runs as the first guest process (no launchd). Per kernel and run: wall / cpu = sum of 8 timed
#      batches (ms), wmed / cmed = median batch, cmin = fastest batch (best A/B metric on a shared host), warm =
#      warm-up batch, chk = result hash (must match across runs and builds). Summary: mean (noise = (max-min)/mean).
#      ios-user runs with host ASLR off (noaslr helper) and MallocNanoZone=0: run-to-run layout noise was ~3%.
#      BENCH_QUIET=<idle%> waits (BENCH_QUIET_MAX s) for an idle host before each run; BENCH_ASLR=1 / BENCH_NANO=1
#      restore the defaults. Guest build: native/tests/jitbench/build.sh into BENCH_BUILD (~/Developer/ios-jit-baseline/jitbench).
set -u
BIN="${1:?usage: jitbench.sh <ios-user binary> <workload> [N]}"
WL="${2:?workload}"
N="${3:-3}"
P="/Volumes/Extreme Pro/Projects/Purplish"
D="$HOME/Developer/ios-user"
OUT="${BENCH_OUT:-$HOME/Developer/ios-jit-baseline/bench}/$WL"
[ -x "$BIN" ] || { echo "jitbench: no binary $BIN"; exit 2; }
BIN="$(cd "$(dirname "$BIN")" && pwd)/$(basename "$BIN")"

# --- workload definitions -------------------------------------------------------------------------------------
# PROFILE, DEV (ipsw2root output dir: rootfs/ + DeviceTree.bin), BASE (overlay template), EXTRA (ios-user args),
# SECS (hard --seconds limit), SCRIPT (timed input).
EXTRA=""
case "$WL" in
  ios6-boot|ios6-sbscroll)
    # Intended target: iOS 6.1.3 n90ap (devices/n90ap-10B329). That rootfs is NOT on this machine (2026-12-20), so
    # this falls back to iOS 6.1.4 on iPhone 5 (n41ap, devices/n41ap-10B350), the same iOS 6 / A32 / GL-off-by-app path.
    if [ -d "$P/devices/n90ap-10B329/root/rootfs/System" ]; then
      PROFILE=ios6.1.3; DEV="$P/devices/n90ap-10B329/root"; BASE="$D/overlay-base-ios6"; W=640x960
    else
      echo "jitbench: WARN n90ap-10B329 rootfs missing; using iOS 6.1.4 n41ap (devices/n41ap-10B350)"
      PROFILE=ios6.1.4:n41ap; DEV="$P/devices/n41ap-10B350/root"; BASE="$D/overlay-base-n41ap614"; W=640x1136
    fi
    SECS=150 ;;
  a64-ios8) PROFILE=ios8.0:n61ap; DEV="$P/devices/n61ap-12A365/root"; BASE="$D/overlay-base-n61ap80"; EXTRA="--gl on"; SECS=300; W=750x1334 ;;
  a64-ios9) PROFILE=ios9.3.5:n71ap; DEV="$P/devices/n71ap-13G36/root"; BASE="$D/overlay-base-n71ap935"; EXTRA="--gl on"; SECS=300; W=750x1334 ;;
  # Fixed-work CPU kernels (native/tests/jitbench/cpubench.c) run as the FIRST guest process: no launchd, no daemons,
  # one guest thread. The signal is the guest's own per-kernel time (mach_absolute_time), not total CPU.
  compute-a32) PROFILE=ios6.1.4:n41ap; DEV="$P/devices/n41ap-10B350/root"; COMPUTE=cpubench-a32; SECS=600 ;;
  compute-t32) PROFILE=ios6.1.4:n41ap; DEV="$P/devices/n41ap-10B350/root"; COMPUTE=cpubench-t32; SECS=600 ;;
  compute-a64) PROFILE=ios9.3.5:n71ap; DEV="$P/devices/n71ap-13G36/root"; COMPUTE=cpubench-a64; SECS=600 ;;
  *) echo "jitbench: unknown workload $WL"; exit 2 ;;
esac
SCRIPTFILE=""
write_script() {   # $1 = file
  case "$WL" in
    ios6-boot)     # n41ap 640x1136: lock screen wakes on home, slide to unlock, then idle; quit at 90
      cat > "$1" <<'EOF'
18 button home
19.5 png 1-lock
20 swipe 115 1039 600 1039 400
40 tap 320 786
60 png 2-home
90 quit
EOF
      ;;
    ios6-sbscroll)  # boot + unlock as above, then page swipes left/right on SpringBoard for a fixed time
      { cat <<'EOF'
18 button home
20 swipe 115 1039 600 1039 400
40 tap 320 786
50 png 1-home
EOF
        echo "53.5 png 1b-page2"
        t=52; for i in 1 2 3 4 5 6 7 8 9 10 11 12 13 14 15 16 17 18 19 20; do
          echo "$t swipe 560 500 80 500 250"; t=$((t+2)); echo "$t swipe 80 500 560 500 250"; t=$((t+2)); done
        echo "$t png 2-after"; echo "$((t+2)) quit"; } > "$1" ;;
    a64-ios9)      # lock screen is up at ~25 s and sleeps ~5 s later: wake with home, slide to unlock, Home, idle
      cat > "$1" <<'EOF2'
40 button home
42 swipe 90 1170 650 1170 400
60 png 1-home
80 quit
EOF2
      ;;
    a64-ios8)      # NOSETUP seed is not enough on iOS 8 (mini-buddy pages still run): walk them blind, coordinates for 750x1334.
                   # Update Completed -> Location (Disable, OK) -> Apple ID (Skip, Don't Use) -> Passcode (Don't Add, Continue)
                   # -> Diagnostics (Don't Send) -> Welcome (Get Started) -> Home at ~140 s. NO home press during Setup (opens Emergency Call).
      cat > "$1" <<'EOF2'
25 button home
28 swipe 60 1215 700 1215 400
38 tap 375 473
50 tap 375 423
58 tap 510 778
72 tap 375 550
78 tap 240 816
92 tap 375 843
100 tap 375 702
114 tap 375 423
128 tap 375 783
150 png 1-home
165 quit
EOF2
      ;;
  esac
}

# --- per-run helpers --------------------------------------------------------------------------------------------
seed_nosetup() {   # same seeding as native/tools/run.sh NOSETUP=1, on the run overlay $1
  local OV="$1" pb="$1/private/var/mobile/Library/Preferences/com.apple.purplebuddy.plist" k
  mkdir -p "$(dirname "$pb")"; [ -f "$pb" ] || plutil -create binary1 "$pb"
  plutil -replace SetupDone -bool YES "$pb"; plutil -replace SetupFinishedAllSteps -bool YES "$pb"
  plutil -replace SetupVersion -integer 100 "$pb"; plutil -replace AssistantPresented -bool YES "$pb"
  for k in ActivationLockPresented AppleIDPB9Presented CloudConfigPresented KeychainSync3Presented \
           LocationServices5Presented MagnifyPresented Mesa2Presented MesaPurchasesPresented PBAppActivity2Presented \
           PBDiagnostics2Presented PBTCPresented Passcode4Presented Payment2Presented TrueTonePresented WiFiPresented; do
    plutil -replace "$k" -bool YES "$pb"
  done
  local ark="$OV/private/var/root/Library/Lockdown/data_ark.plist"
  if [ -f "$ark" ] && ! plutil -extract -FirstPurpleBuddyCompletion raw "$ark" >/dev/null 2>&1; then
    plutil -insert -FirstPurpleBuddyCompletion -integer 1700000000 "$ark"   # fixed value: identical state every run
  fi
  local cc="$OV/private/var/containers/Shared/SystemGroup/systemgroup.com.apple.configurationprofiles/Library/ConfigurationProfiles"
  if [ -d "$cc" ]; then
    [ -f "$cc/CloudConfigurationDetails.plist" ] || plutil -create xml1 "$cc/CloudConfigurationDetails.plist"
    plutil -replace CloudConfigurationUIComplete -bool YES "$cc/CloudConfigurationDetails.plist"
  fi
}

[ -d "$DEV/rootfs/System" ] || { echo "jitbench: no rootfs at $DEV/rootfs"; exit 2; }

# JIT pool like a phone (auto_pool_mb: 512/384/256). The Mac default is no pool: chunks scatter over VA and most
# direct branches can't be linked (out of B range), so A/Bs of linking/dispatch/placement were not phone-like (R13).
# BENCH_POOL_MB=0: the Mac default.
export IOSUSER_JIT_POOL_MB="${BENCH_POOL_MB:-512}"
if [ -n "${COMPUTE:-}" ]; then
  # Build the guest bench if missing or older than its sources (output outside the repo).
  JB="$P/native/tests/jitbench"; BB="${BENCH_BUILD:-$HOME/Developer/ios-jit-baseline/jitbench}"
  if [ ! -x "$BB/$COMPUTE" ] || [ -n "$(find "$JB" -newer "$BB/$COMPUTE" -type f 2>/dev/null)" ]; then
    "$JB/build.sh" "$BB" >/dev/null || { echo "jitbench: cpubench build failed"; exit 2; }
  fi
  # BENCH_ASLR=1 keeps host ASLR; default runs ios-user through noaslr (fixed host layout of image, heap, JIT pool)
  WRAP=""
  if [ "${BENCH_ASLR:-0}" != 1 ]; then
    [ "$BB/noaslr" -nt "$JB/noaslr.c" ] || xcrun clang -O2 -w "$JB/noaslr.c" -o "$BB/noaslr" || exit 2
    WRAP="$BB/noaslr"
  fi
  NANO="MallocNanoZone=0"; [ "${BENCH_NANO:-0}" = 1 ] && NANO=""   # host malloc without the randomised nano zone
  echo "jitbench: host layout: ${WRAP:+ASLR off, }${NANO:-nano malloc on}"
  mkdir -p "$OUT"
  echo "jitbench: $WL profile=$PROFILE bin=$BIN n=$N guest=$COMPUTE args=${BENCH_ARGS:-all}"
  other=$(ps -axo pid=,pcpu=,comm= | awk '{ p = $1; c = $2; $1 = $2 = "" } /\/ios-user[^\/]*$/ { printf "pid %s %s%% cpu; ", p, c }')
  [ -n "$other" ] && echo "jitbench: WARN other ios-user running (adds noise): $other"
  idle() { top -l 2 -s 1 -n 0 | awk '/CPU usage/ { v = $7 } END { sub("%", "", v); print int(v) }'; }   # host idle %, 1 s sample
  RES="$OUT/results.tsv"; : > "$RES"
  for k in $(seq 1 "$N"); do
    # BENCH_QUIET=<idle %>: wait (at most BENCH_QUIET_MAX s, default 600) until the host is at least that idle
    id=$(idle); waited=0
    while [ -n "${BENCH_QUIET:-}" ] && [ "$id" -lt "$BENCH_QUIET" ] && [ "$waited" -lt "${BENCH_QUIET_MAX:-600}" ]; do
      sleep 4; waited=$((waited + 5)); id=$(idle); done
    echo "$WL run$k: host idle ${id}% at start${BENCH_QUIET:+ (waited ${waited} s)}"
    R="$OUT/run$k"; rm -rf "$R"; mkdir -p "$R/overlay/usr/local/bin"
    cp "$BB/$COMPUTE" "$R/overlay/usr/local/bin/"
    # shellcheck disable=SC2086
    env -u IOSUSER_STATS -u IOSUSER_JIT_PCACHE -u IOSUSER_EXEC_ENV -u IOSUSER_TRACE_EXE -u IOSUSER_ECHO_STDERR $NANO \
      /usr/bin/time -p -o "$R/time" $WRAP "$BIN" --root "$DEV/rootfs" --overlay "$R/overlay" --devicetree "$DEV/DeviceTree.bin" \
      --profile "$PROFILE" --net off --headless --seconds "$SECS" "/usr/local/bin/$COMPUTE" ${BENCH_ARGS:-all} > "$R/log" 2>&1
    rc=$?
    grep -q "^cpubench [a-z0-9]* done" "$R/log" || { echo "$WL run$k: FAILED rc=$rc (see $R/log)"; continue; }
    # per kernel (ms): wall = sum of the timed batches (mach_absolute_time), wmed = median batch; cpu / cmed = the same
    # from getrusage (host CPU time: drops preemption by other load), cmin = fastest batch (least disturbed: the
    # A/B metric when the host is shared); warm = warm-up batch (translation), not counted
    awk -v wl="$WL" -v run="run$k" '
      function med(a, n,   i, j, v) { for (i = 2; i <= n; i++) { v = a[i]; for (j = i - 1; j >= 1 && a[j] > v; j--) a[j+1] = a[j]; a[j+1] = v }
        return (n % 2) ? a[(n+1)/2] : (a[n/2] + a[n/2+1]) / 2 }
      /^cpubench [a-z0-9]+ [a-z]+ iters=/ { delete f
        for (i = 4; i <= NF; i++) { split($i, kv, "="); f[kv[1]] = kv[2] }
        split(f["tb"], tb, "/"); sc = tb[1] / tb[2] / 1e6
        n = split(f["t"], t, ","); w = 0; for (i = 1; i <= n; i++) { t[i] *= sc; w += t[i] }
        m = split(f["cpu"], c, ","); cs = 0; for (i = 1; i <= m; i++) { c[i] /= 1000; cs += c[i] }
        cm = c[1]; for (i = 2; i <= m; i++) if (c[i] < cm) cm = c[i]
        printf "%s\t%s\t%s\twall=%.2f\twmed=%.3f\tcpu=%.2f\tcmed=%.3f\tcmin=%.3f\twarm=%.2f\tchk=%s\n", wl, run, $3, w, med(t, n), cs, (m ? med(c, m) : 0), cm, f["warm"] * sc, f["chk"] }' \
      "$R/log" | tee -a "$RES"
    [ "${KEEPOV:-0}" = 1 ] || rm -rf "$R/overlay"
  done
  # summary per kernel over runs: mean and noise = (max-min)/mean of each metric; chk must be identical in every run
  awk -F'\t' -v wl="$WL" '$2 ~ /^run/ {
      k = $3; if (!(k in n)) order[++nk] = k; n[k]++
      for (i = 4; i <= 8; i++) { split($i, kv, "="); v = kv[2] + 0; nm[i] = kv[1]; S[k,i] += v
        if (n[k] == 1 || v < MN[k,i]) MN[k,i] = v; if (n[k] == 1 || v > MX[k,i]) MX[k,i] = v }
      split($10, ch, "="); if (n[k] == 1) ck[k] = ch[2]; else if (ck[k] != ch[2]) ck[k] = "MISMATCH" }
    END { for (j = 1; j <= nk; j++) { k = order[j]; printf "%s %-7s n=%d", wl, k, n[k]
        for (i = 4; i <= 8; i++) { m = S[k,i] / n[k]; printf "  %s=%.2f (%.2f%%)", nm[i], m, (m > 0 ? 100 * (MX[k,i] - MN[k,i]) / m : 0) }
        printf "  chk=%s\n", ck[k] } }' "$RES" > "$RES.sum"
  tee -a "$RES" < "$RES.sum"; rm -f "$RES.sum"
  exit 0
fi
[ -d "$BASE" ] || { echo "jitbench: no overlay base $BASE"; exit 2; }
mkdir -p "$OUT"
echo "jitbench: $WL profile=$PROFILE bin=$BIN n=$N (stats/pcache env cleared)"
RES="$OUT/results.tsv"; : > "$RES"; rm -f "$RES.nums"
for k in $(seq 1 "$N"); do
  R="$OUT/run$k"; rm -rf "$R"; mkdir -p "$R/png"
  OV="$R/overlay"
  cp -R "$BASE" "$OV"
  [ "${BENCH_SEED:-1}" = 1 ] && seed_nosetup "$OV"   # iOS 8: seed alone is not enough, script walks the rest
  if [ -n "${BENCH_SCRIPT:-}" ]; then cp "$BENCH_SCRIPT" "$R/input.script"; else write_script "$R/input.script"; fi   # BENCH_SCRIPT: debug override
  # shellcheck disable=SC2086
  env -u IOSUSER_STATS -u IOSUSER_JIT_PCACHE -u IOSUSER_EXEC_ENV -u IOSUSER_TRACE_EXE -u IOSUSER_ECHO_STDERR \
    /usr/bin/time -p -o "$R/time" "$BIN" --root "$DEV/rootfs" --overlay "$OV" --devicetree "$DEV/DeviceTree.bin" \
    --profile "$PROFILE" --net off $EXTRA --headless --png-dir "$R/png" --png-every 100000 \
    --script "$R/input.script" --seconds "$SECS" /sbin/launchd > "$R/log" 2>&1
  rc=$?
  Q=$(grep '^ios-user: script quit after' "$R/log" | tail -1)
  if [ -z "$Q" ]; then echo "$WL run$k: FAILED rc=$rc (no script quit line; see $R/log)"; continue; fi
  w=$(sed -E 's/.*after ([0-9.]+) s wall.*/\1/' <<<"$Q"); c=$(sed -E 's/.*wall, ([0-9.]+) s cpu.*/\1/' <<<"$Q")
  f=$(sed -E 's/.*\(.*\), ([0-9]+) frames.*/\1/' <<<"$Q")
  printf '%s\trun%d\twall=%s\tcpu=%s\tframes=%s\n' "$WL" "$k" "$w" "$c" "$f" | tee -a "$RES"
  printf '%s\t%s\t%s\n' "$w" "$c" "$f" >> "$RES.nums"
  [ "${KEEPOV:-0}" = 1 ] || rm -rf "$OV"
done
if [ -s "$RES.nums" ]; then
  awk -F'\t' -v wl="$WL" '
    { for (i=1;i<=3;i++){ v[i,NR]=$i; s[i]+=$i; if(NR==1||$i<mn[i])mn[i]=$i; if(NR==1||$i>mx[i])mx[i]=$i } n=NR }
    END { split("wall cpu frames",nm," ");
      for(i=1;i<=3;i++){ m=s[i]/n; q=0; for(j=1;j<=n;j++) q+=(v[i,j]-m)^2; sd=(n>1)?sqrt(q/(n-1)):0;
        printf "%s %-6s mean=%.2f min=%.2f max=%.2f sd=%.2f noise=(max-min)/mean=%.1f%%\n", wl, nm[i], m, mn[i], mx[i], sd, (m>0)?100*(mx[i]-mn[i])/m:0 } }' "$RES.nums" | tee -a "$RES"
  rm -f "$RES.nums"
fi
