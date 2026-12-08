# Internal check (not shipped: contains S01 pixels): the model rendered orthographically at the scale of an S01
# drawing crop, with the drawing's lines laid over it in red.
#   Blender -b --factory-startup --python ip4_check.py -- <view> <crop.png> <out.png> [x_l x_r y_t y_b]
# view: front | rear | left | right | top | bottom. The four numbers are the body's extent in crop pixels
# (found automatically for the front and rear views).
import bpy, sys, os, json
import numpy as np
BUILD_DIR = os.path.dirname(os.path.abspath(__file__))
for _n in ("lib", "geo", "mats", "marks", "scene", "render", "export", "final"):
    _p = os.path.join(BUILD_DIR, "ip4_%s.py" % _n)
    exec(compile(open(_p).read(), _p, "exec"), globals())
argv = sys.argv[sys.argv.index("--") + 1:]
view, crop, outp = argv[0], argv[1], argv[2]
cname = argv[3] if len(argv) > 3 and not argv[3].lstrip("-").replace(".", "").isdigit() else "iphone4_white"
nums = [float(v) for v in argv[3:] if v.replace(".", "").isdigit()]

a = _load_px(crop)[::-1]                       # rows top-down
g = a[:, :, :3].mean(axis=2)
h, w = g.shape
dark = g < 0.6
if len(nums) >= 4:
    x_l, x_r, y_t, y_b = nums[:4]
    # snap each guess to the outermost long line within +-30 px
    def snap(guess, axis, lo, hi, outer_low):
        v = dark[int(lo):int(hi)].mean(axis=0) if axis == 0 else dark[:, int(lo):int(hi)].mean(axis=1)
        rng = [i for i in range(int(guess) - 30, int(guess) + 31) if 0 <= i < len(v) and v[i] > 0.7]
        if not rng: return guess
        return float(min(rng) if outer_low else max(rng))
    ya, yb = y_t + 0.3 * (y_b - y_t), y_t + 0.7 * (y_b - y_t)
    xa, xb = x_l + 0.3 * (x_r - x_l), x_l + 0.7 * (x_r - x_l)
    x_l = snap(x_l, 0, ya, yb, True); x_r = snap(x_r, 0, ya, yb, False)
    y_t = snap(y_t, 1, xa, xb, True); y_b = snap(y_b, 1, xa, xb, False)
else:
    # find the body by its known size: pairs of long lines the right distance apart, strongest pair wins
    e0 = {"front": (W, H), "rear": (W, H), "left": (D, H), "right": (D, H), "top": (W, D), "bottom": (W, D)}[view]
    sc0 = 26.62; BW, BH = e0[0] * sc0, e0[1] * sc0
    def best_pair(v, dist):
        idx = np.where(v > 0.5)[0]; best = None
        for i in idx:
            for j in idx:
                if abs((j - i) - dist) < 4:
                    q = v[i] + v[j] - 0.01 * abs((j - i) - dist)
                    if best is None or q > best[0]: best = (q, float(i), float(j))
        return best
    found = None
    for y0 in range(0, max(1, h - int(BH)), 20):
        bp = best_pair(dark[y0 + int(BH * 0.3): y0 + int(BH * 0.7)].mean(axis=0), BW)
        if not bp: continue
        bq = best_pair(dark[:, int(bp[1] + BW * 0.3): int(bp[1] + BW * 0.7)].mean(axis=1), BH)
        if bq and (found is None or bp[0] + bq[0] > found[0]): found = (bp[0] + bq[0], bp[1], bp[2], bq[1], bq[2])
    x_l, x_r, y_t, y_b = found[1:]
ext = {"front": (W, H), "rear": (W, H), "left": (D, H), "right": (D, H), "top": (W, D), "bottom": (W, D)}[view]
scale = ((x_r - x_l) / ext[0] + (y_b - y_t) / ext[1]) / 2
print("BODY px", x_l, x_r, y_t, y_b, "px/mm x %.3f y %.3f" % ((x_r - x_l) / ext[0], (y_b - y_t) / ext[1]))

clear_default_scene(); setup_cycles(32); setup_world()
assemble("4", None, 0)
K = 2                                           # render at 1/K of the crop resolution
rw, rh = w // K, h // K
dx = (w / 2 - (x_l + x_r) / 2) / scale * MM     # image-right offset of the camera target, units
dy = (h / 2 - (y_t + y_b) / 2) / scale * MM     # image-down offset
V = {"front": ((dx, 0, -dy), (0, -1, 0), (0, 0, 1)), "rear": ((-dx, 0, -dy), (0, 1, 0), (0, 0, 1)),
     "left": ((0, -dx, -dy), (-1, 0, 0), (0, 0, 1)),        # S01 volume side: front glass faces right
     "right": ((0, dx, -dy), (1, 0, 0), (0, 0, 1)),         # S01 SIM side: front glass faces left
     "top": ((dx, -dy, 0), (0, 0, 1), (0, 1, 0)),             # third angle: front glass toward the bottom of the image
     "bottom": ((dx, dy, 0), (0, 0, -1), (0, -1, 0))}[view]  # front glass toward the top of the image
tmp = outp + ".render.png"
shot(tmp, V[0], V[1], up=V[2], ortho=max(w, h) / scale * MM, res=(rw, rh), only=cname, samples=32, exposure=0.0)
r = _load_px(tmp)[::-1][:, :, :3]
dg = g[:rh * K, :rw * K].reshape(rh, K, rw, K).mean(axis=(1, 3))
line = np.clip((0.85 - dg) / 0.5, 0, 1)[:, :, None]
base = 0.55 + 0.45 * r                          # faded render
o = base * (1 - line) + np.array([0.9, 0.0, 0.0]) * line
out = np.ones((rh, rw, 4), dtype=np.float32); out[:, :, :3] = o
_save_px(out[::-1].copy(), outp)
os.remove(tmp)
print("CHECK", outp, "scale px/mm %.3f" % scale)
