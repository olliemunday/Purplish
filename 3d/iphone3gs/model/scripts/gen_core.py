# iPhone 3GS generator - core geometry (all maths in mm, meshes written in metres)
import bpy, bmesh, math, numpy as np

MM = 0.001
HX, HY, T = 31.05, 57.75, 12.3          # half width, half length, thickness
ZF = T / 2                               # z of front face (d = 0)
R0, NEXP = 13.75, 2.85                   # plan corner: superellipse fitted to drawing (rms 0.055 mm)
CC = HX - R0                             # start of corner curve, measured from ridge end
YE = HY - HX                             # y of ridge end points (patch lines in drawing at 31.05 from ends)
MG, NMID = 12, 16                        # segments per corner half / along straight mid section
D_SEAM = 2.51                            # depth of ring/shell seam below front face (drawing)
U_C = 10.0                               # inset where spoke rings hand over to grid rings
NS = 18                                  # spoke ring count seam -> U_C
ALPHA_P = 6.0                            # mm per radian weighting, profile sampling
ALPHA_C = 12.0                           # mm per radian weighting, plan corner sampling

# (u = inset from max outline, d = depth below front face), digitised from the Apple drawing (800 dpi)
PROFILE_SHELL = [(0.22,2.51),(0.15,2.9),(0.09,3.3),(0.03,3.7),(0.0,4.0),(0.02,4.4),(0.07,4.9),(0.13,5.3),
 (0.20,5.55),(0.28,5.8),(0.37,6.0),(0.48,6.2),(0.60,6.4),(0.75,6.65),(0.93,6.9),(1.03,7.03),(1.22,7.28),
 (1.42,7.5),(1.72,7.8),(2.02,8.1),(3,8.86),(4,9.45),(5,9.9),(6,10.29),(7,10.6),(8,10.89),(9,11.1),(10,11.3),
 (11,11.46),(12.2,11.62),(13.5,11.75),(14.7,11.87),(16,11.97),(17.3,12.04),(18.5,12.10),(19.8,12.16),
 (21,12.19),(23.6,12.26),(26,12.29),(28.5,12.30),(31.05,12.30)]

def _smooth_profile():
    P = np.array(PROFILE_SHELL, float)
    Pm = P[::-1][1:].copy(); Pm[:,0] = 2*HX - Pm[:,0]
    d0 = P[0] - P[1]; d0 /= np.linalg.norm(d0)
    pre = np.array([P[0] + d0*t for t in (3.0, 2.0, 1.0)])
    Q = np.vstack([pre, P, Pm])
    seg = np.linalg.norm(np.diff(Q, axis=0), axis=1); s = np.concatenate([[0], np.cumsum(seg)])
    step = 0.02
    sr = np.arange(0, s[-1], step)
    X = np.interp(sr, s, Q[:,0]); Y = np.interp(sr, s, Q[:,1])
    sig = 0.45/step
    k = np.arange(-int(4*sig), int(4*sig)+1); g = np.exp(-0.5*(k/sig)**2); g /= g.sum()
    Xs = np.convolve(X, g, mode='same'); Ys = np.convolve(Y, g, mode='same')
    i0 = int(np.argmax(Ys >= D_SEAM))
    i1 = int(np.argmax(Xs >= HX))
    U = Xs[i0:i1+1].copy(); D = Ys[i0:i1+1].copy()
    U -= U.min()
    U[-1] = HX; D[-1] = T
    D[0] = D_SEAM
    # scale depth slightly so that the ridge is exactly T
    return U, D

PU, PD = _smooth_profile()
_seg = np.sqrt(np.diff(PU)**2 + np.diff(PD)**2)
PS = np.concatenate([[0], np.cumsum(_seg)])
IB = int(np.argmin(PU))                  # belt index (max outline)
U_SEAM = float(PU[0]); D_BELT = float(PD[IB])

def u_of_d(d):
    d = np.asarray(d, float)
    back = np.interp(d, PD[IB:], PU[IB:])
    front = np.interp(d, PD[:IB+1], PU[:IB+1])
    return np.where(d >= D_BELT, back, front)

def d_of_u_back(u):
    return np.interp(u, PU[IB:], PD[IB:])

def profile_rings():
    """(u,d) of body rings: seam .. U_C (spoke rings), weighted by arc length + turn."""
    iC = int(np.argmax((PU >= U_C) & (np.arange(len(PU)) > IB)))
    ang = np.arctan2(np.diff(PD[:iC+1]), np.diff(PU[:iC+1]))
    turn = np.concatenate([[0], np.abs(np.diff(ang))])
    w = np.concatenate([[0], np.cumsum(_seg[:iC] + ALPHA_P*turn)])
    tg = np.linspace(0, w[-1], NS+1)
    idx = np.interp(tg, w, np.arange(iC+1))
    u = np.interp(idx, np.arange(iC+1), PU[:iC+1]); d = np.interp(idx, np.arange(iC+1), PD[:iC+1])
    u[-1] = U_C; d[-1] = float(d_of_u_back(U_C))
    return list(zip(u.tolist(), d.tolist()))

