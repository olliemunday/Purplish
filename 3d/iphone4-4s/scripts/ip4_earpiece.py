# Earpiece grille as baked textures (the procedural mesh shader is lost in USD; image textures survive).
# exec after ip4_mats and ip4_scene: wraps make() and assemble(). Ported from 3d/iphone5-5s/scripts/ip5_earpiece.py.
import bpy, os, math
import numpy as np

TEX_DIR = os.path.join(os.path.dirname(BUILD_DIR), "textures") + "/"
EAR_W, EAR_H = 9.60, 1.20       # mesh pill, mm (ip4_geo ear_l(0.05): 9.70 x 1.30 slot less 0.05)
EAR_PX = (2048, 256)            # ~213 px/mm
EAR_PITCH = 0.16                # weave pitch, mm (counted on Apple's render)
EAR_HOLE_R = 0.052              # hole radius, mm
EAR_GAP = 0.10                  # thin wall band inside the slot edge, mm (iPhone 4: mesh fills the slot)


def _srgb_to_lin(c):
    c = np.asarray(c, dtype=np.float32)
    return np.where(c <= 0.04045, c / 12.92, ((c + 0.055) / 1.055) ** 2.4)


def _pill_dist(x, y):
    """signed distance to the pill outline (negative inside), mm; centre at (0, 0)."""
    r = EAR_H / 2; hx = EAR_W / 2 - r
    qx = np.maximum(np.abs(x) - hx, 0.0)
    return np.hypot(qx, y) - r


def _save(name, rgb, colorspace):
    h, w = rgb.shape[:2]
    img = bpy.data.images.get(name)
    if img is not None and (img.size[0] != w or img.size[1] != h):
        bpy.data.images.remove(img); img = None
    if img is None:
        img = bpy.data.images.new(name, w, h, alpha=False, float_buffer=False)
    rgba = np.ones((h, w, 4), dtype=np.float32); rgba[..., :3] = rgb
    img.pixels.foreach_set(rgba.ravel())
    os.makedirs(TEX_DIR, exist_ok=True)
    path = TEX_DIR + name + ".png"
    img.filepath_raw = path; img.file_format = 'PNG'; img.save()
    img.colorspace_settings.name = colorspace
    return img


def earpiece_textures(dark):
    """woven mesh, diagonal checker (Apple's iPhone 5 render), dark on every colourway (photos of white fronts too),
    in a wide dark band where the deep hole's wall shows. dark: slightly darker wires for black fronts."""
    tag = "dark" if dark else "light"
    W, H = EAR_PX
    xs = (np.arange(W) + 0.5) / W * EAR_W - EAR_W / 2
    ys = (np.arange(H) + 0.5) / H * EAR_H - EAR_H / 2
    X, Y = np.meshgrid(xs, ys)
    p = EAR_PITCH
    A = (X + Y) / math.sqrt(2) / p; B = (X - Y) / math.sqrt(2) / p
    fa = A - np.floor(A); fb = B - np.floor(B)
    # wires run along A and B; each wire is a rounded cylinder (0 at its edge, 1 on top)
    wire_w = 0.45                                                       # wire width as a fraction of the pitch
    on_a = (np.minimum(fb, 1 - fb) < wire_w / 2)
    on_b = (np.minimum(fa, 1 - fa) < wire_w / 2)
    # over/under: alternate which wire is on top per cell
    ia = np.floor(A).astype(int); ib = np.floor(B).astype(int)
    a_top = ((ia + ib) % 2 == 0)
    prof_a = np.sqrt(np.clip(1 - (np.minimum(fb, 1 - fb) / (wire_w / 2)) ** 2, 0, 1))
    prof_b = np.sqrt(np.clip(1 - (np.minimum(fa, 1 - fa) / (wire_w / 2)) ** 2, 0, 1))
    hump_a = 0.6 + 0.4 * np.sin(np.pi * fa); hump_b = 0.6 + 0.4 * np.sin(np.pi * fb)
    ha = np.where(on_a, prof_a * hump_a * np.where(a_top, 1.0, 0.7), 0.0)
    hb = np.where(on_b, prof_b * hump_b * np.where(a_top, 0.7, 1.0), 0.0)
    height = np.maximum(ha, hb)
    hole = 1.0 - np.clip(height * 6, 0, 1)
    sd = -_pill_dist(X, Y)                                               # >0 inside the glass hole
    band = np.clip((sd - EAR_GAP) / (0.12 if dark else 0.03), 0.0, 1.0) ** (1.4 if dark else 1.0)   # mesh beyond the band
    # black fronts: dark wall band (Apple render). White fronts: white frame around a dark brown-black mesh (photo).
    wire = _srgb_to_lin([0.30, 0.30, 0.31] if dark else [0.24, 0.22, 0.20])
    deep = _srgb_to_lin([0.012, 0.012, 0.013] if dark else [0.035, 0.030, 0.026])
    wall = _srgb_to_lin([0.030, 0.030, 0.032] if dark else [0.82, 0.83, 0.84])
    col = wire * (0.45 + 0.55 * height)[..., None]
    col = col * (1 - hole[..., None]) + deep * hole[..., None]
    if not dark:
        wall = wall * (0.80 + 0.20 * np.clip(sd / EAR_GAP, 0, 1))[..., None]
    col = col * band[..., None] + wall * (1 - band[..., None])
    col = np.clip(col, 0, 1)
    srgb = np.where(col <= 0.0031308, col * 12.92, 1.055 * np.power(col, 1 / 2.4) - 0.055)
    px_mm = W / EAR_W
    gy, gx = np.gradient(height * band * 0.03 * px_mm)
    n = np.dstack([-gx, -gy, np.ones_like(gx)])
    n /= np.linalg.norm(n, axis=2, keepdims=True)
    base = _save("earpiece_%s_base" % tag, srgb.astype(np.float32), 'sRGB')
    norm = _save("earpiece_%s_normal" % tag, (n * 0.5 + 0.5).astype(np.float32), 'Non-Color')
    return base, norm


