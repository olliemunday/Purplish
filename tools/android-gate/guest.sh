#!/bin/sh
# One guest test program in a fresh overlay, run where the emulator core runs. guesttests.py drives it.
#   guest.sh <work> <ios-user> <firmware dir> <name> <net on|off> <seconds> <programs dir> <program> [args...]
# Everything in <programs dir> is put in the guest's /usr/local/bin. Writes <work>/log.<name>, prints rc=<status>.
W=$1 bin=$2 fw=$3 name=$4 net=$5 secs=$6 progs=$7
shift 7
ov=$W/ov/$name
rm -rf "$ov"
mkdir -p "$ov/usr/local/bin" "$W/tmp" || exit 1
cp "$progs"/* "$ov/usr/local/bin/" && chmod 755 "$ov/usr/local/bin/"* || exit 1
export HOME="$W" TMPDIR="$W/tmp" IOSUSER_JIT_POOL_MB=512
cd "$W" || exit 1
prog=$1
shift
timeout $((secs + 60)) "$bin" --root "$fw/rootfs" --overlay "$ov" --devicetree "$fw/DeviceTree.bin" \
    --profile "${PROFILE:-ios6.1.4:n41ap}" --net "$net" --headless --seconds "$secs" "/usr/local/bin/$prog" "$@" \
    > "$W/log.$name" 2>&1
echo "rc=$?"
