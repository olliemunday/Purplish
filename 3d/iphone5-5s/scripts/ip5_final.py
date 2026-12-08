# Final deliverables: swatch sheet, per-colourway renders, .blend saving. Uses the other ip5_* files' namespace.
import bpy, math, os
from mathutils import Vector

SWATCH_ROWS = [
    ('alu', 'body aluminium (bead-blasted, anodised)'),
    ('chamfer', 'chamfer (diamond-cut, polished)'),
    ('button', 'buttons / mute lever'),
    ('button_edge', 'button edge'),
    ('engrave', 'volume + / - marks'),
    ('strip', 'antenna split strips'),
    ('inlay', 'rear glass inlays'),
    ('front', 'front glass'),
    ('gasket', 'front gasket'),
    ('home_face', 'Home button face'),
    ('home_glyph', 'Home glyph (5)'),
    ('home_ring', 'Home ring (5s)'),
    ('logo', 'rear Apple logo'),
    ('wordmark', 'rear "iPhone"'),
    ('legal', 'rear legal text'),
    ('cam_ring', 'camera ring'),
    ('screw', 'pentalobe screws'),
    ('port_metal', 'Lightning / jack metal'),
    ('jack_liner', 'jack liner'),
    ('earpiece_mesh', 'earpiece mesh'),
    ('mute_orange', 'mute indicator'),
]
CW_TITLES = {'slate': 'iPhone 5\nBlack & Slate', 'white': 'iPhone 5\nWhite & Silver', 'spacegray': 'iPhone 5s\nSpace Gray',
             'silver': 'iPhone 5s\nSilver', 'gold': 'iPhone 5s\nGold'}
SW = "swatch_tmp"


def _used_roles(cname):
    roles = set()
    for o in bpy.data.collections[cname].objects:
        idx = {p.material_index for p in o.data.polygons}
        for i, s in enumerate(o.material_slots):
            if s.material and i in idx: roles.add(s.material.name.split(".", 1)[1])
    return roles


def _text(col, body, loc, size, mat, align='LEFT'):
    cu = bpy.data.curves.new("sw_txt", 'FONT')
    cu.body = body; cu.size = size; cu.align_x = align; cu.align_y = 'CENTER'
    ob = bpy.data.objects.new("sw_txt", cu); col.objects.link(ob)
    ob.location = loc; ob.rotation_euler = (math.pi / 2, 0, 0)
    ob.data.materials.append(mat)
    return ob