_HC = {}
def half_contour(m):
    """m+1 points (p,q) on the unit outline, from mid-section boundary (HX,0) to the corner diagonal."""
    if m in _HC: return _HC[m]
    if m == 0:
        r = np.array([[HX, 0.0]])
    else:
        a = np.linspace(0, CC, 80, endpoint=False)
        line = np.stack([np.full_like(a, HX), a], 1)
        t = (np.linspace(0, 1, 900)**1.7) * (math.pi/4)
        arc = np.stack([CC + R0*np.cos(t)**(2/NEXP), CC + R0*np.sin(t)**(2/NEXP)], 1)
        P = np.vstack([line, arc])
        seg = np.diff(P, axis=0); L = np.linalg.norm(seg, axis=1)
        ang = np.unwrap(np.arctan2(seg[:,1], seg[:,0])); turn = np.concatenate([[0], np.abs(np.diff(ang))])
        w = np.concatenate([[0], np.cumsum(L + ALPHA_C*turn)])
        tg = np.linspace(0, w[-1], m+1)
        r = np.stack([np.interp(tg, w, P[:,0]), np.interp(tg, w, P[:,1])], 1)
        r[0] = (HX, 0.0)
        dg = 0.5*(r[-1,0] + r[-1,1]); r[-1] = (dg, dg)
    _HC[m] = r
    return r

def quad_pts(m):
    """2m+1 unit points (p,q): boundary -> diagonal -> centre line."""
    S = half_contour(m)
    E = S[::-1][:, ::-1]
    return np.vstack([S, E[1:]]) if m > 0 else S

def ring_loop(u, m=MG):
    """Closed CCW loop of xy points (N = 2*NMID + 8m) at inset u (homothetic about ridge ends)."""
    s = 1 - u/HX
    Q = quad_pts(m) * s
    ys = np.linspace(-YE, YE, NMID+1)
    pts = [(s*HX, y) for y in ys]
    pts += [(Q[j,0], YE + Q[j,1]) for j in range(1, 2*m+1)]
    pts += [(-Q[j,0], YE + Q[j,1]) for j in range(2*m-1, -1, -1)]
    pts += [(-s*HX, y) for y in ys[::-1][1:]]
    pts += [(-Q[j,0], -YE - Q[j,1]) for j in range(1, 2*m+1)]
    pts += [(Q[j,0], -YE - Q[j,1]) for j in range(2*m-1, 0, -1)]
    return np.array(pts)

def offset_loop(P, delta):
    """Offset closed CCW loop inward by delta (true offset along normals)."""
    t = np.roll(P, -1, axis=0) - np.roll(P, 1, axis=0)
    t /= np.linalg.norm(t, axis=1)[:, None]
    n = np.stack([-t[:,1], t[:,0]], 1)
    return P + n*delta

# ---------------- surface evaluators (for conforming detail parts) ----------------
def _corner_far(p_abs, s):
    """outline coordinate (other axis, measured from ridge end) for abs coordinate p at scale s."""
    p_abs = np.asarray(p_abs, float)
    t = np.clip((p_abs - s*CC)/(s*R0), 0, 1)
    return s*(CC + R0*(1 - t**NEXP)**(1/NEXP))

def top_y(x, d):
    """|y| of the top/bottom wall at given x and depth d."""
    u = u_of_d(d); s = 1 - u/HX
    return YE + _corner_far(np.abs(x), s)

def side_x(y, d):
    """|x| of the side wall at given y and depth d."""
    u = u_of_d(d); s = 1 - u/HX
    q = np.clip(np.abs(y) - YE, 0, None)
    return _corner_far(q, s)

def back_depth(x, y):
    """depth d of back surface below front face at plan position (x,y)."""
    p = abs(x); q = max(abs(y) - YE, 0.0)
    lo, hi = max(p, q)/HX, 1.0
    def inside(s):
        if s <= 0: return False
        a = max(p - s*CC, 0)/(s*R0); b = max(q - s*CC, 0)/(s*R0)
        return a**NEXP + b**NEXP <= 1.0
    lo = min(lo, 1.0)
    for _ in range(60):
        mid = 0.5*(lo+hi)
        if inside(mid): hi = mid
        else: lo = mid
    u = HX*(1 - hi)
    return float(d_of_u_back(u))

