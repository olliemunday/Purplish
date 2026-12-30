#!/usr/bin/env python3
"""The guest test programs (and cpubench) of the Linux baseline, on an Android device (--serial) or on Linux.

  guesttests.py --work DIR --bin FILE --firmware DIR --baseline DIR --out DIR [--serial S] [--bench a32,t32] [name ...]

--work, --bin and --firmware are paths on the target; --baseline (the Linux baseline's inputs/ and mac/, which
are not in git) and --out are on this machine. The programs are copied from the baseline to <work> on the target.
--bench runs cpubench instead of the tests and compares checksums and CPU times with the Mac's.
Exit status 1 if compare.py finds a problem, or a checksum differs.
"""
import argparse
import os
import re
import statistics
import subprocess
import sys

sys.dont_write_bytecode = True
HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
from target import Target  # noqa: E402


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--serial")
    ap.add_argument("--adb")
    ap.add_argument("--su", default="2000")
    for name in ("work", "bin", "firmware", "baseline", "out"):
        ap.add_argument("--" + name, required=True)
    ap.add_argument("--bench", help="a32, t32 or both (comma separated)")
    ap.add_argument("only", nargs="*")
    a = ap.parse_args()
    gate = os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "gate")
    sys.path.insert(0, gate)
    import runner
    t = Target(a.serial, a.su, a.adb)
    inputs = os.path.join(a.baseline, "inputs")

    def put(src_files, folder):
        t.sh("mkdir -p %s && chmod 777 %s %s" % (folder, a.work, folder))
        for f in src_files:
            t.push(f, folder)

    def run(name, net, secs, progs, argv):
        args = " ".join("'%s'" % x for x in [a.work, a.bin, a.firmware, name, net, str(secs), progs] + argv)
        r = t.sh("sh %s/guest.sh %s" % (a.work, args), timeout=secs + 180)
        m = re.search(r"rc=(\d+)", r)
        return int(m[1]) if m else -1

    t.sh("mkdir -p %s && chmod 777 %s" % (a.work, a.work))
    t.push(os.path.join(HERE, "guest.sh"), a.work)

    if a.bench:
        bad = 0
        for w in a.bench.split(","):
            exe = "cpubench-" + w
            put([os.path.join(inputs, "guest-bench", exe)], a.work + "/bench-" + w)
            rc = run("bench-" + w, "off", 600, a.work + "/bench-" + w, [exe, "all"])
            os.makedirs(a.out, exist_ok=True)
            log = os.path.join(a.out, "bench-%s.log" % w)
            t.pull("%s/log.bench-%s" % (a.work, w), log)
            mac = {}
            for line in open(os.path.join(a.baseline, "mac", "cpubench-compute-%s.txt" % w)):
                f = line.split("\t")
                if len(f) > 8 and f[0] == "compute-" + w:
                    d = dict(x.strip().split("=", 1) for x in f[3:] if "=" in x)
                    mac.setdefault(f[2], []).append((float(d["cmed"]), d["chk"]))
            seen = set()
            for m in re.finditer(r"^cpubench \w+ (\w+) .*cpu=([\d,]+) chk=(\w+)", open(log).read(), re.M):
                cpu = statistics.median(int(x) for x in m[2].split(",")) / 1000
                ref = statistics.median(x[0] for x in mac[m[1]])
                same = m[3] == mac[m[1]][0][1]
                bad += not same
                seen.add(m[1])
                print("%s %-7s cpu %4.0f ms, Mac %4.0f ms (%.2f), checksum %s"
                      % (w, m[1], cpu, ref, cpu / ref, "as the Mac" if same else "DIFFERS"), flush=True)
            if rc != 0 or seen != set(mac):
                print("%s: did not finish (rc=%d, %s)" % (w, rc, log))
                bad += 1
        return 1 if bad else 0

    progs = os.path.join(inputs, "guest", "usr", "local", "bin")
    put([os.path.join(progs, f) for f in sorted(os.listdir(progs))], a.work + "/progs")
    rows = []
    def connects(tries=5):
        """The same plain connects as runner.plain_connects, from the device."""
        r = t.sh("n=0; i=0; while [ $i -lt %d ]; do i=$((i+1)); toybox nc -w 5 -q 1 %s 80 </dev/null >/dev/null 2>&1 "
                 "|| n=$((n+1)); done; echo failed=$n" % (tries, runner.NET_HOST), timeout=tries * 15)
        m = re.search(r"failed=(\d+)", r)
        return (int(m[1]) if m else tries), tries

    for name, argv, net, rules in runner.TESTS:
        if a.only and name not in a.only:
            continue
        d = os.path.join(a.out, "tests", name)
        os.makedirs(d, exist_ok=True)

        def run_once(n):
            if n > 1:   # the failed try's log stays beside the one that counts
                os.replace(d + "/run1.log", d + "/run1.log.try%d" % (n - 1))
            rc = run(name, net, 30 if rules is None else 90, a.work + "/progs", argv)
            t.pull("%s/log.%s" % (a.work, name), d + "/run1.log")
            text = open(d + "/run1.log", errors="replace").read()
            return rc, runner.verdict(rules, "hung" if rc == 124 else rc, text)

        rc, v = runner.with_retries(name, run_once, connects)
        rows.append("%s\t1\t%d\t%s\t0.0\n" % (name, rc, v))
        print("%-22s rc=%-4d %s" % (name, rc, v), flush=True)
    with open(os.path.join(a.out, "tests", "results.tsv"), "w") as f:
        f.writelines(rows)
    c = subprocess.run([sys.executable, "-B", os.path.join(gate, "compare.py"), os.path.join(a.baseline, "mac"),
                        a.out], capture_output=True, text=True)
    problems = [x for x in c.stdout.splitlines() if x.startswith("PROBLEM: tests")]
    if not re.search(r"^compare: ", c.stdout, re.M):
        problems.append("PROBLEM: tests: compare.py did not finish")
    print("\n".join(problems) or "compare.py: no problem in the tests")
    return 1 if problems else 0


if __name__ == "__main__":
    sys.exit(main())
