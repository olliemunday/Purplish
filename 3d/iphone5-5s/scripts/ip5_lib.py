# iPhone 5 / 5s model builder: geometry helpers.
# All geometry is written in millimetres in "front view" terms and converted to model space:
#   front view: x from the LEFT edge, y from the TOP end, z from the BACK face (brief section 3)
#   model: Z up, front faces -Y, centred; 1 unit = 23.71 mm (app convention)
import bpy, math
from mathutils import Vector
from mathutils.geometry import delaunay_2d_cdt

UNIT_MM = 23.71
MM = 1.0 / UNIT_MM
W, H, D = 58.57, 123.83, 7.60
Z_RCH, Z_FCH, Z_EDGE = 0.64, 6.49, 7.13      # rear chamfer end, front chamfer start, housing front edge
CH_W = 0.63                                   # chamfer width seen from the front/back

CORNER_RAW = [(0.005, 12.399), (0.009, 11.233), (0.013, 10.669), (0.017, 10.189), (0.029, 9.749), (0.040, 9.333),
              (0.060, 8.928), (0.167, 7.727), (0.397, 6.501), (0.806, 5.252), (1.429, 4.030), (2.269, 2.904),
              (3.301, 1.936), (4.474, 1.171), (5.712, 0.631), (7.104, 0.267), (8.448, 0.092), (8.865, 0.060),
              (9.281, 0.040), (9.706, 0.025), (10.154, 0.017), (10.701, 0.013), (11.597, 0.009)]
CORNER_EXT = 13.4      # corner zone length along each edge; beyond it the edge is exactly straight


def M(x, y, z):
    """front-view mm -> model mm (X right, Y back, Z up), centred."""
    return (x - W / 2, D / 2 - z, H / 2 - y)


# ---------------------------------------------------------------- outline
def _catmull(pts, sub):
    out = []
    n = len(pts)
    for i in range(n - 1):
        p0 = Vector(pts[max(i - 1, 0)]); p1 = Vector(pts[i]); p2 = Vector(pts[i + 1]); p3 = Vector(pts[min(i + 2, n - 1)])
        def tj(ti, a, b):
            return ti + max((b - a).length, 1e-9) ** 0.5
        t0 = 0.0; t1 = tj(t0, p0, p1); t2 = tj(t1, p1, p2); t3 = tj(t2, p2, p3)
        if i == 0: t0 = t1 - (t2 - t1)
        if i == n - 2: t3 = t2 + (t2 - t1)
        for k in range(sub):
            t = t1 + (t2 - t1) * k / sub
            a1 = p0 * ((t1 - t) / (t1 - t0)) + p1 * ((t - t0) / (t1 - t0)) if t1 != t0 else p1
            a2 = p1 * ((t2 - t) / (t2 - t1)) + p2 * ((t - t1) / (t2 - t1))
            a3 = p2 * ((t3 - t) / (t3 - t2)) + p3 * ((t - t2) / (t3 - t2)) if t3 != t2 else p2
            b1 = a1 * ((t2 - t) / (t2 - t0)) + a2 * ((t - t0) / (t2 - t0))
            b2 = a2 * ((t3 - t) / (t3 - t1)) + a3 * ((t - t1) / (t3 - t1))
            out.append(b1 * ((t2 - t) / (t2 - t1)) + b2 * ((t - t1) / (t2 - t1)))
    out.append(Vector(pts[-1]))
    return out


def corner_curve(nseg=72):
    """(a, b) = (distance from the side, distance from the end), from the side tangent point (0, EXT) to the end
    tangent point (EXT, 0). Symmetrised drawing trace, resampled by angle round (EXT, EXT)."""
    E = CORNER_EXT
    raw = [(0.0, E)] + [(u, v) for (u, v) in CORNER_RAW] + [(E, 0.0)]
    # here raw is (u from end, v from side); as (x=u, y=v) it runs from "on the end" to "on the side"
    dense = _catmull(raw, 24)
    def radius_at(theta, pts):
        # angle measured round (E,E): pi (pointing to -x) ... 3pi/2 (pointing to -y); clamped at the ends
        ar = [(math.atan2(p[1] - E, p[0] - E) % (2 * math.pi), math.hypot(p[0] - E, p[1] - E)) for p in pts]
        if theta <= ar[0][0]: return ar[0][1]
        if theta >= ar[-1][0]: return ar[-1][1]
        for i in range(len(ar) - 1):
            ta, ra = ar[i]; tb, rb = ar[i + 1]
            if ta <= theta <= tb and tb > ta:
                f = (theta - ta) / (tb - ta)
                # interpolate the point, not the radius, to stay on the polyline
                pa = Vector(pts[i]); pb = Vector(pts[i + 1])
                return ((pa + (pb - pa) * f) - Vector((E, E))).length
        return ar[-1][1]
    dense2 = [(p[0], p[1]) for p in dense]
    mirror = [(p[1], p[0]) for p in reversed(dense2)]
    out = []
    for k in range(nseg + 1):
        th = math.pi + (math.pi / 2) * k / nseg
        r1 = radius_at(th, dense2); r2 = radius_at(th, mirror)
        if r1 is None: r1 = r2
        if r2 is None: r2 = r1
        r = 0.5 * (r1 + r2)
        out.append((E + r * math.cos(th), E + r * math.sin(th)))
    # out runs (0,E) [x=u=0: on the end] ... (E,0) [on the side] in (u, v); convert to (a=v, b=u) reversed
    res = [(v, u) for (u, v) in out]          # (a from side, b from end): starts (E,0)?? -> fix order below
    res.sort(key=lambda p: p[0])              # a increasing: from the side tangent (0,E) to the end tangent (E,0)
    res[0] = (0.0, E); res[-1] = (E, 0.0)
    return res


