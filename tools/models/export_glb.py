"""Turns one of the app's .usdz device models into a .glb for the Android 3D view (Filament).

Run it through tools/models/export-glb.sh, which does:
  Blender --background --factory-startup --python export_glb.py -- <model.usdz> <model.glb> <repo>

Unit and axes of the .glb
  1 unit is the usdz's own unit, about 23.7 mm (the usdz says metersPerUnit = 1, which is not true of
  any of these models; ui/Sources/Phone.swift gives the figure per device). It is kept, so that the
  app's measurements (screen size, button travel) hold on Android unchanged.
  Axes are glTF's: +Y is the top of the device, +Z is out of the screen, +X is the viewer's right.
  A point (x, y, z) in the app's "model space" (Z up, front -Y) is (x, z, -y) here. The app's -90 degree
  turn of the model (Phone3D.swift, load) is therefore already done.

Display
  The mesh of node "display" has TEXCOORD_0 in 0..1 with (0, 0) at the top left of the screen and
  (1, 1) at the bottom right, so an image uploaded top row first is shown upright. Its material is
  unlit with a small black placeholder texture, ready to be replaced by the live picture.

What is baked in (the app does it at load time: Phone3D.swift load, MeshFix3D.swift, HomeButton3D.swift)
  - flat normals on the front glass, flat normals on the iPod touch 5G's back, smooth normals on the
    2G's back
  - the replacement Home button (mesh, glyph texture, materials) on the models in HomeButton3D.fits
  - black front glass values, unlit black for mat_black_mask, a darker glyph on white Home buttons
  - screen_glass: clear black (alpha 0), mirror smooth, single sided
What stays run-time work on Android
  - screen_glass is drawn additively in the app, after the display, with a studio reflection, a
    Fresnel term (exponent 1.5) and a faint floor (0.5 * 0.004); glTF cannot say "additive"
  - the LCD shader on the display, the dithering shader, the lights and the environment (studio.exr)
  - moving the buttons (model space, in glTF axes): home_button (0, 0, -0.012), lock_button
    (0, -0.015, 0), volume_up and volume_down 0.015 toward the middle of the device in X
  - moving mute_switch when silent: by N mm / 23.71 toward -Z (iPhones), or toward -Y (iPads);
    N is in Phone3D.swift, muteSwitch
  Node translations are in the parent's space. On the 3G and 3GS the parent is turned 90 degrees and
  scaled by 42.2, so convert those vectors through the parent's world matrix on every model.
  Touches: the app picks "display", the button nodes, and never screen_glass, which lies over the screen.
"""
import json
import math
import os
import re
import struct
import sys
import zlib

import bpy
import numpy as np
from mathutils import Matrix
from pxr import Usd, UsdGeom


def fail(msg):
    print('EXPORT FAILED: ' + msg, flush=True)
    sys.exit(1)


# ---------------------------------------------------------------- what the app does, read from its sources

def app_rules(repo):
    """The names and numbers Phone3D.swift and HomeButton3D.swift use, so that they cannot drift apart."""
    phone = open(os.path.join(repo, 'ui/Sources/Phone3D.swift')).read()
    home = open(os.path.join(repo, 'ui/Sources/HomeButton3D.swift')).read()

    def one(pattern, text, what):
        m = re.search(pattern, text)
        if not m:
            fail('cannot read %s from the app sources; update export_glb.py' % what)
        return m

    def names(var):
        m = one(r'let %s: Set<String> = \[([^\]]*)\]' % var, phone, var)
        return set(re.findall(r'"([^"]+)"', m.group(1)))

    rules = {'front': names('frontGlass'), 'white': names('whiteFront')}
    m = one(r'let smooth: \[String: Set<String>\] = \[(.*)\]\n', phone, 'the autoSmooth list')
    rules['smooth'] = {k: set(re.findall(r'"([^"]+)"', v)) for k, v in re.findall(r'"([^"]+)": \[([^\]]*)\]', m.group(1))}
    one(r'name\.hasPrefix\("ipodtouch5g"\), let body = geometryNode\(phone, "Body"\)', phone, 'the flatBack rule')
    fits = {}
    for name, body in re.findall(r'"(\w+)":\s*Fit\(([^)]*)\)', home):
        fits[name] = {k: float(v) for k, v in re.findall(r'(\w+):\s*(-?[\d.]+)', body)}
    if not fits:
        fail('no HomeButton3D fits found')
    rules['fits'] = fits
    for k in ('depth', 'glyphSide', 'glyphStroke', 'glyphCorner', 'glyphInnerCorner'):
        rules[k] = float(one(r'static let %s: \w+ = ([\d.]+)' % k, home, k).group(1))
    return rules


