# Edits 3d/iphone3gs/iphone3gs.blend in place and re-exports iphone3gs.usdz (same layout as before: app units, Z-up,
# front -Y). Run: blender -b 3d/iphone3gs/iphone3gs.blend --python 3d/iphone3gs/scripts/lcd_active.py
# - display: the real active area, 320 x 480 at 163 ppi = 49.87 x 74.79 mm (was 50.72 x 75.68, which stretched the
#   image), centred; UV stays 0..1.
# - LCD_Mask: black ring in front of the grey LCD surround so the frame round the display is LCD_GAP all round
#   (as on iphone2g), behind the front glass; the clear window glass shrunk to the same frame.
import bpy, os
HERE = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
MM = 1 / 23.70                 # app units per mm
LCD_GAP = 0.35 * MM
scene = bpy.context.scene
root = bpy.data.objects["iPhone3GS_Root"]
d = bpy.data.objects["display"]
W = [d.matrix_world @ v.co for v in d.data.vertices]
cx, cz = sum(v.x for v in W) / 4, sum(v.z for v in W) / 4
x0, x1, z0, z1 = min(v.x for v in W), max(v.x for v in W), min(v.z for v in W), max(v.z for v in W)
AW, AH = 320 / 163 * 25.4 * MM, 480 / 163 * 25.4 * MM
if abs((x1 - x0) - AW) > 1e-4:
    inv = d.matrix_world.inverted()
    for v, w in zip(d.data.vertices, W):
        w.x = cx + (w.x - cx) * AW / (x1 - x0)
        w.z = cz + (w.z - cz) * AH / (z1 - z0)
        v.co = inv @ w
y = W[0].y
old = bpy.data.objects.get("LCD_Mask")
if old: bpy.data.objects.remove(old, do_unlink=True)
lx0, lx1 = cx - AW / 2 - LCD_GAP, cx + AW / 2 + LCD_GAP
lz0, lz1 = cz - AH / 2 - LCD_GAP, cz + AH / 2 + LCD_GAP
mo = 1.5 * MM
my = y - 0.04 * MM             # just in front of the display (front is -Y), behind the glass (0.05 mm in front)
pts = [(lx0 - mo, lz0 - mo), (lx1 + mo, lz0 - mo), (lx1 + mo, lz1 + mo), (lx0 - mo, lz1 + mo),
       (lx0, lz0), (lx1, lz0), (lx1, lz1), (lx0, lz1)]
me = bpy.data.meshes.new("LCD_Mask")
me.from_pydata([(px, my, pz) for px, pz in pts], [], [(0, 1, 5, 4), (1, 2, 6, 5), (2, 3, 7, 6), (3, 0, 4, 7)])
me.materials.append(bpy.data.materials["Glass_BlackMask"])   # looks like the black glass round it...
ob = bpy.data.objects.new("LCD_Mask", me)
for c in d.users_collection: c.objects.link(ob)
ob.parent = root
ob.matrix_parent_inverse = root.matrix_world.inverted()
# ...once the clear window glass (Phone3D draws it additive, which lifts black to grey) ends at the LCD frame too.
sg = bpy.data.objects["screen_glass"]
GW = [sg.matrix_world @ v.co for v in sg.data.vertices]
gx0, gx1 = min(v.x for v in GW), max(v.x for v in GW)
gz0, gz1 = min(v.z for v in GW), max(v.z for v in GW)
sx, sz = (lx1 - lx0) / (gx1 - gx0), (lz1 - lz0) / (gz1 - gz0)
if abs(sx - 1) > 1e-4:
    gcx, gcz = (gx0 + gx1) / 2, (gz0 + gz1) / 2
    inv = sg.matrix_world.inverted()
    for v, w in zip(sg.data.vertices, GW):
        w.x = gcx + (w.x - gcx) * sx; w.z = gcz + (w.z - gcz) * sz
        v.co = inv @ w
bpy.ops.wm.save_mainfile()
bpy.ops.object.select_all(action='DESELECT')
for o in scene.objects:
    o.select_set(o == root or o.parent == root)
bpy.ops.wm.usd_export(filepath=os.path.join(HERE, "iphone3gs.usdz"), selected_objects_only=True,
                      export_materials=True, generate_preview_surface=True, export_textures_mode='NEW',
                      overwrite_textures=True, triangulate_meshes=True, convert_orientation=False,
                      export_animation=False, export_lights=False, export_cameras=False, root_prim_path="/root")
