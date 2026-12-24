#!/usr/bin/env python3
"""A scripted boot INSIDE the app (org.purplish.app), for tools/android-gate.sh: lock screen, unlock, Home, idle.
bootdrive.py's flow and idle windows, with the screen and the input through the app's API (appbridge.mjs) and the
CPU time of the whole app process from /proc/<pid>/stat (so threads that ended are counted).

  appboot.py --serial S --fw ios6.1.4-n41ap --gl on|off --out DIR --refs DIR [--api-port 7000]

The firmware and a fresh overlay must be in the app already (tools/android-device.sh firmware / overlay --app).
Home is checked against the reference picture BEFORE anything is measured. Writes <out>/{metrics.json,log,home.png,
lock.png,png/}. Exit status 0: Home was reached, is Home, and the idle window was measured.
"""
import argparse
import json
import os
import shutil
import subprocess
import sys
import time

sys.dont_write_bytecode = True
HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
sys.path.insert(0, os.path.dirname(HERE))
import picture_check  # noqa: E402


class Png:
    """What bootdrive.py takes from the baseline's pnglite module: a grey thumbnail, how lit, how different."""
    GH, GW = picture_check.GH, picture_check.GW

    @staticmethod
    def thumb(path):
        return [sum(c) // 3 for line in picture_check.cells(path) for c in line]

    @staticmethod
    def lit(t):
        return sum(1 for v in t if v > 12) / len(t)

    @classmethod
    def diff(cls, a, b, rows=None):
        r0, r1 = rows or (0, cls.GH)
        cells = range(r0 * cls.GW, r1 * cls.GW)
        return sum(abs(a[i] - b[i]) for i in cells) / len(cells)


sys.modules["pnglite"] = Png
import bootdrive  # noqa: E402

PKG = "org.purplish.app"


class AppBoot(bootdrive.Boot):
    def __init__(self, a):
        a.su, a.adb = "", None   # bootdrive.py's own target, not used here
        super().__init__(a)
        self.adb = [os.path.join(os.environ["ANDROID_HOME"], "platform-tools", "adb"), "-s", a.serial]
        self.pid, self.bridge = None, None

    def shell(self, cmd, timeout=60):
        return subprocess.run(self.adb + ["shell", cmd], stdin=subprocess.DEVNULL, capture_output=True, text=True,
                              errors="replace", timeout=timeout).stdout

    def app(self, cmd):
        """A shell command as the app's own user."""
        return self.shell("run-as %s sh -c '%s'" % (PKG, cmd))

    # --- in place of the shell boot's polling, pulling and live script
    def measure(self):
        """One sample of the whole process. /proc/uptime is for the shell, the process's files for the app's user."""
        n = len(self.samples)
        self.sample(self.shell("cat /proc/uptime; echo STAT $(run-as %s cat /proc/%d/stat); "
                               "run-as %s grep -E \"VmRSS|VmHWM|Threads\" /proc/%d/status"
                               % (PKG, self.pid, PKG, self.pid)))
        return len(self.samples) > n

    def tick(self, secs=1.0):
        end = time.time() + secs
        while True:
            if not self.measure():
                raise RuntimeError("the core's process is gone")
            self.frames = sorted((float(f.split("-")[2][:-5]), f) for f in os.listdir(self.local) if f.endswith("s.png"))
            if self.bridge.poll() is not None:
                raise RuntimeError("lost the API: " + self.bridge.stdout.read().strip()[-300:])
            if time.time() >= end:
                return
            time.sleep(min(1.0, max(0.0, end - time.time())))

    def thread_times(self):
        r = self.app("cd /proc/%d/task && grep . */comm */schedstat 2>/dev/null" % self.pid)
        names = dict(bootdrive.re.findall(r"^(\d+)/comm:(.*)$", r, bootdrive.re.M))
        return {tid: (names.get(tid, "?"), int(ns) / 1e9, int(runs))
                for tid, ns, runs in bootdrive.re.findall(r"^(\d+)/schedstat:(\d+) \d+ (\d+)$", r, bootdrive.re.M)}

    def send(self, line):
        self.bridge.stdin.write(line + "\n")
        self.bridge.stdin.flush()

    # --- the app
    def top(self):
        return self.shell("dumpsys activity activities | grep -m1 ResumedActivity").strip()[-120:]

    def start(self):
        a = self.a
        self.shell("am force-stop %s; input keyevent KEYCODE_WAKEUP; svc power stayon true" % PKG)
        self.app("rm -f files/api.token files/log/core.log")
        # -f: a new task. From API 33 the app asks to post notifications, and that dialog outlives a
        # force-stop in the old task, where a plain start would only bring it forward.
        self.shell("am start -f 0x10008000 -n %s/.MainActivity --ez start true --es fw %s --es gl %s" % (PKG, a.fw, a.gl))
        token = ""
        for _ in range(60):
            time.sleep(1)
            p = self.shell("pidof %s:core" % PKG).split()
            token = self.app("cat files/api.token 2>/dev/null").strip()
            if p and token:
                self.pid = int(p[0])
                break
        if not self.pid:
            raise RuntimeError("the app did not start its core (on top: %s)" % self.top())
        if "permissioncontroller" in self.top():
            self.shell("input keyevent KEYCODE_BACK")   # closes the question; grants nothing
        subprocess.run(self.adb + ["forward", "tcp:%d" % a.api_port, "tcp:7341"], check=True, capture_output=True)
        if not self.measure():
            raise RuntimeError("cannot read the core's CPU time")
        age = self.samples[-1]["t"]
        url = "ws://127.0.0.1:%d/?token=%s" % (a.api_port, token)
        for attempt in range(20):   # the API listens a moment after the token is written
            self.bridge = subprocess.Popen(["node", os.path.join(HERE, "appbridge.mjs"), url, self.local, str(age)],
                                           stdin=subprocess.PIPE, stdout=subprocess.PIPE, text=True)
            if self.bridge.stdout.readline().strip() == "connected":
                return
            self.bridge.wait()
            time.sleep(1)
        raise RuntimeError("cannot connect to the API")

    def stop(self):
        if self.bridge and self.bridge.poll() is None:
            self.bridge.stdin.close()
            try:
                self.bridge.wait(timeout=20)
            except subprocess.TimeoutExpired:
                self.bridge.kill()
        with open(os.path.join(self.a.out, "log"), "w") as f:
            f.write(self.app("cat files/log/core.log 2>/dev/null"))
        self.shell("am force-stop %s" % PKG)
        subprocess.run(self.adb + ["forward", "--remove", "tcp:%d" % self.a.api_port], capture_output=True)

    # --- the flow
    def keep(self, frame, name):
        path = os.path.join(self.a.out, name + ".png")
        shutil.copyfile(os.path.join(self.local, frame), path)
        return path

    def check(self, screen, frame):
        path = self.keep(frame, screen)
        return picture_check.compare(screen, path, os.path.join(
            self.a.refs, "ios6.1.4-n41ap-%s-gl-%s.txt" % (screen, self.a.gl)))

    def real_home(self):
        """Unlocked is not yet Home: a swipe too many opens the search page. Press Home until the picture is Home."""
        self.unlock()
        first = None
        for attempt in range(4):
            self.tick(3)
            ok, text = self.check("home", self.latest()[1])
            if ok:
                print("Home: " + text, flush=True)
                return self.latest()
            first = first or text
            if attempt < 3:
                self.send("button home")
        raise RuntimeError("not on Home (first look: %s; after pressing Home: %s)" % (first, text))

    def run(self):
        a = self.a
        os.makedirs(self.local, exist_ok=True)
        error, home = None, None
        try:
            self.start()
            self.wait_lock()
            self.tick(4)   # past the fade-in
            self.marks["lock_ok"], self.marks["lock_text"] = self.check("lock", self.latest()[1])
            print("lock: " + self.marks["lock_text"], flush=True)
            home = self.real_home()
            self.tick(10)
            self.idle("first", 30)
            ok, text = self.check("home", self.latest()[1])   # still there after the idle window
            if not ok and self.state(self.latest()[2]) != "black":
                raise RuntimeError("left Home during the idle window (%s)" % text)
            self.keep(home[1], "home")
        except (RuntimeError, subprocess.SubprocessError, OSError, TypeError) as e:
            error = str(e)
            print("ERROR " + error, flush=True)
        finally:
            self.stop()
        self.finish(home, error)
        return 1 if error else 0


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    for name in ("serial", "fw", "out", "refs"):
        ap.add_argument("--" + name, required=True)
    ap.add_argument("--gl", choices=["on", "off"], required=True)
    ap.add_argument("--api-port", type=int, default=7000)
    ap.add_argument("--lock-timeout", type=float, default=420)
    a = ap.parse_args()
    sys.exit(AppBoot(a).run())


if __name__ == "__main__":
    main()
