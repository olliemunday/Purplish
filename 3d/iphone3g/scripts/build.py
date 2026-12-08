# Builds 3d/iphone3g/iphone3g.blend + iphone3g.usdz from the iPhone 3GS model (same shell).
# Run: blender -b 3d/iphone3gs/iphone3gs.blend --python 3d/iphone3g/scripts/build.py
# 3G vs 3GS back:
# - "iPhone", capacity and regulatory text are printed matte grey; Apple logo satin silver (3GS: all mirror).
# - Model No. A1241, FCC ID BCGE2175A, IC 579C-E2175A (3GS: A1303 / BCGA1303B / 579C-A1303B).
# The regulatory line is rebuilt with the 3GS decal generator (gen_decals) in its mm frame, then mapped into the app
# frame with the affine fit from a regenerated 3GS line to the shipped 3GS mesh.
import bpy, os, sys
import numpy as np
from mathutils import Matrix

HERE = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))          # 3d/iphone3g
GS = os.path.join(os.path.dirname(HERE), "iphone3gs", "model", "scripts")
sys.path.insert(0, GS)
import gen_decals as D

OLD_L2 = 'Model No.: A1303   FCC ID: BCGA1303B   IC ID: 579C-A1303B'
NEW_L2 = 'Model No.: A1241   FCC ID: BCGE2175A   IC ID: 579C-E2175A'
L1 = 'Designed by Apple in California   Assembled in China'

lucida = bpy.data.fonts.load('/System/Library/Fonts/LucidaGrande.ttc', check_existing=True)
mat = bpy.data.materials["Text_Silver"]

def width(polys):
    xs = [v[0] for vs, _ in polys for v in vs]
    return max(xs) - min(xs)

def lines(l2):
    """same letter size as the 3GS: line 2 scaled by the 3GS factor (29.7 mm for OLD_L2)."""
    s = 29.7 / width([D._text_polys(OLD_L2, lucida)])
    p2 = [D._text_polys(l2, lucida)]
    l1 = D.fit([D._text_polys(L1, lucida)], width=28.2, center=(0, -35.65))
    return l1 + D.fit(p2, width=width(p2) * s, center=(0, -37.6))

def world_verts(ob):
    mw = ob.matrix_world
    return np.array([(mw @ v.co)[:] for v in ob.data.vertices])

ship = bpy.data.objects["Text_Regulatory"]
g_old = D.make_decal('_gen_old', lines(OLD_L2), mat)
g_new = D.make_decal('_gen_new', lines(NEW_L2), mat)
bpy.context.view_layer.update()
A, Bv = world_verts(g_old), world_verts(ship)
assert len(A) == len(Bv), (len(A), len(Bv))
H = np.hstack([A, np.ones((len(A), 1))])
T, *_ = np.linalg.lstsq(H, Bv, rcond=None)                  # 4x3: gen world -> shipped world
err = np.abs(H @ T - Bv).max()
print("affine fit max err", err)
assert err < 1e-4, err
N = world_verts(g_new)
NW = np.hstack([N, np.ones((len(N), 1))]) @ T
me = g_new.data.copy(); me.name = "Text_Regulatory"
inv = ship.matrix_world.inverted()
from mathutils import Vector
for v, w in zip(me.vertices, NW):
    v.co = inv @ Vector(w.tolist())
old_me = ship.data
ship.data = me
for o in (g_old, g_new):
    d = o.data; bpy.data.objects.remove(o, do_unlink=True); bpy.data.meshes.remove(d)
if old_me.users == 0: bpy.data.meshes.remove(old_me)
for f in list(bpy.data.fonts):
    if f.name != 'Bfont Regular' and f.filepath not in ('', '<builtin>'):
        bpy.data.fonts.remove(f)

# matte grey print for every back text decal; the Apple logo keeps Logo_MirrorGrey
grey = bpy.data.materials.new("Text_PrintGrey"); grey.use_nodes = True
p = grey.node_tree.nodes["Principled BSDF"]
p.inputs["Base Color"].default_value = (0.26, 0.26, 0.27, 1.0)
p.inputs["Metallic"].default_value = 0.0
p.inputs["Roughness"].default_value = 0.5
for n in ("Text_iPhone", "Text_Capacity_16GB", "Text_Regulatory", "Text_RegulatoryMarks"):
    ob = bpy.data.objects[n]
    for i in range(len(ob.data.materials)): ob.data.materials[i] = grey
# Apple logo: satin silver, no mirror (refs/wc_IPhone_3G_and_3G_S_backs.jpg: 3G flat, 3GS reflects)
satin = bpy.data.materials.new("Logo_SatinGrey"); satin.use_nodes = True
p = satin.node_tree.nodes["Principled BSDF"]
p.inputs["Base Color"].default_value = (0.42, 0.42, 0.44, 1.0)
p.inputs["Metallic"].default_value = 0.5
p.inputs["Roughness"].default_value = 0.5
logo = bpy.data.objects["Logo_Apple"]
for i in range(len(logo.data.materials)): logo.data.materials[i] = satin

root = bpy.data.objects["iPhone3GS_Root"]
root.name = "iPhone3G_Root"
bpy.ops.wm.save_as_mainfile(filepath=os.path.join(HERE, "iphone3g.blend"))
scene = bpy.context.scene
bpy.ops.object.select_all(action='DESELECT')
for o in scene.objects:
    o.select_set(o == root or o.parent == root)
bpy.ops.wm.usd_export(filepath=os.path.join(HERE, "iphone3g.usdz"), selected_objects_only=True,
                      export_materials=True, generate_preview_surface=True, export_textures_mode='NEW',
                      overwrite_textures=True, triangulate_meshes=True, convert_orientation=False,
                      export_animation=False, export_lights=False, export_cameras=False, root_prim_path="/root")
