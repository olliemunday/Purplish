# Builds ipodtouch1g.blend + ipodtouch1g.usdz from scratch: iPod touch 1st gen, A1213 (2007).
# Run: blender -b --factory-startup --python build.py [-- outdir]        (outdir defaults to the folder above scripts/)
# Reads logos/ beside this script and ../../iphone3g/iphone3g.blend (the Home button).
# Outlines, edge profile, corner curves and feature positions are numbers measured from Apple's dimensional drawing
# (the drawing is not read by this script and not shipped); the back artwork positions come from a perspective-corrected
# photo. No photo textures.
# App conventions (same as ipodtouch2g / iphone3g): Z-up, screen faces -Y, 1 unit = 23.70 mm, body centre at the origin,
# node names display / screen_glass / home_button / lock_button, display UV 0..1 (u along +X, v along +Z), each part's
# origin at its own centre, exported triangulated. No volume keys, no speaker grille on this model.
# All geometry is written in mm (x right seen from the front, z up, "d" = depth in mm behind the front plane) and
# scaled to app units at the end.
#
# How the shell is made: one surface S(s, v), s = distance round the outline, v = distance along the edge profile
# (glass edge -> front lip -> chamfer -> frame side -> parting groove -> curved steel shell -> flat back). It is
# triangulated in (s, v) with every region boundary (antenna window, bottom tongue, port openings) as a constraint
# edge, so there are no booleans and every vertex and normal comes from the exact surface.
import bpy, bmesh, math, os, re, sys
from mathutils import Vector
from mathutils.geometry import delaunay_2d_cdt

HERE = os.path.dirname(os.path.abspath(__file__))
OUT = os.path.abspath(sys.argv[sys.argv.index("--") + 1]) if "--" in sys.argv else os.path.dirname(HERE)
NAME = "ipodtouch1g"
MM_PER_UNIT = 23.70
CAP_TEXT = "8GB"                       # engraved capacity (8, 16 and 32 GB units differ only in this)

# ---- dimensions (mm) -------------------------------------------------------------------------------------------
W, H, D = 61.8, 110.0, 8.0             # body
a, b = W / 2, H / 2
CX, CZ = 20.21, 44.31                  # corner curves of every outline start here (10.7 from the body edges)
# outlines: (corner extent from (CX, CZ), superellipse exponent). Continuous curvature, fitted to the drawing.
OUT_O = (a - CX, 2.57)                 # outer silhouette                  x 30.90, z 55.00
OUT_F = (8.20, 2.57)                   # front face of the frame            x 28.41, z 52.51
OUT_G = (8.10, 2.65)                   # edge of the black glass            x 28.31, z 52.41
OUT_I = (2.54, 3.35)                   # edge of the flat part of the back  x 22.75, z 46.85
D_CHAM = 0.92                          # chamfer depth (front face to the widest line)
D_GRV0, D_GRV1, GRV_IN = 2.26, 2.36, 0.10        # parting line between frame and steel shell: a fine V groove
E_FLAT = a - (CX + OUT_I[0])           # inset at which the back turns flat (8.15)
# shell edge profile, depth D_GRV1 -> D over inset 0 -> E_FLAT: quintic Bezier in (inset / E_FLAT, depth fraction),
# vertical at the parting line, zero curvature where it meets the flat back (fit rms 0.02 mm, worst 0.05 mm)
PROFILE = [(0, 0), (0, 0.4211), (0.1847, 0.9999), (1 - 0.5173, 1), (1 - 0.2264, 1), (1, 1)]
# front
GLASS_Y = 0.10                         # front glass plane (black glass, screen_glass, Home button rim)
DISP_Y = 1.15                          # display
PIT_Y = 1.17                           # matt black floor round and under the display (lcd_surround)
SCREEN_W, SCREEN_H = 49.9, 74.9        # active display, centred
LCD_BORDER = 0.35
WIN_W, WIN_H = SCREEN_W + 2 * LCD_BORDER, SCREEN_H + 2 * LCD_BORDER
HOME_R, HOME_Z = 4.8, -b + 9.7
# bottom face ports, (x, d)
DOCK_HW, DOCK_D0, DOCK_D1, DOCK_R = 11.1, 1.89, 5.06, 0.66       # 22.2 x 3.17, axis 3.475
DOCK_DEEP = 3.8
JACK_X, JACK_Y, JACK_R, JACK_BORE = a - 10.0, 3.8, 1.95, 1.80    # 3.6 dia, 10.0 from the right edge
# sleep key on the top edge, (x, d)
KEY_X0, KEY_X1 = -a + 9.15, -a + 19.0
KEY_D0, KEY_D1, KEY_PROUD, KEY_GAP = 3.62, 5.30, 0.40, 0.09
# antenna window: everything with x, z, d beyond these, three edges rounded
ANT_X, ANT_Z, ANT_D, ANT_R = 10.80, b - 12.05, 3.60, 2.25
# dark frame running onto the bottom face ("tongue"): half-outline in (x, d), mirrored; rounded S ends
TONGUE_END = [(23.87, 2.26), (23.87, 3.26), (23.85, 3.84), (23.78, 4.43), (23.65, 4.85), (23.44, 5.24), (23.18, 5.59),
              (22.84, 5.89), (22.49, 6.10), (22.08, 6.28), (21.62, 6.40), (21.15, 6.46), (20.67, 6.49), (20.21, 6.49)]
# Back engraving, measured on a perspective-corrected photo of a 32 GB unit (+-0.5 to 1 mm). z = height above centre.
LOGO_H, LOGO_Z = 11.5, 10.2            # Apple logo, 9.4 wide
WORD_W, WORD_Z = 14.0, -3.45           # "iPod"
BOX_W, BOX_H, BOX_Z = 10.3, 5.3, -31.65          # capacity box
BOX_R, BOX_LINE, CAP_H, CAP_Z = 1.0, 0.25, 2.35, -31.75
# small print: stand-in wording, the real lines are unreadable in every photo. No serial number, FCC ID or IC ID.
# Laid out as on the 2G (first line joined); the longest line is as wide as the block of text in the photo.
SMALL = [("Designed by Apple in California   Assembled in China", -37.9), ("Model No.: A1213", -39.5)]
SMALL_W = 27.0                         # width of the longest line (all lines share one letter size)
MARKS_Z = -44.6                        # regulatory mark row
SHEET_OFF = 0.04                       # engraving sheets above the flat back
TONGUE_HW, TONGUE_RAMP = 23.87, 0.30   # the parting groove stops at the tongue; it opens up over this width beside it

def P(x, d, z):                        # mm (x, depth, z) -> world mm
    return Vector((x, -D / 2 + d, z))

# ---- the surface S(s, v) ---------------------------------------------------------------------------------------
def se_table(ext, p, n=3000):          # quarter superellipse (ext,0)->(0,ext), points + cumulative length fraction
    pts = []
    for i in range(n + 1):
        t = math.pi / 2 * i / n
        pts.append((ext * max(math.cos(t), 0.0) ** (2 / p), ext * max(math.sin(t), 0.0) ** (2 / p)))
    acc = [0.0]
    for i in range(n):
        acc.append(acc[-1] + math.dist(pts[i], pts[i + 1]))
    return pts, [v / acc[-1] for v in acc], acc[-1]

def interp(xs, ys, x):                 # ys(x) for increasing xs
    lo, hi = 0, len(xs) - 1
    if x <= xs[0]: return ys[0]
    if x >= xs[-1]: return ys[-1]
    while hi - lo > 1:
        mid = (lo + hi) // 2
        if xs[mid] <= x: lo = mid
        else: hi = mid
    f = (x - xs[lo]) / (xs[hi] - xs[lo]) if xs[hi] > xs[lo] else 0.0
    return ys[lo] + (ys[hi] - ys[lo]) * f

class Outline:
    def __init__(self, spec):
        self.ext, p = spec
        pts, self.frac, self.len = se_table(self.ext, p)
        self.x = [q[0] for q in pts]; self.z = [q[1] for q in pts]
    def corner(self, f):
        return interp(self.frac, self.x, f), interp(self.frac, self.z, f)

O, F, G, I = Outline(OUT_O), Outline(OUT_F), Outline(OUT_G), Outline(OUT_I)

# perimeter: counter-clockwise seen from the front, starting in the middle of the left side
SEGS = [("L0", CZ), ("BL", O.len), ("B", 2 * CX), ("BR", O.len), ("R", 2 * CZ), ("TR", O.len), ("T", 2 * CX),
        ("TL", O.len), ("L1", CZ)]
