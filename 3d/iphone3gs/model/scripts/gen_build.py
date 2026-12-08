# iPhone 3GS generator - parts
import bpy, bmesh, math, numpy as np
import gen_core as G
from gen_core import MM, HX, HY, T, ZF, MG, NMID, D_SEAM, QuadSoup, get_coll, mat

ROOT = 'iPhone3GS'
GLASS_U = 3.0          # inset of glass edge from max outline (drawing front view line)
GLASS_D = 0.05         # glass top below ring top
GLASS_T = 1.0
LIMIT_COMP = 0.013

def setup_scene():
    sc = bpy.context.scene
    sc.unit_settings.system = 'METRIC'; sc.unit_settings.scale_length = 1.0
    sc.unit_settings.length_unit = 'MILLIMETERS'
    root = get_coll(ROOT)
    for n in ('Body', 'Front', 'Buttons', 'Ports', 'Camera', 'Decals', 'Cutters'):
        get_coll('IP3GS_' + n, root)
    get_coll('Studio')
    return root

def materials():
    M = {}
    M['body'] = mat('Body_GlossBlack_Polycarbonate', (0.004,0.004,0.0045), 0.0, 0.09, **{'Coat Weight': 0.3, 'Coat Roughness': 0.03})
    M['steel'] = mat('Ring_PolishedSteel', (0.80,0.80,0.82), 1.0, 0.10)
    M['mask'] = mat('Glass_BlackMask', (0.0035,0.0035,0.004), 0.0, 0.03)
    M['clear'] = mat('Glass_ClearWindow', (0.92,0.93,0.95), 0.0, 0.0, **{'Transmission Weight': 1.0, 'IOR': 1.5})
    M['lcd'] = mat('LCD_Emissive', (0.02,0.025,0.03), 0.0, 0.3, **{'Emission Color': (0.07,0.15,0.40), 'Emission Strength': 1.2})
    M['lcd_sur'] = mat('LCD_Surround_Black', (0.001,0.001,0.001), 0.0, 1.0, **{'Specular IOR Level': 0.0})
    M['gasket'] = mat('Gasket_BlackRubber', (0.012,0.012,0.012), 0.0, 0.55)
    M['button'] = mat('Metal_ButtonInsert', (0.74,0.74,0.76), 1.0, 0.22)
    M['cavity'] = mat('Cavity_Black', (0.006,0.006,0.006), 0.0, 0.6)
    M['grille'] = mat('Grille_DarkMesh', (0.10,0.10,0.105), 1.0, 0.45)
    M['screw'] = mat('Screw_Steel', (0.55,0.55,0.57), 1.0, 0.32)
    M['dock_metal'] = mat('Dock_MetalLiner', (0.42,0.42,0.44), 1.0, 0.38)
    M['dock_plastic'] = mat('Dock_Tongue_Plastic', (0.012,0.012,0.012), 0.0, 0.45)
    M['dock_gold'] = mat('Dock_Contacts_Gold', (0.80,0.60,0.25), 1.0, 0.35)
    M['home'] = mat('HomeButton_Black', (0.005,0.005,0.0055), 0.0, 0.16)
    M['home_icon'] = mat('HomeButton_Icon_Grey', (0.20,0.20,0.21), 0.0, 0.45)
    M['sensor'] = mat('Sensor_Window_DarkIR', (0.007,0.004,0.010), 0.0, 0.04)
    M['cam_lens'] = mat('Camera_Lens_Glass', (0.004,0.004,0.006), 0.0, 0.02, **{'Coat Weight': 1.0, 'Coat Roughness': 0.0})
    M['cam_inner'] = mat('Camera_Lens_Inner', (0.02,0.022,0.035), 0.3, 0.12)
    M['logo'] = mat('Logo_MirrorGrey', (0.70,0.70,0.72), 1.0, 0.07)
    M['text'] = mat('Text_Silver', (0.62,0.62,0.64), 1.0, 0.22)
    M['orange'] = mat('Switch_Orange', (0.9,0.25,0.02), 0.0, 0.5)
    return M

