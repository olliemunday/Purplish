#!/usr/bin/env python3
"""Compare two result folders written by runner.py or boot.py (baseline first).

  compare.py <baseline dir> <new dir> [--speed-limit 1.15]

Exit 0: verdicts, exit codes, guest output, chk and screenshots match. Exit 1: one of them differs. Parts missing
from <new> only get a "note:" line. Speed and boot numbers are printed for a person to judge (speed is flagged only
when both sides are CLEAN).
Tests: verdict, exit code and the guest program's own output (emulator lines are dropped).
cpubench: chk hashes must match exactly; speed is judged only when both sides were measured on a quiet host.
Boot: numbers side by side; screenshots compared as thumbnails with the clock rows ignored.
"""
import argparse
import glob
import json
import os
import re
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import pnglite

problems, notes = [], []


def bad(msg):
    problems.append(msg)


# --- tests -----------------------------------------------------------------------------------------------------

def mask_ip(line):
    return re.sub(r"\b(?!127\.0\.0\.1\b|1\.1\.1\.1\b|0\.0\.0\.0\b)\d{1,3}(\.\d{1,3}){3}\b", "<ip>", line)


# Only what was seen to vary between Mac runs (or plainly depends on the host network).
MASKS = {
    "dispatchtest": [(r"thread port 0x[0-9a-f]+", "thread port <p>"), (r"pthread 0x[0-9a-f]+", "pthread <a>"),
                     (r"main thread port 0x[0-9a-f]+", "main thread port <p>")],
    "motiontest-alone": [(r"CMMotionManager 0x[0-9a-f]+", "CMMotionManager <a>")],
}
SORTED = {"dispatchtest"}


def guest_lines(path, name):
    out = []
    for line in open(path, errors="replace").read().splitlines():
        if line.startswith("[") or line.startswith("ios-user:"):
            continue
        for pat, rep in MASKS.get(name, []):
            line = re.sub(pat, rep, line)
        if name.startswith("nettest"):
            # 1.1.1.1 answers with HTTP/1.0 or 1.1 as it likes; that an answer came is what counts.
            line = re.sub(r"(reply: HTTP/1\.)[01] ", r"\1x ", line)
            line = mask_ip(line)
        out.append(line)
    return sorted(out) if name in SORTED else out


def read_results(d):
    res = {}
    path = os.path.join(d, "tests", "results.tsv")
    if not os.path.exists(path):
        return None
    for line in open(path):
        name, k, rc, v, _ = line.rstrip("\n").split("\t")
        res.setdefault(name, []).append((int(k), rc, v))
    return res


def compare_tests(a, b):
    ra, rb = read_results(a), read_results(b)
    if rb is None:
        notes.append("tests: none in new folder")
        return
    if ra is None:
        bad("tests: none in baseline folder")
        return
    print("== tests")
    for name in ra:
        if name not in rb:
            bad("tests: %s missing" % name)
            continue
        va, vb = sorted({x[2] for x in ra[name]}), sorted({x[2] for x in rb[name]})
        outs = [guest_lines(os.path.join(a, "tests", name, "run%d.log" % k), name) for k, _, _ in ra[name]]
        if set(va) & {"fail", "crash", "timeout"}:
            status = "no reference (baseline %s)" % "/".join(va)
            if va != vb:
                notes.append("tests: %s was %s in the baseline, now %s: check by hand" % (name, va, vb))
        elif va != vb:
            status = "VERDICT %s -> %s" % ("/".join(va), "/".join(vb))
            bad("tests: %s %s" % (name, status))
        elif sorted({x[1] for x in ra[name]}) != sorted({x[1] for x in rb[name]}):
            status = "EXIT CODE differs"
            bad("tests: %s %s" % (name, status))
        else:
            status = "same"
            for k, _, _ in rb[name]:
                got = guest_lines(os.path.join(b, "tests", name, "run%d.log" % k), name)
                if got not in outs:
                    status = "OUTPUT differs (run%d)" % k
                    bad("tests: %s %s" % (name, status))
                    extra = [l for l in got if l not in outs[0]][:3]
                    missing = [l for l in outs[0] if l not in got][:3]
                    for l in missing:
                        print("     - " + l[:150])
                    for l in extra:
                        print("     + " + l[:150])
                    break
        print("  %-24s %-8s %s" % (name, "/".join(vb), status))


# --- cpubench --------------------------------------------------------------------------------------------------

def read_bench(d, wl):
    """-> ({kernel: (best cmin ms, best wall ms, {chk})}, clean) or None"""
    logs = sorted(glob.glob(os.path.join(d, "cpubench", wl, "run*", "log")))
    if not logs:
        return None
    kern, clean = {}, True
    for log in logs:
        host = os.path.join(os.path.dirname(log), "host")
        if not (os.path.exists(host) and "state=CLEAN" in open(host).read()):
            clean = False
        for line in open(log, errors="replace"):
            m = re.match(r"cpubench [a-z0-9]+ ([a-z]+) iters=", line)
            if not m:
                continue
            f = dict(x.split("=", 1) for x in line.split() if "=" in x)
            num, den = f["tb"].split("/")
            wall = sum(int(x) for x in f["t"].split(",")) * int(num) / int(den) / 1e6
            cmin = min(int(x) for x in f["cpu"].split(",")) / 1000.0
            old = kern.get(m.group(1), (cmin, wall, set()))
            kern[m.group(1)] = (min(old[0], cmin), min(old[1], wall), old[2] | {f["chk"]})
    return kern, clean


