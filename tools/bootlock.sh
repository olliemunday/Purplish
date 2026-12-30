#!/usr/bin/env bash
# bootlock.sh: only one guest boot or benchmark at a time, across agents, worktrees, the Mac and the OrbStack VM.
#
#   tools/bootlock.sh <command> [args...]   wait for the lock, run the command, release, return its exit code
#   tools/bootlock.sh --status              who holds it (exit 0 = free, 1 = held)
#
# Env: PURPLISH_BOOTLOCK          lock directory. Default: a fixed Mac path, which the VM sees too (its $HOME
#                                 differs, so $HOME is not used); /tmp on a machine without it.
#      PURPLISH_BOOTLOCK_MAX_AGE  seconds after which a lock is broken even if its holder lives (default 3600)
#
# A lock is broken when its holder is dead on this host (wrapper and command both gone), was taken before the
# last reboot (a pid can be in use again by then), or is older than the max age. On the Mac this includes a
# lock a VM took before the Mac booted. A command run under the lock may call bootlock.sh again: the nested
# call runs at once.
# The command gets its own process group; INT, TERM and HUP stop the whole group before the lock is released.
set -u

if [ -z "${PURPLISH_BOOTLOCK:-}" ]; then
  if [ -d /Users/ollie/Developer ]; then PURPLISH_BOOTLOCK=/Users/ollie/Developer/ios-linux-baseline/bootlock.d
  else PURPLISH_BOOTLOCK=/tmp/purplish-bootlock.d; fi
fi
LOCK=$PURPLISH_BOOTLOCK
mkdir -p "$(dirname "$LOCK")" || exit 2   # a mkdir of the lock itself must fail only because it is held
GUARD=$LOCK.break
MAX_AGE=${PURPLISH_BOOTLOCK_MAX_AGE:-3600}
EMPTY_GRACE=30   # a lock directory with no info yet is "just taken", not stale

# BOOT identifies this boot (an id, unlike the boot time, does not move when the clock is set). BOOTED is when
# the Mac booted; it is only used there, because every VM sharing the lock runs on the Mac.
if [ "$(uname -s)" = Darwin ]; then
  HOST="Darwin:$(scutil --get LocalHostName 2>/dev/null || uname -n)"
  BOOT=$(sysctl -n kern.bootsessionuuid 2>/dev/null)
  BOOTED=$(sysctl -n kern.boottime 2>/dev/null | sed -n 's/^{ sec = \([0-9]*\),.*/\1/p')
else
  HOST="$(uname -s):$(uname -n)"
  BOOT=$(cat /proc/sys/kernel/random/boot_id 2>/dev/null)
  BOOTED=
fi

say() { echo "bootlock: $*" >&2; }
now() { date +%s; }

read_info() {   # sets i_token i_host i_boot i_pid i_child i_start i_cmd; fails if there is no info
  i_token= i_host= i_boot= i_pid= i_child= i_start= i_cmd=
  [ -f "$LOCK/info" ] || return 1
  local k v
  while IFS='=' read -r k v; do
    case $k in
      token) i_token=$v ;; host) i_host=$v ;; boot) i_boot=$v ;; pid) i_pid=$v ;; child) i_child=$v ;;
      start) i_start=$v ;; cmd) i_cmd=$v ;;
    esac
  done 2>/dev/null < "$LOCK/info"
  [ -n "$i_token" ]
}

from_earlier_boot() {
  [ "$i_host" = "$HOST" ] && [ -n "$i_boot" ] && [ -n "$BOOT" ] && [ "$i_boot" != "$BOOT" ] && return 0
  [ -n "$BOOTED" ] && [ -n "$i_start" ] && [ "$i_start" -lt $((BOOTED - 5)) ]
}
holder_alive() {   # only meaningful when i_host = HOST
  ps -p "$i_pid" >/dev/null 2>&1 && return 0
  [ -n "$i_child" ] && kill -0 -- "-$i_child" 2>/dev/null
}

# Every removal of the lock happens under GUARD, so a token checked there cannot change before the removal.
guard_take() {
  local n=0
  until mkdir "$GUARD" 2>/dev/null; do
    n=$((n + 1))
    [ "$n" -ge 100 ] && { say "removing a leftover $GUARD"; rmdir "$GUARD" 2>/dev/null; n=0; }
    sleep 0.1
  done
}
remove_if_token() {   # $1 = token ('' = the lock must still have no info)
  guard_take
  local ok=1
  read_info
  # Delete only our own two files, then the directory: a wrong PURPLISH_BOOTLOCK must never lose anything.
  if [ -d "$LOCK" ] && [ "$i_token" = "$1" ]; then
    if [ -z "$1" ]; then
      rm -f "$LOCK"/info.tmp.*; rmdir "$LOCK" 2>/dev/null && ok=0
    elif mv "$LOCK" "$LOCK.dead.$$" 2>/dev/null; then
      ok=0
      rm -f "$LOCK.dead.$$/info" "$LOCK.dead.$$"/info.tmp.*; rmdir "$LOCK.dead.$$" 2>/dev/null
    fi
  fi
  rmdir "$GUARD" 2>/dev/null
  return $ok
}

