# Builds 3d/iphone2g/iphone2g.blend + iphone2g.usdz from the Sketchfab source 3d/iphone/iphone.optimised.blend.
# Run: blender -b 3d/iphone/iphone.optimised.blend --python 3d/iphone2g/scripts/build.py
# App conventions (same as iphone4/iphone5/iphone3gs): Z-up, screen faces -Y, 1 unit = 23.70 mm, body centre at the
# origin, node names display / screen_glass / home_button / lock_button / volume_up / volume_down, display UV 0..1
# (u along +X, v along +Z), triangulated (iOS Metal cannot draw n-gons).
import bpy, bmesh, os
from mathutils import Vector, Matrix

HERE = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))   # 3d/iphone2g
BODY_MM = 115.0             # iPhone (2007) body height, Apple spec 115 x 61 x 11.6
MM_PER_UNIT = 23.70

RENAME = {
    "display": "display", "Glass": "screen_glass", "Home Button": "home_button", "Lock Button": "lock_button",
    "Object_4": "Body_Back", "Object_11": "Body_BottomCap", "Object_5": "FrontPanel", "SideBezels": "FrontPanel_Sides",
    "Object_13": "Bezel_Chrome", "Object_10": "TopEdge", "Object_9": "HeadphoneJack", "Object_12": "RearCamera_Glass",
    "Object_28": "RearCamera_Ring", "Object_30": "RearCamera_Lens", "Object_32": "Logo_Apple", "Back Text": "Back_Text",
    "Dock Connector": "DockConnector", "Mute Switch": "SilentSwitch", "Mute Switch Housing": "SilentSwitch_Housing",
    "Lock Button Housing": "lock_button_Housing", "Volume Rocker Housing": "Volume_Housing",
}
for i in range(15, 21):
    RENAME[f"Object_{i}"] = f"ReceiverGrille_{i - 14}"

scene = bpy.context.scene
meshes = [o for o in scene.objects if o.type == 'MESH']

# 1. Bake world transforms into single-user mesh data; drop the Sketchfab empties.
for o in meshes:
    if o.data.users > 1:
        o.data = o.data.copy()
    mw = o.matrix_world.copy()
    o.parent = None
    o.data.transform(mw)
    o.matrix_world = Matrix.Identity(4)
for o in [o for o in scene.objects if o.type == 'EMPTY']:
    bpy.data.objects.remove(o)

# 2. Centre the body on the origin and scale to app units.
def bbox(objs):
    pts = [v.co for o in objs for v in o.data.vertices]
    return Vector([min(p[i] for p in pts) for i in range(3)]), Vector([max(p[i] for p in pts) for i in range(3)])
lo, hi = bbox([scene.objects["Object_4"], scene.objects["Object_11"], scene.objects["Object_5"]])
centre = (lo + hi) / 2
s = (BODY_MM / MM_PER_UNIT) / (hi.z - lo.z)
xf = Matrix.Diagonal((s, s, s, 1)) @ Matrix.Translation(-centre)
for o in meshes:
    o.data.transform(xf)

# 3. Split the one-piece volume rocker into volume_up (top half) and volume_down.
rock = scene.objects["Object_22"]
zs = [v.co.z for v in rock.data.vertices]
zmid = (min(zs) + max(zs)) / 2
down = rock.copy(); down.data = rock.data.copy(); scene.collection.objects.link(down)
for ob, keep_up in ((rock, True), (down, False)):
    bm = bmesh.new(); bm.from_mesh(ob.data)
    r = bmesh.ops.bisect_plane(bm, geom=bm.verts[:] + bm.edges[:] + bm.faces[:], plane_co=(0, 0, zmid),
                               plane_no=(0, 0, 1), clear_inner=keep_up, clear_outer=not keep_up)
    cut = [e for e in r["geom_cut"] if isinstance(e, bmesh.types.BMEdge)]
    if cut:
        bmesh.ops.holes_fill(bm, edges=cut, sides=0)
    bm.to_mesh(ob.data); bm.free()
rock.name = rock.data.name = "volume_up"
down.name = down.data.name = "volume_down"
meshes.append(down)

# 4. Names (object and mesh data: USD names the Mesh prim after the data; Phone3D looks up the geometry node).
for old, new in RENAME.items():
    o = scene.objects.get(old)
    if o:
        o.name = new; o.data.name = new

# 5. Each part's origin at its own centre (button travel moves the part node).
for o in [o for o in scene.objects if o.type == 'MESH']:
    a, b = bbox([o])
    c = (a + b) / 2
    o.data.transform(Matrix.Translation(-c))
    o.location = c