def compare_bench(a, b, limit):
    for wl in ("compute-a32", "compute-t32", "compute-a64"):
        x, y = read_bench(a, wl), read_bench(b, wl)
        if y is None:
            if x is not None:
                notes.append("cpubench: no %s in new folder" % wl)
            continue
        if x is None:
            notes.append("cpubench: no %s in baseline" % wl)
            continue
        judged = x[1] and y[1]
        print("== cpubench %s (ms, best of runs)%s" % (wl, "" if judged else "  [NOISY: no speed verdict]"))
        print("  %-8s %10s %10s %6s %6s  chk" % ("kernel", "cmin base", "cmin new", "cmin x", "wall x"))
        for k in x[0]:
            if k not in y[0]:
                bad("cpubench %s: kernel %s missing (run failed?)" % (wl, k))
                continue
            (c0, w0, h0), (c1, w1, h1) = x[0][k], y[0][k]
            ok = h0 == h1 and len(h1) == 1
            if not ok:
                bad("cpubench %s %s: chk %s -> %s" % (wl, k, sorted(h0), sorted(h1)))
            if judged and c1 / c0 > limit:
                bad("cpubench %s %s: %.2fx slower (cmin)" % (wl, k, c1 / c0))
            print("  %-8s %10.2f %10.2f %6.2f %6.2f  %s" % (k, c0, c1, c1 / c0, w1 / w0, "ok" if ok else "MISMATCH"))


# --- boot ------------------------------------------------------------------------------------------------------

BOOT_KEYS = ["host_state", "first_frame_s", "lock_s", "swipe_s", "home_s", "unlock_to_home_s", "first_frame_cpu_s",
             "lock_cpu_s", "home_cpu_s", "total_cpu_s", "idle_cpu_pct_of_core", "frames", "guest_tasks_end",
             "guest_threads_end", "guest_threads_created", "guest_threads_peak", "guest_mapped_mb_peak",
             "host_threads_max_sampled", "footprint_mb_idle_end", "footprint_peak_mb_max_sampled",
             "rss_mb_idle_end", "rss_mb_max_sampled", "screen_at_idle_end", "unlock_retries"]
# Screenshot rows (of 57) left out: status bar, and the clock and date on the lock screen.
SHOTS = {"lock": (13, pnglite.GH), "home": (3, pnglite.GH)}


def compare_boot(a, b):
    for run in ("gl-off", "gl-off-stats", "gl-on", "gl-on-stats"):
        pa, pb = os.path.join(a, "boot", run), os.path.join(b, "boot", run)
        if not os.path.exists(os.path.join(pb, "metrics.json")):
            if os.path.exists(os.path.join(pa, "metrics.json")):
                notes.append("boot: no %s in new folder" % run)
            continue
        if not os.path.exists(os.path.join(pa, "metrics.json")):
            notes.append("boot: no %s in baseline" % run)
            continue
        x, y = (json.load(open(os.path.join(p, "metrics.json"))) for p in (pa, pb))
        print("== boot %s%s" % (run, "  (stats on: thread/memory counts only, timings are slowed)" if "stats" in run else ""))
        if not y.get("ok"):
            bad("boot %s: %s" % (run, y.get("error")))
        for k in BOOT_KEYS:
            u, v = x.get(k), y.get(k)
            if u is None and v is None:
                continue
            ratio = "%.2f" % (v / u) if isinstance(u, (int, float)) and isinstance(v, (int, float)) and u else ""
            print("  %-30s %10s %10s %s" % (k, u, v, ratio))
        for shot, rows in SHOTS.items():
            fa, fb = os.path.join(pa, "png", shot + ".png"), os.path.join(pb, "png", shot + ".png")
            if not os.path.exists(fa):
                continue
            if not os.path.exists(fb):
                bad("boot %s: no %s.png" % (run, shot))
                continue
            d = pnglite.diff(pnglite.thumb(fa), pnglite.thumb(fb), rows)
            print("  %-30s thumbnail difference %.1f (0 = same, > 10 = look)" % (shot + ".png", d))
            if d > 10:
                bad("boot %s: %s.png looks different (%.1f); compare %s and %s" % (run, shot, d, fa, fb))


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("base")
    ap.add_argument("new")
    ap.add_argument("--speed-limit", type=float, default=1.15)
    a = ap.parse_args()
    compare_tests(a.base, a.new)
    compare_bench(a.base, a.new, a.speed_limit)
    compare_boot(a.base, a.new)
    for n in notes:
        print("note: " + n)
    for p in problems:
        print("PROBLEM: " + p)
    print("compare: %d problem(s)" % len(problems))
    sys.exit(1 if problems else 0)


if __name__ == "__main__":
    main()
