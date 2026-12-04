# studio: world, light rig, cameras, render helper
import bpy, math
from mathutils import Vector, Matrix
from gen_core import get_coll, mat

BACKDROP = (0.74, 0.745, 0.75)

def setup_world():
    """camera rays see a flat light-grey backdrop; reflections/lighting see a soft studio gradient that
    follows the active camera (bright behind/above the camera, dark opposite) - vector set in set_view()."""
    w = bpy.data.worlds.get('Studio_World') or bpy.data.worlds.new('Studio_World')
    bpy.context.scene.world = w
    w.use_nodes = True
    nt = w.node_tree; nt.nodes.clear()
    out = nt.nodes.new('ShaderNodeOutputWorld')
    lp = nt.nodes.new('ShaderNodeLightPath')
    cam_bg = nt.nodes.new('ShaderNodeBackground'); cam_bg.inputs['Color'].default_value = (*BACKDROP, 1); cam_bg.inputs['Strength'].default_value = 1.0
    env = nt.nodes.new('ShaderNodeBackground'); env.inputs['Strength'].default_value = 1.0
    tc = nt.nodes.new('ShaderNodeTexCoord')
    nrm = nt.nodes.new('ShaderNodeVectorMath'); nrm.operation = 'NORMALIZE'
    dot = nt.nodes.new('ShaderNodeVectorMath'); dot.operation = 'DOT_PRODUCT'; dot.name = 'EnvDir'
    dot.inputs[1].default_value = (0, 0, 1)
    mp = nt.nodes.new('ShaderNodeMapRange'); mp.inputs['From Min'].default_value = -1; mp.inputs['From Max'].default_value = 1
    ramp = nt.nodes.new('ShaderNodeValToRGB'); ramp.color_ramp.interpolation = 'EASE'
    e = ramp.color_ramp.elements
    e[0].position = 0.0; e[0].color = (0.02, 0.02, 0.022, 1)
    e[1].position = 1.0; e[1].color = (0.80, 0.80, 0.82, 1)
    m1 = ramp.color_ramp.elements.new(0.45); m1.color = (0.10, 0.10, 0.105, 1)
    m2 = ramp.color_ramp.elements.new(0.72); m2.color = (0.38, 0.38, 0.39, 1)
    nt.links.new(tc.outputs['Generated'], nrm.inputs[0]); nt.links.new(nrm.outputs['Vector'], dot.inputs[0])
    nt.links.new(dot.outputs['Value'], mp.inputs['Value'])
    nt.links.new(mp.outputs['Result'], ramp.inputs['Fac']); nt.links.new(ramp.outputs['Color'], env.inputs['Color'])
    mix = nt.nodes.new('ShaderNodeMixShader')
    nt.links.new(lp.outputs['Is Camera Ray'], mix.inputs['Fac'])
    nt.links.new(env.outputs[0], mix.inputs[1]); nt.links.new(cam_bg.outputs[0], mix.inputs[2])
    nt.links.new(mix.outputs[0], out.inputs['Surface'])
    return w

def _area(name, coll, parent, loc, size, power, target=(0, 0, 0), size_y=None, color=(1, 1, 1)):
    ob = bpy.data.objects.get(name)
    if ob is None:
        ld = bpy.data.lights.new(name, 'AREA'); ob = bpy.data.objects.new(name, ld); coll.objects.link(ob)
    ld = ob.data; ld.shape = 'RECTANGLE'; ld.size = size; ld.size_y = size_y or size; ld.energy = power; ld.color = color
    ob.parent = parent; ob.location = loc
    d = Vector(target) - Vector(loc)
    ob.rotation_euler = d.to_track_quat('-Z', 'Y').to_euler()
    return ob

def setup_rig():
    coll = get_coll('Studio')
    rig = bpy.data.objects.get('LightRig')
    if rig is None:
        rig = bpy.data.objects.new('LightRig', None); coll.objects.link(rig)
    rig.empty_display_size = 0.05
    # rig local frame = camera frame (camera looks along -Z, +Y up, +X right); phone at origin
    _area('Light_Key', coll, rig, (-0.38, 0.42, 0.45), 0.40, 16.0)
    _area('Light_Fill', coll, rig, (0.55, 0.00, 0.30), 0.40, 6.0)
    _area('Light_Rim', coll, rig, (0.15, 0.50, -0.40), 0.50, 1.3, size_y=0.9)
    return rig

def setup_floor():
    coll = get_coll('Studio')
    ob = bpy.data.objects.get('ShadowCatcher')
    if ob is None:
        me = bpy.data.meshes.new('ShadowCatcher')
        s = 2.0
        me.from_pydata([(-s, -s, 0), (s, -s, 0), (s, s, 0), (-s, s, 0)], [], [(0, 1, 2, 3)])
        ob = bpy.data.objects.new('ShadowCatcher', me); coll.objects.link(ob)
        me.materials.append(mat('Studio_Floor', BACKDROP, 0.0, 0.6))
    ob.is_shadow_catcher = True
    return ob