status() {
  if [ ! -d "$LOCK" ]; then echo "bootlock: free ($LOCK)"; return 0; fi
  if read_info; then
    local state="on another host, cannot check"
    if from_earlier_boot; then state="dead (before the last reboot)"
    elif [ "$i_host" = "$HOST" ]; then
      if holder_alive; then state=alive; else state=dead; fi
    fi
    echo "bootlock: held ($LOCK)"
    echo "  host=$i_host pid=$i_pid child=${i_child:--} age=$(($(now) - i_start))s holder=$state"
    echo "  cmd=$i_cmd"
  else
    echo "bootlock: held, holder not written yet ($LOCK)"
  fi
  return 1
}

case "${1:-}" in
  --status) status; exit $? ;;
  --) shift ;;
  ''|-h|--help) echo "usage: bootlock.sh <command> [args...] | --status" >&2; exit 2 ;;
  -*) say "unknown option $1"; exit 2 ;;
esac
[ $# -gt 0 ] || { say "no command"; exit 2; }

# Nested call from a command that already runs under this lock.
if [ -n "${PURPLISH_BOOTLOCK_TOKEN:-}" ] && read_info && [ "$i_token" = "$PURPLISH_BOOTLOCK_TOKEN" ]; then
  exec "$@"
fi

mkdir -p "$(dirname "$LOCK")" || exit 2
TOKEN="$HOST-$$-$(now)-$RANDOM$RANDOM"
CMDLINE=$(printf '%s ' "$@" | tr '\n' ' ')
CHILD=
SIG=0
HELD=0

write_info() {   # $1 = start
  printf 'token=%s\nhost=%s\nboot=%s\npid=%s\nchild=%s\nstart=%s\nsince=%s\ncmd=%s\n' \
    "$TOKEN" "$HOST" "$BOOT" "$$" "$CHILD" "$1" "$(date '+%Y-%m-%d %H:%M:%S')" "$CMDLINE" > "$LOCK/info.tmp.$$" &&
    mv "$LOCK/info.tmp.$$" "$LOCK/info"
}
release() { [ "$HELD" = 1 ] && { HELD=0; remove_if_token "$TOKEN" || say "lock was taken from us (older than max age?)"; }; }
on_signal() {
  SIG=$1
  if [ -n "$CHILD" ]; then kill -TERM -- "-$CHILD" 2>/dev/null; else exit "$SIG"; fi
}
trap release EXIT
trap 'on_signal 129' HUP
trap 'on_signal 130' INT
trap 'on_signal 143' TERM

waited=0 seen= empty=0 fails=0
while :; do
  if mkdir "$LOCK" 2>/dev/null; then
    HELD=1; START=$(now)
    write_info "$START" || { say "cannot write $LOCK/info"; rm -f "$LOCK"/info.tmp.*; rmdir "$LOCK"; HELD=0; exit 2; }
    break
  fi
  if [ ! -d "$LOCK" ]; then
    fails=$((fails + 1))
    [ "$fails" -ge 20 ] && { say "cannot create $LOCK"; exit 2; }
    sleep 0.2; continue
  fi
  fails=0
  if read_info; then
    empty=0
    why=
    if from_earlier_boot; then why="taken before the last reboot"
    elif [ "$i_host" = "$HOST" ] && ! holder_alive; then why="holder pid $i_pid is dead"
    elif [ $(($(now) - i_start)) -ge "$MAX_AGE" ]; then why="older than ${MAX_AGE}s"
    fi
    if [ -n "$why" ]; then
      remove_if_token "$i_token" && say "broke the lock of $i_host pid $i_pid ($why): $i_cmd"
      continue
    fi
    [ "$seen" = "$i_token" ] || { say "waiting for $i_host pid $i_pid: $i_cmd"; seen=$i_token; }
  else
    [ "$empty" = 0 ] && empty=$(now)
    if [ $(($(now) - empty)) -ge "$EMPTY_GRACE" ]; then
      remove_if_token "" && say "broke a lock with no holder info"
      empty=0; continue
    fi
  fi
  sleep 1; waited=$((waited + 1))
done
[ "$waited" -gt 0 ] && say "got the lock after about ${waited}s"

export PURPLISH_BOOTLOCK PURPLISH_BOOTLOCK_TOKEN="$TOKEN"
# Job control gives the command its own process group. Keep the caller's stdin, except a terminal, which a
# background group cannot read.
if [ -t 0 ]; then exec 3</dev/null; else exec 3<&0; fi
set -m
"$@" <&3 3<&- &
CHILD=$!
set +m
exec 3<&-
write_info "$START"

while :; do
  wait "$CHILD" 2>/dev/null; rc=$?
  [ "$SIG" != 0 ] && break
  kill -0 "$CHILD" 2>/dev/null || break
done
if [ "$SIG" != 0 ]; then
  for _ in 1 2 3 4 5 6 7 8 9 10 11 12 13 14 15 16 17 18 19 20 21 22 23 24 25 26 27 28 29 30 31 32 33 34 35 36 37 38 39 40 41 42 43 44 45 46 47 48 49 50; do
    kill -0 -- "-$CHILD" 2>/dev/null || break
    sleep 0.2
  done
  kill -KILL -- "-$CHILD" 2>/dev/null
  rc=$SIG
fi
exit "$rc"