SEG_AT, acc = {}, 0.0
for name, L in SEGS:
    SEG_AT[name] = (acc, L); acc += L
PERIM = acc

def outline_point(o, s):               # point (x, z) of outline o at perimeter distance s (measured on O)
    s = min(max(s, 0.0), PERIM)
    for name, L in SEGS:
        s0 = SEG_AT[name][0]
        if s <= s0 + L + 1e-12: break
    t = min(max((s - s0) / L, 0.0), 1.0)
    ex, ez = CX + o.ext, CZ + o.ext
    if name == "L0": return -ex, -CZ * t
    if name == "L1": return -ex, CZ * (1 - t)
    if name == "B": return -CX + 2 * CX * t, -ez
    if name == "R": return ex, -CZ + 2 * CZ * t
    if name == "T": return CX - 2 * CX * t, ez
    if name == "BL": x, z = o.corner(t); return -(CX + x), -(CZ + z)
    if name == "BR": x, z = o.corner(1 - t); return CX + x, -(CZ + z)
    if name == "TR": x, z = o.corner(t); return CX + x, CZ + z
    x, z = o.corner(1 - t); return -(CX + x), CZ + z

def bez(t):
    n = len(PROFILE) - 1
    u = sum(math.comb(n, i) * (1 - t) ** (n - i) * t ** i * PROFILE[i][0] for i in range(n + 1))
    w = sum(math.comb(n, i) * (1 - t) ** (n - i) * t ** i * PROFILE[i][1] for i in range(n + 1))
    return u * E_FLAT, D_GRV1 + w * (D - D_GRV1)          # (inset, depth)

TAU = [i / 2000 for i in range(2001)]
TAB = [bez(t) for t in TAU]
TL = [0.0]
for i in range(2000): TL.append(TL[-1] + math.dist(TAB[i], TAB[i + 1]))
SHELL_LEN = TL[-1]

# profile segments along v
V_F = F.ext - G.ext                    # lip: glass edge -> chamfer's inner edge, at d = 0
V_O = V_F + math.hypot(O.ext - F.ext, D_CHAM)
V_A = V_O + (D_GRV0 - D_CHAM)          # groove start
V_M = V_A + math.hypot(GRV_IN, (D_GRV1 - D_GRV0) / 2)
V_B = V_M + (V_M - V_A)                # shell start
V_END = V_B + SHELL_LEN
PSEG = [(0.0, V_F), (V_F, V_O), (V_O, V_A), (V_A, V_M), (V_M, V_B), (V_B, V_END)]

def pseg(v):
    for i, (v0, v1) in enumerate(PSEG):
        if v <= v1: return i
    return len(PSEG) - 1

def groove_depth(s):                   # 0 across the bottom tongue (no parting line there), GRV_IN elsewhere
    x, z = outline_point(O, s)
    if z > 0: return GRV_IN
    t = min(max((abs(x) - TONGUE_HW) / TONGUE_RAMP, 0.0), 1.0)
    return GRV_IN * t * t * (3 - 2 * t)

def S(s, v, k=None):                   # surface point (x, d, z); k forces the profile segment (for one-sided normals)
    if k is None: k = pseg(v)
    v0, v1 = PSEG[k]
    w = min(max((v - v0) / (v1 - v0), 0.0), 1.0)
    def lerp(p, q, t): return p[0] + (q[0] - p[0]) * t, p[1] + (q[1] - p[1]) * t
    if k == 0:
        x, z = lerp(outline_point(G, s), outline_point(F, s), w); d = 0.0
    elif k == 1:
        x, z = lerp(outline_point(F, s), outline_point(O, s), w); d = D_CHAM * w
    elif k == 2:
        x, z = outline_point(O, s); d = D_CHAM + (D_GRV0 - D_CHAM) * w
    elif k in (3, 4):
        e = groove_depth(s) * (w if k == 3 else 1 - w)
        x, z = lerp(outline_point(O, s), outline_point(I, s), e / E_FLAT)
        d = D_GRV0 + (D_GRV1 - D_GRV0) / 2 * (k - 3 + w)
    else:
        tau = interp(TL, TAU, w * SHELL_LEN)
        e, d = bez(tau)
        x, z = lerp(outline_point(O, s), outline_point(I, s), e / E_FLAT)
    return Vector((x, d, z))

def normal(s, v, k):                   # outward normal in (x, d, z)
    h = 0.01
    v0, v1 = PSEG[k]
    hv = min(h, (v1 - v0) / 4)
    v = min(max(v, v0), v1)
    s0, s1 = s - h, s + h
    if s0 < 0: s0, s1 = PERIM - h, h
    if s1 > PERIM: s0, s1 = PERIM - h, h
    ds = S(s1, v, k) - S(s0, v, k)
    dv = S(s, min(v + hv, v1), k) - S(s, max(v - hv, v0), k)
    n = ds.cross(dv)
    if n.length < 1e-12: n = Vector((0, 1, 0))
    return n.normalized() * NSIGN

NSIGN = 1.0
NSIGN = 1.0 if normal(SEG_AT["R"][0] + CZ, V_END - SHELL_LEN * 0.1, 5).x > 0 else -1.0

def v_of_d(d):
    if d <= D_GRV0: return V_O + (d - D_CHAM)
    if d <= D_GRV1:
        return V_A + (V_B - V_A) * (d - D_GRV0) / (D_GRV1 - D_GRV0)
    lo, hi = 0.0, 1.0
    for _ in range(50):
        mid = (lo + hi) / 2
        if bez(mid)[1] < d: lo = mid
        else: hi = mid
    return V_B + interp(TAU, TL, (lo + hi) / 2)

def sv_of(x, d, top=False):            # (s, v) of the surface point on the top / bottom edge at width x, depth d
    v = v_of_d(d)
    lo = SEG_AT["TR" if top else "BL"][0]
    hi = SEG_AT["TL" if top else "BR"][0] + O.len
    for _ in range(50):
        mid = (lo + hi) / 2
        px = S(mid, v).x
        if (px < x) != top: lo = mid
        else: hi = mid
    return (lo + hi) / 2, v

# ---- region outlines in (s, v) ----------------------------------------------------------------------------------
def densify(pts, step, closed):
    out = []
    n = len(pts)
    for i in range(n if closed else n - 1):
        p, q = pts[i], pts[(i + 1) % n]
        m = max(1, math.ceil(math.dist(p, q) / step))
        out += [(p[0] + (q[0] - p[0]) * j / m, p[1] + (q[1] - p[1]) * j / m) for j in range(m)]
    if not closed: out.append(pts[-1])
    return out

def rrect(x0, x1, y0, y1, r, n=8):
    pts = []
    for cx, cy, a0 in ((x1 - r, y1 - r, 0), (x0 + r, y1 - r, 90), (x0 + r, y0 + r, 180), (x1 - r, y0 + r, 270)):
        for i in range(n + 1):
            t = math.radians(a0 + 90 * i / n); pts.append((cx + r * math.cos(t), cy + r * math.sin(t)))
    return pts

def circle(cx, cy, r, n):
    return [(cx + r * math.cos(2 * math.pi * k / n), cy + r * math.sin(2 * math.pi * k / n)) for k in range(n)]

dock_loop = [sv_of(x, d) for x, d in densify(rrect(-DOCK_HW, DOCK_HW, DOCK_D0, DOCK_D1, DOCK_R), 0.6, True)]
jack_loop = [sv_of(x, d) for x, d in circle(JACK_X, JACK_Y, JACK_R, 40)]
def pill(x0, x1, d0, d1, n=10):
    r, dc = (d1 - d0) / 2, (d0 + d1) / 2
    pts = [(x1 - r + r * math.cos(t), dc + r * math.sin(t)) for t in [-math.pi / 2 + math.pi * i / n for i in range(n + 1)]]
    pts += [(x0 + r + r * math.cos(t), dc + r * math.sin(t)) for t in [math.pi / 2 + math.pi * i / n for i in range(n + 1)]]
    return pts
key_loop = [sv_of(x, d, top=True) for x, d in
            densify(pill(KEY_X0 - KEY_GAP, KEY_X1 + KEY_GAP, KEY_D0 - KEY_GAP, KEY_D1 + KEY_GAP), 0.4, True)]
tongue_xd = [(-x, d) for x, d in TONGUE_END] + [(x, d) for x, d in reversed(TONGUE_END)]
tongue_line = [sv_of(x, d) for x, d in densify(tongue_xd, 0.5, False)]