class Outline:
    """Closed body outline in front-view mm, with arclength; s = 0 at the left side, y = 11.60, running up,
    over the top to the right, down the right side, along the bottom to the left, and back up the left side."""
    def __init__(self, extra_left_right_y=(), nseg=72):
        c = corner_curve(nseg)
        E = CORNER_EXT
        pts = []
        # start: left side at mid height going up
        pts.append((0.0, H / 2))
        pts += [(a, b) for (a, b) in c]                               # TL: (0,E) -> (E,0)
        pts += [(W - a, b) for (a, b) in reversed(c)]                 # TR: (W-E,0) -> (W,E)
        pts += [(W - a, H - b) for (a, b) in c]                       # BR: (W, H-E) -> (W-E, H)
        pts += [(a, H - b) for (a, b) in reversed(c)]                 # BL: (E,H) -> (0,H-E)
        # insert exact vertices on the sides at the requested y values
        def insert_y(pts, side_x, yv):
            for i in range(len(pts)):
                a = pts[i]; b = pts[(i + 1) % len(pts)]
                if abs(a[0] - side_x) < 1.0 and abs(b[0] - side_x) < 1.0 and (a[1] - yv) * (b[1] - yv) < 0:
                    f = (yv - a[1]) / (b[1] - a[1])
                    pts.insert(i + 1, (a[0] + (b[0] - a[0]) * f, yv))
                    return
        for yv in extra_left_right_y:
            insert_y(pts, 0.0, yv); insert_y(pts, W, yv)
        # rotate so the list starts at left side y = 11.60
        start = min(range(len(pts)), key=lambda i: (abs(pts[i][0]) > 1.0, abs(pts[i][1] - 11.60)))
        pts = pts[start:] + pts[:start]
        self.P = [Vector(p) for p in pts]
        n = len(self.P)
        self.S = [0.0]
        for i in range(1, n):
            self.S.append(self.S[-1] + (self.P[i] - self.P[i - 1]).length)
        self.L = self.S[-1] + (self.P[0] - self.P[-1]).length
        self.N = []
        for i in range(n):
            t = (self.P[(i + 1) % n] - self.P[i - 1]).normalized()
            nrm = Vector((t.y, -t.x))       # traversal is clockwise on screen (y down): outward = (t.y, -t.x)
            self.N.append(nrm)
        # sanity: outward at the start (left side going up, t = (0,-1)) -> (-1, 0)

    def at(self, s):
        s = s % self.L
        S = self.S; n = len(S)
        lo, hi = 0, n - 1
        if s >= S[-1]:
            i = n - 1; j = 0; s0 = S[-1]; s1 = self.L
        else:
            while hi - lo > 1:
                mid = (lo + hi) // 2
                if S[mid] <= s: lo = mid
                else: hi = mid
            i = lo; j = lo + 1; s0 = S[i]; s1 = S[j]
        f = 0.0 if s1 == s0 else (s - s0) / (s1 - s0)
        p = self.P[i].lerp(self.P[j], f)
        nr = self.N[i].lerp(self.N[j], f).normalized()
        return p, nr

    def s_at(self, side, coord):
        """arclength of the point on `side` ('left','right','top','bottom') at the side's own coordinate
        (y for left/right, x for top/bottom)."""
        n = len(self.P)
        for i in range(n):
            a = self.P[i]; b = self.P[(i + 1) % n]
            sa = self.S[i]; sb = self.S[i + 1] if i + 1 < n else self.L
            if side == 'left' and (a.x > 3 or b.x > 3): continue
            if side == 'right' and (a.x < W - 3 or b.x < W - 3): continue
            if side == 'top' and (a.y > 3 or b.y > 3): continue
            if side == 'bottom' and (a.y < H - 3 or b.y < H - 3): continue
            ca, cb = (a.y, b.y) if side in ('left', 'right') else (a.x, b.x)
            if min(ca, cb) - 1e-9 <= coord <= max(ca, cb) + 1e-9 and ca != cb:
                return sa + (sb - sa) * (coord - ca) / (cb - ca)
        raise ValueError("s_at: %s %s" % (side, coord))

    def samples(self, s0, s1):
        """outline sample arclengths inside [s0, s1] inclusive (s1 may exceed L for wrap)."""
        out = [s0]
        for k in (0, 1):
            for s in self.S:
                ss = s + k * self.L
                if s0 + 1e-6 < ss < s1 - 1e-6: out.append(ss)
        out.append(s1)
        return out

    def shell(self, s, inset, z):
        p, n = self.at(s)
        q = p - n * inset
        return M(q.x, q.y, z)

    def normal3(self, s):
        p, n = self.at(s)
        return Vector((n.x, 0.0, -n.y))