def swatch_sheet(path, res_w=1800, samples=96):
    """one sphere per (part, colourway) with the model's own material, hex of the base colour under it."""
    old = bpy.data.collections.get(SW)
    if old: remove_collection(SW)
    col = bpy.data.collections.new(SW); bpy.context.scene.collection.children.link(col)
    ink = bpy.data.materials.new("sw_ink"); ink.use_nodes = True
    b = ink.node_tree.nodes["Principled BSDF"]
    b.inputs['Base Color'].default_value = (0.01, 0.01, 0.012, 1); b.inputs['Roughness'].default_value = 1.0
    b.inputs['Specular IOR Level'].default_value = 0.0
    sph = bpy.data.meshes.new("sw_sphere")
    import bmesh
    bm = bmesh.new(); bmesh.ops.create_uvsphere(bm, u_segments=64, v_segments=32, radius=0.40); bm.to_mesh(sph); bm.free()
    for p in sph.polygons: p.use_smooth = True
    sph.materials.append(None)                  # one slot; each ball sets it at object level
    cws = [(cw, cname) for cws_ in MODELS.values() for (cw, cname) in cws_]
    base = Vector((0, 0, -200.0))               # far below the phones
    LW, CWD, RH = 5.6, 2.3, 1.22
    top = 2.9
    used = {cw: _used_roles(cname) for cw, cname in cws}
    _text(col, "Colour swatches per part: ALL ESTIMATED (start values from Apple product renders, not measured)", base + Vector((0.2, 0, top + 0.95)), 0.30, ink)
    _text(col, "sphere = the model's material; hex = its sRGB base colour; '-' = part not on that model", base + Vector((0.2, 0, top + 0.5)), 0.22, ink)
    for j, (cw, cname) in enumerate(cws):
        _text(col, CW_TITLES[cw], base + Vector((LW + CWD * (j + 0.5), 0, top - 0.6)), 0.25, ink, 'CENTER')
    z = top - 1.9
    for role, label in SWATCH_ROWS:
        _text(col, label, base + Vector((0.2, 0, z + 0.12)), 0.25, ink)
        _text(col, role, base + Vector((0.2, 0, z - 0.22)), 0.17, ink)
        for j, (cw, cname) in enumerate(cws):
            x = LW + CWD * (j + 0.5)
            if role not in used[cw]:
                _text(col, "-", base + Vector((x, 0, z)), 0.3, ink, 'CENTER'); continue
            m = bpy.data.materials.get("%s.%s" % (cw, role))
            ob = bpy.data.objects.new("sw_ball", sph); col.objects.link(ob)
            ob.location = base + Vector((x - 0.55, 0, z))
            ob.material_slots[0].link = 'OBJECT'; ob.material_slots[0].material = m
            spec = _table(cw)[role]
            hx = spec[1] if len(spec) > 1 and isinstance(spec[1], str) else ""
            kind = spec[0] + ("" if len(spec) < 3 or not isinstance(spec[2], float) else " r%.2f" % spec[2])
            _text(col, hx, base + Vector((x - 0.02, 0, z + 0.12)), 0.20, ink)
            _text(col, kind, base + Vector((x - 0.02, 0, z - 0.2)), 0.15, ink)
        z -= RH
    width = LW + CWD * len(cws) + 0.3
    height = top + 1.4 - z + 0.2
    centre = Vector((width / 2, 0, (top + 1.4 + z + RH * 0.4) / 2))
    isolate("__none__")
    sc = bpy.context.scene
    clear_rig(); rc = _rig_collection()
    cd = bpy.data.cameras.new("cam"); cam = bpy.data.objects.new("cam", cd); rc.objects.link(cam)
    eye = base + centre + Vector((0, -30, 0))
    cam.matrix_world = look_at_matrix(eye, base + centre, (0, 0, 1))
    R3 = cam.matrix_world.to_3x3(); wn = sc.world.node_tree.nodes
    for i, nm in enumerate(("cam_right", "cam_up", "cam_back")): wn[nm].inputs[1].default_value = R3.col[i]
    cd.type = 'ORTHO'; cd.ortho_scale = max(width, height)
    sc.camera = cam
    sc.render.resolution_x = res_w; sc.render.resolution_y = int(res_w * height / width)
    cd.ortho_scale = width if width >= height else height
    sc.cycles.samples = samples; sc.view_settings.exposure = 0.0
    sc.render.filepath = path
    bpy.ops.render.render(write_still=True)
    isolate(None)
    remove_collection(SW)
    for blk in (sph,):
        if blk.users == 0: bpy.data.meshes.remove(blk)
    for cu in [c for c in bpy.data.curves if c.name.startswith("sw_txt") and c.users == 0]: bpy.data.curves.remove(cu)
    if ink.users == 0: bpy.data.materials.remove(ink)
    return (sc.render.resolution_x, sc.render.resolution_y)