def in_antenna(p):                     # p = (x, d, z)
    x, d, z = p
    if x < ANT_X or z < ANT_Z or d < ANT_D: return False
    q = (max(ANT_X + ANT_R - x, 0), max(ANT_Z + ANT_R - z, 0), max(ANT_D + ANT_R - d, 0))
    return q[0] ** 2 + q[1] ** 2 + q[2] ** 2 <= ANT_R ** 2

def antenna_contour():                 # rays from the middle of the corner on the flat-back edge (star shaped there)
    sc = SEG_AT["TR"][0] + O.len / 2
    out = []
    for i in range(721):
        th = math.pi * i / 720
        cs, sn = math.cos(th), math.sin(th)
        pt = lambda t: (sc + t * cs, V_END - t * sn)
        hi = 0.1
        while in_antenna(S(*pt(hi))): hi += 0.1
        lo = hi - 0.1
        for _ in range(30):
            mid = (lo + hi) / 2
            if in_antenna(S(*pt(mid))): lo = mid
            else: hi = mid
        s, v = pt(lo)
        out.append((s, V_END if i in (0, 720) else v))
    keep = [out[0]]
    for i in range(1, len(out) - 1):    # thin out: about 0.3 mm between points, closer where the curve turns
        p, q, r = keep[-1], out[i], out[i + 1]
        turn = abs(math.atan2(q[1] - p[1], q[0] - p[0]) - math.atan2(r[1] - q[1], r[0] - q[0]))
        if math.dist(p, q) > 0.6 or (math.dist(p, q) > 0.2 and turn > 0.12): keep.append(q)
    keep.append(out[-1])
    return keep
ant_line = antenna_contour()

def inside(poly, p):
    c = False
    j = len(poly) - 1
    for i in range(len(poly)):
        xi, yi = poly[i]; xj, yj = poly[j]
        if (yi > p[1]) != (yj > p[1]) and p[0] < (xj - xi) * (p[1] - yi) / (yj - yi) + xi: c = not c
        j = i
    return c
tongue_poly = tongue_line                          # closed along the groove
ant_poly = ant_line + [(ant_line[-1][0], V_END + 1), (ant_line[0][0], V_END + 1)]

# ---- triangulate (s, v) -----------------------------------------------------------------------------------------
cols = set()
for name, L in SEGS:
    s0 = SEG_AT[name][0]
    n = 36 if len(name) == 2 and name[0] in "BT" else max(2, math.ceil(L / (2.0 if name in ("B", "T") else 3.0)))
    cols.update(round(s0 + L * i / n, 6) for i in range(n + 1))
cols.update((round(ant_line[0][0], 6), round(ant_line[-1][0], 6)))
for s_ in [sv_of(sx * (TONGUE_HW + TONGUE_RAMP * i / 4), D_GRV0)[0] for sx in (-1, 1) for i in range(1, 5)]:
    if min(abs(c - s_) for c in cols) > 0.03: cols.add(round(s_, 6))   # no near-twin columns (they weld into slivers)
cols = sorted(cols)
rows_free = [V_F + (V_O - V_F) * i / 3 for i in (1, 2)] + [(V_O + V_A) / 2] + \
            [V_B + interp(TAU, TL, i / 24) for i in range(1, 24)]
rows_fixed = [0.0, V_F, V_O, V_A, V_M, V_B, V_END]       # boundaries and creases: constraint lines

pts, edges = [], []
def add_pt(p):
    pts.append(Vector(p)); return len(pts) - 1
for v in rows_fixed:
    ids = [add_pt((s, v)) for s in cols]
    edges += [(ids[i], ids[i + 1]) for i in range(len(ids) - 1)]
segs2d = []
def add_line(line, closed):
    ids = [add_pt(p) for p in line]
    for i in range(len(ids) if closed else len(ids) - 1):
        edges.append((ids[i], ids[(i + 1) % len(ids)]))
        segs2d.append((line[i], line[(i + 1) % len(line)]))
add_line(dock_loop, True); add_line(jack_loop, True); add_line(key_loop, True)
add_line(tongue_line, False); add_line(ant_line, False)
def near(p, tol):
    for q, r in segs2d:
        if p[0] < min(q[0], r[0]) - tol or p[0] > max(q[0], r[0]) + tol: continue
        if p[1] < min(q[1], r[1]) - tol or p[1] > max(q[1], r[1]) + tol: continue
        dx, dy = r[0] - q[0], r[1] - q[1]
        t = min(max(((p[0] - q[0]) * dx + (p[1] - q[1]) * dy) / max(dx * dx + dy * dy, 1e-12), 0), 1)
        if math.hypot(p[0] - q[0] - dx * t, p[1] - q[1] - dy * t) < tol: return True
    return False
for v in rows_free:
    for s in cols:
        if not near((s, v), 0.22): add_pt((s, v))
for s in (0.0, PERIM):                 # both ends of the seam get the same points
    for v in rows_free:
        if not any(abs(q[0] - s) < 1e-6 and abs(q[1] - v) < 1e-6 for q in pts): add_pt((s, v))

res = delaunay_2d_cdt(pts, edges, [], 0, 1e-6)
dv2, dtris = res[0], res[2]

# ---- assemble -----------------------------------------------------------------------------------------------------
scene = bpy.context.scene
for o in list(bpy.data.objects):
    bpy.data.objects.remove(o)
for coll in (bpy.data.meshes, bpy.data.materials, bpy.data.cameras, bpy.data.lights, bpy.data.curves):
    for blk in list(coll):
        coll.remove(blk)
col = bpy.data.collections.new("iPodTouch1G")
scene.collection.children.link(col)
for c in [c for c in scene.collection.children if c is not col]:
    scene.collection.children.unlink(c); bpy.data.collections.remove(c)

def material(name, color, metallic=0.0, rough=0.5, alpha=1.0, blended=False):
    m = bpy.data.materials.new(name); m.use_nodes = True
    s = m.node_tree.nodes["Principled BSDF"]
    s.inputs["Base Color"].default_value = (*color, 1)
    s.inputs["Metallic"].default_value = metallic
    s.inputs["Roughness"].default_value = rough
    s.inputs["Alpha"].default_value = alpha
    m.diffuse_color = (*color, alpha); m.metallic = metallic; m.roughness = rough
    if blended: m.surface_render_method = 'BLENDED'
    return m

M_STEEL = material("Steel_Mirror", (0.80, 0.80, 0.82), 1.0, 0.04)
M_FRAME = material("Frame_Dark", (0.062, 0.060, 0.066), 1.0, 0.45)      # estimate: dark anodised-look frame
M_DARK = material("Port_Dark", (0.012, 0.012, 0.013), 0.0, 0.7)
M_GLASS = material("Glass_Black", (0.004, 0.004, 0.005), 0.0, 0.03)
M_DISPLAY = material("Display", (0.005, 0.005, 0.006), 0.0, 0.5)        # dark LCD, the app puts the screen here
M_SURROUND = material("LCD_Surround_Black", (0.001, 0.001, 0.001), 0.0, 1.0)
M_SURROUND.node_tree.nodes["Principled BSDF"].inputs["Specular IOR Level"].default_value = 0.0
M_SGLASS = material("Glass", (0, 0, 0), 0.0, 0.02, alpha=0.25, blended=True)
M_HOME = material("Button_Black", (0.005, 0.005, 0.0055), 0.0, 0.16)
M_ICON = material("Home_Icon", (0.20, 0.20, 0.21), 0.0, 0.45)
M_KEY = material("Key_Black", (0.015, 0.015, 0.016), 0.0, 0.30)
M_ANT = material("Antenna_Plastic", (0.02, 0.02, 0.021), 0.0, 0.38)
M_ENGRAVE = material("Engraving", (0.40, 0.39, 0.38), 1.0, 0.45)
M_FAINT = material("Engraving_Faint", (0.74, 0.74, 0.75), 1.0, 0.17)
M_JACK = material("Jack_Plastic", (0.03, 0.03, 0.032), 0.0, 0.4)
M_TONGUE = material("Dock_Tongue", (0.05, 0.05, 0.052), 0.0, 0.5)
M_SHELL = material("Dock_Metal", (0.30, 0.30, 0.31), 1.0, 0.35)
M_GOLD = material("Contact_Gold", (0.75, 0.56, 0.24), 1.0, 0.30)

