# Rear markings as separate, hideable overlay meshes (own vectors; no photo textures, nothing traced from Apple images).
# Apple logo: Commons SVG as is. "iPhone": glyphs of the Commons "iPhone 4" logo SVG (the "4" dropped).
# Legal lines + "0682": PT Sans (OFL; the hardware uses Myriad). FCC / CE / bin: outline ribbons round the Commons
# solid shapes. Alert sign: drawn here. No IMEI or serial (the 4 / 4S back glass carries none).
# Placement and sizes are ESTIMATED: read from an Apple press image at 6.38 px/mm (+-0.3 mm), not dimensioned anywhere.
import bpy, math, os
from mathutils import Vector

SVG_DIR = os.path.join(BUILD_DIR, "svg") + os.sep
FONT_PATH = "/System/Library/Fonts/Supplemental/PTSans.ttc"
LIFT = 0.02          # mm proud of the back face (overlay; avoids z-fighting)
LINE_W = 0.085       # outline stroke of the regulatory symbols, mm

TEXT = {
    "4": ("Designed by Apple in California  Assembled in China",
          "Model A1332  EMC 380A  FCC ID: BCG-E2380A  IC: 579C-E2380A"),
    "4s": ("Designed by Apple in California  Assembled in China",
           "Model A1387  EMC 2430  FCC ID: BCG-E2430A  IC: 579C-E2430A"),
}

def svg_shapes(path, seg=16):
    before = set(bpy.data.objects); bcol = set(bpy.data.collections)
    bpy.ops.import_curve.svg(filepath=path)
    new = [o for o in bpy.data.objects if o not in before]
    shapes = []
    for o in new:
        mw = o.matrix_world
        loops = []
        for sp in o.data.splines:
            pts = []
            if sp.type == 'BEZIER':
                bp = sp.bezier_points; n = len(bp)
                rng = range(n) if sp.use_cyclic_u else range(n - 1)
                for i in rng:
                    a = bp[i]; b = bp[(i + 1) % n]
                    p0 = a.co; p1 = a.handle_right; p2 = b.handle_left; p3 = b.co
                    for j in range(seg):
                        t = j / seg
                        q = p0 * (1 - t) ** 3 + p1 * 3 * t * (1 - t) ** 2 + p2 * 3 * t * t * (1 - t) + p3 * t ** 3
                        w = mw @ q; pts.append((w.x, w.y))
            else:
                for p in sp.points:
                    w = mw @ Vector(p.co[:3]); pts.append((w.x, w.y))
            loops.append(clean_loop(pts))
        shapes.append([l for l in loops if len(l) > 2])
    for o in new:
        d = o.data; bpy.data.objects.remove(o, do_unlink=True)
        if d.users == 0: bpy.data.curves.remove(d)
    for c in list(bpy.data.collections):
        if c not in bcol and not c.objects: bpy.data.collections.remove(c)
    for m in list(bpy.data.materials):
        if m.name.startswith("SVGMat") and m.users == 0: bpy.data.materials.remove(m)
    return shapes


def clean_loop(pts, tol=1e-7):
    """drop duplicate and collinear points."""
    cl = []
    for p in pts:
        if not cl or (abs(p[0] - cl[-1][0]) + abs(p[1] - cl[-1][1])) > tol: cl.append(p)
    if len(cl) > 2 and (abs(cl[0][0] - cl[-1][0]) + abs(cl[0][1] - cl[-1][1])) < tol: cl.pop()
    out = []
    n = len(cl)
    for i in range(n):
        a = Vector(cl[i - 1]); b = Vector(cl[i]); c = Vector(cl[(i + 1) % n])
        e1 = b - a; e2 = c - b
        if e1.length > 0 and e2.length > 0 and abs(e1.normalized().cross(e2.normalized())) < 1e-6 and e1.dot(e2) > 0: continue
        out.append(cl[i])
    return out


def bbox(loops):
    xs = [p[0] for l in loops for p in l]; ys = [p[1] for l in loops for p in l]
    return min(xs), min(ys), max(xs), max(ys)


