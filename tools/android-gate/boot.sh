#!/bin/sh
# One scripted boot, run where the emulator core runs (an Android device's shell, or Linux). bootdrive.py drives it.
#   boot.sh <work dir> <ios-user> <firmware dir> <overlay dir> <name> <gl on|off> <seconds> [K=V ...]
# <firmware dir> holds rootfs/ and DeviceTree.bin. Writes <work>/{pid,live,log}.<name> and <work>/png.<name>/.
# K=V are exported: PURPLISH_TZ, PURPLISH_DNS, PURPLISH_ZONEINFO, IOSUSER_*; also PROFILE and PREFIX (put in
# front of the program, e.g. "taskset -c 0-5").
W=$1 bin=$2 fw=$3 ov=$4 name=$5 gl=$6 secs=$7
shift 7
rm -rf "$W/png.$name"
mkdir -p "$W/png.$name" "$W/tmp" || exit 1
: > "$W/live.$name"
export HOME="$W" TMPDIR="$W/tmp" IOSUSER_SCRIPT_LIVE="$W/live.$name" IOSUSER_JIT_POOL_MB=512
for kv in "$@"; do export "$kv"; done
cd "$W" || exit 1
echo $$ > "$W/pid.$name"
exec ${PREFIX:-} "$bin" --root "$fw/rootfs" --overlay "$ov" --devicetree "$fw/DeviceTree.bin" \
    --profile "${PROFILE:-ios6.1.4:n41ap}" --net off --gl "$gl" --headless --png-dir "$W/png.$name" --png-every 1 \
    --seconds "$secs" /sbin/launchd > "$W/log.$name" 2>&1