class Mesh:                            # welded vertices, faces with per-corner normals (None = flat face normal)
    def __init__(self, name, mats):
        self.name, self.mats = name, mats
        self.v, self.weld, self.f, self.fm, self.fn, self.sharp = [], {}, [], [], [], []
    def vert(self, p):                 # p in (x, d, z)
        key = (round(p[0], 4), round(p[1], 4), round(p[2], 4))
        if key not in self.weld:
            self.weld[key] = len(self.v); self.v.append(P(*p))
        return self.weld[key]
    def face(self, pts, mat, normals=None, out=None):
        """pts in (x, d, z); normals per corner in (x, d, z); `out` = direction the face must look along"""
        idx = [self.vert(p) for p in pts]
        keep = [k for k in range(len(idx)) if idx[k] != idx[k - 1]]
        if len(set(idx)) < 3 or len(keep) < 3: return
        idx = [idx[k] for k in keep]
        nn = [normals[k] for k in keep] if normals else None
        n = Vector((0, 0, 0))          # Newell normal
        for k in range(len(idx)):
            p, q = self.v[idx[k - 1]], self.v[idx[k]]
            n += Vector(((p.y - q.y) * (p.z + q.z), (p.z - q.z) * (p.x + q.x), (p.x - q.x) * (p.y + q.y)))
        ref = out
        if ref is None and nn: ref = sum((Vector(m) for m in nn), Vector())
        if ref is not None and n.dot(Vector(ref)) < 0:
            idx.reverse()
            if nn: nn.reverse()
        self.f.append(tuple(idx)); self.fm.append(mat); self.fn.append([Vector(m).normalized() for m in nn] if nn else None)
    def make(self):
        me = bpy.data.meshes.new(self.name)
        me.from_pydata([tuple(v) for v in self.v], [], self.f)
        for m in self.mats: me.materials.append(m)
        me.polygons.foreach_set("material_index", self.fm)
        me.polygons.foreach_set("use_smooth", [n is not None for n in self.fn])
        me.update()
        assert len(me.polygons) == len(self.f)
        ob = bpy.data.objects.new(self.name, me); col.objects.link(ob)
        self.ob = ob
        return ob
    def set_normals(self):             # custom split normals: exact surface normals, face normals on flat faces
        me = self.ob.data
        out = []
        for p, ns in zip(me.polygons, self.fn):
            out += [tuple(n) for n in ns] if ns else [tuple(p.normal)] * p.loop_total
        me.normals_split_custom_set(out)

body = Mesh("Body", [M_STEEL, M_FRAME, M_DARK])
ant = Mesh("AntennaWindow", [M_ANT])
STEEL, FRAME, DARK = 0, 1, 2
ring_end, ring_g = {}, {}              # s -> (x, d, z) on the flat-back edge and on the glass edge
boundary_cut = []                      # edges of removed triangles
for tri in dtris:
    q = [dv2[i] for i in tri]
    cs = sum(p.x for p in q) / 3; cv = sum(p.y for p in q) / 3
    k = pseg(cv)
    hole = next((n for n, loop in (("dock", dock_loop), ("jack", jack_loop), ("key", key_loop)) if inside(loop, (cs, cv))), None)
    for p in q:
        if abs(p.y - V_END) < 1e-6: ring_end[round(p.x, 5)] = tuple(S(p.x, V_END, 5))
        if abs(p.y) < 1e-6: ring_g[round(p.x, 5)] = tuple(S(p.x, 0.0, 0))
    if hole: continue
    three = [tuple(S(p.x, p.y, k)) for p in q]
    nn = [normal(p.x, p.y, k) for p in q]
    if k == 5 and inside(ant_poly, (cs, cv)):
        ant.face(three, 0, nn)
        continue
    if k in (1, 2): mat = FRAME
    elif k in (3, 4): mat = FRAME if inside(tongue_poly, (cs, cv)) else DARK
    elif k == 0: mat = DARK
    else: mat = FRAME if inside(tongue_poly, (cs, cv)) else STEEL
    body.face(three, mat, nn)

# flat part of the back
ring = [ring_end[s] for s in sorted(ring_end)]
dedup = []
for p in ring:
    if not dedup or math.dist(p, dedup[-1]) > 1e-4: dedup.append(p)
if math.dist(dedup[0], dedup[-1]) < 1e-4: dedup.pop()
ring = dedup
fpts = [Vector((p[0], p[2])) for p in ring]
fedges = [(i, (i + 1) % len(ring)) for i in range(len(ring))]
ia = min(range(len(ring)), key=lambda i: math.dist(ring[i], tuple(S(ant_line[0][0], V_END, 5))))
ib = min(range(len(ring)), key=lambda i: math.dist(ring[i], tuple(S(ant_line[-1][0], V_END, 5))))
inner = [(ANT_X, ANT_Z + ANT_R)] + [(ANT_X + ANT_R + ANT_R * math.cos(math.radians(t)), ANT_Z + ANT_R + ANT_R * math.sin(math.radians(t)))
                                   for t in range(190, 270, 10)] + [(ANT_X + ANT_R, ANT_Z)]
start = len(fpts); fpts += [Vector(p) for p in inner]
chain_ids = [ia] + list(range(start, start + len(inner))) + [ib]
fedges += [(chain_ids[i], chain_ids[i + 1]) for i in range(len(chain_ids) - 1)]
for i in range(-4, 5):
    for j in range(-9, 10):
        x, z = i * 5.0, j * 4.9
        if abs(x) < CX + I.ext - 1.5 and abs(z) < CZ + I.ext - 1.5 and not (x > ANT_X - 1 and z > ANT_Z - 1):
            fpts.append(Vector((x, z)))
fres = delaunay_2d_cdt(fpts, fedges, [], 0, 1e-6)
for tri in fres[2]:
    q = [fres[0][i] for i in tri]
    cx, cz = sum(p.x for p in q) / 3, sum(p.y for p in q) / 3
    three = [(p.x, D, p.y) for p in q]
    area = abs((q[1].x - q[0].x) * (q[2].y - q[0].y) - (q[2].x - q[0].x) * (q[1].y - q[0].y))
    if area < 1e-6: continue
    nn = [(0, 1, 0)] * 3
    if in_antenna((cx, D, cz)): ant.face(three, 0, nn)
    else: body.face(three, STEEL, nn)

# ---- openings: walls and floors, from the surface's own boundary loops -------------------------------------------
def open_loops(meshes):
    count, coord = {}, {}
    for m in meshes:
        for f in m.f:
            for k in range(len(f)):
                p, q = m.v[f[k - 1]], m.v[f[k]]
                kp, kq = tuple(round(c, 3) for c in p), tuple(round(c, 3) for c in q)
                coord[kp], coord[kq] = p, q
                e = frozenset((kp, kq))
                count[e] = count.get(e, 0) + 1
    adj = {}
    for e, n in count.items():
        if n == 1 and len(e) == 2:
            p, q = tuple(e)
            adj.setdefault(p, []).append(q); adj.setdefault(q, []).append(p)
    loops = []
    bad = sum(1 for n in count.values() if n > 2)
    while adj:
        start = next(iter(adj)); loop = [start]; prev = None; cur = start
        while True:
            nxt = adj[cur].pop()
            adj[nxt].remove(cur)
            if not adj[cur]: del adj[cur]
            if not adj.get(nxt): adj.pop(nxt, None)
            if nxt == start: break
            loop.append(nxt); cur = nxt
            if cur not in adj: break
        loops.append([(coord[k].x, coord[k].y + D / 2, coord[k].z) for k in loop])
    return loops, bad