def nest(loops):
    """even-odd nesting -> list of (outer, [holes])."""
    depth = []
    for i, l in enumerate(loops):
        d = 0; parent = None
        for j, m in enumerate(loops):
            if i != j and pt_in_poly(l[0][0], l[0][1], m):
                d += 1
        depth.append(d)
    res = []
    for i, l in enumerate(loops):
        if depth[i] % 2 == 0:
            holes = [m for j, m in enumerate(loops) if depth[j] == depth[i] + 1 and pt_in_poly(m[0][0], m[0][1], l)]
            res.append((l, holes))
    return res


def text_loops(body, size=1.0, spacing=1.0):
    """PT Sans text as filled triangles: returns (verts2d, tris) with the baseline at y = 0, x from 0."""
    font = None
    for f in bpy.data.fonts:
        if f.filepath == FONT_PATH: font = f
    if font is None: font = bpy.data.fonts.load(FONT_PATH)
    cu = bpy.data.curves.new("_txt", 'FONT')
    cu.body = body; cu.font = font; cu.size = size; cu.space_character = spacing
    cu.resolution_u = 6; cu.fill_mode = 'BOTH'; cu.align_x = 'LEFT'
    ob = bpy.data.objects.new("_txt", cu)
    bpy.context.scene.collection.objects.link(ob)
    bpy.context.view_layer.update()
    dg = bpy.context.evaluated_depsgraph_get()
    me = bpy.data.meshes.new_from_object(ob.evaluated_get(dg))
    v = [(p.co.x, p.co.y) for p in me.vertices]
    f = [list(p.vertices) for p in me.polygons]
    bpy.data.meshes.remove(me)
    bpy.data.objects.remove(ob, do_unlink=True)
    bpy.data.curves.remove(cu)
    return v, f


def fit_text(body, cap_h, width):
    """text sized to a cap height, tracked to a width. Returns (verts, faces) with x in [0, width], y up, baseline 0."""
    v, f = text_loops("H", 1.0)
    unit_cap = max(p[1] for p in v)
    size = cap_h / unit_cap
    sp = 1.0
    for it in range(4):
        v, f = text_loops(body, size, sp)
        x0 = min(p[0] for p in v); x1 = max(p[0] for p in v)
        w = x1 - x0
        if abs(w - width) < 0.01: break
        sp *= 1.0 + (width - w) / w * 1.15
    x0 = min(p[0] for p in v); x1 = max(p[0] for p in v)
    k = width / (x1 - x0)
    return [((p[0] - x0) * k, p[1]) for p in v], f, size, sp


