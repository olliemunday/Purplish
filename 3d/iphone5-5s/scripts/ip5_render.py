# Studio + camera helpers for the review renders (not part of the exported models).
import bpy, math
from mathutils import Vector, Matrix

RIG = "render_rig"


def setup_cycles(samples=96):
    sc = bpy.context.scene
    sc.render.engine = 'CYCLES'
    try:
        prefs = bpy.context.preferences.addons['cycles'].preferences
        prefs.compute_device_type = 'METAL'
        prefs.get_devices()
        for d in prefs.devices: d.use = True
        sc.cycles.device = 'GPU'
    except Exception:
        pass
    sc.cycles.samples = samples
    sc.cycles.use_denoising = True
    sc.cycles.use_adaptive_sampling = True
    sc.cycles.adaptive_threshold = 0.02
    sc.cycles.max_bounces = 10; sc.cycles.transmission_bounces = 10; sc.cycles.glossy_bounces = 6
    sc.cycles.caustics_reflective = False; sc.cycles.caustics_refractive = False
    sc.render.film_transparent = False
    sc.view_settings.view_transform = 'Standard'
    sc.view_settings.look = 'None'
    sc.render.image_settings.file_format = 'PNG'
    sc.render.image_settings.color_mode = 'RGB'


def setup_world(bg=0.9, strength=0.72):
    """Studio tent as a world shader, in CAMERA space so every view is lit the same way:
    soft key lobe upper left, fill right, rim from behind, and a dark patch behind the camera so that flat
    glass seen face-on stays black. Camera rays see a plain white backdrop."""
    w = bpy.data.worlds.get("studio") or bpy.data.worlds.new("studio")
    bpy.context.scene.world = w
    w.use_nodes = True
    nt = w.node_tree
    for n in list(nt.nodes): nt.nodes.remove(n)
    N = nt.nodes.new; Lk = nt.links.new
    out = N('ShaderNodeOutputWorld'); mix = N('ShaderNodeMixShader'); lp = N('ShaderNodeLightPath')
    cam_bg = N('ShaderNodeBackground'); cam_bg.name = "backdrop"; cam_bg.inputs['Color'].default_value = (bg, bg, bg, 1)
    w["backdrop"] = bg
    env = N('ShaderNodeBackground'); env.name = "env"
    tc = N('ShaderNodeTexCoord')
    # camera-space direction by hand (three dot products with the camera axes; shot() sets the axes)
    comb = N('ShaderNodeCombineXYZ')
    for i, nm in enumerate(("cam_right", "cam_up", "cam_back")):
        dp = N('ShaderNodeVectorMath'); dp.operation = 'DOT_PRODUCT'; dp.name = nm
        dp.inputs[1].default_value = ((1, 0, 0), (0, 0, 1), (0, -1, 0))[i]
        Lk(tc.outputs['Generated'], dp.inputs[0])
        Lk(dp.outputs['Value'], comb.inputs[i])
    nrm = N('ShaderNodeVectorMath'); nrm.operation = 'NORMALIZE'
    Lk(comb.outputs['Vector'], nrm.inputs[0])

    def lobe(direction, power, gain):
        d = Vector(direction).normalized()
        dot = N('ShaderNodeVectorMath'); dot.operation = 'DOT_PRODUCT'
        dot.inputs[1].default_value = d
        Lk(nrm.outputs['Vector'], dot.inputs[0])
        mx = N('ShaderNodeMath'); mx.operation = 'MAXIMUM'; mx.inputs[1].default_value = 0.0
        Lk(dot.outputs['Value'], mx.inputs[0])
        pw = N('ShaderNodeMath'); pw.operation = 'POWER'; pw.inputs[1].default_value = power
        Lk(mx.outputs['Value'], pw.inputs[0])
        g = N('ShaderNodeMath'); g.operation = 'MULTIPLY'; g.inputs[1].default_value = gain
        Lk(pw.outputs['Value'], g.inputs[0])
        return g.outputs['Value']

    # Blender camera space: x right, y up, +z toward the viewer (behind the camera)
    terms = [lobe((-0.70, 0.60, 0.35), 8.0, 3.0),     # key, upper left, in front
             lobe((0.95, 0.05, 0.3), 4.0, 1.0),       # fill, right
             lobe((0.0, 1.0, 0.1), 4.0, 1.5),         # top
             lobe((0.4, -0.1, -0.9), 2.0, 0.8),       # rim, behind the subject
             lobe((0.0, -1.0, 0.1), 3.0, 0.5)]        # floor bounce
    acc = None
    for t in terms:
        if acc is None: acc = t
        else:
            a = N('ShaderNodeMath'); a.operation = 'ADD'; Lk(acc, a.inputs[0]); Lk(t, a.inputs[1]); acc = a.outputs['Value']
    base = N('ShaderNodeMath'); base.operation = 'ADD'; base.inputs[1].default_value = 0.38
    Lk(acc, base.inputs[0])
    sep = N('ShaderNodeSeparateXYZ'); Lk(nrm.outputs['Vector'], sep.inputs[0])
    def smooth(a, b, lo, hi):
        mr = N('ShaderNodeMapRange'); mr.interpolation_type = 'SMOOTHSTEP'
        mr.inputs['From Min'].default_value = a; mr.inputs['From Max'].default_value = b
        mr.inputs['To Min'].default_value = lo; mr.inputs['To Max'].default_value = hi
        Lk(sep.outputs['Z'], mr.inputs['Value'])
        return mr.outputs['Result']
    # ring light round the view axis (about 14..42 degrees off axis): rough metal seen face-on catches it,
    # mirror-flat glass seen face-on does not
    r1 = smooth(0.72, 0.84, 0.0, 1.0); r2 = smooth(0.93, 0.985, 1.0, 0.0)
    ring = N('ShaderNodeMath'); ring.operation = 'MULTIPLY'; Lk(r1, ring.inputs[0]); Lk(r2, ring.inputs[1])
    ringg = N('ShaderNodeMath'); ringg.operation = 'MULTIPLY'; ringg.inputs[1].default_value = 2.0; ringg.name = "ring_gain"
    Lk(ring.outputs['Value'], ringg.inputs[0])
    tot = N('ShaderNodeMath'); tot.operation = 'ADD'; Lk(base.outputs['Value'], tot.inputs[0]); Lk(ringg.outputs['Value'], tot.inputs[1])
    dark = smooth(0.985, 0.998, 1.0, 0.02)             # dark spot straight behind the camera
    mul = N('ShaderNodeMath'); mul.operation = 'MULTIPLY'
    Lk(tot.outputs['Value'], mul.inputs[0]); Lk(dark, mul.inputs[1])
    env.inputs['Strength'].default_value = strength
    Lk(mul.outputs['Value'], env.inputs['Color'])
    Lk(lp.outputs['Is Camera Ray'], mix.inputs['Fac'])
    Lk(env.outputs['Background'], mix.inputs[1])
    Lk(cam_bg.outputs['Background'], mix.inputs[2])
    Lk(mix.outputs['Shader'], out.inputs['Surface'])
    return env