loops, bad = open_loops([body, ant])
print("REPORT open loops after surface:", len(loops), [len(l) for l in loops], "non-manifold edges", bad)
jack = Mesh("HeadphoneJack", [M_JACK, M_DARK])
seen = set()
for loop in loops:
    n = len(loop)
    c = [sum(p[i] for p in loop) / n for i in range(3)]
    if c[2] < -50:
        kind = "jack" if c[0] > 15 else "dock"
    elif c[2] > 50 and c[0] < 0: kind = "key"
    else: kind = "glass"
    seen.add(kind)
    print("REPORT opening %-5s points %3d centre (%.2f, d %.2f, %.2f)" % (kind, n, *c))
    if kind == "glass":                                    # slot wall from the frame down past the glass
        low = [(p[0], 0.22, p[2]) for p in loop]
        for k in range(n):
            mx, mz = (loop[k][0] + loop[k - 1][0]) / 2, (loop[k][2] + loop[k - 1][2]) / 2
            body.face([loop[k - 1], loop[k], low[k], low[k - 1]], DARK, out=(-mx, 0, -mz))
    elif kind in ("dock", "key"):
        floor_z = -b + DOCK_DEEP if kind == "dock" else b - 1.6
        low = [(p[0], p[1], floor_z) for p in loop]
        for k in range(n):
            mx, md = (loop[k][0] + loop[k - 1][0]) / 2, (loop[k][1] + loop[k - 1][1]) / 2
            body.face([loop[k - 1], loop[k], low[k], low[k - 1]], DARK, out=(c[0] - mx, c[1] - md, 0))
        body.face(low, DARK, out=(0, 0, -1 if kind == "dock" else 1))
    else:                                                  # jack: small countersink, bore, floor
        ang = [math.atan2(p[1] - JACK_Y, p[0] - JACK_X) for p in loop]
        r1 = []                                            # inner edge of the countersink: follows the curved face
        for t in ang:
            x_, d_ = JACK_X + JACK_BORE * math.cos(t), JACK_Y + JACK_BORE * math.sin(t)
            r1.append((x_, d_, S(*sv_of(x_, d_)).z + 0.2))
        r2 = [(p[0], p[1], -b + 5.0) for p in r1]
        for k in range(n):
            tm = math.atan2(math.sin(ang[k]) + math.sin(ang[k - 1]), math.cos(ang[k]) + math.cos(ang[k - 1]))
            out = (-math.cos(tm), -math.sin(tm), 0)
            jack.face([loop[k - 1], loop[k], r1[k], r1[k - 1]], 0, out=(out[0], out[1], -1))
            nn = [(-math.cos(ang[i]), -math.sin(ang[i]), 0) for i in (k - 1, k, k, k - 1)]
            jack.face([r1[k - 1], r1[k], r2[k], r2[k - 1]], 1, nn)
        jack.face(r2, 1, out=(0, 0, -1))
assert seen == {"glass", "dock", "jack", "key"}, seen

body.make(); ant.make(); jack.make()

# ---- front: black glass with the Home well, display stack --------------------------------------------------------
HOLE_R, HOLE_N = HOME_R + 0.05, 64
gring = []
for s in sorted(ring_g):
    p = ring_g[s]
    if not gring or math.dist(p, gring[-1]) > 1e-3: gring.append(p)
if math.dist(gring[0], gring[-1]) < 1e-3: gring.pop()
outer = [(p[0], p[2]) for p in gring]
hole = circle(0, HOME_Z, HOLE_R, HOLE_N)
window = [(-WIN_W / 2, -WIN_H / 2), (WIN_W / 2, -WIN_H / 2), (WIN_W / 2, WIN_H / 2), (-WIN_W / 2, WIN_H / 2)]
flat = outer + hole + window
glass = Mesh("FrontGlass_Black", [M_GLASS, M_DARK])
gedges, i0 = [], 0
for loop in (outer, hole, window):
    gedges += [(i0 + i, i0 + (i + 1) % len(loop)) for i in range(len(loop))]; i0 += len(loop)
gres = delaunay_2d_cdt([Vector(p) for p in flat], gedges, [], 0, 1e-6)
for t in gres[2]:
    q = [gres[0][i] for i in t]
    c = (sum(p.x for p in q) / 3, sum(p.y for p in q) / 3)
    if abs((q[1] - q[0]).cross(q[2] - q[0])) < 1e-6 or not inside(outer, c) or inside(hole, c) or inside(window, c): continue
    glass.face([(p.x, GLASS_Y, p.y) for p in q], 0, out=(0, -1, 0))
for k in range(HOLE_N):
    p, q = hole[k - 1], hole[k]
    mx, mz = (p[0] + q[0]) / 2, (p[1] + q[1]) / 2 - HOME_Z
    glass.face([(p[0], GLASS_Y, p[1]), (q[0], GLASS_Y, q[1]), (q[0], 1.6, q[1]), (p[0], 1.6, p[1])], 1, out=(-mx, 0, -mz))
for k in range(HOLE_N):                                    # floor of the Home well
    glass.face([(0, 1.6, HOME_Z), (hole[k - 1][0], 1.6, hole[k - 1][1]), (hole[k][0], 1.6, hole[k][1])], 1, out=(0, -1, 0))
glass.make()

def quad(name, w, h, d, mat):
    m = Mesh(name, [mat])
    c = [(-w / 2, d, -h / 2), (w / 2, d, -h / 2), (w / 2, d, h / 2), (-w / 2, d, h / 2)]
    m.face(c, 0, out=(0, -1, 0))
    ob = m.make()
    layer = ob.data.uv_layers.new(name="UVMap")
    for loop in ob.data.loops:
        co = ob.data.vertices[loop.vertex_index].co
        layer.data[loop.index].uv = ((co.x + w / 2) / w, (co.z + h / 2) / h)
    return ob
quad("display", SCREEN_W, SCREEN_H, DISP_Y, M_DISPLAY)
quad("screen_glass", WIN_W, WIN_H, GLASS_Y, M_SGLASS)
sur = Mesh("lcd_surround", [M_SURROUND])
for k in range(4):
    p, q = window[k - 1], window[k]
    sur.face([(p[0], GLASS_Y, p[1]), (q[0], GLASS_Y, q[1]), (q[0], PIT_Y, q[1]), (p[0], PIT_Y, p[1])], 0,
             out=(-(p[0] + q[0]), 0, -(p[1] + q[1])))
sur.face([(x, PIT_Y, z) for x, z in window], 0, out=(0, -1, 0))
sur.make()

# ---- Home button: the iphone3g sibling's own button (same dish and glyph), scaled to 9.6 ------------------------
SIB = os.path.normpath(os.path.join(HERE, "..", "..", "iphone3g", "iphone3g.blend"))
with bpy.data.libraries.load(SIB, link=False) as (src, dst):
    dst.objects = ["home_button"]
sib = dst.objects[0]
me = sib.data.copy()
def world(o):
    return world(o.parent) @ o.matrix_parent_inverse @ o.matrix_basis if o.parent else o.matrix_basis
me.transform(world(sib))
from mathutils import Matrix
me.transform(Matrix.Scale(MM_PER_UNIT, 4))
xs = [v.co.x for v in me.vertices]; zs = [v.co.z for v in me.vertices]
hcx, hcz = (min(xs) + max(xs)) / 2, (min(zs) + max(zs)) / 2
r3 = (max(xs) - min(xs)) / 2
front = min(v.co.y for v in me.vertices)
k = HOME_R / r3
me.transform(Matrix.Translation((0, P(0, GLASS_Y, 0).y, HOME_Z)) @ Matrix.Diagonal((k, 1, k, 1)) @
             Matrix.Translation((-hcx, -front, -hcz)))
sm = sib.data
old = [m for m in me.materials]
assert [m.name.split('.')[0] for m in old] == ["HomeButton_Black", "HomeButton_Icon_Grey"], [m.name for m in old]
me.materials[0] = M_HOME; me.materials[1] = M_ICON
bpy.data.objects.remove(sib); bpy.data.meshes.remove(sm)
for m in old:
    if m.users == 0: bpy.data.materials.remove(m)
for img in list(bpy.data.images):
    if img.users == 0: bpy.data.images.remove(img)
me.name = "home_button"
home = bpy.data.objects.new("home_button", me); col.objects.link(home)

# ---- sleep key: a pill lying on the curved shell, top face 0.4 proud along the surface normal ---------------------
def key_grid(x0, x1, d0, d1, nx=None, nd=8):          # columns along x, rows across d; round ends
    r, dc = (d1 - d0) / 2, (d0 + d1) / 2
    ts = [math.pi / 2 * i / 7 for i in range(8)]
    xs = [x0 + r * (1 - math.cos(t)) for t in ts] + [x0 + r + (x1 - x0 - 2 * r) * i / 8 for i in range(1, 8)] \
        + [x1 - r * (1 - math.cos(t)) for t in reversed(ts)]
    grid = []
    for x in xs:
        e = max(0.0, x0 + r - x, x - (x1 - r))
        h = math.sqrt(max(r * r - e * e, 0.0))
        h = max(h, 0.02)
        grid.append([(x, dc + h * (2 * j / nd - 1)) for j in range(nd + 1)])
    return grid
def key_point(xd, off):
    s, v = sv_of(xd[0], xd[1], top=True)
    p, n = S(s, v), normal(s, v, 5)
    return tuple(p + n * off), tuple(n)
BEV = 0.16
top_g = key_grid(KEY_X0 + BEV, KEY_X1 - BEV, KEY_D0 + BEV, KEY_D1 - BEV)
rim_g = key_grid(KEY_X0, KEY_X1, KEY_D0, KEY_D1)
top = [[key_point(p, KEY_PROUD) for p in col_] for col_ in top_g]
rim = [[key_point(p, KEY_PROUD - BEV) for p in col_] for col_ in rim_g]
sunk = [[key_point(p, -0.9) for p in col_] for col_ in rim_g]
key = Mesh("lock_button", [M_KEY])
NX, ND = len(top), len(top[0])
for i in range(NX - 1):
    for j in range(ND - 1):
        q = [top[i][j], top[i + 1][j], top[i + 1][j + 1], top[i][j + 1]]
        key.face([p for p, n in q], 0, [n for p, n in q])
