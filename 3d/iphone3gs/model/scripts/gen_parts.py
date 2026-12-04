# iPhone 3GS generator - detail parts (buttons, ports, camera, front details, cutters)
import bpy, bmesh, math, numpy as np
from mathutils import Vector
import gen_core as G
import gen_build as B
from gen_core import MM, HX, HY, T, ZF, QuadSoup, get_coll

# ---------------- frames ----------------
def F_top(x0, z0):    return lambda a, b, c: (x0 + a, c, z0 + b)
def F_bottom(x0, z0): return lambda a, b, c: (x0 + a, -c, z0 + b)
def F_left(y0, z0):   return lambda a, b, c: (-c, y0 + a, z0 + b)
def F_front(x0, y0):  return lambda a, b, c: (x0 + a, y0 + b, c)
def F_generic(o, A, Bv, C):
    o = np.array(o, float); A = np.array(A, float); Bv = np.array(Bv, float); C = np.array(C, float)
    return lambda a, b, c: tuple((o + a*A + b*Bv + c*C).tolist())

def S_top(x0, z0):  return lambda a, b: float(G.top_y(x0 + a, ZF - (z0 + b)))
def S_left(y0, z0): return lambda a, b: float(G.side_x(y0 + a, ZF - (z0 + b)))

# ---------------- 2D shapes ----------------
def rr_rows(w, r, nb_mid, n_arc):
    hw = w/2; rows = []
    for k in range(n_arc + 1):
        th = -math.pi/2 + (math.pi/2)*k/n_arc
        rows.append(-(hw - r) + r*math.sin(th))
    if hw - r > 1e-6:
        for k in range(1, nb_mid + 1):
            rows.append(-(hw - r) + 2*(hw - r)*k/nb_mid)
    for k in range(1, n_arc + 1):
        th = (math.pi/2)*k/n_arc
        rows.append((hw - r) + r*math.sin(th))
    return rows

def rr_half(L, w, r, b):
    e = abs(b) - (w/2 - r)
    return L/2 - r + math.sqrt(max(r*r - e*e, 0.0)) if e > 0 else L/2

def rr_grid(L, w, r, nx, nb_mid=2, n_arc=5, ends=(True, True)):
    """rows x cols grid of (a,b) filling a rounded rect; ends=(round at -a, round at +a)."""
    rows = rr_rows(w, r, nb_mid, n_arc)
    grid = []
    for b in rows:
        h = rr_half(L, w, r, b)
        a0 = -h if ends[0] else -L/2
        a1 = h if ends[1] else L/2
        grid.append([(a0 + (a1 - a0)*j/nx, b) for j in range(nx + 1)])
    return grid

def grid_boundary(grid):
    nb = len(grid) - 1; nx = len(grid[0]) - 1
    loop = [grid[0][j] for j in range(nx + 1)]
    loop += [grid[i][nx] for i in range(1, nb + 1)]
    loop += [grid[nb][j] for j in range(nx - 1, -1, -1)]
    loop += [grid[i][0] for i in range(nb - 1, 0, -1)]
    out = []
    for p in loop:
        if not out or (abs(p[0]-out[-1][0]) > 1e-6 or abs(p[1]-out[-1][1]) > 1e-6): out.append(p)
    if abs(out[0][0]-out[-1][0]) < 1e-6 and abs(out[0][1]-out[-1][1]) < 1e-6: out.pop()
    return out

def rr_outline(L, w, r, n_arc=8):
    pts = []
    cx, cy = L/2 - r, w/2 - r
    for (sx, sy, a0) in ((1, -1, -90), (1, 1, 0), (-1, 1, 90), (-1, -1, 180)):
        for k in range(n_arc + 1):
            th = math.radians(a0 + 90*k/n_arc)
            p = (sx*cx + r*math.cos(th), sy*cy + r*math.sin(th))
            if not pts or (abs(p[0]-pts[-1][0]) > 1e-6 or abs(p[1]-pts[-1][1]) > 1e-6): pts.append(p)
    if abs(pts[0][0]-pts[-1][0]) < 1e-6 and abs(pts[0][1]-pts[-1][1]) < 1e-6: pts.pop()
    return pts

def circle(r, n=32, ph=0.0):
    return [(r*math.cos(ph + 2*math.pi*k/n), r*math.sin(ph + 2*math.pi*k/n)) for k in range(n)]