# 6. Display: UV 0..1 over the quad (the source used an atlas slice, v flipped). Dark LCD, no emission.
d = scene.objects["display"]
xsv = [v.co.x for v in d.data.vertices]; zsv = [v.co.z for v in d.data.vertices]
x0, x1, z0, z1 = min(xsv), max(xsv), min(zsv), max(zsv)
uv = d.data.uv_layers.active
for loop in d.data.loops:
    co = d.data.vertices[loop.vertex_index].co
    uv.data[loop.index].uv = ((co.x - x0) / (x1 - x0), (co.z - z0) / (z1 - z0))

# Black backing just behind the display, over the source's whole screen window: the source front panel has hairline
# gaps at the screen's top and bottom edges, and it shows as the black LCD border around the resized display below.
bk = bpy.data.meshes.new("display_backing")
bx, bz = (x1 - x0) / 2, (z1 - z0) / 2 + 0.03
by = d.data.vertices[0].co.y + 0.004
bk.from_pydata([(-bx, by, -bz), (bx, by, -bz), (bx, by, bz), (-bx, by, bz)], [], [(0, 1, 2, 3)])
bm_ = bpy.data.materials.new("Display_Backing"); bm_.diffuse_color = (0, 0, 0, 1); bm_.use_nodes = True
bm_.node_tree.nodes["Principled BSDF"].inputs["Base Color"].default_value = (0, 0, 0, 1)
bm_.node_tree.nodes["Principled BSDF"].inputs["Roughness"].default_value = 1.0
bk.materials.append(bm_)
bko = bpy.data.objects.new("display_backing", bk); scene.collection.objects.link(bko)
bko.location = d.location.copy()

# The source display fills its window (50.9 x 76.2 mm) and the side strips ("SideBezels", 1 mm) cover its edges, so
# the screen image was cropped. Real active area: 320 x 480 at 163 ppi = 49.87 x 74.79 mm. Shrink the quad to that
# about its centre and drop the strips: the backing shows as a thin black border, as on the device.
ACTIVE_W, ACTIVE_H = 320 / 163 * 25.4 / MM_PER_UNIT, 480 / 163 * 25.4 / MM_PER_UNIT
cx, cz = (x0 + x1) / 2, (z0 + z1) / 2
for v in d.data.vertices:
    v.co.x = cx + (v.co.x - cx) * ACTIVE_W / (x1 - x0)
    v.co.z = cz + (v.co.z - cz) * ACTIVE_H / (z1 - z0)
x0, x1 = cx - ACTIVE_W / 2, cx + ACTIVE_W / 2
z0, z1 = cz - ACTIVE_H / 2, cz + ACTIVE_H / 2
for loop in d.data.loops:
    co = d.data.vertices[loop.vertex_index].co
    uv.data[loop.index].uv = ((co.x - x0) / (x1 - x0), (co.z - z0) / (z1 - z0))
bpy.data.objects.remove(scene.objects["FrontPanel_Sides"], do_unlink=True)

# 6a. Chrome bezel: the source ring is 3.85 mm wide seen from the front, all round, leaving 0.5 mm of black glass beside
# the screen; on the device the chrome is a thin rim and the black glass shows ~2.5 mm beside the LCD. Squeeze the ring
# toward its outer edge (distance from the outer rounded rect x CHROME_K), then fill the freed band with black glass.
import math
CHROME_K = 0.5
bpy.context.view_layer.update()   # matrix_world after the origin moves in step 5
ch = scene.objects["Bezel_Chrome"]
CM = ch.matrix_world; CMi = CM.inverted()
wv = [CM @ v.co for v in ch.data.vertices]
A = max(abs(v.x) for v in wv); zc = (max(v.z for v in wv) + min(v.z for v in wv)) / 2
B = max(abs(v.z - zc) for v in wv); R = 9.0 / MM_PER_UNIT
def push(x, z):           # inward depth from the outer rounded rect -> moved outward so depth x CHROME_K
    sx, sz = math.copysign(1, x), math.copysign(1, z - zc)
    qx, qz = abs(x) - (A - R), abs(z - zc) - (B - R)
    if qx > 0 and qz > 0:
        l = math.hypot(qx, qz); d = R - l; nx, nz = qx / l, qz / l
    elif qx >= qz:
        d = A - abs(x); nx, nz = 1, 0
    else:
        d = B - abs(z - zc); nx, nz = 0, 1
    m = d * (1 - CHROME_K)
    return x + sx * nx * m, z + sz * nz * m
for v, w in zip(ch.data.vertices, wv):
    w.x, w.z = push(w.x, w.z)
    v.co = CMi @ w