def _remove(name):
    ob = bpy.data.objects.get(name)
    # only ever remove objects this generator owns (never pre-existing scene objects)
    if ob is not None and not any(c.name.startswith('IP3GS_') for c in ob.users_collection):
        raise RuntimeError('refusing to replace foreign object ' + name)
    if ob is not None:
        me = ob.data
        bpy.data.objects.remove(ob, do_unlink=True)
        if me is not None and me.users == 0:
            if isinstance(me, bpy.types.Mesh): bpy.data.meshes.remove(me)
            elif isinstance(me, bpy.types.Curve): bpy.data.curves.remove(me)

def body_ring_specs():
    """list of (u, m, z) for the outer skin, seam -> ridge."""
    # LIMIT_COMP: Catmull-Clark limit surface sits ~0.013 mm inside the cage at the belt; push the cage out
    comp = lambda u: u - LIMIT_COMP*(1 - u/HX)
    rs = [(comp(u), MG, ZF - d) for u, d in G.profile_rings()]
    for k in range(1, MG+1):
        u = G.U_C + (HX - G.U_C)*(k/MG)**1.1
        if k == MG: u = HX
        rs.append((comp(u), MG - k, ZF - float(G.d_of_u_back(u))))
    return rs

def build_body(M):
    _remove('Body_BackShell')
    qs = QuadSoup()
    rs = body_ring_specs()
    for a, b in zip(rs[:-1], rs[1:]):
        G.bridge_rings(qs, a, b, 0)
    # flat inner cap at seam level (closes the solid; hidden under ring / glass)
    zc = ZF - D_SEAM
    cap = [(body_ring_specs()[0][0], MG, zc), (1.0, MG, zc), (2.6, MG, zc)]
    for k in range(1, MG+1):
        u = 2.6 + (HX - 2.6)*k/MG
        if k == MG: u = HX
        cap.append((u, MG - k, zc))
    for a, b in zip(cap[:-1], cap[1:]):
        G.bridge_rings(qs, a, b, 0)
    seam = G.ring3(body_ring_specs()[0][0], MG, zc)
    for i in range(len(seam)):
        qs.crease_edge(seam[i], seam[(i+1) % len(seam)], 1.0)
    ob = qs.to_object('Body_BackShell', get_coll('IP3GS_Body'), [M['body'], M['cavity']], smooth=True)
    sub = ob.modifiers.new('Subdivision', 'SUBSURF'); sub.levels = 2; sub.render_levels = 2
    sub.boundary_smooth = 'ALL'
    return ob

RING_PROFILE = [  # (u, d, crease)
    (None, 2.51, 1.0), (0.25, 2.38, 0), (0.36, 2.10, 0), (0.52, 1.81, 0), (0.76, 1.40, 0), (1.03, 0.95, 0),
    (1.30, 0.55, 0), (1.53, 0.25, 0), (1.68, 0.10, 0), (1.80, 0.025, 0), (1.93, 0.0, 0), (2.20, 0.0, 0),
    (2.46, 0.0, 0), (2.52, 0.03, 0), (2.55, 0.10, 0), (2.55, 0.90, 0), (2.55, 2.51, 1.0)]

def seam_loop():
    return G.ring_loop(G.U_SEAM, MG)

def loop_at(u):
    """plan loop at inset u >= U_SEAM: true offset of the seam loop (ring / glass family)."""
    return G.offset_loop(seam_loop(), u - G.U_SEAM)

def build_ring(M):
    _remove('Ring')
    qs = QuadSoup()
    loops = []
    for u, d, cr in RING_PROFILE:
        uu = G.U_SEAM if u is None else u
        P = loop_at(uu)
        loops.append(([(x, y, ZF - d) for x, y in P], cr))
    n = len(loops)
    for i in range(n):
        A, cr = loops[i]; B, _ = loops[(i+1) % n]
        qs.strip(A, B, 0, closed=True)
        if cr:
            for k in range(len(A)):
                qs.crease_edge(A[k], A[(k+1) % len(A)], cr)
    ob = qs.to_object('Ring', get_coll('IP3GS_Body'), [M['steel']], origin=(0, 0, ZF - D_SEAM/2), smooth=True)
    sub = ob.modifiers.new('Subdivision', 'SUBSURF'); sub.levels = 2; sub.render_levels = 2
    return ob

