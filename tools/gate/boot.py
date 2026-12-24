#!/usr/bin/env python3
"""One scripted headless boot of ios6.1.4:n41ap: wake, unlock, Home, idle. Mac and Linux.

  boot.py <ios-user> <new out dir> --gl on|off [--stats]

Inputs react to what is on screen (periodic PNGs), so a slower build does not miss the swipe.
Without --stats: the timing and CPU numbers. With --stats (IOSUSER_STATS=1, which slows the guest): peak guest
threads and mapped pages. Env: FIRMWARE, SCRATCH, OVERLAY_BASE, NET (default off), LOCK_TIMEOUT (240 s),
SETTLE (10 s after Home before the idle window), IDLE (30 s).
"""
import argparse
import ctypes
import glob
import json
import os
import platform
import re
import shutil
import subprocess
import sys
import tempfile
import time

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import pnglite
import runner

SWIPE = "swipe 115 1039 600 1039 400"
LOCK_TIMEOUT = float(os.environ.get("LOCK_TIMEOUT", 240))
SETTLE = float(os.environ.get("SETTLE", 10))
IDLE = float(os.environ.get("IDLE", 30))


class Sampler:
    """Memory and host threads of one process."""

    def __init__(self, pid):
        self.pid = pid
        self.mac = platform.system() == "Darwin"
        self.peak = {}
        if self.mac:
            self.lib = ctypes.CDLL("/usr/lib/libproc.dylib", use_errno=True)

    def read(self):
        m = {}
        try:
            if self.mac:
                ru = (ctypes.c_uint64 * 64)()   # rusage_info_v4: uuid[16] then uint64 fields
                if self.lib.proc_pid_rusage(self.pid, 4, ctypes.byref(ru)) == 0:
                    f = ru[2:]
                    m["rss_mb"] = f[6] / 1048576.0
                    m["footprint_mb"] = f[7] / 1048576.0
                    m["footprint_peak_mb"] = f[28] / 1048576.0
                ti = (ctypes.c_uint8 * 96)()     # proc_taskinfo; pti_threadnum at byte 84
                if self.lib.proc_pidinfo(self.pid, 4, ctypes.c_uint64(0), ti, 96) == 96:
                    m["host_threads"] = ctypes.c_int32.from_buffer(ti, 84).value
            else:
                st = dict(l.split(":", 1) for l in open("/proc/%d/status" % self.pid) if ":" in l)
                m["rss_mb"] = int(st["VmRSS"].split()[0]) / 1024.0
                m["rss_peak_kernel_mb"] = int(st["VmHWM"].split()[0]) / 1024.0
                m["host_threads"] = int(st["Threads"])
        except (OSError, KeyError, ValueError):
            pass
        for k, v in m.items():
            self.peak[k] = max(v, self.peak.get(k, 0))
        return m


def state_of(t):
    lit = pnglite.lit(t)
    return "black" if lit < 0.05 else "lock" if lit < 0.85 else "full"


