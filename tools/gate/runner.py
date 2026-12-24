#!/usr/bin/env python3
"""Run one part of the baseline with a given ios-user binary. Mac and Linux; used by tools/linux-gate.sh.

  runner.py tests    <binary> <out> [--runs 3] [--only a,b]
  runner.py cpubench <binary> <out> <compute-a32|compute-t32|compute-a64> [--runs 3]

Env: PURPLISH_BASELINE (~/Developer/ios-linux-baseline: inputs/, the guest programs, not in git), FIRMWARE (dir
     with rootfs/ and DeviceTree.bin), SCRATCH (overlays; put it on the Linux disk in the VM),
     IOSUSER_JIT_POOL_MB (default 512).
"""
import argparse
import os
import platform
import re
import shutil
import socket
import subprocess
import sys
import tempfile
import time

BASELINE = os.environ.get("PURPLISH_BASELINE") or os.path.expanduser("~/Developer/ios-linux-baseline")
INPUTS = os.path.join(BASELINE, "inputs")
FIRMWARE = os.environ.get("FIRMWARE", "/Volumes/Extreme Pro/Projects/Purplish/devices/n41ap-10B350/root")
PROFILE = "ios6.1.4:n41ap"
NET_HOST = "1.1.1.1"   # what the nettest program connects to
CBENCH = {"compute-a32": "cpubench-a32", "compute-t32": "cpubench-t32", "compute-a64": "cpubench-a64"}

# The nettest rows also need the answer of the server: without it the program still ends well, and only compare.py
# would see it, too late for another try.
HTTP_REPLY = r"reply: HTTP/1\.[01] \d{3}"

# name, guest argv, net, regexes that must all match the output (None: no pass rule, record only)
TESTS = [
    ("forktest", ["forktest"], "off",
     [r"status 0x2a00", r"waitpid -> \d+ exit 64", r"SIGUSR1\) handler saw 30", r"SIGALRM handler saw 14",
      r"killed, status 0xf"]),
    ("mallocstress", ["mallocstress"], "off", [r"-> OK"]),
    ("pthreadstress", ["pthreadstress"], "off", [r"2400 ran: PASS"]),
    ("psemtest", ["psemtest"], "off", [r"psemtest: PASS"]),
    ("threadstate", ["threadstate"], "off", [r"threadstate: PASS"]),
    ("ptytest", ["ptytest"], "off", [r"child: isatty 1", r'child: read 6 "hello', r"SIGINT", r"exit 7"]),
    ("xattrtest", ["xattrtest"], "off", [r"xattrtest: PASS"]),
    ("jbtest", ["jbtest"], "off", [r"jbtest: PASS \(0 failed\)"]),
    ("rootfstest", ["rootfstest"], "off", [r"rootfstest: PASS"]),
    ("nettest", ["nettest"], "on", [r"RTM_GET", r"reachability\(1\.1\.1\.1\) ok", HTTP_REPLY]),
    ("nettest-netoff", ["nettest"], "off", [r"RTM_GET", r"reachability\(1\.1\.1\.1\) ok", HTTP_REPLY]),
    ("kqdispatchtest", ["kqdispatchtest"], "off", [r"all 3 events delivered"]),
    ("kqproctest", ["kqproctest"], "off", [r"both exits delivered"]),
    ("dispatchtest", ["dispatchtest"], "off", [r"all 4 work items done"]),
    ("cfmachporttest", ["cfmachporttest"], "off", [r"all cycles done"]),
    ("nettest-launch2", ["launch2", "/usr/sbin/notifyd", "-d", "--", "/usr/local/bin/nettest"], "on",
     [r"RTM_GET", r"reachability\(1\.1\.1\.1\) ok", HTTP_REPLY, r"client exited 0x0\b"]),
    ("nettest-launch2-netoff", ["launch2", "/usr/sbin/notifyd", "-d", "--", "/usr/local/bin/nettest"], "off",
     [r"RTM_GET", r"reachability\(1\.1\.1\.1\) ok", HTTP_REPLY, r"client exited 0x0\b"]),
    ("notifytest-alone", ["notifytest"], "off", [r"notify_post = 0"]),
    ("notifytest-launch2", ["launch2", "/usr/sbin/notifyd", "-d", "--", "/usr/local/bin/notifytest"], "off",
     [r"notify_register_mach_port\([^)]*\) = 0 ", r"notify_post = 0", r"mach_msg receive = 0x0,",
      r"client exited 0x0\b"]),
    ("ipainstall-alone", ["ipainstall", "/private/var/mobile/Media/install.ipa"], "off", None),
    ("motiontest-alone", ["motiontest", "3"], "off", None),
    ("bootwrap-alone", ["bootwrap"], "off", None),
]


def die(msg):
    sys.exit("runner: " + msg)