def build_gasket(M):
    _remove('FrontGasket')
    qs = QuadSoup()
    z = ZF - 0.14
    A = [(x, y, z) for x, y in loop_at(2.50)]
    B = [(x, y, z) for x, y in loop_at(3.06)]
    qs.strip(A, B, 0, closed=True)
    return qs.to_object('FrontGasket', get_coll('IP3GS_Front'), [M['gasket']], origin=(0, 0, z), smooth=False)

def _rect_loop(w, h):
    """rect loop with same indexing as ring_loop(m=MG): corners at the 4 diagonal indices."""
    N = 2*NMID + 8*MG
    d1 = NMID + MG; d2 = NMID + 3*MG; d3 = 2*NMID + 5*MG; d4 = 2*NMID + 7*MG
    pts = [None]*N
    nside = NMID + 2*MG; ntop = 2*MG
    for k in range(nside + 1):   # right edge bottom->top : d4 .. d1 (wrapping)
        pts[(d4 + k) % N] = (w/2, -h/2 + h*k/nside)
    for k in range(ntop + 1):    # top edge right->left
        pts[d1 + k] = (w/2 - w*k/ntop, h/2)
    for k in range(nside + 1):   # left edge top->bottom
        pts[d2 + k] = (-w/2, h/2 - h*k/nside)
    for k in range(ntop + 1):    # bottom edge left->right
        pts[d3 + k] = (-w/2 + w*k/ntop, -h/2)
    return pts

def build_glass(M):
    _remove('FrontGlass')
    qs = QuadSoup()
    zt = ZF - GLASS_D; zb = zt - GLASS_T
    W, H = 51.42, 76.38
    outer = loop_at(GLASS_U)
    rect = _rect_loop(W, H)
    nx = 2*MG; ny = NMID + 2*MG
    for z, _ in ((zt, 0), (zb, 0)):
        A = [(x, y, z) for x, y in outer]; B = [(x, y, z) for x, y in rect]
        qs.strip(A, B, 0, closed=True)
        for i in range(nx):
            for j in range(ny):
                x0 = -W/2 + W*i/nx; x1 = -W/2 + W*(i+1)/nx
                y0 = -H/2 + H*j/ny; y1 = -H/2 + H*(j+1)/ny
                qs.face([(x0, y0, z), (x1, y0, z), (x1, y1, z), (x0, y1, z)], 1)
    A = [(x, y, zt) for x, y in outer]; B = [(x, y, zb) for x, y in outer]
    qs.strip(A, B, 0, closed=True)
    ob = qs.to_object('FrontGlass', get_coll('IP3GS_Front'), [M['mask'], M['clear'], M['cavity']],
                      origin=(0, 0, zt - GLASS_T/2), smooth=False)
    return ob

def build_lcd(M):
    _remove('LCD')
    qs = QuadSoup()
    z = ZF - GLASS_D - GLASS_T - 0.05
    w, h = 49.4, 74.0; W, H = 54.0, 79.0
    xs = [-W/2, -w/2, w/2, W/2]; ys = [-H/2, -h/2, h/2, H/2]
    for i in range(3):
        for j in range(3):
            m_ = 0 if (i == 1 and j == 1) else 1
            qs.face([(xs[i], ys[j], z), (xs[i+1], ys[j], z), (xs[i+1], ys[j+1], z), (xs[i], ys[j+1], z)], m_)
    ob = qs.to_object('LCD', get_coll('IP3GS_Front'), [M['lcd'], M['lcd_sur']], origin=(0, 0, z), smooth=False)
    return ob
