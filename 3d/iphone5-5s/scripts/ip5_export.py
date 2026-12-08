# USDZ export: one file per colourway, objects renamed to the app's node names, colourway moved to the origin.
import bpy, os
from mathutils import Vector


# role -> (grey level, alpha) used in the usdz for the clear cover parts
GLASS_EXPORT = {'screen_glass': (0.0, 0.12), 'lens_glass': (0.0, 0.10), 'flash_lens': (0.92, 0.30)}


def _cw_collections():
    return [bpy.data.collections[c] for cws in MODELS.values() for (cw, c) in cws if c in bpy.data.collections]


def export_usdz(cname, path):
    col = bpy.data.collections[cname]
    off = Vector(col["offset_units"])
    objs_all = [o for c in _cw_collections() for o in c.objects]
    saved_o = {o: o.name for o in objs_all}
    meshes = list({o.data for o in objs_all})
    saved_m = {m: m.name for m in meshes}
    mats = list({s.material for o in col.objects for s in o.material_slots if s.material})
    saved_mat = {m: m.name for m in mats}
    saved_glass = []
    try:
        for i, o in enumerate(objs_all): o.name = "__tmp_o%d" % i
        for i, m in enumerate(meshes): m.name = "__tmp_m%d" % i
        for o in col.objects:
            o.name = o["usd_name"]; o.data.name = o["usd_name"]
            o.location = Vector(o.location) - off
        for m in mats:                       # "slate.alu" -> "alu" (material names inside each file are per role)
            m.name = "mat_" + saved_mat[m].split(".", 1)[1]
        # Blender writes Transmission 1 as opacity 0 (cover glass would vanish in SceneKit/RealityKit):
        # for the export only, turn the clear covers into a faint glossy layer (opacity 0.10-0.16), then restore.
        for m in mats:
            role = saved_mat[m].split(".", 1)[1]
            if role in GLASS_EXPORT and m.use_nodes:
                b = next((n for n in m.node_tree.nodes if n.type == 'BSDF_PRINCIPLED'), None)
                if b is None: continue
                I = b.inputs
                saved_glass.append((I, tuple(I['Base Color'].default_value), I['Transmission Weight'].default_value, I['Alpha'].default_value))
                col_, a_ = GLASS_EXPORT[role]
                I['Base Color'].default_value = (col_, col_, col_, 1); I['Transmission Weight'].default_value = 1.0 - a_   # exporter writes opacity = 1 - transmission
        bpy.ops.object.select_all(action='DESELECT')
        for c in _cw_collections(): c.hide_viewport = False
        for o in col.objects:
            o.hide_set(False); o.select_set(True)
        bpy.context.view_layer.objects.active = col.objects[0]
        bpy.context.view_layer.update()
        if os.path.exists(path): os.remove(path)
        bpy.ops.wm.usd_export(filepath=path, selected_objects_only=True, export_animation=False, export_hair=False,
                              export_uvmaps=True, export_normals=True, export_materials=True,
                              generate_preview_surface=True, generate_materialx_network=False,
                              export_textures_mode='NEW', relative_paths=True, root_prim_path="/root",
                              export_custom_properties=False, triangulate_meshes=True, convert_orientation=False,
                              export_lights=False, export_cameras=False, export_curves=False, export_volumes=False,
                              export_armatures=False, export_shapekeys=False, use_instancing=False,
                              evaluation_mode='RENDER', merge_parent_xform=False)
    finally:
        for I, bc, tw, al in saved_glass:
            I['Base Color'].default_value = bc; I['Transmission Weight'].default_value = tw; I['Alpha'].default_value = al
        for o in col.objects: o.location = Vector(o.location) + off
        for i, o in enumerate(objs_all): o.name = "__tmp_o%d" % i
        for m in meshes: m.name = "__tmp_m_" + saved_m[m]
        for m in mats: m.name = "__tmp_mat_" + saved_mat[m]
        for o, n in saved_o.items(): o.name = n
        for m, n in saved_m.items(): m.name = n
        for m, n in saved_mat.items(): m.name = n
        bpy.ops.object.select_all(action='DESELECT')
    return os.path.getsize(path)


def inspect_usdz(path):
    """re-open with pxr: prim tree, bounds, materials (opacity etc.)."""
    from pxr import Usd, UsdGeom, UsdShade
    st = Usd.Stage.Open(path)
    bb = UsdGeom.BBoxCache(Usd.TimeCode.Default(), [UsdGeom.Tokens.default_])
    info = {"up": UsdGeom.GetStageUpAxis(st), "mpu": UsdGeom.GetStageMetersPerUnit(st), "default": str(st.GetDefaultPrim().GetPath()),
            "meshes": {}, "materials": {}}
    for p in st.Traverse():
        if p.GetTypeName() == "Mesh":
            r = bb.ComputeWorldBound(p).ComputeAlignedRange()
            m = UsdGeom.Mesh(p)
            subs = [s.GetPrim().GetName() for s in UsdGeom.Subset.GetAllGeomSubsets(m)]
            bind = str(UsdShade.MaterialBindingAPI(p).GetDirectBinding().GetMaterialPath())
            sub_bind = [str(UsdShade.MaterialBindingAPI(s.GetPrim()).GetDirectBinding().GetMaterialPath()).split("/")[-1] for s in UsdGeom.Subset.GetAllGeomSubsets(m)]
            pv = [x.GetPrimvarName() for x in UsdGeom.PrimvarsAPI(p).GetPrimvars()]
            nrm = m.GetNormalsAttr().Get()
            info["meshes"][str(p.GetPath())] = {"min": [round(v, 4) for v in r.GetMin()], "max": [round(v, 4) for v in r.GetMax()],
                                                "faces": len(m.GetFaceVertexCountsAttr().Get()), "bind": bind.split("/")[-1], "subsets": sub_bind,
                                                "primvars": pv, "normals": (len(nrm) if nrm else 0, m.GetNormalsInterpolation())}
        elif p.GetTypeName() == "Shader":
            sh = UsdShade.Shader(p)
            if sh.GetIdAttr().Get() == "UsdPreviewSurface":
                d = {}
                for i in sh.GetInputs():
                    v = i.Get()
                    d[i.GetBaseName()] = (tuple(round(c, 4) for c in v) if hasattr(v, "__len__") else (round(v, 4) if isinstance(v, float) else v)) if v is not None else "connected"
                info["materials"][str(p.GetPath()).split("/")[-2]] = d
    r = bb.ComputeWorldBound(st.GetPseudoRoot()).ComputeAlignedRange()
    info["total"] = [[round(v, 4) for v in r.GetMin()], [round(v, 4) for v in r.GetMax()]]
    return info
