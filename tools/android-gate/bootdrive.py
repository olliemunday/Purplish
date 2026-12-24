#!/usr/bin/env python3
"""A scripted headless boot of iOS 6 on an iPhone 5 profile: lock screen, unlock, Home, idle, and with --tour two
apps. The same flow and the same sampling on an Android device (--serial) and on Linux (no --serial), so that the
numbers can be compared. Inputs react to what is on screen (a PNG a second), so a slow build does not miss them.

  bootdrive.py --work DIR --bin FILE --firmware DIR --overlay DIR --gl on|off --out DIR --pnglite DIR [...]

--work, --bin, --firmware and --overlay are paths on the target; --out and --pnglite are on this machine.
--pnglite: the folder of the Linux baseline's pnglite.py. The overlay must already be past Setup.
Writes <out>/{metrics.json,log,home.png,lock.png,settings.png,calendar.png,png/}. Exit status 1 if it did not get
where it was going.
"""
import argparse
import json
import os
import re
import subprocess
import sys
import time

sys.dont_write_bytecode = True
HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
from target import Target  # noqa: E402

SWIPE = "swipe 115 1039 600 1039 400"   # 640x1136
APPS = (("settings", 91, 827), ("calendar", 243, 125))
TICKS = 100.0   # USER_HZ on arm64 Linux and Android


def parse_args():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--serial", help="adb device; without it the boot runs on this machine")
    ap.add_argument("--adb")
    ap.add_argument("--su", default="2000", help="run as `su <uid>` on the device; empty: plain shell")
    for name in ("work", "bin", "firmware", "overlay", "out", "pnglite"):
        ap.add_argument("--" + name, required=True)
    ap.add_argument("--gl", choices=["on", "off"], required=True)
    ap.add_argument("--name", default="boot")
    ap.add_argument("--env", action="append", default=[], metavar="K=V", help="passed to boot.sh")
    ap.add_argument("--idle", type=float, default=30, help="seconds of each idle window; 0: none (profiling)")
    ap.add_argument("--late", action="store_true", help="a second idle window a minute after the first")
    ap.add_argument("--tour", action="store_true", help="open Settings and Calendar")
    ap.add_argument("--lock-timeout", type=float, default=420)
    ap.add_argument("--seconds", type=int, default=900, help="the program's own time limit")
    return ap.parse_args()


