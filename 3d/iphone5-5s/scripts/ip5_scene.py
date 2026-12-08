# Scene assembly: mesh datablocks -> one object set per colourway (shared meshes, object-level materials).
import bpy, math
from mathutils import Vector

MODELS = {"5": [("slate", "iphone5_slate"), ("white", "iphone5_white")],
          "5s": [("spacegray", "iphone5s_spacegray"), ("silver", "iphone5s_silver"), ("gold", "iphone5s_gold")]}
WHITE_FRONT = ('white', 'silver', 'gold')
SPACING = 3.4      # units between colourways in the .blend (export moves each to the origin)


def clear_default_scene():
    for n, t in (("Cube", 'MESH'), ("Camera", 'CAMERA'), ("Light", 'LIGHT')):
        o = bpy.data.objects.get(n)
        if o and o.type == t: bpy.data.objects.remove(o, do_unlink=True)
    c = bpy.data.collections.get("Collection")
    if c and not c.objects and not c.children: bpy.data.collections.remove(c)
    for m in list(bpy.data.materials):
        if m.name in ("Material",) and m.users == 0: bpy.data.materials.remove(m)
    for me in list(bpy.data.meshes):
        if me.users == 0: bpy.data.meshes.remove(me)


def remove_collection(name):
    c = bpy.data.collections.get(name)
    if not c: return
    for o in list(c.objects):
        bpy.data.objects.remove(o, do_unlink=True)
    bpy.data.collections.remove(c)


def display_mesh(quad_mm):
    me = bpy.data.meshes.new("display")
    me.from_pydata([(p[0] * MM, p[1] * MM, p[2] * MM) for p in quad_mm], [], [[0, 1, 2, 3]])
    uv = me.uv_layers.new(name="st")
    for li, co in zip(range(4), ((0, 0), (1, 0), (1, 1), (0, 1))):
        uv.data[li].uv = co
    me.materials.append(None)
    me["slots"] = ["display"]
    me["origin_units"] = [0.0, 0.0, 0.0]
    return me


def assemble(model, markings=None):
    """(re)builds all colourways of one model in the current scene."""
    meshes_mb, OL = build_meshes(model)
    if markings: meshes_mb.update(markings(model, OL))
    for cw, cname in MODELS[model]: remove_collection(cname)
    for me in list(bpy.data.meshes):
        if me.users == 0: bpy.data.meshes.remove(me)
    bl = {}
    for name, (mb, origin) in meshes_mb.items():
        if isinstance(mb, str) and mb == 'display':
            me = display_mesh(origin); origin = (0.0, 0.0, 0.0)
        elif isinstance(mb, bpy.types.Mesh):
            me = mb
        else:
            me = mb.build(name, origin)
        me.name = name
        bl[name] = (me, origin)
    stats = {}
    for i, (cw, cname) in enumerate(MODELS[model]):
        col = bpy.data.collections.new(cname)
        bpy.context.scene.collection.children.link(col)
        col["offset_units"] = [i * SPACING, 0.0, 0.0]
        col["colourway"] = cw
        mats = make(cw)
        for name, (me, origin) in bl.items():
            oname = name
            if name == 'front_glass' and cw in WHITE_FRONT: oname = 'front_panel_white'
            ob = bpy.data.objects.new(oname if i == 0 else "%s.%s" % (oname, cw), me)
            col.objects.link(ob)
            ob.location = (origin[0] * MM + i * SPACING, origin[1] * MM, origin[2] * MM)
            ob["usd_name"] = oname
            for si, slot in enumerate(me["slots"]):
                ob.material_slots[si].link = 'OBJECT'
                ob.material_slots[si].material = mats[slot]
        stats[cname] = len(col.objects)
    tris = sum(sum(len(p.vertices) - 2 for p in me.polygons) for me, o in bl.values())
    return {"objects": stats, "tris_per_colourway": tris}