# ---------------------------------------------------------------- import

def usd_meshes(stage):
    """USD mesh prims: (node name, prim). The importer merges a Mesh into its parent Xform and keeps the
    Xform's name (the usdz has Xform "SIMTray" over Mesh "SIMTray_001"; the node is "SIMTray")."""
    out = []
    for prim in stage.Traverse():
        if prim.GetTypeName() != 'Mesh':
            continue
        parent = prim.GetParent()
        kids = [c for c in parent.GetChildren() if c.GetTypeName() in ('Mesh', 'Xform')]
        merged = parent.GetTypeName() == 'Xform' and len(kids) == 1
        out.append((parent.GetName() if merged else prim.GetName(), prim))
    return out


def import_usdz(path):
    bpy.ops.wm.read_factory_settings(use_empty=True)
    bpy.ops.wm.usd_import(filepath=path, import_textures_mode='IMPORT_PACK', merge_parent_xform=True,
                          create_world_material=False, import_cameras=False, import_lights=False)
    stage = Usd.Stage.Open(path)
    # Materials live in a Scope, which is no node of the model.
    for ob in list(bpy.data.objects):
        if ob.type == 'EMPTY' and ob.name == '_materials' and not ob.children:
            bpy.data.objects.remove(ob)
    # The importer drops the top "root" Xform: put it back.
    root = stage.GetDefaultPrim()
    if root and root.GetName() not in bpy.data.objects:
        empty = bpy.data.objects.new(root.GetName(), None)
        bpy.context.scene.collection.objects.link(empty)
        for ob in list(bpy.context.scene.objects):
            if ob != empty and ob.parent is None:
                ob.parent = empty
    bpy.context.view_layer.update()
    return stage


# ---------------------------------------------------------------- geometry

class Mesh:
    """A Blender object with its USD corner normals, exact, and the maps to the app's model space."""

    def __init__(self, ob, prim):
        self.ob, self.me = ob, ob.data
        self.me.name = ob.name
        g = UsdGeom.Mesh(prim)
        self.double_sided = bool(g.GetDoubleSidedAttr().Get())
        counts = g.GetFaceVertexCountsAttr().Get()
        if any(c != 3 for c in counts):
            fail('%s: not all triangles' % ob.name)
        indices = np.array(g.GetFaceVertexIndicesAttr().Get(), dtype=np.int64)
        loops = np.empty(len(self.me.loops), dtype=np.int32)
        self.me.loops.foreach_get('vertex_index', loops)
        if len(loops) != len(indices) or (loops != indices).any():
            fail('%s: the imported corners are not in the USD order' % ob.name)
        self.corner_vert = indices
        self.pos = np.empty(len(self.me.vertices) * 3, dtype=np.float32)
        self.me.vertices.foreach_get('co', self.pos)
        self.pos = self.pos.reshape(-1, 3)
        value = g.GetNormalsAttr().Get()
        if value is None:   # one small ring on the 3G and 3GS has none: keep the normals the importer made
            n = np.empty(len(loops) * 3, dtype=np.float32)
            self.me.corner_normals.foreach_get('vector', n)
            n = n.reshape(-1, 3).copy()
        else:
            n = np.array(value, dtype=np.float32)
        if (value is not None and g.GetNormalsInterpolation() != 'faceVarying') or len(n) != len(loops):
            fail('%s: normals are not per corner' % ob.name)
        # A few degenerate triangles have zero normals, and some are not of unit length.
        length = np.linalg.norm(n, axis=1)
        bad = length < 0.5
        if bad.any():
            p = self.pos[indices].reshape(-1, 3, 3)
            fn = np.repeat(np.cross(p[:, 1] - p[:, 0], p[:, 2] - p[:, 0]), 3, axis=0)
            fl = np.linalg.norm(fn, axis=1)
            fn[fl > 0] /= fl[fl > 0][:, None]
            fn[fl <= 0] = (0, 0, 1)
            n[bad] = fn[bad]
            length = np.linalg.norm(n, axis=1)
        self.normals = n / length[:, None]

    def world(self):
        return np.array(self.ob.matrix_world, dtype=np.float32)

    def model_positions(self):
        m = self.world()
        return self.pos @ m[:3, :3].T + m[:3, 3]

    def local_direction(self, v):
        """A model space direction in this mesh's space (SceneKit convertVector), normalised."""
        d = np.linalg.inv(self.world()[:3, :3]) @ np.array(v, dtype=np.float32)
        return (d / np.linalg.norm(d)).astype(np.float32)

    def write_normals(self):
        old = self.me.attributes.get('custom_normal')
        if old:
            self.me.attributes.remove(old)
        a = self.me.attributes.new('custom_normal', 'FLOAT_VECTOR', 'CORNER')   # free normals: stored as given
        a.data.foreach_set('vector', self.normals.astype(np.float32).ravel())
        self.me.update()