# ---------------- mesh helpers ----------------
class QuadSoup:
    def __init__(self):
        self.v = []; self.idx = {}; self.f = []; self.fm = []; self.crease = set()
    def vid(self, p):
        k = (round(p[0], 4), round(p[1], 4), round(p[2], 4))
        i = self.idx.get(k)
        if i is None:
            i = len(self.v); self.idx[k] = i; self.v.append((p[0], p[1], p[2]))
        return i
    def face(self, pts, mat=0):
        ids = []
        for p in pts:
            i = self.vid(p)
            if i not in ids: ids.append(i)
        if len(ids) >= 3:
            self.f.append(ids); self.fm.append(mat)
    def crease_edge(self, p, q, w=1.0):
        a, b = self.vid(p), self.vid(q)
        if a != b: self.crease.add((min(a,b), max(a,b), w))
    def strip(self, A, B, mat=0, closed=False):
        n = len(A)
        rng = range(n) if closed else range(n-1)
        for i in rng:
            j = (i+1) % n
            self.face([A[i], A[j], B[j], B[i]], mat)
    def to_object(self, name, coll, mats=(), origin=(0,0,0), smooth=True, sharp_angle=None):
        o3 = np.array(origin, float)
        me = bpy.data.meshes.new(name)
        verts = [tuple(((np.array(v) - o3)*MM).tolist()) for v in self.v]
        me.from_pydata(verts, [], self.f)
        for m in mats: me.materials.append(m)
        me.polygons.foreach_set('material_index', self.fm)
        bm = bmesh.new(); bm.from_mesh(me)
        bmesh.ops.recalc_face_normals(bm, faces=bm.faces)
        if self.crease:
            lay = bm.edges.layers.float.get('crease_edge') or bm.edges.layers.float.new('crease_edge')
            bm.verts.ensure_lookup_table()
            for a, b, w in self.crease:
                e = bm.edges.get((bm.verts[a], bm.verts[b]))
                if e: e[lay] = w
        bm.to_mesh(me); bm.free()
        if smooth:
            me.polygons.foreach_set('use_smooth', [True]*len(me.polygons))
        if sharp_angle is not None:
            me.set_sharp_from_angle(angle=math.radians(sharp_angle))
        me.update()
        ob = bpy.data.objects.new(name, me)
        ob.location = tuple((o3*MM).tolist())
        coll.objects.link(ob)
        return ob

def ring3(u, m, z):
    P = ring_loop(u, m)
    return [(x, y, z) for x, y in P]

def quadrant_lists(u, m, z):
    """per-quadrant point lists (boundary->diag->centre) for the 4 quadrants, and the two mid strips."""
    s = 1 - u/HX
    Q = quad_pts(m) * s
    quads = []
    for sx, sy in ((1,1), (-1,1), (-1,-1), (1,-1)):
        quads.append([(sx*Q[j,0], sy*(YE + Q[j,1]), z) for j in range(len(Q))])
    ys = np.linspace(-YE, YE, NMID+1)
    mids = [[(sx*s*HX, y, z) for y in ys] for sx in (1, -1)]
    return quads, mids

def bridge_rings(qs, a, b, mat=0):
    """a, b = (u, m, z); b.m == a.m or a.m - 1"""
    qa, ma_ = quadrant_lists(*a); qb, mb_ = quadrant_lists(*b)
    for A, B in zip(ma_, mb_):
        qs.strip(A, B, mat)
    m = a[1]
    for O, I in zip(qa, qb):
        if b[1] == m:
            qs.strip(O, I, mat)
        else:
            for j in range(0, m-1):
                qs.face([O[j], O[j+1], I[j+1], I[j]], mat)
            qs.face([O[m-1], O[m], O[m+1], I[m-1]], mat)
            for j in range(m+1, 2*m):
                qs.face([O[j], O[j+1], I[j-1], I[j-2]], mat)

def get_coll(name, parent=None):
    c = bpy.data.collections.get(name)
    if c is None:
        c = bpy.data.collections.new(name)
        (parent or bpy.context.scene.collection).children.link(c)
    return c

def mat(name, base=(0.8,0.8,0.8), metallic=0.0, rough=0.5, **kw):
    m = bpy.data.materials.get(name)
    if m is None:
        m = bpy.data.materials.new(name)
    m.use_nodes = True
    b = m.node_tree.nodes.get('Principled BSDF')
    b.inputs['Base Color'].default_value = (*base, 1)
    b.inputs['Metallic'].default_value = metallic
    b.inputs['Roughness'].default_value = rough
    for k, v in kw.items():
        if k in b.inputs:
            inp = b.inputs[k]
            inp.default_value = (*v, 1) if isinstance(v, tuple) and len(v) == 3 else v
    m.diffuse_color = (*base, 1); m.metallic = metallic; m.roughness = rough
    return m