def env_for(extra=None):
    e = dict(os.environ)
    for k in ("IOSUSER_STATS", "IOSUSER_JIT_PCACHE", "IOSUSER_EXEC_ENV", "IOSUSER_TRACE_EXE",
              "IOSUSER_ECHO_STDERR"):
        e.pop(k, None)
    e.setdefault("IOSUSER_JIT_POOL_MB", "512")
    e.update(extra or {})
    return e


def scratch_root(out):
    d = os.environ.get("SCRATCH", os.path.join(out, "scratch"))
    os.makedirs(d, exist_ok=True)
    return d


def remove_tree(d):
    """Only for directories this process made with mkdtemp."""
    def writable(func, path, _):
        os.chmod(os.path.dirname(path), 0o700)
        func(path)
    shutil.rmtree(d, onerror=writable)


def firmware():
    root, dt = os.path.join(FIRMWARE, "rootfs"), os.path.join(FIRMWARE, "DeviceTree.bin")
    if not os.path.isdir(os.path.join(root, "System")):
        die("no rootfs at " + root)
    return root, dt


def rootfs_state(root):
    st = os.lstat(os.path.join(root, "System/Library/CoreServices/SystemVersion.plist"))
    return (st.st_mode, st.st_mtime_ns, st.st_size, st.st_uid, os.path.lexists(os.path.join(root, "dev/rootfstest")))


def host_state():
    """(other ios-user processes, CPU % of all other processes). Inside the Linux VM the Mac's load is not visible."""
    me = {os.getpid(), os.getppid()}
    emus, total = [], 0.0
    ps = subprocess.run(["ps", "-A", "-o", "pid=,ppid=,pcpu=,comm="], capture_output=True, text=True).stdout
    for line in ps.splitlines():
        f = line.split(None, 3)
        if len(f) < 4:
            continue
        pid, ppid, pcpu, comm = int(f[0]), int(f[1]), float(f[2].replace(",", ".")), f[3]
        if pid in me or ppid == os.getpid():
            continue
        total += pcpu
        if os.path.basename(comm).startswith("ios-user"):
            emus.append("%d:%.0f%%" % (pid, pcpu))
    return emus, total


def noisy(*states):
    """A run is NOISY if another emulator was busy or other processes used more than two cores."""
    return any(float(e.split(":")[1][:-1]) > 20 for s in states for e in s[0]) or max(s[1] for s in states) > 200


def wait_quiet(limit):
    """Wait up to `limit` seconds for two quiet samples in a row. Call before taking the boot lock."""
    end, good = time.time() + limit, 0
    while limit > 0 and good < 2:
        good = 0 if noisy(host_state()) else good + 1
        if good < 2:
            if time.time() >= end:
                print("runner: host did not go quiet in %d s; the run will be marked if it is noisy" % limit, flush=True)
                return
            time.sleep(5)


def run_guest(binary, out_log, scratch, progs_dir, argv, net, seconds, wrap=(), env=None):
    root, dt = firmware()
    tmp = tempfile.mkdtemp(prefix="ov-", dir=scratch)
    bindir = os.path.join(tmp, "usr/local/bin")
    os.makedirs(bindir)
    for f in os.listdir(progs_dir):
        if f != "noaslr":
            shutil.copy(os.path.join(progs_dir, f), os.path.join(bindir, f))
    cmd = list(wrap) + [binary, "--root", root, "--overlay", tmp, "--devicetree", dt, "--profile", PROFILE,
                        "--net", net, "--headless", "--seconds", str(seconds), "/usr/local/bin/" + argv[0]] + argv[1:]
    t0 = time.time()
    with open(out_log, "wb") as log:
        try:
            rc = subprocess.run(cmd, stdin=subprocess.DEVNULL, stdout=log, stderr=subprocess.STDOUT,
                                env=env or env_for(), timeout=seconds + 60).returncode
        except subprocess.TimeoutExpired:
            rc = "hung"
    remove_tree(tmp)
    return rc, time.time() - t0


def verdict(rules, rc, text):
    """pass / fail / timeout / crash / ran (no rule)."""
    if rc == "hung":
        return "timeout"
    if re.search(r"^ios-user: time limit after", text, re.M):
        return "timeout"
    if rc < 0 or "Unhandled EXC" in text or not re.search(r"^ios-user: guest exited with", text, re.M):
        return "crash"
    if rules is None:
        return "ran"
    return "pass" if rc == 0 and all(re.search(r, text) for r in rules) else "fail"


def plain_connects(tries=5):
    """Plain TCP connects from this machine to the address nettest asks: (failed, tried)."""
    failed = 0
    for _ in range(tries):
        try:
            socket.create_connection((NET_HOST, 80), 5).close()
        except OSError:
            failed += 1
    return failed, tries