def flat_plane(mesh, side):
    """MeshFix3D.flatPlane: triangles lying flat in the outermost plane on `side` (-1 front, +1 back,
    model Y) get the plane's normal. Returns how many corners changed."""
    p = mesh.model_positions()
    out = float((p[:, 1] * side).max())
    flat = mesh.local_direction((0, side, 0))
    tri = p[mesh.corner_vert].reshape(-1, 3, 3)
    fn = np.cross(tri[:, 1] - tri[:, 0], tri[:, 2] - tri[:, 0])
    fl = np.linalg.norm(fn, axis=1)
    in_plane = (tri[:, :, 1] * side > out - 0.002).all(axis=1)
    level = np.zeros(len(tri), dtype=bool)
    level[fl > 0] = np.abs(fn[fl > 0, 1] / fl[fl > 0]) > 0.9994   # within 2 degrees of flat
    corners = np.repeat(in_plane & level, 3)
    changed = int((corners & (mesh.normals @ flat < 0.9994)).sum())
    if changed:
        mesh.normals[corners] = flat
    return changed


def auto_smooth(mesh, degrees=35.0):
    """MeshFix3D.autoSmooth: each corner averages the faces round its point that turn less than `degrees`."""
    limit = math.cos(math.radians(degrees))
    tri = mesh.pos[mesh.corner_vert].reshape(-1, 3, 3)
    fn = np.cross(tri[:, 1] - tri[:, 0], tri[:, 2] - tri[:, 0]) / 2   # length is the area
    fl = np.linalg.norm(fn, axis=1)
    unit = np.zeros_like(fn)
    unit[fl > 0] = fn[fl > 0] / fl[fl > 0][:, None]
    keys = [tuple(k) for k in np.round(mesh.pos * 1e5).astype(np.int64).tolist()]
    faces = {}
    for t in range(len(tri)):
        if fl[t] > 0:
            for c in range(3):
                faces.setdefault(keys[mesh.corner_vert[t * 3 + c]], []).append(t)
    out = mesh.normals.copy()
    for t in range(len(tri)):
        if not fl[t] > 0:
            continue
        for c in range(3):
            near = faces.get(keys[mesh.corner_vert[t * 3 + c]], [])
            total = np.zeros(3, dtype=np.float32)
            for u in near:
                if float(unit[u] @ unit[t]) >= limit:
                    total += fn[u]
            length = np.linalg.norm(total)
            out[t * 3 + c] = total / length if length > 0 else unit[t]
    changed = int((np.sum(out * mesh.normals, axis=1) < 0.9994).sum())
    mesh.normals = out
    return changed