def _rig_collection():
    c = bpy.data.collections.get(RIG)
    if c is None:
        c = bpy.data.collections.new(RIG)
        bpy.context.scene.collection.children.link(c)
    return c


def clear_rig():
    c = bpy.data.collections.get(RIG)
    if c:
        for o in list(c.objects): bpy.data.objects.remove(o, do_unlink=True)


def look_at_matrix(eye, target, up):
    eye = Vector(eye); target = Vector(target); up = Vector(up)
    f = (target - eye).normalized()
    r = f.cross(up).normalized()
    u = r.cross(f)
    m = Matrix((( r.x, u.x, -f.x, eye.x), (r.y, u.y, -f.y, eye.y), (r.z, u.z, -f.z, eye.z), (0, 0, 0, 1)))
    return m


def softbox(name, cam_m, pos_cam, size, power, target, color=(1, 1, 1)):
    """area light placed in camera space (x right, y up, z toward the viewer), aimed at target."""
    c = _rig_collection()
    ld = bpy.data.lights.new(name, 'AREA')
    ld.shape = 'RECTANGLE'; ld.size = size[0]; ld.size_y = size[1]
    ld.energy = power; ld.color = color
    ob = bpy.data.objects.new(name, ld); c.objects.link(ob)
    p = cam_m @ Vector(pos_cam)
    ob.matrix_world = look_at_matrix(p, target, (cam_m.to_3x3() @ Vector((0, 1, 0))))
    return ob