# ---------------------------------------------------------------- 2D shapes (lists of (u, v))
def circle(r, n=64, cx=0.0, cy=0.0, a0=0.0):
    return [(cx + r * math.cos(a0 + 2 * math.pi * i / n), cy + r * math.sin(a0 + 2 * math.pi * i / n)) for i in range(n)]


def pill(length, width, n=24, cx=0.0, cy=0.0, vertical=False):
    """stadium, long axis along u (or v if vertical); n segments per end cap."""
    r = width / 2; hl = max(length / 2 - r, 0.0)
    pts = []
    for i in range(n + 1):
        a = -math.pi / 2 + math.pi * i / n
        pts.append((hl + r * math.cos(a), r * math.sin(a)))
    for i in range(n + 1):
        a = math.pi / 2 + math.pi * i / n
        pts.append((-hl + r * math.cos(a), r * math.sin(a)))
    if vertical: pts = [(-y, x) for (x, y) in pts]
    return [(cx + x, cy + y) for (x, y) in pts]


def rrect(w, h, r, n=8, cx=0.0, cy=0.0):
    r = min(r, w / 2, h / 2)
    pts = []
    for (sx, sy, a0) in ((1, 1, 0.0), (-1, 1, math.pi / 2), (-1, -1, math.pi), (1, -1, 3 * math.pi / 2)):
        ox = sx * (w / 2 - r); oy = sy * (h / 2 - r)
        for i in range(n + 1):
            a = a0 + (math.pi / 2) * i / n
            pts.append((cx + ox + r * math.cos(a), cy + oy + r * math.sin(a)))
    return pts


def poly_offset(pts, d):
    """offset a closed polyline outward (d > 0) by vertex normals; orientation independent."""
    n = len(pts)
    area = sum(pts[i][0] * pts[(i + 1) % n][1] - pts[(i + 1) % n][0] * pts[i][1] for i in range(n))
    sgn = 1.0 if area > 0 else -1.0
    out = []
    for i in range(n):
        p0 = Vector(pts[i - 1]); p1 = Vector(pts[i]); p2 = Vector(pts[(i + 1) % n])
        e1 = (p1 - p0); e2 = (p2 - p1)
        if e1.length < 1e-12: e1 = e2
        if e2.length < 1e-12: e2 = e1
        n1 = Vector((e1.y, -e1.x)).normalized() * sgn; n2 = Vector((e2.y, -e2.x)).normalized() * sgn
        m = (n1 + n2)
        if m.length < 1e-9: m = n1
        m.normalize()
        k = 1.0 / max(m.dot(n1), 0.3)
        out.append((p1.x + m.x * d * k, p1.y + m.y * d * k))
    return out


def pt_in_poly(x, y, poly):
    inside = False
    n = len(poly)
    j = n - 1
    for i in range(n):
        xi, yi = poly[i]; xj, yj = poly[j]
        if (yi > y) != (yj > y) and x < (xj - xi) * (y - yi) / (yj - yi) + xi:
            inside = not inside
        j = i
    return inside


def cdt(outer, holes=(), extra_edges=(), eps=1e-6, points=()):
    """Constrained Delaunay of a polygon with holes. extra_edges: list of ((u,v),(u,v)) constraint segments.
    Returns (verts2d, triangles)."""
    verts = []; edges = []
    def add_loop(loop):
        o = len(verts)
        verts.extend(Vector(p) for p in loop)
        edges.extend((o + i, o + (i + 1) % len(loop)) for i in range(len(loop)))
    add_loop(outer)
    for hl in holes: add_loop(hl)
    for (a, b) in extra_edges:
        o = len(verts); verts.append(Vector(a)); verts.append(Vector(b)); edges.append((o, o + 1))
    verts.extend(Vector(p) for p in points)
    v, e, f, ov, oe, of = delaunay_2d_cdt(verts, edges, [], 0, eps, False)
    tris = []
    for t in f:
        cx = sum(v[i].x for i in t) / len(t); cy = sum(v[i].y for i in t) / len(t)
        if not pt_in_poly(cx, cy, outer): continue
        if any(pt_in_poly(cx, cy, hl) for hl in holes): continue
        tris.append(list(t))
    return [(p.x, p.y) for p in v], tris