def home_button_mesh(ob, fit, rules):
    """HomeButton3D.geometry, built in model space and then put into the old node's space."""
    cx, cz, r, rim = fit['cx'], fit['cz'], fit['r'], fit['rimY']
    lip = fit.get('lip')
    depth = rules['depth']
    rings, segs = 40, 128
    pos, nrm, uv = [], [], []

    def emit(x, y, z, n, u, v):
        pos.append((x, y, z))
        nrm.append(n)
        uv.append((u, v))

    def sag(t):
        roll = 0.0012 * ((t - 0.96) / 0.04) ** 2 if t > 0.96 else 0.0
        return depth * (1 - t * t) + roll

    def circle(j):
        a = j / segs * 2 * math.pi
        return math.cos(a), math.sin(a)

    dt = 1e-3
    for i in range(rings + 1):
        t = i / rings
        s = sag(t)
        slope = (sag(min(t + dt, 1)) - sag(max(t - dt, 0))) / ((min(t + dt, 1) - max(t - dt, 0)) * r)
        for j in range(1 if i == 0 else segs):
            ca, sa = circle(j)
            n = np.array((slope * ca, -1.0, slope * sa))
            n /= np.linalg.norm(n)
            emit(cx + t * r * ca, rim + s, cz + t * r * sa, tuple(n), 0.5 + t * ca / 2, 0.5 - t * sa / 2)

    def start(i):
        return 0 if i == 0 else 1 + (i - 1) * segs

    face, wall = [], []
    for j in range(segs):
        face += [(0, start(1) + (j + 1) % segs, start(1) + j)]
    for i in range(1, rings):
        a0, a1 = start(i), start(i + 1)
        for j in range(segs):
            j1 = (j + 1) % segs
            face += [(a0 + j, a1 + j1, a1 + j), (a0 + j, a0 + j1, a1 + j1)]

    def band(first, out):
        for j in range(segs):
            a, b = first + j, first + (j + 1) % segs
            out += [(a, a + segs, b), (b, a + segs, b + segs)]

    top = len(pos)
    for k in range(2):   # wall: from the rim straight back 0.5 mm
        y = rim + sag(1) + (0 if k == 0 else 0.02)
        for j in range(segs):
            ca, sa = circle(j)
            emit(cx + r * ca, y, cz + r * sa, (ca, 0.0, sa), 0.0, 0.0)
    band(top, wall)
    if lip is not None:
        first = len(pos)
        for rr in (r + 0.0002, lip):
            for j in range(segs):
                ca, sa = circle(j)
                emit(cx + rr * ca, rim - 0.0005, cz + rr * sa, (0.0, -1.0, 0.0), 0.0, 0.0)
        band(first, wall)
    seat = len(pos)
    for rr in (0.98, 1.10):   # seat: a dark flange behind the rim, out under the glass
        for j in range(segs):
            ca, sa = circle(j)
            emit(cx + rr * r * ca, rim + 0.006, cz + rr * r * sa, (0.0, -1.0, 0.0), 0.0, 0.0)
    band(seat, wall)

    inverse = np.array(ob.matrix_world.inverted(), dtype=np.float64)
    local = np.array(pos) @ inverse[:3, :3].T + inverse[:3, 3]
    ln = np.array(nrm) @ inverse[:3, :3].T
    ln /= np.linalg.norm(ln, axis=1)[:, None]

    def orient(tris):
        out = []
        for a, b, c in tris:
            if np.dot(np.cross(local[b] - local[a], local[c] - local[a]), ln[a]) < 0:
                b, c = c, b
            out.append((a, b, c))
        return out

    tris = orient(face) + orient(wall)
    me = bpy.data.meshes.new('home_button_dish')
    me.from_pydata(local.tolist(), [], tris)
    if len(me.polygons) != len(tris):
        fail('the Home button mesh lost triangles')
    for name in ('home_dish', 'home_wall'):
        me.materials.append(bpy.data.materials.new(name))
    me.polygons.foreach_set('material_index', [0] * len(face) + [1] * len(wall))
    me.polygons.foreach_set('use_smooth', [True] * len(tris))
    corner = [v for t in tris for v in t]
    layer = me.uv_layers.new(name='st')
    # Blender's V runs upward, glTF's and SceneKit's downward; the exporter flips it back.
    layer.data.foreach_set('uv', np.array([(uv[v][0], 1 - uv[v][1]) for v in corner], dtype=np.float32).ravel())
    a = me.attributes.new('custom_normal', 'FLOAT_VECTOR', 'CORNER')
    a.data.foreach_set('vector', ln[corner].astype(np.float32).ravel())
    me.update()
    old = ob.data
    ob.data = me
    if old.users == 0:
        bpy.data.meshes.remove(old)
    me.name = ob.name


# ---------------------------------------------------------------- textures

def png(width, height, rgb):
    """An 8 bit RGB PNG from a (height, width, 3) uint8 array."""
    def chunk(kind, data):
        return struct.pack('>I', len(data)) + kind + data + struct.pack('>I', zlib.crc32(kind + data))
    raw = b''.join(b'\0' + rgb[y].tobytes() for y in range(height))
    return (b'\x89PNG\r\n\x1a\n' + chunk(b'IHDR', struct.pack('>IIBBBBB', width, height, 8, 2, 0, 0, 0))
            + chunk(b'IDAT', zlib.compress(raw, 9)) + chunk(b'IEND', b''))