def isolate(only):
    """render only one colourway collection (others would show up in reflections)."""
    for cws in MODELS.values():
        for cw, cname in cws:
            c = bpy.data.collections.get(cname)
            if c: c.hide_render = (only is not None and cname != only)


def shot(path, target, direction, up=(0, 0, 1), ortho=None, lens=85, dist=14.0, res=(1000, 1600), only=None, samples=None, exposure=None):
    """target/direction in the colourway's own model space (the collection offset is added).
    direction: from the target toward the camera. ortho: scale in units, or None for perspective."""
    sc = bpy.context.scene
    clear_rig()
    c = _rig_collection()
    off = Vector((0, 0, 0))
    if only:
        off = Vector(bpy.data.collections[only]["offset_units"])
    isolate(only)
    cd = bpy.data.cameras.new("cam")
    cam = bpy.data.objects.new("cam", cd); c.objects.link(cam)
    target = Vector(target) + off; d = Vector(direction).normalized()
    eye = target + d * dist
    cam.matrix_world = look_at_matrix(eye, target, up)
    wn = sc.world.node_tree.nodes
    R3 = cam.matrix_world.to_3x3()
    for i, nm in enumerate(("cam_right", "cam_up", "cam_back")):
        if nm in wn: wn[nm].inputs[1].default_value = R3.col[i]
    if ortho:
        cd.type = 'ORTHO'; cd.ortho_scale = ortho
    else:
        cd.lens = lens; cd.sensor_width = 36
    cd.clip_start = 0.05; cd.clip_end = 200
    sc.camera = cam
    sc.render.resolution_x, sc.render.resolution_y = res
    sc.render.resolution_percentage = 100
    if samples: sc.cycles.samples = samples
    # white-fronted colourways are shot a little darker so the white glass keeps its shading
    ex = 0.0
    if exposure is not None: ex = exposure
    elif only and bpy.data.collections[only].get("colourway") in WHITE_FRONT: ex = -0.15
    sc.view_settings.exposure = ex
    if "backdrop" in wn:                       # keep the backdrop the same tone whatever the exposure
        g = sc.world.get("backdrop", 0.9) / (2.0 ** ex)
        wn["backdrop"].inputs['Color'].default_value = (g, g, g, 1)
    sc.render.filepath = path
    bpy.ops.render.render(write_still=True)
    isolate(None)
    return path


def detail_views(cw, outdir, tag, res=900, samples=96):
    """review close-ups; returns list of paths."""
    mm = MM
    V = [
        ("cam", (16 * mm, 3.8 * mm, 54 * mm), (0.25, 1, 0.3), None, 135, 6.0, (res, int(res * 0.62))),
        ("bottom", (0, 0, -61.9 * mm), (0, 0, -1), 2.62, None, 14, (res, int(res * 0.2))),
        ("top", (0, 0, 61.9 * mm), (0, 0, 1), 2.62, None, 14, (res, int(res * 0.2))),
        ("left", (-29.3 * mm, 0, 31 * mm), (-1, 0, 0), 1.6, None, 14, (res, int(res * 0.26))),
        ("right", (29.3 * mm, 0, 0.7 * mm), (1, 0, 0), 1.6, None, 14, (res, int(res * 0.26))),
        ("fronttop", (0, -3.8 * mm, 53 * mm), (0, -1, 0), 1.3, None, 14, (res, int(res * 0.5))),
        ("home", (0, -3.8 * mm, -52.8 * mm), (-0.25, -1, -0.45), None, 135, 6.0, (res, int(res * 0.62))),
        ("corner", (-24 * mm, -3.0 * mm, -57 * mm), (-0.6, -1, -0.5), None, 135, 5.0, (res, int(res * 0.62))),
    ]
    out = []
    for name, tgt, d, ortho, lens, dist, rs in V:
        up = (0, 0, 1)
        if name in ("bottom", "top"): up = (0, -1, 0)
        if name in ("left", "right"): up = (0, -1, 0) if False else (0, 0, 1)
        p = "%s%s_%s.png" % (outdir, tag, name)
        if name in ("left", "right"):
            # show the side lying down (length horizontal, top end to the right)
            shot(p, tgt, d, up=(0, -1, 0), ortho=ortho, res=rs, only=cw, samples=samples)
        else:
            shot(p, tgt, d, up=up, ortho=ortho, lens=lens or 85, dist=dist, res=rs, only=cw, samples=samples)
        out.append(p)
    return out