# ---------------- builders ----------------
def plug(qs, F, grid, top_fn, c_base, mt=0, ms=None, base=True):
    """conformed plug: top = grid at c=top_fn(a,b), walls down to c_base."""
    ms = mt if ms is None else ms
    nb = len(grid) - 1; nx = len(grid[0]) - 1
    for i in range(nb):
        for j in range(nx):
            ps = [grid[i][j], grid[i][j+1], grid[i+1][j+1], grid[i+1][j]]
            qs.face([F(a, b, top_fn(a, b)) for a, b in ps], mt)
            if base:
                qs.face([F(a, b, c_base) for a, b in ps], ms)
    loop = grid_boundary(grid)
    A = [F(a, b, top_fn(a, b)) for a, b in loop]; Bq = [F(a, b, c_base) for a, b in loop]
    qs.strip(A, Bq, ms, closed=True)

def prism(qs, F, loop, c0, c1, m=0, caps=True):
    A = [F(a, b, c0) for a, b in loop]; Bq = [F(a, b, c1) for a, b in loop]
    qs.strip(A, Bq, m, closed=True)
    if caps:
        qs.face(A, m); qs.face(Bq, m)

def tube(qs, F, r_out, r_in, c0, c1, n=40, m=0):
    O = circle(r_out, n); I = circle(r_in, n)
    qs.strip([F(a, b, c1) for a, b in O], [F(a, b, c1) for a, b in I], m, closed=True)   # top annulus
    qs.strip([F(a, b, c1) for a, b in O], [F(a, b, c0) for a, b in O], m, closed=True)
    qs.strip([F(a, b, c1) for a, b in I], [F(a, b, c0) for a, b in I], m, closed=True)
    qs.strip([F(a, b, c0) for a, b in O], [F(a, b, c0) for a, b in I], m, closed=True)

def disc(qs, F, r, c, n=40, m=0, rings=1):
    prev = None
    for k in range(rings, 0, -1):
        loop = [F(a, b, c) for a, b in circle(r*k/rings, n)]
        if prev is not None: qs.strip(prev, loop, m, closed=True)
        prev = loop
    ctr = F(0, 0, c)
    for i in range(n):
        qs.face([prev[i], prev[(i+1) % n], ctr], m)

def add_bevel(ob, width=0.12, seg=2, angle=35):
    md = ob.modifiers.new('Bevel', 'BEVEL')
    md.width = width*MM; md.segments = seg; md.limit_method = 'ANGLE'; md.angle_limit = math.radians(angle)
    md.harden_normals = False
    return md

def finish(qs, name, coll, mats, origin, sharp=35, smooth=True):
    B._remove(name)
    return qs.to_object(name, get_coll(coll), mats, origin=origin, smooth=smooth, sharp_angle=sharp)

def cutter(qs, name, sub, M):
    ob = finish(qs, name, 'IP3GS_Cutters_' + sub, [M['cavity']], (0, 0, 0), sharp=30, smooth=False)
    ob.display_type = 'WIRE'; ob.hide_render = True
    for attr in ('visible_camera', 'visible_diffuse', 'visible_glossy', 'visible_transmission', 'visible_shadow'):
        try: setattr(ob, attr, False)
        except Exception: pass
    return ob

# positions (mm)
JACK = (-17.15, 0.95)                 # x, z
SLEEP = (15.2, 1.0, 10.1, 2.1)        # x0, z0, L, w
SIM = (-2.1, 0.95, 20.9, 2.05)
SIM_EJECT_X = -11.5
SWITCH = (43.5, 0.15, 5.1, 3.8)       # y0, z0, L(y), w(z)
VOLUME = (27.05, 1.0, 20.1, 2.1)
DOCK = (0.0, 1.525, 22.1, 3.05)
GRILLE = (18.35, 1.55, 5.0, 2.0)
SCREW = (13.45, 1.55)
CAMERA = (20.3, 47.55)
HOME = (0.0, -46.45, 11.2)
RECEIVER = (0.0, 46.45, 11.2, 2.4)
SENSORS = {'ALS': (-18.65, 46.45), 'Prox_Lower': (-10.25, 46.45), 'Prox_Upper': (-10.25, 49.70)}