def recompress_png(data):
    """The same PNG, its scanlines deflated as hard as zlib can: no pixel changes, 20-40% smaller."""
    if data[:8] != b'\x89PNG\r\n\x1a\n':
        return data
    offset, head, idat, tail = 8, [], b'', []
    while offset < len(data):
        length = struct.unpack_from('>I', data, offset)[0]
        chunk = data[offset:offset + 12 + length]
        if chunk[4:8] == b'IDAT':
            idat += chunk[8:-4]
        else:
            (tail if idat else head).append(chunk)
        offset += 12 + length
    best = zlib.compress(zlib.decompress(idat), 9)
    out = (data[:8] + b''.join(head) + struct.pack('>I', len(best)) + b'IDAT' + best
           + struct.pack('>I', zlib.crc32(b'IDAT' + best)) + b''.join(tail))
    return out if len(out) < len(data) else data


def to_linear(c):
    return c / 12.92 if c <= 0.04045 else ((c + 0.055) / 1.055) ** 2.4


def to_srgb(c):
    return c * 12.92 if c <= 0.0031308 else 1.055 * c ** (1 / 2.4) - 0.055


def cg_gray(v):
    """CGColor(gray:) in linear light: Apple's Generic Gray, measured (gamma 1.8 with a linear toe)."""
    return max(v / 16, v ** 1.8)


def glyph_png(rules):
    """HomeButton3D.glyphImage: black disc texture with the rounded square outline."""
    n = 1024
    y, x = np.mgrid[0:n, 0:n].astype(np.float64) + 0.5 - n / 2

    def inside(half, radius):   # coverage of a rounded square, one pixel of anti-aliasing
        qx, qy = np.abs(x) - (half - radius), np.abs(y) - (half - radius)
        d = np.hypot(np.maximum(qx, 0), np.maximum(qy, 0)) + np.minimum(np.maximum(qx, qy), 0) - radius
        return np.clip(0.5 - d, 0, 1)

    side, stroke = rules['glyphSide'] * n, rules['glyphStroke'] * n
    cover = inside(side / 2, rules['glyphCorner'] * side) - inside(side / 2 - stroke, rules['glyphInnerCorner'] * side)
    bg, fg = to_srgb(cg_gray(0.02)) * 255, to_srgb(cg_gray(0.78)) * 255   # 4 and 209, as CoreGraphics draws it
    v = np.round(bg + (fg - bg) * np.clip(cover, 0, 1)).astype(np.uint8)
    return png(n, n, np.repeat(v[:, :, None], 3, axis=2))


# ---------------------------------------------------------------- the glb

def read_glb(path):
    data = open(path, 'rb').read()
    length = struct.unpack_from('<I', data, 12)[0]
    doc = json.loads(data[20:20 + length])
    blob = data[28 + length:] if len(data) > 20 + length else b''
    return doc, blob