def with_retries(name, run_once, probe=plain_connects):
    """run_once(try) -> (rc, verdict, ...). The nettest rows, and no other test, depend on a server on the internet: a
    failed one is run again, at most twice more, and plain connects beside it say how the network did meanwhile."""
    r = run_once(1)
    if r[1] == "pass" or not name.startswith("nettest"):
        return r
    failed, tried = probe()
    print("network: %s failed, plain connects failed %d of %d" % (name, failed, tried), flush=True)
    for n in (2, 3):
        r = run_once(n)
        if r[1] == "pass":
            print("network: passed on try %d, plain connects failed %d of %d (%s)" % (n, failed, tried, name),
                  flush=True)
            return r
    print("network: failed 3 tries, plain connects failed %d of %d (%s)" % (failed, tried, name), flush=True)
    return r


def cmd_tests(a):
    progs = os.path.join(INPUTS, "guest/usr/local/bin")
    out = os.path.join(a.out, "tests")
    scratch = scratch_root(a.out)
    only = a.only.split(",") if a.only else None
    rows = []
    for name, argv, net, rules in TESTS:
        if only and name not in only:
            continue
        d = os.path.join(out, name)
        os.makedirs(d, exist_ok=True)
        for k in range(1, a.runs + 1):
            log = os.path.join(d, "run%d.log" % k)

            def run_once(n):
                if n > 1:   # the failed try's log stays beside the one that counts
                    os.replace(log, "%s.try%d" % (log, n - 1))
                before = rootfs_state(firmware()[0])
                rc, secs = run_guest(a.binary, log, scratch, progs, argv, net, 30 if rules is None else a.seconds)
                v = verdict(rules, rc, open(log, errors="replace").read())
                if rootfs_state(firmware()[0]) != before:
                    v = "fail"
                    print("runner: ROOTFS CHANGED during " + name, file=sys.stderr)
                return rc, v, secs

            rc, v, secs = with_retries(name, run_once)
            if rc != "hung" and rc < 0:
                rc = 128 - rc
            rows.append((name, k, rc, v, secs))
            print("%-20s run%d rc=%-4s %-8s %.1fs" % (name, k, rc, v, secs), flush=True)
    path = os.path.join(out, "results.tsv")
    with open(path, "w") as f:
        for r in rows:
            f.write("%s\t%d\t%s\t%s\t%.1f\n" % r)


def cmd_cpubench(a):
    bench = os.path.join(INPUTS, "guest-bench")
    exe = CBENCH[a.workload]
    if a.workload == "compute-a64":
        die("compute-a64 needs iOS 9 firmware: run it on the Mac with tools/jitbench.sh")
    scratch = scratch_root(a.out)
    wrap = []
    extra = {}
    if platform.system() == "Darwin":
        noaslr = os.path.join(bench, "noaslr")
        wrap, extra = [noaslr], {"MallocNanoZone": "0"}
    elif shutil.which("setarch"):
        wrap = ["setarch", platform.machine(), "-R"]
    for k in range(1, a.runs + 1):
        d = os.path.join(a.out, "cpubench", a.workload, "run%d" % k)
        os.makedirs(d, exist_ok=True)
        log = os.path.join(d, "log")
        load = os.getloadavg()[0]
        before = host_state()
        tmp = tempfile.mkdtemp(prefix="bench-", dir=scratch)
        shutil.copy(os.path.join(bench, exe), tmp)
        rc, secs = run_guest(a.binary, log, scratch, tmp, [exe, "all"], "off", 600, wrap, env_for(extra))
        remove_tree(tmp)
        done = re.search(r"^cpubench \w+ done", open(log, errors="replace").read(), re.M)
        after = host_state()
        state = "NOISY" if noisy(before, after) else "CLEAN"
        with open(os.path.join(d, "host"), "w") as f:
            f.write("state=%s\nload1_start=%.1f\nload1_end=%.1f\ncpus=%d\nother_cpu_pct=%.0f,%.0f\nemulators=%s\n"
                    % (state, load, os.getloadavg()[0], os.cpu_count(), before[1], after[1],
                       " ".join(before[0] + after[0])))
        print("%s run%d rc=%s %s %.0fs load=%.1f %s" % (a.workload, k, rc, "done" if done else "FAILED", secs, load,
              state), flush=True)


def main():
    ap = argparse.ArgumentParser()
    sub = ap.add_subparsers(dest="cmd", required=True)
    t = sub.add_parser("tests")
    t.add_argument("binary")
    t.add_argument("out")
    t.add_argument("--runs", type=int, default=3)
    t.add_argument("--only")
    t.add_argument("--seconds", type=int, default=90)
    c = sub.add_parser("cpubench")
    c.add_argument("binary")
    c.add_argument("out")
    c.add_argument("workload", choices=sorted(CBENCH))
    c.add_argument("--runs", type=int, default=3)
    q = sub.add_parser("quiet")
    q.add_argument("limit", type=int)
    a = ap.parse_args()
    if a.cmd == "quiet":
        return wait_quiet(a.limit)
    a.binary = os.path.abspath(a.binary)
    a.out = os.path.abspath(a.out)
    if not os.access(a.binary, os.X_OK):
        die("no binary " + a.binary)
    {"tests": cmd_tests, "cpubench": cmd_cpubench}[a.cmd](a)


if __name__ == "__main__":
    main()