def markings(model, OL):
    out = {}
    RB = lambda u, v: M(W - u, v, -LIFT)             # rear-view mm (SIM side left) -> model, lifted off the back
    BDIR = (0, 1, 0)
    CX = W / 2

    def fill(mb, loops, mat):
        for outer, holes in nest(loops):
            mb.planar(RB, outer, holes, mat, ('dir', BDIR))

    def ribbon(mb, loop, mat, w=LINE_W):
        a = loop; b = poly_offset(loop, -w)
        n = len(a)
        mb.add([RB(*p) for p in a] + [RB(*p) for p in b], [[i, (i + 1) % n, n + (i + 1) % n, n + i] for i in range(n)], mat, ('dir', BDIR))

    def place(loops, box, keep_aspect=True, src=None):
        """map loops (y up) into rear-view box (x0, y0, x1, y1), y down."""
        sx0, sy0, sx1, sy1 = src or bbox(loops)
        x0, y0, x1, y1 = box
        kx = (x1 - x0) / (sx1 - sx0); ky = (y1 - y0) / (sy1 - sy0)
        if keep_aspect:
            kx = ky = min(kx, ky)
            x0 = (box[0] + box[2]) / 2 - kx * (sx1 - sx0) / 2; y0 = (box[1] + box[3]) / 2 - ky * (sy1 - sy0) / 2
        return [[(x0 + (p[0] - sx0) * kx, y0 + (sy1 - p[1]) * ky) for p in l] for l in loops]

    # ---- Apple logo: 12.7 wide, centre 28.3 from the top
    logo = MB(['logo'])
    sh = svg_shapes(SVG_DIR + "commons_Apple_logo_black.svg", 24)
    loops = [l for s in sh for l in s]
    box = (CX - 6.35, 20.5, CX + 6.35, 36.1)
    fill(logo, place(loops, box), 'logo')
    out['logo_apple'] = (logo, M(W / 2, (box[1] + box[3]) / 2, 0.0))

    # ---- "iPhone" wordmark: 13.45 wide, 82.3 .. 85.9 from the top
    wm = MB(['wordmark'])
    sh = [s for s in svg_shapes(SVG_DIR + "commons_IPhone_4_logo.svg", 12) if s]
    sh.sort(key=lambda s: bbox(s)[0])
    letters = []
    for s in sh:
        b = bbox(s)
        if letters and b[0] < letters[-1][1] - 1e-6:
            letters[-1][0].extend(s); letters[-1][1] = max(letters[-1][1], b[2])
        else:
            letters.append([list(s), b[2]])
    letters = letters[:-1]                             # drop the "4"
    loops = [l for L_, _ in letters for l in L_]
    wbox = (CX - 6.73, 82.3, CX + 6.73, 85.9)
    fill(wm, place(loops, wbox), 'wordmark')
    out['wordmark_iphone'] = (wm, M(W / 2, (wbox[1] + wbox[3]) / 2, 0.0))

    # ---- legal lines (x0, x1, baseline y, cap height)
    lt = MB(['legal'])
    lines = ((CX - 13.85, CX + 13.85, 90.80, 0.80), (CX - 16.15, CX + 16.15, 92.25, 0.80))
    for body, (x0, x1, base, cap) in zip(TEXT[model], lines):
        v, f, size, sp = fit_text(body, cap, x1 - x0)
        lt.add([RB(x0 + p[0], base - p[1]) for p in v], f, 'legal', ('dir', BDIR))
    out['legal_text'] = (lt, M(W / 2, 91.5, 0.0))

    # ---- regulatory symbols (outline style): FC, crossed bin, CE, 0682, alert sign
    sy = MB(['legal'])
    yc = 96.4
    sh = svg_shapes(SVG_DIR + "commons_FCC-Symbol.svg", 12)
    loops = [l for s in sh for l in s]
    for l in place(loops, (17.9, yc - 1.75, 23.3, yc + 1.75), keep_aspect=False): ribbon(sy, l, 'legal')
    sh = svg_shapes(SVG_DIR + "commons_WEEE_symbol_vectors.svg", 10)
    loops = [l for s in sh for l in s if bbox([l])[3] > 0.03]          # crossed bin, without the bar underneath
    for l in place(loops, (23.8, yc - 1.95, 27.4, yc + 1.95), keep_aspect=False): ribbon(sy, l, 'legal', LINE_W * 0.9)
    sh = svg_shapes(SVG_DIR + "commons_Conformit_Europ_enne_logo_.svg", 16)
    loops = [l for s in sh for l in s]
    for l in place(loops, (27.9, yc - 1.65, 33.1, yc + 1.65), keep_aspect=False): ribbon(sy, l, 'legal')
    v, f, size, sp = fit_text("0682", 0.70, 2.3)
    sy.add([RB(33.6 + p[0], yc + 0.35 - p[1]) for p in v], f, 'legal', ('dir', BDIR))
    cx = 38.6
    ribbon(sy, circle(1.85, 72, cx, yc), 'legal')
    ribbon(sy, circle(1.52, 64, cx, yc), 'legal')
    ribbon(sy, rrect(0.44, 1.30, 0.05, 3, cx, yc - 0.33), 'legal')
    ribbon(sy, rrect(0.44, 0.44, 0.05, 3, cx, yc + 0.80), 'legal')
    out['legal_symbols'] = (sy, M(W / 2, yc, 0.0))
    return out