# ---------------------------------------------------------------- mesh builder
class MB:
    def __init__(self, slots):
        self.slots = list(slots)
        self.v = []; self.f = []; self.fm = []

    def slot(self, name):
        if name not in self.slots: self.slots.append(name)
        return self.slots.index(name)

    def add(self, verts, faces, mat, hint):
        """hint: ('dir', vec) | ('radial',) | ('hole', axis_pt, out_dir) | ('boss', axis_pt, out_dir) | ('away', pt)"""
        o = len(self.v)
        V = [Vector(p) for p in verts]
        per_face = isinstance(mat, (list, tuple))
        mi = None if per_face else self.slot(mat)
        for fi, f in enumerate(faces):
            if per_face: mi = self.slot(mat[fi])
            if len(set(f)) < 3: continue
            c = sum((V[i] for i in f), Vector()) / len(f)
            nrm = Vector()
            for i in range(len(f)):
                a = V[f[i]]; b = V[f[(i + 1) % len(f)]]
                nrm += a.cross(b)
            if nrm.length < 1e-14: continue
            k = hint[0]
            if k == 'dir': ref = Vector(hint[1])
            elif k == 'radial': ref = Vector((c.x, 0.0, c.z))
            elif k == 'away': ref = c - Vector(hint[1])
            elif k in ('hole', 'boss'):
                ax = Vector(hint[1]); od = Vector(hint[2]).normalized()
                rv = (c - ax); rv = rv - od * rv.dot(od)
                if rv.length > 1e-9: rv.normalize()
                ref = (-rv if k == 'hole' else rv) + od * 0.35
            else: raise ValueError(k)
            ff = list(f) if nrm.dot(ref) >= 0 else list(reversed(f))
            self.f.append([o + i for i in ff]); self.fm.append(mi)
        self.v.extend(V)

    def loft(self, loops, mat, hint, closed=True):
        n = len(loops[0])
        verts = [p for lp in loops for p in lp]
        faces = []
        for r in range(len(loops) - 1):
            for i in range(n if closed else n - 1):
                j = (i + 1) % n
                faces.append([r * n + i, r * n + j, (r + 1) * n + j, (r + 1) * n + i])
        self.add(verts, faces, mat, hint)

    def fan(self, loop, mat, hint, centre=None):
        c = Vector(centre) if centre is not None else sum((Vector(p) for p in loop), Vector()) / len(loop)
        n = len(loop)
        self.add(list(loop) + [c], [[i, (i + 1) % n, n] for i in range(n)], mat, hint)

    def planar(self, mapf, outer, holes, mat, hint, extra_edges=()):
        v2, tris = cdt(outer, holes, extra_edges)
        self.add([mapf(u, v) for (u, v) in v2], tris, mat, hint)

    def stack(self, mapf, loopf, groups, kind, axis_pt, out_dir, cap=None):
        """mapf(u, v, depth) -> model mm. loopf(shrink) -> 2D loop (same count for every shrink).
        groups: list of (material, [(shrink, depth), ...]); each group is one smooth patch.
        cap: material for a fan closing the last loop (or None)."""
        hint = (kind, axis_pt, out_dir)
        last = None
        for mat, prof in groups:
            loops = [[mapf(u, v, dp) for (u, v) in loopf(sh)] for (sh, dp) in prof]
            if len(loops) > 1: self.loft(loops, mat, hint)
            last = (loops[-1], prof[-1])
        if cap is not None and last is not None:
            self.fan(last[0], cap, ('dir', out_dir))

    def build(self, name, origin=(0.0, 0.0, 0.0), collection=None):
        """origin in model mm. Returns (object). Mesh has empty material slots named by self.slots (custom prop)."""
        me = bpy.data.meshes.new(name)
        ox, oy, oz = origin
        me.from_pydata([((p.x - ox) * MM, (p.y - oy) * MM, (p.z - oz) * MM) for p in self.v], [], self.f)
        me.polygons.foreach_set("material_index", self.fm)
        me.polygons.foreach_set("use_smooth", [True] * len(self.f))
        for sname in self.slots: me.materials.append(None)
        me["slots"] = list(self.slots)
        me["origin_units"] = [ox * MM, oy * MM, oz * MM]
        me.update()
        return me