def final_views(cname, outdir, samples=160, scale=1.0):
    """front, back, sides, top, bottom, two 3/4 views and four close-ups for one colourway."""
    mm = MM
    def R(w, h): return (int(w * scale), int(h * scale))
    V = [
        ("front", (0, 0, 0), (0, -1, 0), (0, 0, 1), 5.75, None, 14, R(1100, 2000)),
        ("back", (0, 0, 0), (0, 1, 0), (0, 0, 1), 5.75, None, 14, R(1100, 2000)),
        ("side_left", (0, 0, 0), (-1, 0, 0), (0, 0, 1), 5.75, None, 14, R(500, 2000)),
        ("side_right", (0, 0, 0), (1, 0, 0), (0, 0, 1), 5.75, None, 14, R(500, 2000)),
        ("top", (0, 0, 61.9 * mm), (0, 0, 1), (0, 1, 0), 2.8, None, 14, R(1800, 420)),
        ("bottom", (0, 0, -61.9 * mm), (0, 0, -1), (0, -1, 0), 2.8, None, 14, R(1800, 420)),
        ("34_front", (0, 0, 0), (-0.62, -1, 0.3), (0, 0, 1), None, 85, 16, R(1200, 1800)),
        ("34_back", (0, 0, 0), (-0.62, 1, 0.3), (0, 0, 1), None, 85, 16, R(1200, 1800)),
        ("closeup_camera", (15 * mm, 3.8 * mm, 54.5 * mm), (0.25, 1, 0.3), (0, 0, 1), None, 135, 5.0, R(1600, 1000)),
        ("closeup_ports", (0, 0, -61.9 * mm), (0.0, -0.42, -1), (0, -1, 0), None, 135, 10.5, R(1600, 640)),
        ("closeup_home", (0, -3.8 * mm, -52.8 * mm), (-0.35, -1, -0.55), (0, 0, 1), None, 135, 5.0, R(1600, 1000)),
        ("closeup_chamfer", (-24 * mm, -3.0 * mm, -57 * mm), (-0.6, -1, -0.5), (0, 0, 1), None, 135, 5.0, R(1600, 1000)),
    ]
    out = []
    for name, tgt, d, up, ortho, lens, dist, rs in V:
        p = os.path.join(outdir, "%s_%s.png" % (cname, name))
        shot(p, tgt, d, up=up, ortho=ortho, lens=lens or 85, dist=dist, res=rs, only=cname, samples=samples)
        out.append(p)
    return out


def purge_orphans():
    for _ in range(4):
        bpy.ops.outliner.orphans_purge(do_local_ids=True, do_linked_ids=True, do_recursive=True)


def save_blend(model, path, scratch):
    """scene with only this model's colourways (clean datablock names), studio world, one 3/4 camera; saved as a copy."""
    for cws in MODELS.values():
        for cw, cname in cws: remove_collection(cname)
    if bpy.data.collections.get(SW): remove_collection(SW)
    purge_orphans()
    st = assemble(model, markings)
    first = MODELS[model][0][1]
    n = len(MODELS[model])
    sc = bpy.context.scene
    # leave a camera that frames all colourways of the file (the studio world follows it)
    shot(os.path.join(scratch, "_cam_setup.png"), ((n - 1) * SPACING / 2.0, 0, 0), (-0.45, -1, 0.25), lens=50, dist=13 + 5 * n,
         res=(96, 64), only=None, samples=4, exposure=0.0)
    sc.render.resolution_x, sc.render.resolution_y = 1800, 1200
    sc.cycles.samples = 160
    sc.render.filepath = "//final/"
    sc["unit_mm"] = UNIT_MM
    sc["model"] = "iPhone " + model
    sc["note"] = "1 unit = 23.71 mm, Z up, front faces -Y. Colourways are collections; meshes are shared, materials sit on object slots. Colours are estimated."
    for img in list(bpy.data.images):
        if img.type not in ('RENDER_RESULT', 'COMPOSITING') and not img.name.startswith('earpiece_'): bpy.data.images.remove(img)
    purge_orphans()
    isolate(None)
    bpy.ops.wm.save_as_mainfile(filepath=path, copy=True, compress=True)
    return {"assemble": st, "size": os.path.getsize(path),
            "counts": {"objects": len(bpy.data.objects), "meshes": len(bpy.data.meshes), "materials": len(bpy.data.materials),
                       "images": len(bpy.data.images), "worlds": len(bpy.data.worlds), "cameras": len(bpy.data.cameras),
                       "collections": [c.name for c in bpy.data.collections], "texts": len(bpy.data.texts), "curves": len(bpy.data.curves)}}