class Frames:
    def __init__(self, d):
        self.d, self.seen, self.cache = d, None, {}

    def all(self):
        out = []
        for p in glob.glob(os.path.join(self.d, "frame-*.png")):
            out.append((float(re.search(r"-(\d+\.\d)s\.png$", p).group(1)), p))
        return sorted(out)

    def thumb(self, p):
        if p not in self.cache:
            self.cache[p] = pnglite.thumb(p)   # raises while the file is being written
        return self.cache[p]

    def latest(self):
        for t, p in reversed(self.all()[-2:]):
            try:
                return t, p, self.thumb(p)
            except Exception:
                continue
        return None


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("binary")
    ap.add_argument("out")
    ap.add_argument("--gl", choices=["on", "off"], required=True)
    ap.add_argument("--stats", action="store_true")
    a = ap.parse_args()
    binary, out = os.path.abspath(a.binary), os.path.abspath(a.out)
    if os.path.exists(os.path.join(out, "metrics.json")):
        sys.exit("boot: " + out + " already has results")
    pngs = os.path.join(out, "png")
    os.makedirs(pngs, exist_ok=True)
    root, dt = runner.firmware()
    base = os.environ.get("OVERLAY_BASE", os.path.join(runner.INPUTS, "overlay-base-n41ap614"))
    scratch = runner.scratch_root(out)
    tmp = tempfile.mkdtemp(prefix="boot-", dir=scratch)
    overlay = os.path.join(tmp, "overlay")
    cp = ["cp", "-Rp"] if platform.system() == "Darwin" else ["cp", "-a"]
    subprocess.run(cp + [base, overlay], check=True)
    live = os.path.join(out, "live")
    open(live, "w").close()
    log_path = os.path.join(out, "log")

    env = runner.env_for({"IOSUSER_SCRIPT_LIVE": live})
    if a.stats:
        env["IOSUSER_STATS"] = "1"
    cmd = [binary, "--root", root, "--overlay", overlay, "--devicetree", dt, "--profile", runner.PROFILE,
           "--net", os.environ.get("NET", "off"), "--gl", a.gl, "--headless", "--png-dir", pngs, "--png-every", "1",
           "--seconds", str(int(LOCK_TIMEOUT + SETTLE + IDLE + 90)), "/sbin/launchd"]
    hosts = [runner.host_state()]
    log = open(log_path, "wb")
    t0 = time.time()
    proc = subprocess.Popen(cmd, stdin=subprocess.DEVNULL, stdout=log, stderr=subprocess.STDOUT, env=env)
    sampler = Sampler(proc.pid)
    frames = Frames(pngs)
    marks = {}
    last_host = [t0]

    def send(line):
        with open(live, "a") as f:
            f.write(line + "\n")

    def tick(secs=1.0):
        end = time.time() + secs
        while True:
            sampler.read()
            if time.time() - last_host[0] > 10:
                last_host[0] = time.time()
                hosts.append(runner.host_state())
            if proc.poll() is not None:
                raise RuntimeError("emulator exited early with %s" % proc.returncode)
            if time.time() >= end:
                return
            time.sleep(min(0.5, max(0.0, end - time.time())))

    error = None
    retries = 0
    try:
        # 1. lock screen
        nudge = 30.0
        while True:
            tick()
            f = frames.latest()
            if f and state_of(f[2]) == "lock":
                marks["lock_s"] = f[0]
                shutil.copy(f[1], os.path.join(pngs, "lock.png"))
                break
            el = time.time() - t0
            if el > LOCK_TIMEOUT:
                raise RuntimeError("no lock screen after %d s" % LOCK_TIMEOUT)
            if el > nudge and (not f or state_of(f[2]) == "black"):
                send("button home")
                nudge = el + 10
        send("cpu lock")
        # 2. unlock
        tick(4)
        while True:
            send("button home")
            tick(2)
            send(SWIPE)
            got, prev = False, None
            for _ in range(20):
                tick()
                f = frames.latest()
                if f and state_of(f[2]) == "full":
                    if prev is not None and pnglite.diff(prev, f[2], (3, pnglite.GH)) < 2:
                        got = True
                        break
                    prev = f[2]
            if got:
                break
            retries += 1
            if retries >= 5:
                raise RuntimeError("could not unlock")
        send("cpu home")
        # 3. idle window
        tick(SETTLE)
        marks["at_idle_start"] = sampler.read()
        send("cpu idle0")
        tick(IDLE)
        send("cpu idle1")
        marks["at_idle_end"] = sampler.read()
        send("png home")
        tick(2)
        send("quit")
        proc.wait(timeout=60)
    except (RuntimeError, subprocess.TimeoutExpired) as e:
        error = str(e)
        if proc.poll() is None:
            proc.kill()   # our own child
    finally:
        if proc.poll() is None:
            proc.kill()
        proc.wait()
        log.close()
    hosts.append(runner.host_state())

    text = open(log_path, errors="replace").read()
    m = {"gl": a.gl, "stats": a.stats, "ok": error is None, "error": error, "exit": proc.returncode,
         "host_state": "NOISY" if runner.noisy(*hosts) else "CLEAN",
         "other_cpu_pct_max": round(max(h[1] for h in hosts)), "other_emulators": sorted({e for h in hosts for e in h[0]}),
         "cpus": os.cpu_count(), "unlock_retries": retries, "lock_s": marks.get("lock_s")}
    g = re.search(r"first frame presented at ([\d.]+) s \(cpu ([\d.]+) s\)", text)
    if g:
        m["first_frame_s"], m["first_frame_cpu_s"] = float(g.group(1)), float(g.group(2))
    cpu = {n: (float(w), float(c)) for n, w, c in re.findall(r"\[glue\] cpu (\w+): ([\d.]+) s wall, ([\d.]+) s cpu", text)}
    if "lock" in cpu:
        m["lock_cpu_s"] = cpu["lock"][1]
    if "home" in cpu:
        m["home_detected_s"], m["home_cpu_s"] = cpu["home"]
    if "idle0" in cpu and "idle1" in cpu:
        (w0, c0), (w1, c1) = cpu["idle0"], cpu["idle1"]
        m["idle_window_s"] = round(w1 - w0, 1)
        m["idle_cpu_pct_of_core"] = round(100 * (c1 - c0) / (w1 - w0), 1)
    sw = re.findall(r"\[glue\] ([\d.]+) s script: swipe", text)
    if sw:
        m["swipe_s"] = float(sw[-1])
    home_png = os.path.join(pngs, "home.png")
    if os.path.exists(home_png):
        final = pnglite.thumb(home_png)
        m["screen_at_idle_end"] = state_of(final)
        for t, p in frames.all():
            try:
                if sw and t >= float(sw[-1]) and pnglite.diff(final, frames.thumb(p), (3, pnglite.GH)) < 6:
                    m["home_s"] = t   # first 1 Hz frame that shows the final Home screen
                    m["unlock_to_home_s"] = round(t - float(sw[-1]), 1)
                    break
            except Exception:
                pass
    q = re.search(r"^ios-user: script quit after ([\d.]+) s wall, ([\d.]+) s cpu .*?(\d+) frames .*?(\d+) tasks, "
                  r"(\d+) threads \((\d+) tasks, (\d+) threads created\)", text, re.M)
    if q:
        m.update(total_wall_s=float(q.group(1)), total_cpu_s=float(q.group(2)), frames=int(q.group(3)),
                 guest_tasks_end=int(q.group(4)), guest_threads_end=int(q.group(5)),
                 guest_tasks_created=int(q.group(6)), guest_threads_created=int(q.group(7)))
    st = re.findall(r"^\[stats\] tick .*$", text, re.M)
    if st:
        vals = [dict(re.findall(r"(\w+)=([\d.]+)", l)) for l in st]
        m["guest_threads_peak"] = max(int(v["threads_peak"]) for v in vals)
        m["guest_mapped_mb_peak"] = round(max(int(v["guest_mapped_4k"]) for v in vals) * 4 / 1024.0)
    for key in ("at_idle_start", "at_idle_end"):
        for k, v in (marks.get(key) or {}).items():
            m[k + "_" + key[3:]] = round(v, 1)
    for k, v in sampler.peak.items():
        m[k + "_max_sampled"] = round(v, 1)
    with open(os.path.join(out, "metrics.json"), "w") as f:
        json.dump(m, f, indent=1, sort_keys=True)
    # keep the checkpoints and a few frames, drop the rest of the 1 Hz frames
    keep = [p for _, p in frames.all()]
    for p in keep[:]:
        t = float(re.search(r"-(\d+\.\d)s\.png$", p).group(1))
        if t in (m.get("lock_s"), m.get("home_s")):
            keep.remove(p)
    for p in keep:
        os.remove(p)
    runner.remove_tree(tmp)
    print(json.dumps(m, sort_keys=True))
    sys.exit(0 if error is None else 1)


if __name__ == "__main__":
    main()