def border(g):
    return [g[i][0] for i in range(NX)] + [g[NX - 1][j] for j in range(1, ND)] + \
           [g[i][ND - 1] for i in range(NX - 2, -1, -1)] + [g[0][j] for j in range(ND - 2, 0, -1)]
bt, br, bs = border(top), border(rim), border(sunk)
mid = sum((Vector(p) for p, n in bs), Vector()) / len(bs)
kx0, kx1 = KEY_X0 + (KEY_D1 - KEY_D0) / 2, KEY_X1 - (KEY_D1 - KEY_D0) / 2
def side_out(p, n):
    axis = Vector((min(max(p[0], kx0), kx1), mid.y, p[2]))
    o = Vector(p) - axis
    nn = Vector(n)
    o -= nn * o.dot(nn)
    return o.normalized() if o.length > 1e-6 else Vector((1, 0, 0))
for k in range(len(bt)):
    q = [bt[k - 1], bt[k], br[k], br[k - 1]]
    ns = [bt[k - 1][1], bt[k][1], (side_out(*br[k]) * 0.8 + Vector(br[k][1]) * 0.6), (side_out(*br[k - 1]) * 0.8 + Vector(br[k - 1][1]) * 0.6)]
    key.face([p for p, n in q], 0, ns)
    q = [br[k - 1], br[k], bs[k], bs[k - 1]]
    ns = [side_out(*br[k - 1]), side_out(*br[k]), side_out(*br[k]), side_out(*br[k - 1])]
    key.face([p for p, n in q], 0, ns)
key.make()

# ---- dock connector: metal receptacle frame, plastic tongue, 30 contacts -------------------------------------------
dock = Mesh("DockConnector", [M_TONGUE, M_SHELL, M_GOLD])
def prism(mesh, loop, z0, z1, mat, cap0=True, cap1=True, inward=False):    # loop [(x, d)], extruded along z
    n = len(loop)
    cx, cd = sum(p[0] for p in loop) / n, sum(p[1] for p in loop) / n
    for k in range(n):
        p, q = loop[k - 1], loop[k]
        out = ((p[0] + q[0]) / 2 - cx, (p[1] + q[1]) / 2 - cd, 0)
        ex, ed = q[0] - p[0], q[1] - p[1]
        nx_, nd_ = ed, -ex
        if nx_ * out[0] + nd_ * out[1] < 0: nx_, nd_ = -nx_, -nd_
        if inward: nx_, nd_ = -nx_, -nd_
        mesh.face([(p[0], p[1], z0), (q[0], q[1], z0), (q[0], q[1], z1), (p[0], p[1], z1)], mat, out=(nx_, nd_, 0))
    if cap0: mesh.face([(x, d, z0) for x, d in loop], mat, out=(0, 0, -1))
    if cap1: mesh.face([(x, d, z1) for x, d in loop], mat, out=(0, 0, 1))
zf = -b + DOCK_DEEP                                        # pocket floor
dc = (DOCK_D0 + DOCK_D1) / 2
so = rrect(-10.85, 10.85, dc - 1.34, dc + 1.34, 0.45, 5)
si = rrect(-10.55, 10.55, dc - 1.08, dc + 1.08, 0.28, 5)
zm = max(S(*sv_of(x, d)).z for x, d in so) + 0.15          # mouth of the metal frame: inside the curved face
prism(dock, so, zm, zf, 1, False, False)
prism(dock, si, zm, zf, 1, False, False, inward=True)
for k in range(len(so)):
    dock.face([(so[k - 1][0], so[k - 1][1], zm), (so[k][0], so[k][1], zm), (si[k][0], si[k][1], zm), (si[k - 1][0], si[k - 1][1], zm)], 1, out=(0, 0, -1))
TG_D0, TG_D1, TG_Z = dc - 0.18, dc + 0.55, zm + 0.25
prism(dock, rrect(-7.85, 7.85, TG_D0, TG_D1, 0.22, 4), TG_Z, zf, 0)
for i in range(30):                                        # 0.5 mm pitch
    x = -7.25 + 0.5 * i
    prism(dock, [(x - 0.11, TG_D0 - 0.05), (x + 0.11, TG_D0 - 0.05), (x + 0.11, TG_D0 + 0.02), (x - 0.11, TG_D0 + 0.02)],
          TG_Z + 0.12, zf - 0.2, 2)
for sx in (-1, 1):                                         # the two latch springs at the ends
    x = sx * 9.7
    prism(dock, [(x - 0.45, dc - 1.07), (x + 0.45, dc - 1.07), (x + 0.45, dc - 0.62), (x - 0.45, dc - 0.62)], -b + 1.3, zf, 1)
dock.make()

# ---- back engraving ------------------------------------------------------------------------------------------------
NUM = r'[-+]?(?:\d*\.\d+|\d+\.?)(?:[eE][-+]?\d+)?'
def arc_segs(p0, rx, ry, phi, large, sweep, p1):   # SVG elliptical arc -> cubic segments (SVG 1.1, F.6.5)
    if (p1 - p0).length < 1e-12 or rx == 0 or ry == 0: return []
    rx, ry = abs(rx), abs(ry); cp, sn = math.cos(math.radians(phi)), math.sin(math.radians(phi))
    dx, dy = (p0.x - p1.x) / 2, (p0.y - p1.y) / 2
    x1, y1 = cp * dx + sn * dy, -sn * dx + cp * dy
    lam = (x1 / rx) ** 2 + (y1 / ry) ** 2
    if lam > 1: rx *= math.sqrt(lam); ry *= math.sqrt(lam)
    q = max(0.0, (rx * ry) ** 2 - (rx * y1) ** 2 - (ry * x1) ** 2) / ((rx * y1) ** 2 + (ry * x1) ** 2)
    co = math.sqrt(q) * (-1 if large == sweep else 1)
    cx1, cy1 = co * rx * y1 / ry, -co * ry * x1 / rx
    cx, cy = cp * cx1 - sn * cy1 + (p0.x + p1.x) / 2, sn * cx1 + cp * cy1 + (p0.y + p1.y) / 2
    t0 = math.atan2((y1 - cy1) / ry, (x1 - cx1) / rx); t1 = math.atan2((-y1 - cy1) / ry, (-x1 - cx1) / rx)
    dt = t1 - t0
    if sweep and dt < 0: dt += 2 * math.pi
    if not sweep and dt > 0: dt -= 2 * math.pi
    n = max(1, math.ceil(abs(dt) / (math.pi / 2) - 1e-9)); h = dt / n; k = 4 / 3 * math.tan(h / 4)
    pt = lambda t: Vector((cx + rx * math.cos(t) * cp - ry * math.sin(t) * sn, cy + rx * math.cos(t) * sn + ry * math.sin(t) * cp))
    dv = lambda t: Vector((-rx * math.sin(t) * cp - ry * math.cos(t) * sn, -rx * math.sin(t) * sn + ry * math.cos(t) * cp))
    out = []
    for j in range(n):
        a0, a1 = t0 + j * h, t0 + (j + 1) * h
        out.append((pt(a0), pt(a0) + dv(a0) * k, pt(a1) - dv(a1) * k, pt(a1)))
    out[0] = (p0.copy(),) + out[0][1:]; out[-1] = out[-1][:3] + (p1.copy(),)
    return out