def write_glb(path, doc, blob, extra_images):
    """Writes the file anew, with only the textures, images and buffer views still in use.
    extra_images: {image index: PNG bytes} for the images added here."""
    refs = []   # every {"index": texture} in the materials

    def walk(o):
        if isinstance(o, dict):
            for k, v in o.items():
                if k.endswith('Texture') and isinstance(v, dict) and 'index' in v:
                    refs.append(v)
                walk(v)
        elif isinstance(o, list):
            for v in o:
                walk(v)

    used_materials = sorted({p['material'] for m in doc['meshes'] for p in m['primitives'] if 'material' in p})
    remap = {old: new for new, old in enumerate(used_materials)}
    for m in doc['meshes']:
        for p in m['primitives']:
            if 'material' in p:
                p['material'] = remap[p['material']]
    doc['materials'] = [doc['materials'][i] for i in used_materials]
    walk(doc['materials'])

    textures, images, samplers = doc.get('textures', []), doc.get('images', []), doc.get('samplers', [])
    keep_t = sorted({r['index'] for r in refs})
    keep_i = sorted({textures[t]['source'] for t in keep_t})
    keep_s = sorted({textures[t]['sampler'] for t in keep_t if 'sampler' in textures[t]})
    views = doc['bufferViews']
    out, new_views = bytearray(), []

    def add_view(view, payload):
        while len(out) % 4:
            out.append(0)
        nv = dict(view)
        nv['buffer'], nv['byteOffset'], nv['byteLength'] = 0, len(out), len(payload)
        out.extend(payload)
        new_views.append(nv)
        return len(new_views) - 1

    def old_bytes(v):
        o = views[v].get('byteOffset', 0)
        return blob[o:o + views[v]['byteLength']]

    # Tangents only where there is a normal map. The exporter adds them to every mesh with UVs, and where
    # the UVs are degenerate (most of the 2G, the Home button's wall) they lie along the normal; Filament
    # packs tangent and normal together, so a bad tangent spoils the normal.
    for m in doc['meshes']:
        for p in m['primitives']:
            if 'normalTexture' not in doc['materials'][p['material']]:
                p['attributes'].pop('TANGENT', None)
    used_acc = []
    for m in doc['meshes']:
        for p in m['primitives']:
            used_acc += list(p['attributes'].values()) + ([p['indices']] if 'indices' in p else [])
    used_acc = sorted(set(used_acc))
    acc_map = {old: new for new, old in enumerate(used_acc)}
    view_map = {}
    accessors = []
    for i in used_acc:
        a = dict(doc['accessors'][i])
        v = a['bufferView']
        if v not in view_map:
            view_map[v] = add_view(views[v], old_bytes(v))
        a['bufferView'] = view_map[v]
        accessors.append(a)
    for m in doc['meshes']:
        for p in m['primitives']:
            p['attributes'] = {k: acc_map[v] for k, v in p['attributes'].items()}
            if 'indices' in p:
                p['indices'] = acc_map[p['indices']]
    doc['accessors'] = accessors

    new_images = []
    for i in keep_i:
        im = dict(images[i])
        payload = extra_images[i] if i in extra_images else old_bytes(im['bufferView'])
        im['bufferView'] = add_view({}, recompress_png(payload))
        new_images.append(im)
    new_textures = []
    for t in keep_t:
        tx = dict(textures[t])
        tx['source'] = keep_i.index(tx['source'])
        if 'sampler' in tx:
            tx['sampler'] = keep_s.index(tx['sampler'])
        new_textures.append(tx)
    for r in refs:
        r['index'] = keep_t.index(r['index'])
    for key, val in (('images', new_images), ('textures', new_textures), ('samplers', [samplers[s] for s in keep_s])):
        if val:
            doc[key] = val
        else:
            doc.pop(key, None)
    doc['bufferViews'] = new_views
    while len(out) % 4:
        out.append(0)
    doc['buffers'] = [{'byteLength': len(out)}]

    used_ext = set()

    def extensions(o):
        if isinstance(o, dict):
            used_ext.update(o.get('extensions', {}).keys())
            for v in o.values():
                extensions(v)
        elif isinstance(o, list):
            for v in o:
                extensions(v)

    extensions(doc)
    doc.pop('extensionsRequired', None)
    if used_ext:
        doc['extensionsUsed'] = sorted(used_ext)
    else:
        doc.pop('extensionsUsed', None)

    text = json.dumps(doc, separators=(',', ':')).encode()
    text += b' ' * (-len(text) % 4)
    with open(path, 'wb') as f:
        f.write(struct.pack('<III', 0x46546C67, 2, 12 + 8 + len(text) + 8 + len(out)))
        f.write(struct.pack('<II', len(text), 0x4E4F534A) + text)
        f.write(struct.pack('<II', len(out), 0x004E4942) + bytes(out))


