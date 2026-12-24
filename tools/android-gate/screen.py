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
    """The part `box` of a screenshot as a width x height picture (nearest pixel)."""
    w, h, ch, rows = picture_check.read_png(shot)
    x0, y0, x1, y1 = max(box[0], 0), max(box[1], 0), min(box[2], w), min(box[3], h)
    cols = [(x0 + (2 * x + 1) * (x1 - x0) // (2 * width)) * ch for x in range(width)]
    cut_rows = []
    for y in range(height):
        row = rows[y0 + (2 * y + 1) * (y1 - y0) // (2 * height)]
        line = bytearray(width * 3)
        for i, c in enumerate(cols):
            line[3 * i:3 * i + 3] = row[c:c + 3]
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
