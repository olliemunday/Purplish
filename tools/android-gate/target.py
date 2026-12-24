"""Where the program under test runs: an Android device through adb, or this machine (Linux)."""
import os
import shlex
import subprocess


class Target:
    def __init__(self, serial=None, su="2000", adb=None):
        self.serial, self.su = serial, su
        if serial:
            adb = adb or os.path.join(os.environ.get("ANDROID_HOME", ""), "platform-tools", "adb")
            if not os.path.exists(adb):
                adb = "adb"
            self.adb = [adb, "-s", serial]

    def argv(self, cmd):
        """The host command that runs the shell command `cmd` on the target."""
        if not self.serial:
            return ["sh", "-c", cmd]
        # Plain adb shell may not make sockets or FIFOs: su <uid> runs in the permissive su domain.
        if self.su:
            cmd = "su %s sh -c %s" % (self.su, shlex.quote(cmd))
        return self.adb + ["shell", cmd]

    def sh(self, cmd, timeout=60):
        return subprocess.run(self.argv(cmd), stdin=subprocess.DEVNULL, capture_output=True, text=True,
                              errors="replace", timeout=timeout).stdout

    def start(self, cmd):
        return subprocess.Popen(self.argv(cmd), stdin=subprocess.DEVNULL, stdout=subprocess.DEVNULL,
                                stderr=subprocess.STDOUT)

    def push(self, src, dst):
        """dst is a folder on the target."""
        if self.serial:
            subprocess.run(self.adb + ["push", src, dst + "/"], check=True, capture_output=True)
        else:
            subprocess.run(["cp", src, dst + "/"], check=True)

    def pull(self, src, dst):
        if self.serial:
            return subprocess.run(self.adb + ["pull", src, dst], capture_output=True).returncode == 0
        return subprocess.run(["cp", src, dst], capture_output=True).returncode == 0