def _earpiece_material(m, dark):
    base, norm = earpiece_textures(dark)
    nt = m.node_tree
    for n in list(nt.nodes): nt.nodes.remove(n)
    out = nt.nodes.new('ShaderNodeOutputMaterial'); out.location = (400, 0)
    b = nt.nodes.new('ShaderNodeBsdfPrincipled'); b.location = (100, 0)
    nt.links.new(b.outputs['BSDF'], out.inputs['Surface'])
    uv = nt.nodes.new('ShaderNodeUVMap'); uv.location = (-700, 0); uv.uv_map = "st"
    tb = nt.nodes.new('ShaderNodeTexImage'); tb.location = (-400, 150); tb.image = base; tb.interpolation = 'Linear'
    tn = nt.nodes.new('ShaderNodeTexImage'); tn.location = (-400, -200); tn.image = norm; tn.interpolation = 'Linear'
    nm = nt.nodes.new('ShaderNodeNormalMap'); nm.location = (-150, -200); nm.uv_map = "st"
    nt.links.new(uv.outputs['UV'], tb.inputs['Vector']); nt.links.new(uv.outputs['UV'], tn.inputs['Vector'])
    nt.links.new(tb.outputs['Color'], b.inputs['Base Color'])
    nt.links.new(tn.outputs['Color'], nm.inputs['Color']); nt.links.new(nm.outputs['Normal'], b.inputs['Normal'])
    b.inputs['Metallic'].default_value = 0.5
    b.inputs['Roughness'].default_value = 0.45
    m.diffuse_color = (0.35, 0.35, 0.36, 1) if not dark else (0.03, 0.03, 0.03, 1)


def _earpiece_uv(me):
    """planar UVs over the pill's bounding box (front faces -Y: u = x, v = z)."""
    xs = [v.co.x for v in me.vertices]; zs = [v.co.z for v in me.vertices]
    x0, x1, z0, z1 = min(xs), max(xs), min(zs), max(zs)
    uv = me.uv_layers.get("st") or me.uv_layers.new(name="st")
    for l in me.loops:
        co = me.vertices[l.vertex_index].co
        uv.data[l.index].uv = ((co.x - x0) / (x1 - x0), (co.z - z0) / (z1 - z0))


_make_plain = make
def make(cw):
    res = _make_plain(cw)
    if 'earpiece_mesh' in res:
        _earpiece_material(res['earpiece_mesh'], cw.endswith('black'))
    return res


_assemble_plain = assemble
def assemble(model, markings=None, x0=0):
    st = _assemble_plain(model, markings, x0)
    seen = set()
    for cw, cname in MODELS[model]:
        for o in bpy.data.collections[cname].objects:
            if o.get("usd_name") == 'earpiece' and o.data.name not in seen:
                seen.add(o.data.name); _earpiece_uv(o.data)
    return st