def parse_path(d):                    # SVG path (M L H V C S A Z, abs/rel) -> subpaths of cubic segments
    toks = re.findall(r'[MmLlHhVvCcSsAaZz]|' + NUM, d)
    subs, segs, cur, start, prev_c2, cmd, i = [], [], Vector((0, 0)), Vector((0, 0)), None, None, 0
    def num():
        nonlocal i
        v = float(toks[i]); i += 1; return v
    def line_to(p):
        nonlocal cur, prev_c2
        if (p - cur).length > 1e-9: segs.append((cur.copy(), cur + (p - cur) / 3, cur + (p - cur) * 2 / 3, p.copy()))
        cur = p.copy(); prev_c2 = None
    while i < len(toks):
        if re.fullmatch(r'[A-Za-z]', toks[i]): cmd = toks[i]; i += 1
        rel = cmd.islower(); c = cmd.lower()
        if c == 'z':
            line_to(start)
            if segs: subs.append(segs)
            segs = []; continue
        if c == 'm':
            p = Vector((num(), num()))
            if rel: p += cur
            if segs: subs.append(segs)
            segs = []; cur = p; start = p.copy(); prev_c2 = None
            cmd = 'l' if rel else 'L'
        elif c == 'l':
            p = Vector((num(), num())); line_to(p + cur if rel else p)
        elif c == 'h':
            x = num(); line_to(Vector((x + cur.x if rel else x, cur.y)))
        elif c == 'v':
            y = num(); line_to(Vector((cur.x, y + cur.y if rel else y)))
        elif c == 'a':
            rx, ry, phi, large, sweep = num(), num(), num(), num(), num(); p = Vector((num(), num()))
            if rel: p += cur
            segs.extend(arc_segs(cur, rx, ry, phi, bool(large), bool(sweep), p)); cur = p.copy(); prev_c2 = None
        elif c in 'cs':
            if c == 'c':
                c1 = Vector((num(), num()))
                if rel: c1 += cur
            else:
                c1 = cur * 2 - prev_c2 if prev_c2 is not None else cur.copy()
            c2 = Vector((num(), num())); p = Vector((num(), num()))
            if rel: c2 += cur; p += cur
            segs.append((cur.copy(), c1, c2, p.copy())); cur = p.copy(); prev_c2 = c2
    if segs: subs.append(segs)
    return subs

SHEETS = []
def sheet(name, fv, ff, zc, mat):      # flat engraving drawn as read from behind (x right, y up) onto the flat back
    m = Mesh(name, [mat])
    for f in ff:                       # triangle by triangle: mitred stroke quads can fold at sharp corners
        for j in range(1, len(f) - 1):
            tri = [fv[f[0]], fv[f[j]], fv[f[j + 1]]]
            if abs((tri[1][0] - tri[0][0]) * (tri[2][1] - tri[0][1]) - (tri[2][0] - tri[0][0]) * (tri[1][1] - tri[0][1])) < 2e-5:
                continue                                                  # zero area
            m.face([(-x, D + SHEET_OFF, zc + y) for x, y in tri], 0, [(0, 1, 0)] * 3)    # from the back: image right = -X
    assert all(abs(p[0]) <= CX + I.ext and abs(p[2]) <= CZ + I.ext for f in ff for p in
               [(-fv[i][0], 0, zc + fv[i][1]) for i in f]), name + " leaves the flat back"
    m.make(); SHEETS.append(m)

def curve_mesh(cu):                   # filled 2D curve / text -> flat (verts, faces)
    tmp = bpy.data.objects.new("_tmp_curve", cu); col.objects.link(tmp)
    bpy.context.view_layer.update()
    me = bpy.data.meshes.new_from_object(tmp.evaluated_get(bpy.context.evaluated_depsgraph_get()))
    out = [(v.co.x, v.co.y) for v in me.vertices], [tuple(p.vertices) for p in me.polygons]
    bpy.data.objects.remove(tmp); bpy.data.curves.remove(cu); bpy.data.meshes.remove(me)
    return out

LOGOS = os.path.join(HERE, "logos")
def svg_logo(svg, npaths, size_mm, by_height, skip=()):
    text = open(os.path.join(LOGOS, svg)).read()
    subs = [s for d in re.findall(r'\sd="([^"]+)"', text)[:npaths] for s in parse_path(d)]
    subs = [s for i, s in enumerate(subs) if i not in skip and i - len(subs) not in skip]
    pts_ = [p for s in subs for seg in s for p in seg]
    x0, x1 = min(p.x for p in pts_), max(p.x for p in pts_); y0, y1 = min(p.y for p in pts_), max(p.y for p in pts_)
    k = size_mm / ((y1 - y0) if by_height else (x1 - x0))
    T = lambda p: ((p.x - (x0 + x1) / 2) * k, -(p.y - (y0 + y1) / 2) * k, 0)
    cu = bpy.data.curves.new("_logo", 'CURVE'); cu.dimensions = '2D'; cu.fill_mode = 'BOTH'; cu.resolution_u = 8
    for s in subs:
        sp = cu.splines.new('BEZIER'); sp.bezier_points.add(len(s) - 1); sp.use_cyclic_u = True
        for j, seg in enumerate(s):
            bp = sp.bezier_points[j]
            bp.co = T(seg[0]); bp.handle_right = T(seg[1]); bp.handle_left = T(s[j - 1][2])
            bp.handle_left_type = bp.handle_right_type = 'FREE'
    print("REPORT %s drawn %.2f x %.2f mm" % (svg, (x1 - x0) * k, (y1 - y0) * k))
    return curve_mesh(cu)
sheet("Logo_Apple", *svg_logo("apple_logo.svg", 1, LOGO_H, True), LOGO_Z, M_ENGRAVE)
sheet("Logo_iPod", *svg_logo("ipod_touch_logotype.svg", 4, WORD_W, False), WORD_Z, M_ENGRAVE)  # first 4 paths = "iPod"

FONT = bpy.data.fonts.load(os.path.join(bpy.utils.system_resource('DATAFILES'), "fonts", "Inter.woff2"))
def text_flat(s):                     # -> verts, faces, (x0, x1, y0, y1) at Blender's size 1
    cu = bpy.data.curves.new("_text", 'FONT'); cu.body = s; cu.font = FONT; cu.resolution_u = 3
    v, f = curve_mesh(cu)
    return v, f, (min(p[0] for p in v), max(p[0] for p in v), min(p[1] for p in v), max(p[1] for p in v))

class Flat:                           # collects flat polygons
    def __init__(self): self.v, self.f = [], []
    def poly(self, pts_):
        i = len(self.v); self.v += list(pts_); self.f.append(tuple(range(i, i + len(pts_))))
    def band(self, p, q, closed=False):
        n = len(p)
        for k in range(n if closed else n - 1):
            self.poly([p[k], p[(k + 1) % n], q[(k + 1) % n], q[k]])
    def stroke(self, pts_, w, closed=False):                      # line of width w along pts, mitred
        n = len(pts_); Lf, Rr = [], []
        for k, (x, y) in enumerate(pts_):
            pa = pts_[k - 1] if (closed or k > 0) else pts_[k]; pb = pts_[(k + 1) % n] if (closed or k < n - 1) else pts_[k]
            d0 = Vector((x - pa[0], y - pa[1])); d1 = Vector((pb[0] - x, pb[1] - y))
            d0 = d0.normalized() if d0.length > 1e-9 else d1.normalized(); d1 = d1.normalized() if d1.length > 1e-9 else d0
            t = d0 + d1; t = t.normalized() if t.length > 1e-6 else d1
            nrm = Vector((-t.y, t.x)); m = (w / 2) / max(t.dot(d1), 0.35)
            Lf.append((x + nrm.x * m, y + nrm.y * m)); Rr.append((x - nrm.x * m, y - nrm.y * m))
        self.band(Lf, Rr, closed)
    def text(self, s, cx, cy, k=None, width=None, height=None):
        v, f, (x0, x1, y0, y1) = text_flat(s)
        k = k or (width / (x1 - x0) if width else height / (y1 - y0))
        i = len(self.v)
        self.v += [((x - (x0 + x1) / 2) * k + cx, (y - (y0 + y1) / 2) * k + cy) for x, y in v]
        self.f += [tuple(i + j for j in face) for face in f]
        return k, (x1 - x0) * k, (y1 - y0) * k

fl = Flat()                           # capacity box
fl.band(rrect(-BOX_W / 2, BOX_W / 2, -BOX_H / 2, BOX_H / 2, BOX_R, 6),
        rrect(-BOX_W / 2 + BOX_LINE, BOX_W / 2 - BOX_LINE, -BOX_H / 2 + BOX_LINE, BOX_H / 2 - BOX_LINE, BOX_R - BOX_LINE, 6), closed=True)
fl.text(CAP_TEXT, 0, CAP_Z - BOX_Z, height=CAP_H)
sheet("Text_Capacity_" + CAP_TEXT, fl.v, fl.f, BOX_Z, M_ENGRAVE)

fl = Flat()                           # small print
ks = None
for t, z in SMALL:
    ks, w_, h_ = fl.text(t, 0, z - SMALL[0][1], k=ks, width=SMALL_W)
    print("REPORT small print %.2f x %.2f mm  %s" % (w_, h_, t))
print("REPORT small print capital height %.2f mm" % (ks * (lambda y: y[1] - y[0])(text_flat("H")[2][2:])))
sheet("Text_Regulatory", fl.v, fl.f, SMALL[0][1], M_FAINT)