def camera_frame():
    x, y = CAMERA
    e = 0.05
    d0 = G.back_depth(x, y)
    ddx = (G.back_depth(x + e, y) - G.back_depth(x - e, y))/(2*e)
    ddy = (G.back_depth(x, y + e) - G.back_depth(x, y - e))/(2*e)
    # surface z = ZF - d ; outward normal points to -z side
    n = np.array([ddx, ddy, -1.0]) * 1.0
    # z = ZF - d(x,y) -> gradient of (z - ZF + d) = (ddx, ddy, 1); outward (down) = -(that) ... sign fix below
    n = -np.array([ddx, ddy, 1.0]); n /= np.linalg.norm(n)
    o = np.array([x, y, ZF - d0])
    A = np.cross([0, 1, 0], n); A /= np.linalg.norm(A)
    Bv = np.cross(n, A)
    return o, A, Bv, n

def camera_sag(r=2.7):
    o, A, Bv, n = camera_frame()
    hs = []
    for k in range(24):
        th = 2*math.pi*k/24
        p = o + r*math.cos(th)*A + r*math.sin(th)*Bv
        # move along n to hit the surface (small correction: vertical distance projected)
        zs = ZF - G.back_depth(p[0], p[1])
        hs.append((zs - p[2])*n[2])
    return float(np.mean(hs)), float(np.min(hs)), float(np.max(hs))

def build_cutters(M):
    root = get_coll(B.ROOT)
    cc = get_coll('IP3GS_Cutters', root)
    get_coll('IP3GS_Cutters_Body', cc); get_coll('IP3GS_Cutters_Glass', cc)
    obs = []
    def mk(name, sub, fn):
        qs = QuadSoup(); fn(qs); obs.append(cutter(qs, name, sub, M))
    mk('Cut_HeadphoneJack', 'Body', lambda q: prism(q, F_top(*JACK), circle(2.35, 40), HY - 7.0, HY + 1.0))
    mk('Cut_SIMTray', 'Body', lambda q: prism(q, F_top(SIM[0], SIM[1]), rr_outline(SIM[2], SIM[3], SIM[3]/2), HY - 1.3, HY + 1.0))
    mk('Cut_Sleep', 'Body', lambda q: prism(q, F_top(SLEEP[0], SLEEP[1]), rr_outline(SLEEP[2] + 0.2, SLEEP[3] + 0.2, (SLEEP[3] + 0.2)/2), HY - 2.2, HY + 1.0))
    mk('Cut_SilentSwitch', 'Body', lambda q: prism(q, F_left(SWITCH[0], SWITCH[1]), rr_outline(SWITCH[2], SWITCH[3], 0.95), HX - 1.3, HX + 1.0))
    mk('Cut_Volume', 'Body', lambda q: prism(q, F_left(VOLUME[0], VOLUME[1]), rr_outline(VOLUME[2] + 0.2, VOLUME[3] + 0.2, (VOLUME[3] + 0.2)/2), HX - 1.6, HX + 1.0))
    mk('Cut_Dock', 'Body', lambda q: prism(q, F_bottom(DOCK[0], DOCK[1]), rr_outline(DOCK[2], DOCK[3], 0.45, 5), HY - 4.6, HY + 1.0))
    for sgn, tag in ((-1, 'L'), (1, 'R')):
        mk('Cut_SpeakerGrille_' + tag, 'Body', lambda q, s=sgn: prism(q, F_bottom(s*GRILLE[0], GRILLE[1]), rr_outline(GRILLE[2], GRILLE[3], GRILLE[3]/2), HY - 1.1, HY + 1.0))
        mk('Cut_Screw_' + tag, 'Body', lambda q, s=sgn: prism(q, F_bottom(s*SCREW[0], SCREW[1]), circle(1.15, 32), HY - 0.95, HY + 1.0))
    o, A, Bv, n = camera_frame()
    mk('Cut_Camera', 'Body', lambda q: prism(q, F_generic(o, A, Bv, n), circle(2.72, 48), -1.2, 1.0))
    zt = ZF - B.GLASS_D
    mk('Cut_HomeButton', 'Glass', lambda q: prism(q, F_front(HOME[0], HOME[1]), circle(HOME[2]/2, 64), zt - B.GLASS_T - 0.5, zt + 0.5))
    mk('Cut_Receiver', 'Glass', lambda q: prism(q, F_front(RECEIVER[0], RECEIVER[1]), rr_outline(RECEIVER[2], RECEIVER[3], RECEIVER[3]/2, 10), zt - B.GLASS_T - 0.5, zt + 0.5))
    return obs