def setup_render(samples=128):
    sc = bpy.context.scene
    sc.render.engine = 'CYCLES'
    try:
        prefs = bpy.context.preferences.addons['cycles'].preferences
        prefs.compute_device_type = 'METAL'
        prefs.get_devices()
        for d in prefs.devices: d.use = True
        sc.cycles.device = 'GPU'
    except Exception as e:
        sc.cycles.device = 'CPU'
    sc.cycles.samples = samples
    sc.cycles.use_denoising = True
    sc.cycles.use_adaptive_sampling = True
    sc.cycles.max_bounces = 12; sc.cycles.transmission_bounces = 12; sc.cycles.glossy_bounces = 8
    sc.render.film_transparent = False
    sc.render.image_settings.file_format = 'PNG'
    sc.render.image_settings.color_mode = 'RGB'
    sc.view_settings.view_transform = 'AgX'
    try: sc.view_settings.look = 'AgX - Medium High Contrast'
    except Exception: pass

# name: (camera direction from target (unit-ish), up vector, target (mm), distance (m), focal mm, res, floor z or None, rig roll)
VIEWS = {
    'front':            ((0, 0, 1),            (0, 1, 0), (0, 0, 0),       0.85, 200, (1600, 2400), None),
    'back':             ((0, 0, -1),           (0, 1, 0), (0, 0, 0),       0.85, 200, (1600, 2400), None),
    'side_left':        ((-1, 0, 0),           (0, 0, 1), (0, 0, 0),       0.82, 200, (2400, 800), None),
    'top':              ((0, 1, 0),            (0, 0, 1), (0, 0, 0),       0.45, 200, (2000, 900), None),
    'bottom':           ((0, -1, 0),           (0, 0, 1), (0, 0, 0),       0.45, 200, (2000, 900), None),
    'three_quarter_front_left': ((-0.50, -0.62, 0.60), (0, 0, 1), (0, 0, 0), 0.43, 110, (2000, 1600), -6.15),
    'three_quarter_back_right': ((-0.52, 0.55, -0.65), (0, 0, -1), (0, 0, 0), 0.43, 110, (2000, 1600), None),
    'closeup_bottom_edge':  ((0.0, -1.0, -0.42),  (0, 0, -1), (0, -52, 0),   0.30, 120, (2000, 1300), None),
    'closeup_home_button':  ((-0.25, -0.75, 0.62), (0, 0, 1), (0, -44, 5),  0.22, 120, (2000, 1400), None),
    'closeup_ring_buttons_side': ((-0.80, 0.45, 0.40), (0, 0, 1), (-28, 34, 2), 0.22, 120, (2000, 1400), None),
    'closeup_camera_logo':  ((0.42, -0.40, -0.82),  (0, 1, 0), (9, 37, -5),  0.24, 120, (2000, 1500), None),
}

def set_view(name):
    sc = bpy.context.scene
    coll = get_coll('Studio')
    d, up, tgt, dist, focal, res, floor = VIEWS[name]
    cname = 'Cam_' + name
    cam = bpy.data.objects.get(cname)
    if cam is None:
        cd = bpy.data.cameras.new(cname); cam = bpy.data.objects.new(cname, cd); coll.objects.link(cam)
    cd = cam.data; cd.lens = focal; cd.sensor_width = 36; cd.clip_start = 0.01; cd.clip_end = 20
    t = Vector(tgt)*0.001
    dv = Vector(d).normalized()
    cam.location = t + dv*dist
    z = dv; upv = Vector(up)
    x = upv.cross(z).normalized(); y = z.cross(x).normalized()
    R = Matrix((x, y, z)).transposed()
    cam.rotation_euler = R.to_euler()
    sc.camera = cam
    sc.render.resolution_x, sc.render.resolution_y = res
    sc.render.resolution_percentage = 100
    rig = bpy.data.objects['LightRig']
    rig.location = t; rig.rotation_euler = R.to_euler()
    ev = (y*0.30 + z*0.90 - x*0.15).normalized()
    sc.world.node_tree.nodes['EnvDir'].inputs[1].default_value = (ev.x, ev.y, ev.z)
    fl = bpy.data.objects.get('ShadowCatcher')
    if fl is not None:
        fl.hide_render = floor is None; fl.hide_viewport = floor is None
        if floor is not None: fl.location = (0, 0, floor*0.001)
    return cam

def render(name, path, pct=100, samples=None):
    sc = bpy.context.scene
    set_view(name)
    sc.render.resolution_percentage = pct
    if samples: sc.cycles.samples = samples
    sc.render.filepath = path
    bpy.ops.render.render(write_still=True)
    return path