# Black glass ring under the chrome: outer 0.25 mm under the new chrome inner edge (the chrome's front lip; further out
# the rim curves back behind this plane), inner under the LCD mask at the sides and under the source ring at top and bottom (half 25.35 x 52.7 mm about the
# chrome centre, r 4.7 mm). Between the display (in front) and its backing, so window, receiver and Home stay as they were.
def rrect(hw, hh, r, n=16):
    pts = []
    for cx, cz, a0 in ((hw - r, hh - r, 0), (-(hw - r), hh - r, 90), (-(hw - r), -(hh - r), 180), (hw - r, -(hh - r), 270)):
        for i in range(n + 1):
            a = math.radians(a0 + 90 * i / n)
            pts.append((cx + r * math.cos(a), cz + r * math.sin(a)))
    return pts
mmu = 1 / MM_PER_UNIT
off = (A - 25.45 * mmu) * CHROME_K - 0.25 * mmu
outer = rrect(A - off, B - off, R - off)
inner = rrect(25.35 * mmu, 52.7 * mmu, 4.7 * mmu)   # outside the LCD gap, inside the front panel edge (25.45)
gy = (d.matrix_world @ d.data.vertices[0].co).y + 0.05 * mmu
fm = bpy.data.meshes.new("FrontGlass_Black")
N = len(outer)
fm.from_pydata([(x, gy, z + zc) for x, z in outer] + [(x, gy, z + zc) for x, z in inner], [],
               [(i, (i + 1) % N, N + (i + 1) % N, N + i) for i in range(N)])
fm.materials.append(scene.objects["FrontPanel"].active_material)
fo = bpy.data.objects.new("FrontGlass_Black", fm); scene.collection.objects.link(fo)
# LCD border: the backing shows round the display as a thin grey frame; the front panel's window leaves 0.7 mm of it
# above and below but 0.2 mm at the sides. A black mask (same plane as the black glass ring) evens it to LCD_GAP all
# round, as on iphone3gs (0.35 mm). Its outer edge stays below the receiver and above Home.
LCD_GAP = 0.35 * mmu
dw = [d.matrix_world @ v.co for v in d.data.vertices]
lx0, lx1 = min(v.x for v in dw) - LCD_GAP, max(v.x for v in dw) + LCD_GAP
lz0, lz1 = min(v.z for v in dw) - LCD_GAP, max(v.z for v in dw) + LCD_GAP
mo = 1.2 * mmu
mpts = [(lx0 - mo, lz0 - mo), (lx1 + mo, lz0 - mo), (lx1 + mo, lz1 + mo), (lx0 - mo, lz1 + mo),
        (lx0, lz0), (lx1, lz0), (lx1, lz1), (lx0, lz1)]
mm_ = bpy.data.meshes.new("LCD_Mask")
mm_.from_pydata([(x, gy - 0.02 * mmu, z) for x, z in mpts], [], [(0, 1, 5, 4), (1, 2, 6, 5), (2, 3, 7, 6), (3, 0, 4, 7)])
mm_.materials.append(scene.objects["FrontPanel"].active_material)
mo_ = bpy.data.objects.new("LCD_Mask", mm_); scene.collection.objects.link(mo_)
# Screen glass (Phone3D draws it additive for reflections): over the display only. Wider, its reflections lift the black
# border beside the screen to grey, unlike the black glass above and below.
sg = scene.objects["screen_glass"]
dw = [d.matrix_world @ v.co for v in d.data.vertices]
gx0, gx1 = min(v.x for v in dw), max(v.x for v in dw)
gz0, gz1 = min(v.z for v in dw), max(v.z for v in dw)
for v in sg.data.vertices:
    w = sg.matrix_world @ v.co
    w.x = gx1 if w.x > (gx0 + gx1) / 2 else gx0
    w.z = gz1 if w.z > (gz0 + gz1) / 2 else gz0
    v.co = sg.matrix_world.inverted() @ w

# Rear camera cover: the source is white at alpha 0.023, which SceneKit draws opaque white. Dark opaque glass instead.
cg = scene.objects["RearCamera_Glass"].active_material.node_tree.nodes["Principled BSDF"]
cg.inputs["Base Color"].default_value = (0.01, 0.012, 0.02, 1)
cg.inputs["Alpha"].default_value = 1.0
cg.inputs["Roughness"].default_value = 0.05
scene.objects["RearCamera_Glass"].active_material.surface_render_method = 'DITHERED'