class Materials:
    """The material changes the app makes at load time, made to the glb's JSON."""

    def __init__(self, doc):
        self.doc = doc
        self.node = {n['name']: n for n in doc['nodes']}
        self.copies = {}
        self.extra = {}
        # USD opacity came in as glass transmission; the app (SceneKit) knows opacity only, and Filament's
        # transmission costs a refraction pass.
        for m in doc['materials']:
            t = m.get('extensions', {}).pop('KHR_materials_transmission', None)
            if t:
                pbr = m.setdefault('pbrMetallicRoughness', {})
                c = pbr.get('baseColorFactor', [1, 1, 1, 1])
                pbr['baseColorFactor'] = c[:3] + [round(1 - t.get('transmissionFactor', 0), 6)]
                m['alphaMode'] = 'BLEND'
            if not m.get('extensions'):
                m.pop('extensions', None)

    def primitives(self, node):
        n = self.node.get(node)
        return self.doc['meshes'][n['mesh']]['primitives'] if n and 'mesh' in n else []

    def own(self, primitive, tag):
        """The primitive's material, or a copy of it named <name>_<tag> when others use it too."""
        index = primitive['material']
        if (index, tag) in self.copies:
            primitive['material'] = self.copies[index, tag]
        else:
            m = json.loads(json.dumps(self.doc['materials'][index]))
            m['name'] = '%s_%s' % (m['name'], tag)
            self.doc['materials'].append(m)
            primitive['material'] = self.copies[index, tag] = len(self.doc['materials']) - 1
        return self.doc['materials'][primitive['material']]

    def only(self, index, nodes):
        """True when every primitive using material `index` belongs to one of `nodes`."""
        mine = {self.node[n]['mesh'] for n in nodes if n in self.node and 'mesh' in self.node[n]}
        return all(i in mine for i, m in enumerate(self.doc['meshes']) for p in m['primitives'] if p.get('material') == index)

    def texture(self, data, name):
        d = self.doc
        d.setdefault('images', []).append({'mimeType': 'image/png', 'name': name})
        self.extra[len(d['images']) - 1] = data
        d.setdefault('samplers', []).append({'magFilter': 9729, 'minFilter': 9987, 'wrapS': 33071, 'wrapT': 33071})
        d.setdefault('textures', []).append({'sampler': len(d['samplers']) - 1, 'source': len(d['images']) - 1})
        return {'index': len(d['textures']) - 1}

    def apply(self, model, rules):
        doc = self.doc
        # screen_glass: clear black, mirror smooth, one side. Invisible unless the viewer swaps in an
        # additive material, so it can never hide the screen.
        for p in self.primitives('screen_glass'):
            m = self.own(p, 'screen')
            name = m['name']
            m.clear()
            m.update(name=name, alphaMode='BLEND', doubleSided=False,
                     pbrMetallicRoughness={'baseColorFactor': [0, 0, 0, 0], 'metallicFactor': 0, 'roughnessFactor': 0})
        # The display: unlit, with a placeholder the live picture replaces.
        for p in self.primitives('display'):
            m = self.own(p, 'lcd')
            sided = m.get('doubleSided', False)
            m.clear()
            m.update(name='display_lcd', doubleSided=sided, extensions={'KHR_materials_unlit': {}},
                     pbrMetallicRoughness={'baseColorFactor': [1, 1, 1, 1], 'metallicFactor': 0, 'roughnessFactor': 1,
                                           'baseColorTexture': self.texture(png(4, 4, np.zeros((4, 4, 3), np.uint8)), 'screen')})
        # Black front glass (not the white fronts).
        front = [n for n in sorted(rules['front']) if self.primitives(n)]
        front = [n for n in front
                 if not any(doc['materials'][p['material']]['name'].startswith('Glass_White') for p in self.primitives(n))]
        done = set()
        for node in front:
            for p in self.primitives(node):
                if self.only(p['material'], front):
                    m = doc['materials'][p['material']]
                else:
                    m = self.own(p, 'front')
                if id(m) in done:
                    continue
                done.add(id(m))
                pbr = m.setdefault('pbrMetallicRoughness', {})
                if 'baseColorTexture' not in pbr:
                    pbr['baseColorFactor'] = [0, 0, 0, pbr.get('baseColorFactor', [1, 1, 1, 1])[3]]
                pbr['metallicFactor'], pbr['roughnessFactor'] = 0, 0.06
                pbr.pop('metallicRoughnessTexture', None)
                for k in ('occlusionTexture', 'emissiveTexture', 'emissiveFactor'):
                    m.pop(k, None)
                m.get('extensions', {}).pop('KHR_materials_emissive_strength', None)
        # The black print under the glass: plain unlit black.
        for m in doc['materials']:
            if m['name'].startswith('mat_black_mask'):
                name, sided = m['name'], m.get('doubleSided', False)
                m.clear()
                m.update(name=name, doubleSided=sided, extensions={'KHR_materials_unlit': {}},
                         pbrMetallicRoughness={'baseColorFactor': [0, 0, 0, 1], 'metallicFactor': 0, 'roughnessFactor': 1})
        # White Home buttons: a darker glyph.
        hb = self.primitives('home_button')
        face = next((doc['materials'][p['material']] for p in hb if 'home_face' in doc['materials'][p['material']]['name']), None)
        if face:
            pbr = face.get('pbrMetallicRoughness', {})
            c = pbr.get('baseColorFactor', [1, 1, 1, 1])
            lum = 0 if 'baseColorTexture' in pbr else sum(w * to_srgb(v) for w, v in zip((0.2126, 0.7152, 0.0722), c))
            if lum > 0.6:
                k = round(to_linear(0.45), 6)
                for p in hb:
                    if 'home_glyph' in doc['materials'][p['material']]['name']:
                        m = self.own(p, 'dim')
                        pbr = m.setdefault('pbrMetallicRoughness', {})
                        pbr.pop('baseColorTexture', None)
                        pbr['baseColorFactor'] = [k, k, k, 1]
        # The replacement Home button's materials.
        if model in rules['fits']:
            wall = round(cg_gray(0.01), 8)
            for p in hb:
                m = doc['materials'][p['material']]
                dish = m['name'].startswith('home_dish')
                pbr = {'metallicFactor': 0, 'roughnessFactor': 0.12 if dish else 0.5}
                if dish:
                    pbr['baseColorTexture'] = self.texture(glyph_png(rules), 'home_glyph')
                else:
                    pbr['baseColorFactor'] = [wall, wall, wall, 1]
                name = m['name']
                m.clear()
                m.update(name=name, doubleSided=False, pbrMetallicRoughness=pbr)