def apply_booleans(body, glass):
    for ob, sub in ((body, 'Body'), (glass, 'Glass')):
        for md in list(ob.modifiers):
            if md.type in ('BOOLEAN',) or md.name.startswith('Smooth by Angle'):
                ob.modifiers.remove(md)
        md = ob.modifiers.new('Cutouts', 'BOOLEAN')
        md.operation = 'DIFFERENCE'; md.operand_type = 'COLLECTION'
        md.collection = bpy.data.collections['IP3GS_Cutters_' + sub]
        md.solver = 'EXACT'
        try: md.material_mode = 'TRANSFER'
        except Exception: pass

def build_buttons(M):
    obs = []
    # Sleep / wake
    x0, z0, L, w = SLEEP
    qs = QuadSoup(); S = S_top(x0, z0)
    plug(qs, F_top(x0, z0), rr_grid(L, w, w/2, 14, n_arc=6), lambda a, b: S(a, b) + 0.40, HY - 2.0)
    ob = finish(qs, 'Button_Sleep', 'IP3GS_Buttons', [M['button']], (x0, HY - 0.8, z0)); add_bevel(ob, 0.10); obs.append(ob)
    # Silent switch lever (ring position: toward the front)
    y0, z0, L, w = SWITCH
    zl = z0 + 0.95
    qs = QuadSoup(); S = S_left(y0, zl)
    plug(qs, F_left(y0, zl), rr_grid(L - 0.2, 1.9 - 0.1, 0.85, 8, n_arc=5), lambda a, b: S(a, b) + 0.42, HX - 1.2)
    ob = finish(qs, 'SilentSwitch', 'IP3GS_Buttons', [M['button']], (-HX + 0.4, y0, zl)); add_bevel(ob, 0.10); obs.append(ob)
    # Volume rocker halves
    y0, z0, L, w = VOLUME
    half = L/2 - 0.03
    def hfun(t):
        k = min(max((t - 1.5)/3.0, 0.0), 1.0)
        return 0.08 + 0.34*(k*k*(3 - 2*k))
    for name, sgn in (('Button_VolumeUp', 1), ('Button_VolumeDown', -1)):
        yc = y0 + sgn*(half/2 + 0.03)
        qs = QuadSoup(); S = S_left(yc, z0)
        ends = (False, True) if sgn > 0 else (True, False)
        grid = rr_grid(half, w, w/2, 16, n_arc=6, ends=ends)
        top = lambda a, b, s=sgn, yc=yc, S=S: S(a, b) + hfun((a + half/2) if s > 0 else (half/2 - a))
        plug(qs, F_left(yc, z0), grid, top, HX - 1.5)
        ob = finish(qs, name, 'IP3GS_Buttons', [M['button']], (-HX + 0.4, yc, z0)); add_bevel(ob, 0.10); obs.append(ob)
    return obs

def _apply_mods(ob):
    dg = bpy.context.evaluated_depsgraph_get()
    me = bpy.data.meshes.new_from_object(ob.evaluated_get(dg))
    old = ob.data; ob.modifiers.clear(); ob.data = me; me.name = old.name
    bpy.data.meshes.remove(old)

