# back decals: Apple logo (SVG), iPhone wordmark (SVG), capacity box and regulatory text
import bpy, bmesh, math, numpy as np
import gen_core as G
import gen_build as B
from gen_core import MM, HX, HY, ZF, get_coll

REFS = '/Volumes/Extreme Pro/Projects/Purplish/3d/iphone3gs/refs/'
OFFSET = 0.010     # outer face of decals above the shell surface (mm)
THICK = 0.012      # shallow extrusion (mm)

def _svg_to_polys(path, res=10):
    """import SVG, return list of meshes-as-(verts2d, faces) in SVG units, y up; removes temp objects."""
    before = set(bpy.data.objects.keys()); cb = set(bpy.data.collections.keys())
    bpy.ops.import_curve.svg(filepath=path)
    new = [bpy.data.objects[n] for n in bpy.data.objects.keys() if n not in before]
    out = []
    dg = bpy.context.evaluated_depsgraph_get()
    for ob in new:
        if ob.type != 'CURVE': continue
        ob.data.dimensions = '2D'; ob.data.fill_mode = 'BOTH'; ob.data.resolution_u = res
    bpy.context.view_layer.update(); dg = bpy.context.evaluated_depsgraph_get()
    for ob in new:
        if ob.type != 'CURVE': continue
        me = bpy.data.meshes.new_from_object(ob.evaluated_get(dg))
        mw = ob.matrix_world
        vs = [(mw @ v.co) for v in me.vertices]
        out.append(([(v.x, v.y) for v in vs], [list(p.vertices) for p in me.polygons]))
        bpy.data.meshes.remove(me)
    for ob in new:
        d = ob.data; bpy.data.objects.remove(ob, do_unlink=True)
        if d and d.users == 0: bpy.data.curves.remove(d)
    for n in list(bpy.data.collections.keys()):
        if n not in cb:
            bpy.data.collections.remove(bpy.data.collections[n])
    return out

def _text_polys(body, font=None, size=1.0, spacing=1.0, res=3):
    cu = bpy.data.curves.new('_tmp_txt', 'FONT'); cu.body = body; cu.size = size; cu.space_character = spacing
    if font is not None: cu.font = font
    cu.resolution_u = res; cu.fill_mode = 'BOTH'
    ob = bpy.data.objects.new('_tmp_txt', cu); bpy.context.scene.collection.objects.link(ob)
    bpy.context.view_layer.update(); dg = bpy.context.evaluated_depsgraph_get()
    me = bpy.data.meshes.new_from_object(ob.evaluated_get(dg))
    res = ([(v.co.x, v.co.y) for v in me.vertices], [list(p.vertices) for p in me.polygons])
    bpy.data.meshes.remove(me); bpy.data.objects.remove(ob, do_unlink=True); bpy.data.curves.remove(cu)
    return res

def fit(polys, width=None, height=None, center=(0, 0)):
    """scale (uniform) and move a list of (verts, faces) so the joint bbox has given width or height and centre."""
    allv = np.array([v for vs, _ in polys for v in vs], float)
    mn = allv.min(0); mx = allv.max(0); c = (mn + mx)/2
    s = (width/(mx[0]-mn[0])) if width else (height/(mx[1]-mn[1]))
    out = []
    for vs, fs in polys:
        a = (np.array(vs, float) - c)*s + np.array(center, float)
        out.append((a.tolist(), fs))
    return out

def strip_ring(outer, inner):
    """quads between two loops with the same point count -> (verts, faces)."""
    n = len(outer); vs = list(outer) + list(inner)
    fs = [[i, (i+1) % n, n + (i+1) % n, n + i] for i in range(n)]
    return (vs, fs)

def make_decal(name, polys, material, grid=1.5):
    """polys in back-view mm coordinates (x right as seen from the back, y up). Conformed to the shell:
    faces are cut on a regular grid so no face spans more than `grid` mm, then every vertex is put on the
    analytic back surface + OFFSET and the sheet is given a shallow thickness."""
    B._remove(name)
    bm = bmesh.new()
    for vs, fs in polys:
        bv = [bm.verts.new((-x, y, 0.0)) for x, y in vs]      # back view x -> world -x
        for f in fs:
            try: bm.faces.new([bv[i] for i in f])
            except ValueError: pass
    bmesh.ops.remove_doubles(bm, verts=bm.verts, dist=1e-5)
    bmesh.ops.dissolve_limit(bm, angle_limit=0.0005, verts=bm.verts[:], edges=bm.edges[:])
    co = np.array([v.co[:] for v in bm.verts]); mn = co.min(0); mx = co.max(0)
    for ax in (0, 1):
        no = (1, 0, 0) if ax == 0 else (0, 1, 0)
        k0 = math.floor(mn[ax]/grid) + 1
        v = k0*grid
        while v < mx[ax]:
            pc = (v, 0, 0) if ax == 0 else (0, v, 0)
            bmesh.ops.bisect_plane(bm, geom=bm.verts[:] + bm.edges[:] + bm.faces[:], dist=1e-6, plane_co=pc, plane_no=no)
            v += grid
    bmesh.ops.triangulate(bm, faces=[f for f in bm.faces if len(f.verts) > 4])
    for v in bm.verts:
        v.co.z = ZF - G.back_depth(v.co.x, v.co.y) - OFFSET
    bmesh.ops.recalc_face_normals(bm, faces=bm.faces)
    if sum(f.normal.z for f in bm.faces) > 0:                  # outward = -z on the back
        for f in bm.faces: f.normal_flip()
    bmesh.ops.solidify(bm, geom=bm.faces[:], thickness=THICK)
    co = np.array([v.co[:] for v in bm.verts]); c = (co.min(0) + co.max(0))/2
    for v in bm.verts:
        v.co.x -= c[0]; v.co.y -= c[1]; v.co.z -= c[2]
        v.co *= MM
    me = bpy.data.meshes.new(name); bm.to_mesh(me); bm.free()
    me.materials.append(material)
    me.polygons.foreach_set('use_smooth', [True]*len(me.polygons))
    me.set_sharp_from_angle(angle=math.radians(40))
    ob = bpy.data.objects.new(name, me); ob.location = tuple((c*MM).tolist())
    get_coll('IP3GS_Decals').objects.link(ob)
    return ob