class Boot:
    def __init__(self, a):
        import pnglite
        self.png = pnglite
        self.a = a
        self.t = Target(a.serial, a.su, a.adb)
        self.local = a.out + "/png"
        self.frames, self.thumbs, self.seen = [], {}, set()
        self.samples, self.marks, self.threads = [], {}, {}
        self.ticks = 0

    # --- the screen
    def state(self, th):
        lit = self.png.lit(th)
        return "black" if lit < 0.05 else "lock" if lit < 0.85 else "full"

    def diff(self, x, y):
        return self.png.diff(x, y, (3, self.png.GH))   # without the status bar

    def thumb(self, n):
        if n not in self.thumbs:
            self.thumbs[n] = self.png.thumb(os.path.join(self.local, n))
        return self.thumbs[n]

    def latest(self):
        for t, n in reversed(self.frames[-2:]):
            try:
                return t, n, self.thumb(n)
            except Exception:
                continue
        return None

    # --- sampling
    def poll_command(self):
        w, n = self.a.work, self.a.name
        maps = "echo MAPS $(wc -l < /proc/$p/maps); " if self.ticks % 10 == 0 else ""
        return ("ls %s/png.%s 2>/dev/null; echo ==; p=$(cat %s/pid.%s 2>/dev/null); [ -n \"$p\" ] || exit 0; "
                "cat /proc/uptime; echo STAT $(cat /proc/$p/stat); grep -E 'VmRSS|VmHWM|Threads' /proc/$p/status; %s"
                % (w, n, w, n, maps))

    def sample(self, text):
        up = re.search(r"^([\d.]+) [\d.]+$", text, re.M)
        st = re.search(r"STAT \d+ \(.*\) (.*)", text)
        if not up or not st:
            return
        f = st[1].split()
        m = {"t": round(float(up[1]) - int(f[19]) / TICKS, 2), "cpu_s": (int(f[11]) + int(f[12])) / TICKS,
             "sys_s": int(f[12]) / TICKS}
        for k, key, div in (("VmRSS", "rss_mb", 1024), ("VmHWM", "hwm_mb", 1024), ("Threads", "threads", 1)):
            x = re.search(k + r":\s+(\d+)", text)
            if x:
                m[key] = round(int(x[1]) / div, 1)
        x = re.search(r"MAPS (\d+)", text)
        if x:
            m["maps"] = int(x[1])
        self.samples.append(m)

    def thread_times(self):
        """{tid: (name, cpu seconds, times scheduled in)} of the program now (/proc/<tid>/schedstat: ns, not ticks)."""
        w, n = self.a.work, self.a.name
        r = self.t.sh("p=$(cat %s/pid.%s); cd /proc/$p/task && grep . */comm */schedstat 2>/dev/null" % (w, n))
        names = dict(re.findall(r"^(\d+)/comm:(.*)$", r, re.M))
        return {tid: (names.get(tid, "?"), int(ns) / 1e9, int(runs))
                for tid, ns, runs in re.findall(r"^(\d+)/schedstat:(\d+) \d+ (\d+)$", r, re.M)}

    def pull_frames(self, names, final=False):
        names = sorted((n for n in names if re.match(r"frame-\d+-[\d.]+s\.png$", n)),
                       key=lambda n: float(n.split("-")[2][:-5]))
        for n in names:
            have = any(n == f[1] for f in self.frames)
            # The newest may still be being written: take it once it has been there for a tick.
            if have or (not final and n == names[-1] and n not in self.seen):
                continue
            if self.t.pull("%s/png.%s/%s" % (self.a.work, self.a.name, n), os.path.join(self.local, n)):
                self.frames.append((float(n.split("-")[2][:-5]), n))
        self.frames.sort()
        self.seen.update(names)

    def tick(self, secs=1.0):
        end = time.time() + secs
        while True:
            names, _, stats = self.t.sh(self.poll_command()).partition("==")
            self.ticks += 1
            self.sample(stats)
            self.pull_frames(names.split())
            if self.proc.poll() is not None:
                raise RuntimeError("the emulator exited early")
            if time.time() >= end:
                return
            time.sleep(min(1.0, max(0.0, end - time.time())))

    def send(self, line):
        self.t.sh("echo '%s' >> %s/live.%s" % (line, self.a.work, self.a.name))

    # --- the flow
    def wait_lock(self):
        t0, nudge = time.time(), 30.0
        while True:
            self.tick()
            f = self.latest()
            if f and self.state(f[2]) == "lock":
                return f
            el = time.time() - t0
            if el > self.a.lock_timeout:
                raise RuntimeError("no lock screen after %d s" % self.a.lock_timeout)
            if el > nudge and (not f or self.state(f[2]) == "black"):
                self.send("button home")
                nudge = el + 10

    def unlock(self):
        for _ in range(5):
            self.send("button home")
            self.tick(2)
            self.send(SWIPE)
            prev = None
            for _ in range(20):
                self.tick()
                f = self.latest()
                if f and self.state(f[2]) == "full":
                    if prev is not None and self.diff(prev, f[2]) < 2:
                        return f
                    prev = f[2]
        raise RuntimeError("could not unlock")

    def idle(self, label, seconds):
        a, s0 = self.thread_times(), self.samples[-1]
        self.tick(seconds)
        b, s1 = self.thread_times(), self.samples[-1]
        wall = s1["t"] - s0["t"]
        by_name, total = {}, [0.0, 0]
        for tid, (comm, cpu, runs) in b.items():
            old = a.get(tid, (comm, 0.0, 0))
            c = by_name.setdefault(comm, [0.0, 0])
            c[0] += cpu - old[1]
            c[1] += runs - old[2]
            total[0] += cpu - old[1]
            total[1] += runs - old[2]
        top = sorted(((round(100 * v[0] / wall, 2), k, round(v[1] / wall, 1)) for k, v in by_name.items() if v[0] > 0),
                     reverse=True)
        self.threads[label] = {"from_s": s0["t"], "to_s": s1["t"],
                               "cpu_pct": round(100 * (s1["cpu_s"] - s0["cpu_s"]) / wall, 1),
                               "threads_cpu_pct": round(100 * total[0] / wall, 1), "wakes_per_s": round(total[1] / wall),
                               "us_per_wake": round(1e6 * total[0] / max(total[1], 1), 1),
                               "by_name_pct_and_wakes_per_s": top[:20],
                               "born": len(set(b) - set(a)), "died": len(set(a) - set(b))}
        w = self.threads[label]
        print("idle %s: %.1f%% of a core, %d wakes/s, %.0f us a wake (%.0f to %.0f s)"
              % (label, w["cpu_pct"], w["wakes_per_s"], w["us_per_wake"], s0["t"], s1["t"]), flush=True)

    def open_app(self, name, x, y, home):
        self.send("tap %d %d" % (x, y))
        t0, last, since = time.time(), None, 0.0
        while time.time() - t0 < 120:
            self.tick()
            f = self.latest()
            if not f or self.diff(f[2], home) < 10:
                continue
            if last is None or self.diff(f[2], last) >= 2:
                last, since = f[2], time.time()
            elif time.time() - since >= 8:
                break
        f = self.latest()
        if not f or self.diff(f[2], home) < 10:
            raise RuntimeError("%s did not open" % name)
        subprocess.run(["cp", os.path.join(self.local, f[1]), os.path.join(self.a.out, name + ".png")], check=True)
        print("%s: shown after %.0f s" % (name, since - t0), flush=True)
        self.marks[name + "_s"] = round(since - t0, 1)
        self.send("button home")
        for _ in range(60):
            self.tick()
            f = self.latest()
            if f and self.diff(f[2], home) < 3:
                return
        raise RuntimeError("did not get back to Home from " + name)

    def cpu_at(self, t, key="cpu_s"):
        """CPU seconds the program had used t seconds after it started (between the samples around t)."""
        prev = {"t": 0.0, key: 0.0}
        for s in self.samples:
            if s["t"] >= t:
                span = s["t"] - prev["t"]
                return round(prev[key] + (s[key] - prev[key]) * ((t - prev["t"]) / span if span else 1), 1)
            prev = s
        return None

    def run(self):
        a = self.a
        os.makedirs(self.local, exist_ok=True)
        for f in os.listdir(self.local):
            os.unlink(os.path.join(self.local, f))
        self.t.sh("mkdir -p %s && chmod 777 %s; rm -rf %s/pid.%s %s/png.%s" % (a.work, a.work, a.work, a.name, a.work, a.name))
        self.t.push(os.path.join(HERE, "boot.sh"), a.work)
        quoted = " ".join("'%s'" % x for x in [a.bin, a.firmware, a.overlay, a.name, a.gl, str(a.seconds)] + a.env)
        self.proc = self.t.start("sh %s/boot.sh %s %s" % (a.work, a.work, quoted))
        error, home = None, None
        try:
            self.wait_lock()
            lock_frame = self.frames[-1][1]
            subprocess.run(["cp", os.path.join(self.local, lock_frame), os.path.join(a.out, "lock.png")], check=True)
            self.tick(4)
            home = self.unlock()
            print("Home", flush=True)
            subprocess.run(["cp", os.path.join(self.local, home[1]), os.path.join(a.out, "home.png")], check=True)
            if a.idle:
                self.tick(10)
                self.idle("first", a.idle)
            if a.idle and a.late:
                self.tick(25)
                self.idle("late", a.idle)
            if a.tour:
                f = self.latest()
                if not f or self.diff(f[2], home[2]) >= 3:
                    self.unlock()   # the screen has gone to sleep
                for app in APPS:
                    self.open_app(app[0], app[1], app[2], home[2])
        except (RuntimeError, subprocess.TimeoutExpired) as e:
            error = str(e)
            print("ERROR " + error, flush=True)
        finally:
            if self.proc.poll() is None:
                self.send("quit")
                try:
                    self.proc.wait(timeout=90)
                except subprocess.TimeoutExpired:
                    self.t.sh("kill $(cat %s/pid.%s)" % (a.work, a.name))   # our own boot
                    self.proc.wait(timeout=60)
        self.pull_frames(self.t.sh("ls %s/png.%s" % (a.work, a.name)).split(), final=True)
        self.t.pull("%s/log.%s" % (a.work, a.name), os.path.join(a.out, "log"))
        self.finish(home, error)
        return 1 if error else 0

    def finish(self, home, error):
        m = self.marks
        for t, n in self.frames:
            try:
                th = self.thumb(n)
            except Exception:
                continue
            if "lock_s" not in m and self.state(th) == "lock":
                m["lock_s"] = t
            if home and "home_s" not in m and self.state(th) == "full" and self.diff(th, home[2]) < 2:
                m["home_s"] = t
        for k in ("lock", "home"):
            if k + "_s" in m:
                m[k + "_cpu_s"] = self.cpu_at(m[k + "_s"])
                m[k + "_sys_s"] = self.cpu_at(m[k + "_s"], "sys_s")
        try:
            log = open(os.path.join(self.a.out, "log"), errors="replace").read()
        except OSError:
            log = ""
        g = re.search(r"first frame presented at ([\d.]+) s \(cpu ([\d.]+) s\)", log)
        if g:
            m["first_frame_s"], m["first_frame_cpu_s"] = float(g[1]), float(g[2])
        for k in ("rss_mb", "hwm_mb", "threads", "maps"):
            m["peak_" + k] = max((s.get(k, 0) for s in self.samples), default=0)
        json.dump({"marks": m, "idle": self.threads, "samples": self.samples, "error": error},
                  open(os.path.join(self.a.out, "metrics.json"), "w"), indent=1)
        print(json.dumps(m), flush=True)


def main():
    a = parse_args()
    sys.path.insert(0, a.pnglite)
    sys.exit(Boot(a).run())


if __name__ == "__main__":
    main()