def build_ports(M):
    obs = []
    # SIM tray (flush, same plastic) with eject hole
    x0, z0, L, w = SIM
    qs = QuadSoup(); S = S_top(x0, z0)
    plug(qs, F_top(x0, z0), rr_grid(L - 0.16, w - 0.16, (w - 0.16)/2, 24, n_arc=6), lambda a, b: S(a, b) - 0.03, HY - 1.25)
    tray = finish(qs, 'SIMTray', 'IP3GS_Ports', [M['body'], M['cavity']], (x0, HY - 0.6, z0), sharp=40)
    qc = QuadSoup(); prism(qc, F_top(SIM_EJECT_X, z0), circle(0.55, 24), HY - 1.15, HY + 0.5, 0)
    B._remove('_tmp_eject')
    tmp = qc.to_object('_tmp_eject', get_coll('IP3GS_Ports'), [M['cavity']], smooth=False)
    md = tray.modifiers.new('b', 'BOOLEAN'); md.operation = 'DIFFERENCE'; md.object = tmp; md.solver = 'EXACT'
    try: md.material_mode = 'TRANSFER'
    except Exception: pass
    bpy.context.view_layer.update(); _apply_mods(tray); B._remove('_tmp_eject')
    tray.data.set_sharp_from_angle(angle=math.radians(40))
    obs.append(tray)
    # Headphone jack: metal sleeve, recessed
    qs = QuadSoup(); tube(qs, F_top(*JACK), 2.26, 1.78, HY - 6.9, HY - 1.45, 48, 0)
    disc(qs, F_top(*JACK), 1.78, HY - 6.5, 48, 1)
    ob = finish(qs, 'HeadphoneJack', 'IP3GS_Ports', [M['button'], M['cavity']], (JACK[0], HY - 4.0, JACK[1])); add_bevel(ob, 0.06); obs.append(ob)
    # Dock connector
    x0, z0, L, w = DOCK
    Fb = F_bottom(x0, z0); qs = QuadSoup()
    O = rr_outline(L - 0.14, w - 0.14, 0.40, 5); I = rr_outline(L - 0.14 - 0.5, w - 0.14 - 0.5, 0.2, 5)
    c0, c1 = HY - 4.55, HY - 0.75
    qs.strip([Fb(a, b, c1) for a, b in O], [Fb(a, b, c1) for a, b in I], 0, closed=True)
    qs.strip([Fb(a, b, c1) for a, b in O], [Fb(a, b, c0) for a, b in O], 0, closed=True)
    qs.strip([Fb(a, b, c1) for a, b in I], [Fb(a, b, c0 + 0.3) for a, b in I], 0, closed=True)
    qs.face([Fb(a, b, c0 + 0.3) for a, b in I], 1)                                    # dark back wall
    tb = -0.315
    prism(qs, F_bottom(x0, z0 + tb), rr_outline(16.0, 1.15, 0.15, 3), c0, HY - 1.35, 1)       # tongue
    prism(qs, F_bottom(x0, z0 + tb + 0.60), rr_outline(15.0, 0.06, 0.01, 1), c0 + 0.5, HY - 1.6, 2)  # contact strip
    for s in (-1, 1):
        prism(qs, F_bottom(x0 + s*10.0, z0 + 0.1), rr_outline(1.0, 1.7, 0.1, 2), c0, HY - 1.6, 0)   # latch blocks
    ob = finish(qs, 'DockConnector', 'IP3GS_Ports', [M['dock_metal'], M['dock_plastic'], M['dock_gold']], (x0, -HY + 2.6, z0), smooth=False); obs.append(ob)
    # Speaker (left) / microphone (right) grilles and screws
    for sgn, tag in ((-1, 'L'), (1, 'R')):
        qs = QuadSoup()
        plug(qs, F_bottom(sgn*GRILLE[0], GRILLE[1]), rr_grid(GRILLE[2] - 0.04, GRILLE[3] - 0.04, GRILLE[3]/2 - 0.02, 10, n_arc=5), lambda a, b: HY - 0.80, HY - 1.0)
        ob = finish(qs, 'SpeakerGrille_' + tag, 'IP3GS_Ports', [M['grille']], (sgn*GRILLE[0], -HY + 0.9, GRILLE[1])); obs.append(ob)
        qs = QuadSoup(); Fs = F_bottom(sgn*SCREW[0], SCREW[1])
        prism(qs, Fs, circle(1.07, 32), HY - 0.94, HY - 0.58, 0, caps=False)
        disc(qs, Fs, 1.07, HY - 0.58, 32, 0)
        for ang in (25, 115):   # Phillips recess (dark decal)
            ca, sa = math.cos(math.radians(ang)), math.sin(math.radians(ang))
            pts = [(-0.62, -0.13), (0.62, -0.13), (0.62, 0.13), (-0.62, 0.13)]
            qs.face([Fs(a*ca - b*sa, a*sa + b*ca, HY - 0.575 + 0.002*(ang > 90)) for a, b in pts], 1)
        ob = finish(qs, 'Screw_' + tag, 'IP3GS_Ports', [M['screw'], M['cavity']], (sgn*SCREW[0], -HY + 0.7, SCREW[1])); obs.append(ob)
    return obs