def _arc(cx, cy, r, w, a0, a1, n=24):
    o = [(cx + r*math.cos(math.radians(a0 + (a1-a0)*k/n)), cy + r*math.sin(math.radians(a0 + (a1-a0)*k/n))) for k in range(n+1)]
    i = [(cx + (r-w)*math.cos(math.radians(a0 + (a1-a0)*k/n)), cy + (r-w)*math.sin(math.radians(a0 + (a1-a0)*k/n))) for k in range(n+1)]
    m = n + 1
    return (o + i, [[k, k+1, m+k+1, m+k] for k in range(n)])

def _bar(cx, cy, L, w, ang=0):
    ca, sa = math.cos(math.radians(ang)), math.sin(math.radians(ang))
    pts = [(-L/2, -w/2), (L/2, -w/2), (L/2, w/2), (-L/2, w/2)]
    return ([(cx + a*ca - b*sa, cy + a*sa + b*ca) for a, b in pts], [[0, 1, 2, 3]])

def build_all(M):
    """Layout measured from refs (white 3GS straight-on back photo, scaled with the logo/camera as rulers)."""
    import gen_parts as P
    obs = []
    logo = _svg_to_polys(REFS + 'wc_Apple_logo_black.svg')
    obs.append(make_decal('Logo_Apple', fit(logo, height=15.0, center=(0, HY - 28.5)), M['logo']))
    wm = _svg_to_polys(REFS + 'wc_IPhone_3GS_logo.svg')
    iph = [(v, f) for v, f in wm if np.array(v)[:, 0].max() < 0.0206]          # drop the "3GS" glyphs
    obs.append(make_decal('Text_iPhone', fit(iph, width=13.9, center=(0, -24.95)), M['logo']))
    lucida = bpy.data.fonts.load('/System/Library/Fonts/LucidaGrande.ttc', check_existing=True)
    helv = bpy.data.fonts.load('/System/Library/Fonts/HelveticaNeue.ttc', check_existing=True)
    arialb = bpy.data.fonts.load('/System/Library/Fonts/Supplemental/Arial Bold.ttf', check_existing=True)
    O = P.rr_outline(6.6, 3.2, 0.7, 6); I = P.rr_outline(6.6 - 0.44, 3.2 - 0.44, 0.48, 6)
    box = strip_ring([(a, b - 31.0) for a, b in O], [(a, b - 31.0) for a, b in I])
    cap = fit([_text_polys('16GB', helv, res=5)], height=1.45, center=(0, -31.0))
    obs.append(make_decal('Text_Capacity_16GB', [box] + cap, M['text']))
    l1 = fit([_text_polys('Designed by Apple in California   Assembled in China', lucida)], width=28.2, center=(0, -35.65))
    l2 = fit([_text_polys('Model No.: A1303   FCC ID: BCGA1303B   IC ID: 579C-A1303B', lucida)], width=29.7, center=(0, -37.6))
    obs.append(make_decal('Text_Regulatory', l1 + l2, M['text']))
    Y = -42.6
    marks = []
    marks += fit([_text_polys('FC', arialb, res=6)], height=3.5, center=(-8.85, Y))
    marks += [_bar(-3.4, Y + 0.35, 4.4, 0.3, 45), _bar(-3.4, Y + 0.35, 4.4, 0.3, -45), _bar(-3.4, Y - 1.95, 3.0, 0.45, 0)]
    bo = [(-0.9, -0.75), (0.9, -0.75), (1.05, 1.0), (-1.05, 1.0)]; bi = [(-0.68, -0.53), (0.68, -0.53), (0.8, 0.78), (-0.8, 0.78)]
    marks += [strip_ring([(a - 3.4, b + Y + 0.35) for a, b in bo], [(a - 3.4, b + Y + 0.35) for a, b in bi])]
    marks += [_arc(1.2, Y, 1.8, 0.45, 70, 290), _arc(3.8, Y, 1.8, 0.45, 70, 290), _bar(3.0, Y, 1.2, 0.4, 0)]
    marks += fit([_text_polys('0682', helv)], height=0.75, center=(5.9, Y - 0.95))
    marks += [_arc(9.65, Y, 2.0, 0.28, 0, 360, 40), _arc(9.65, Y, 1.42, 0.22, 0, 360, 32), _bar(9.65, Y + 0.2, 0.36, 1.15, 0), _bar(9.65, Y - 0.75, 0.36, 0.34, 0)]
    obs.append(make_decal('Text_RegulatoryMarks', marks, M['text']))
    for f in list(bpy.data.fonts):          # meshes only: no external font dependency left in the file
        if f.name != 'Bfont Regular' and f.filepath not in ('', '<builtin>'):
            bpy.data.fonts.remove(f)
    return obs