# ----------------------------------------------------------------

def main():
    src, dst, repo = sys.argv[sys.argv.index('--') + 1:]
    model = os.path.splitext(os.path.basename(src))[0]
    rules = app_rules(repo)
    stage = import_usdz(src)

    meshes = {}
    for name, prim in usd_meshes(stage):
        # The importer sometimes keeps the Mesh's name after merging (SIMTray_001 on the 3G and 3GS).
        ob = bpy.data.objects.get(name) or bpy.data.objects.get(prim.GetName())
        if ob is None or ob.type != 'MESH':
            fail('no imported object for %s' % prim.GetPath())
        ob.name = name
        if ob.name != name:
            fail('the name %s is taken twice' % name)
        meshes[name] = Mesh(ob, prim)

    baked = []
    for name, mesh in meshes.items():
        if name in rules['front'] | rules['white']:
            baked.append('flatFront %s %d' % (name, flat_plane(mesh, -1)))
        if name in rules['smooth'].get(model, ()):
            baked.append('autoSmooth %s %d' % (name, auto_smooth(mesh)))
        if model.startswith('ipodtouch5g') and name == 'Body':
            baked.append('flatBack %s %d' % (name, flat_plane(mesh, 1)))
        mesh.write_normals()
    fit = rules['fits'].get(model)
    if fit:
        home_button_mesh(meshes['home_button'].ob, fit, rules)
        baked.append('HomeButton3D')

    single_sided = [name for name, mesh in meshes.items() if not mesh.double_sided]

    os.makedirs(os.path.dirname(dst), exist_ok=True)
    tmp = dst + '.tmp.glb'
    bpy.ops.export_scene.gltf(filepath=tmp, export_format='GLB', export_yup=True, export_apply=False,
                              export_texcoords=True, export_normals=True, export_tangents=True,
                              export_materials='EXPORT', export_image_format='AUTO', export_animations=False,
                              export_cameras=False, export_lights=False, export_extras=False)
    doc, blob = read_glb(tmp)
    os.remove(tmp)

    # The exporter writes an index of refraction only for glass; the usdz also gives it to lens coatings.
    for m in doc['materials']:
        source = bpy.data.materials.get(m['name'])
        bsdf = next((n for n in source.node_tree.nodes if n.type == 'BSDF_PRINCIPLED'), None) if source else None
        if bsdf and abs(bsdf.inputs['IOR'].default_value - 1.5) > 1e-3:
            m.setdefault('extensions', {})['KHR_materials_ior'] = {'ior': round(bsdf.inputs['IOR'].default_value, 6)}
    mats = Materials(doc)
    # USD says sidedness per mesh, glTF per material.
    for name in meshes:
        for p in mats.primitives(name):
            if name in single_sided:
                if mats.only(p['material'], single_sided):
                    doc['materials'][p['material']]['doubleSided'] = False
                else:
                    mats.own(p, 'onesided')['doubleSided'] = False
    mats.apply(model, rules)
    write_glb(dst, doc, blob, mats.extra)
    print('EXPORTED %s: %d bytes; baked: %s' % (model, os.path.getsize(dst), ', '.join(baked) or 'materials only'), flush=True)


main()