def build_camera(M):
    o, A, Bv, n = camera_frame()
    mean, lo, hi = camera_sag(2.66)
    top = mean + 0.03
    Fc = F_generic(o, A, Bv, n); qs = QuadSoup()
    ro, ri = 2.665, 2.30
    nseg = 56
    stations = [(ro, top - 1.0), (ro, top - 0.05), (ro - 0.04, top), (ri + 0.05, top), (ri, top - 0.04), (ri, top - 0.14)]
    loops = [[Fc(a, b, c) for a, b in circle(r, nseg)] for r, c in stations]
    for L0, L1 in zip(loops[:-1], loops[1:]): qs.strip(L0, L1, 0, closed=True)
    disc(qs, Fc, ri, top - 0.14, nseg, 1, rings=1)
    # inner lens detail (decals just above the cover glass)
    c = top - 0.136
    qs.strip([Fc(a, b, c) for a, b in circle(1.75, nseg)], [Fc(a, b, c) for a, b in circle(1.25, nseg)], 2, closed=True)
    disc(qs, Fc, 0.85, c, nseg, 2)
    ob = finish(qs, 'RearCamera', 'IP3GS_Camera', [M['steel'], M['cam_lens'], M['cam_inner']], tuple(o.tolist()), sharp=40)
    return ob

def build_front_details(M):
    obs = []
    zt = ZF - B.GLASS_D
    # Home button: concave dish, recessed in the glass hole
    x0, y0, dia = HOME
    Fh = F_front(x0, y0); qs = QuadSoup()
    R = dia/2 - 0.08; zr = zt - 0.08; depth = 0.38; nseg = 64
    dish = lambda r: zr - depth*(1 - min(r/(R - 0.25), 1.0)**2)
    radii = [R, R - 0.12, R - 0.25, 4.4, 3.6, 2.8, 2.0, 1.2, 0.5]
    zs = [zr - 0.10, zr - 0.01, zr] + [dish(r) for r in radii[3:]]
    loops = [[Fh(a, b, z) for a, b in circle(r, nseg)] for r, z in zip(radii, zs)]
    wall = [Fh(a, b, zt - 1.3) for a, b in circle(R, nseg)]
    qs.strip(wall, loops[0], 0, closed=True)
    for L0, L1 in zip(loops[:-1], loops[1:]): qs.strip(L0, L1, 0, closed=True)
    ctr = Fh(0, 0, dish(0))
    for i in range(nseg): qs.face([loops[-1][i], loops[-1][(i+1) % nseg], ctr], 0)
    # square icon (rounded square outline), printed just above the dish
    def rsq(h, r, n=12):
        return rr_outline(2*h, 2*h, r, n)
    Oq = rsq(2.45, 1.15); Iq = rsq(2.45 - 0.34, 1.15 - 0.34)
    zi = lambda a, b: dish(math.hypot(a, b)) + 0.006
    qs.strip([Fh(a, b, zi(a, b)) for a, b in Oq], [Fh(a, b, zi(a, b)) for a, b in Iq], 1, closed=True)
    ob = finish(qs, 'HomeButton', 'IP3GS_Front', [M['home'], M['home_icon']], (x0, y0, zt - 0.3), sharp=40); obs.append(ob)
    # Receiver grille
    x0, y0, L, w = RECEIVER
    qs = QuadSoup()
    plug(qs, F_front(x0, y0), rr_grid(L - 0.04, w - 0.04, w/2 - 0.02, 16, n_arc=5), lambda a, b: zt - 0.45, zt - 0.7)
    ob = finish(qs, 'ReceiverGrille', 'IP3GS_Front', [M['grille']], (x0, y0, zt - 0.5)); obs.append(ob)
    # Sensor windows (ALS + 2 proximity), dia 2.6, printed under the glass: modelled as decals on the glass
    qs = QuadSoup()
    for nm, (sx, sy) in SENSORS.items():
        disc(qs, F_front(sx, sy), 1.3, zt + 0.004, 32, 0)
    ob = finish(qs, 'Sensors', 'IP3GS_Front', [M['sensor']], (-14.45, 48.0, zt), smooth=False); obs.append(ob)
    return obs