# 6b. Rear camera lens: a 63k-tri sphere cap; decimate.
lens = scene.objects["RearCamera_Lens"]
dm = lens.modifiers.new("dec", 'DECIMATE'); dm.ratio = 0.06
bpy.context.view_layer.objects.active = lens
with bpy.context.temp_override(object=lens, active_object=lens):
    bpy.ops.object.modifier_apply(modifier=dm.name)

# 6c. Receiver grille: 6 overlapping meshes (~166k tris, one perforated sheet split by the glTF exporter). Bake it
# from the front into an RGBA image and replace it with one textured quad (alpha keeps the pill shape).
grille = [scene.objects[f"ReceiverGrille_{i}"] for i in range(1, 7)]
glo = Vector([min(o.location[i] + v.co[i] for o in grille for v in o.data.vertices) for i in range(3)])
ghi = Vector([max(o.location[i] + v.co[i] for o in grille for v in o.data.vertices) for i in range(3)])
pad = 0.01
gw, gh = (ghi.x - glo.x) + 2 * pad, (ghi.z - glo.z) + 2 * pad
gc = (glo + ghi) / 2
hidden = [o for o in scene.objects if o.type == 'MESH' and o not in grille]
for o in hidden:
    o.hide_render = True
cam = bpy.data.objects.new("BakeCam", bpy.data.cameras.new("BakeCam")); scene.collection.objects.link(cam)
cam.data.type = 'ORTHO'; cam.data.ortho_scale = gw
cam.location = (gc.x, glo.y - 1.0, gc.z); cam.rotation_euler = (1.5707963, 0, 0)
prev_world = scene.world
w = bpy.data.worlds.new("BakeWorld"); w.use_nodes = True
w.node_tree.nodes["Background"].inputs[0].default_value = (0.6, 0.6, 0.65, 1)
scene.world = w; scene.camera = cam
r = scene.render
r.engine = 'BLENDER_EEVEE'; r.film_transparent = True
r.resolution_x = 1024; r.resolution_y = int(1024 * gh / gw); r.resolution_percentage = 100
r.image_settings.file_format = 'PNG'; r.image_settings.color_mode = 'RGBA'
png = os.path.join(HERE, "textures", "receiver_grille.png")
os.makedirs(os.path.dirname(png), exist_ok=True)
r.filepath = png
bpy.ops.render.render(write_still=True)
for o in hidden:
    o.hide_render = False
scene.world = prev_world
bpy.data.objects.remove(cam); bpy.data.worlds.remove(w)
for o in grille:
    bpy.data.objects.remove(o)

img = bpy.data.images.load(png); img.pack(); img.filepath = "//textures/receiver_grille.png"
gm = bpy.data.materials.new("Receiver_Grille"); gm.use_nodes = True
gm.surface_render_method = 'BLENDED'
nt = gm.node_tree; bsdf = nt.nodes["Principled BSDF"]
tex = nt.nodes.new("ShaderNodeTexImage"); tex.image = img
nt.links.new(tex.outputs["Color"], bsdf.inputs["Base Color"])
nt.links.new(tex.outputs["Alpha"], bsdf.inputs["Alpha"])
bsdf.inputs["Roughness"].default_value = 0.6
me = bpy.data.meshes.new("ReceiverGrille")
hw, hh = gw / 2, gh / 2
me.from_pydata([(-hw, 0, -hh), (hw, 0, -hh), (hw, 0, hh), (-hw, 0, hh)], [], [(0, 1, 2, 3)])
me.uv_layers.new(name="UVMap")
for li, uvv in zip(range(4), [(0, 0), (1, 0), (1, 1), (0, 1)]):
    me.uv_layers[0].data[li].uv = uvv
me.materials.append(gm)
q = bpy.data.objects.new("ReceiverGrille", me); scene.collection.objects.link(q)
q.location = (gc.x, glo.y - 0.0005, gc.z)

# 7. Root empty; everything under it.
root = bpy.data.objects.new("iPhone2G_Root", None)
scene.collection.objects.link(root)
for o in [o for o in scene.objects if o.type == 'MESH']:
    o.parent = root

bpy.ops.wm.save_as_mainfile(filepath=os.path.join(HERE, "iphone2g.blend"), compress=True)

bpy.ops.object.select_all(action='DESELECT')
for o in scene.objects:
    o.select_set(o.type in ('MESH', 'EMPTY'))
bpy.ops.wm.usd_export(filepath=os.path.join(HERE, "iphone2g.usdz"), selected_objects_only=True,
                      export_materials=True, generate_preview_surface=True, export_textures_mode='NEW',
                      overwrite_textures=True, triangulate_meshes=True, convert_orientation=False,
                      export_animation=False, export_lights=False, export_cameras=False, root_prim_path="/root")