# Regulatory marks, left to right in the back view: FCC, crossed-out bin, C-tick (assumed), CE, alert sign, drawn as
# thin outlines like the engraving. Shapes are barely visible in the photos; positions follow them.
MARK_LINE = 0.13
def svg_paths(svg):
    text = open(os.path.join(LOGOS, svg)).read()
    return [parse_path(d) for d in re.findall(r'\sd="([^"]+)"', text)]
def flatten(sub, tol):
    pts_ = []
    for p0, c1, c2, p1 in sub:
        dev = max((c1 - (p0 + (p1 - p0) / 3)).length, (c2 - (p0 + (p1 - p0) * 2 / 3)).length)
        n = max(1, min(24, math.ceil(math.sqrt(dev * 0.75 / tol))))
        for j in range(n):
            t = j / n; u = 1 - t
            pts_.append(p0 * u ** 3 + c1 * 3 * u * u * t + c2 * 3 * u * t * t + p1 * t ** 3)
    pts_.append(sub[-1][3].copy())
    out = []
    for q in pts_:
        if not out or (q - out[-1]).length > 1e-6: out.append(q)
    closed = len(out) > 2 and (out[0] - out[-1]).length < 1e-6
    if closed: out.pop()
    return out, closed
def side(pts_, off, closed):
    n = len(pts_); out = []
    for k, p in enumerate(pts_):
        pa = pts_[k - 1] if (closed or k > 0) else p; pb = pts_[(k + 1) % n] if (closed or k < n - 1) else p
        t = (pb - pa).normalized()
        out.append(p + Vector((-t.y, t.x)) * off)
    return out
def mark(fl, svg, cx, height, skip=(), stroke=None):
    subs = [s for path in svg_paths(svg) for s in path]
    subs = [s for i, s in enumerate(subs) if i not in skip and i - len(subs) not in skip]
    ys = [p.y for s in subs for seg in s for p in (seg[0], seg[3])]
    fine = [flatten(s, 0.006 * (max(ys) - min(ys)) / height) for s in subs]
    shapes = []
    for pts_, closed in fine:
        if stroke is None:
            if len(pts_) > 2: shapes.append(pts_)
        elif closed:
            shapes.append(side(pts_, stroke / 2, True)); shapes.append(side(pts_, -stroke / 2, True))
        else:
            p, q = pts_[0], pts_[-1]; d = (q - p).normalized(); nrm = Vector((-d.y, d.x)); r = stroke / 2; cap = []
            for j in range(13): cap.append(q + (nrm * math.cos(math.pi * j / 12) + d * math.sin(math.pi * j / 12)) * r)
            for j in range(13): cap.append(p + (-nrm * math.cos(math.pi * j / 12) - d * math.sin(math.pi * j / 12)) * r)
            shapes.append(cap)
    xs_ = [p.x for sh in shapes for p in sh]; ys = [p.y for sh in shapes for p in sh]
    x0, x1, y0, y1 = min(xs_), max(xs_), min(ys), max(ys)
    k = (height - MARK_LINE) / (y1 - y0)
    for sh in shapes:
        fl.stroke([((p.x - (x0 + x1) / 2) * k + cx, -(p.y - (y0 + y1) / 2) * k) for p in sh], MARK_LINE, closed=True)

fl = Flat()
mark(fl, "fcc_symbol.svg", -11.3, 2.9)
# the bin's artwork is already thin lines: filled as it is (outlining them made overlapping strips). No bar under it.
bv, bf = svg_logo("weee_symbol.svg", 99, 3.4, True, skip=(-1,))
i0 = len(fl.v)
fl.v += [(x - 6.4, y) for x, y in bv]; fl.f += [tuple(i0 + j for j in f) for f in bf]
CT, CTR, CTW = -1.5, 1.45, 0.4                                     # C-tick, drawn by hand (no 2G supplier code)
ta, tb = Vector((-0.57 * CTR, 0.03 * CTR)), Vector((-0.10 * CTR, -0.50 * CTR))
td = Vector((0.563, 0.826)); tc = tb + td * (-tb.dot(td) + math.sqrt(tb.dot(td) ** 2 - tb.length_squared + CTR * CTR))
d0 = (tb - ta).normalized(); n0, n1 = Vector((-d0.y, d0.x)), Vector((-td.y, td.x))
mit = (n0 + n1).normalized(); mit *= (CTW / 2) / mit.dot(n1)
notch = [tc + n1 * CTW / 2, tb + mit, ta + n0 * CTW / 2, ta - n0 * CTW / 2, tb - mit, tc - n1 * CTW / 2]
a0, a1 = (math.atan2(p.y, p.x) for p in (notch[0], notch[-1]))
span = (a0 - a1) % (2 * math.pi) - 2 * math.pi           # clockwise the long way, from the notch's end to its start
rim_ = [Vector((math.cos(a1 + span * i / 48), math.sin(a1 + span * i / 48))) * CTR for i in range(1, 48)]
fl.stroke([(CT + p.x, p.y) for p in notch + rim_], MARK_LINE, closed=True)
mark(fl, "ce_logo.svg", 6.2, 3.0)
mark(fl, "exclamation_encircled.svg", 11.2, 3.2, stroke=16.0)
x0, x1 = min(p[0] for p in fl.v), max(p[0] for p in fl.v)
print("REPORT marks row x %.2f..%.2f" % (x0, x1))
sheet("Text_RegulatoryMarks", fl.v, fl.f, MARKS_Z, M_FAINT)
bpy.data.fonts.remove(FONT)

# ---- scale to app units, origins at part centres, normals, root ----------------------------------------------------
meshes_all = [body, ant, jack, glass, key, dock] + SHEETS
S_ = Matrix.Diagonal((1 / MM_PER_UNIT,) * 3 + (1,))
parts = [o for o in col.objects if o.type == 'MESH']
for o in parts:
    o.data.transform(S_)
    cs = [v.co for v in o.data.vertices]
    c = (Vector([min(p[i] for p in cs) for i in range(3)]) + Vector([max(p[i] for p in cs) for i in range(3)])) / 2
    o.data.transform(Matrix.Translation(-c)); o.location = c
    o.data.update()
    o.data.name = o.name
for m in meshes_all:                   # normals are directions in (x, d, z) = world axes
    m.set_normals()

root = bpy.data.objects.new("iPodTouch1G_Root", None); col.objects.link(root)
for o in parts:
    o.parent = root
for blk in [m for m in bpy.data.meshes if m.users == 0]:
    bpy.data.meshes.remove(blk)
for blk in [m for m in bpy.data.materials if m.users == 0]:
    bpy.data.materials.remove(blk)

# ---- report ------------------------------------------------------------------------------------------------------
bpy.context.view_layer.update()
def wbox(objs):
    pts_ = [o.matrix_world @ v.co for o in objs for v in o.data.vertices]
    return Vector([min(p[i] for p in pts_) for i in range(3)]), Vector([max(p[i] for p in pts_) for i in range(3)])
lo, hi = wbox([bpy.data.objects["Body"], bpy.data.objects["AntennaWindow"]])
print("REPORT body mm (W, D, H):", [round((hi[i] - lo[i]) * MM_PER_UNIT, 3) for i in range(3)],
      "centre", [round((hi[i] + lo[i]) / 2 * MM_PER_UNIT, 3) for i in range(3)])
total = 0
for o in sorted(parts, key=lambda o: o.name):
    l, h = wbox([o]); o.data.calc_loop_triangles(); total += len(o.data.loop_triangles)
    print("REPORT %-22s size mm %-24s centre mm %-26s tris %d" % (o.name, [round((h[i] - l[i]) * MM_PER_UNIT, 2) for i in range(3)],
          [round((h[i] + l[i]) / 2 * MM_PER_UNIT, 2) for i in range(3)], len(o.data.loop_triangles)))
print("REPORT total tris", total)

bpy.context.preferences.filepaths.save_version = 0     # no .blend1 beside it
bpy.ops.wm.save_as_mainfile(filepath=os.path.join(OUT, NAME + ".blend"), compress=True)
bpy.ops.object.select_all(action='DESELECT')
for o in col.objects:
    o.select_set(o.type in ('MESH', 'EMPTY'))
bpy.ops.wm.usd_export(filepath=os.path.join(OUT, NAME + ".usdz"), selected_objects_only=True,
                      export_materials=True, generate_preview_surface=True, export_textures_mode='NEW',
                      overwrite_textures=True, triangulate_meshes=True, convert_orientation=False,
                      export_animation=False, export_lights=False, export_cameras=False, root_prim_path="/root")
