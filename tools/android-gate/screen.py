"""The guest's picture as the Android screen shows it (screencap), not as the API sends it. For appboot.py.

The app shows the guest in a SurfaceView that fills the guest's shape (plat/android/app.h). Its place is read with
uiautomator, the screenshot is cut to it and brought to 640x1136, and picture_check.py judges it as any Home picture.
"""
import os
import re
import subprocess

import picture_check

NODE = re.compile(r'class="android\.view\.SurfaceView" package="org\.purplish\.app".*?bounds="\[(\d+),(\d+)\]\[(\d+),(\d+)\]"')


def surface_bounds(boot):
    """(x0, y0, x1, y1) of the app's SurfaceView on the screen, or None if there is none."""
    xml = boot.shell("uiautomator dump /data/local/tmp/purplish-ui.xml >/dev/null 2>&1; "
                     "cat /data/local/tmp/purplish-ui.xml; rm -f /data/local/tmp/purplish-ui.xml")
    m = NODE.search(xml)
    return tuple(int(v) for v in m.groups()) if m else None


def capture(boot, path):
    with open(path, "wb") as f:
        subprocess.run(boot.adb + ["exec-out", "screencap", "-p"], stdout=f, check=True, timeout=60)


def cut(shot, box, out, width=640, height=1136):
    """The part `box` of a screenshot as a width x height picture (bilinear)."""
    w, h, ch, rows = picture_check.read_png(shot)
    x0, y0, x1, y1 = max(box[0], 0), max(box[1], 0), min(box[2], w), min(box[3], h)

    def along(i, n, lo, hi):   # where pixel i of n lies in [lo, hi): two neighbours and the second one's weight /256
        p = max((i + 0.5) * (hi - lo) / n - 0.5, 0.0)
        a = min(int(p), hi - lo - 1)
        return lo + a, lo + min(a + 1, hi - lo - 1), int((p - a) * 256)

    cols = [along(x, width, x0, x1) for x in range(width)]
    cut_rows = []
    for y in range(height):
        ya, yb, fy = along(y, height, y0, y1)
        top, bottom, line = rows[ya], rows[yb], bytearray(width * 3)
        for x, (a, b, f) in enumerate(cols):
            a, b = a * ch, b * ch
            for c in range(3):
                u = top[a + c] * (256 - f) + top[b + c] * f
                v = bottom[a + c] * (256 - f) + bottom[b + c] * f
                line[3 * x + c] = (u * (256 - fy) + v * fy + 32768) >> 16
        cut_rows.append(line)
    picture_check.write_png(out, width, height, 3, cut_rows)


def check_home(boot, out, ref):
    """-> None if the app shows no SurfaceView, else (ok, what picture_check says)."""
    box = surface_bounds(boot)
    if not box:
        return None
    shot, part = os.path.join(out, "screencap.png"), os.path.join(out, "screen.png")
    capture(boot, shot)
    cut(shot, box, part)
    ok, text = picture_check.compare("home", part, ref)
    return ok, "%s; SurfaceView %dx%d" % (text, box[2] - box[0], box[3] - box[1])
