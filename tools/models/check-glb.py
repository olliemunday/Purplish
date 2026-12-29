#!/usr/bin/env python3
"""Checks the .glb device models against the .usdz files the apps ship.

  tools/models/check-glb.py <glb dir> [model ...]     default: every model apprt/mac/build.sh ships

The usdz side is read with macOS's usdcat, not with Blender, so that anything Blender's importer loses
shows up here. Fails on: a missing or renamed node, a changed hierarchy or node position, a Blender name
suffix, display UVs that leave 0..1 or are flipped, a missing or broken texture, a material that lost a
texture or changed a value (other than the changes export_glb.py makes on purpose, listed below), a
bounding box more than 0.5% off, or a glTF extension the Android viewer was not told about.
Plain python3, standard library only.
"""
import json
import math
import os
import re
import struct
import subprocess
import sys
import zipfile
import zlib

ROOT = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))

# The app's own lists (Phone3D.swift, HomeButton3D.swift). Kept apart from export_glb.py, which reads them
# from the sources: if the app changes, the two disagree and this check says so.
FRONT = {'FrontGlass_Black', 'FrontPanel', 'LCD_Mask', 'front_glass', 'black_front_002', 'front'}
HOME_FIT = {'iphone2g', 'iphone3g', 'iphone3gs', 'ipodtouch1g', 'ipodtouch2g'}
REQUIRED = ['display', 'screen_glass', 'home_button', 'lock_button']   # on every model
WHERE_PRESENT = ['volume_up', 'volume_down', 'mute_switch']              # not every device has them
EXTENSIONS = {'KHR_materials_clearcoat', 'KHR_materials_ior', 'KHR_materials_unlit',
              'KHR_materials_emissive_strength', 'KHR_materials_specular'}


# ---------------------------------------------------------------- usdz

class Prim:
    def __init__(self, type, name, parent):
        self.type, self.name, self.parent = type, name, parent
        self.children, self.props = [], {}

    def child(self, name):
        return next((c for c in self.children if c.name == name), None)

    def walk(self):
        for c in self.children:
            yield c
            yield from c.walk()


def read_usda(text):
    root = Prim('Root', '', None)
    stack, pending, meta = [root], None, 0
    for line in text.splitlines():
        s = line.strip()
        if meta:   # skip "( ... )" metadata, which holds braces of its own
            bare = re.sub(r'"[^"]*"', '', s)
            meta += bare.count('(') - bare.count(')')
            continue
        m = re.match(r'def (\w+)? *"([^"]+)"', s)
        if m:
            pending = Prim(m.group(1) or '', m.group(2), stack[-1])
            if s.endswith('('):
                meta = 1
        elif s == '{':
            stack[-1].children.append(pending)
            stack.append(pending)
        elif s == '}':
            stack.pop()
        else:
            if ' = ' in s:
                key, value = s.split(' = ', 1)
                stack[-1].props[key.split()[-1]] = value.removesuffix(' (')
            if s.endswith('('):
                meta = 1
    return root


def numbers(value):
    return [float(x) for x in re.findall(r'-?\d+(?:\.\d+)?(?:e-?\d+)?', value)]


def triples(value):
    n = numbers(value)
    return [n[i:i + 3] for i in range(0, len(n), 3)]


def identity():
    return [[1, 0, 0, 0], [0, 1, 0, 0], [0, 0, 1, 0], [0, 0, 0, 1]]


def mul(a, b):
    return [[sum(a[i][k] * b[k][j] for k in range(4)) for j in range(4)] for i in range(4)]


def point(m, p):
    return [m[i][0] * p[0] + m[i][1] * p[1] + m[i][2] * p[2] + m[i][3] for i in range(3)]


def usd_local(prim):
    t = numbers(prim.props.get('xformOp:translate', '(0, 0, 0)'))
    r = [math.radians(a) for a in numbers(prim.props.get('xformOp:rotateXYZ', '(0, 0, 0)'))]
    s = numbers(prim.props.get('xformOp:scale', '(1, 1, 1)'))
    if any(k.startswith('xformOp:') and k not in ('xformOp:translate', 'xformOp:rotateXYZ', 'xformOp:scale') for k in prim.props):
        raise ValueError('%s: an xform op this check does not know' % prim.name)
    cx, sx, cy, sy, cz, sz = math.cos(r[0]), math.sin(r[0]), math.cos(r[1]), math.sin(r[1]), math.cos(r[2]), math.sin(r[2])
    rx = [[1, 0, 0, 0], [0, cx, -sx, 0], [0, sx, cx, 0], [0, 0, 0, 1]]
    ry = [[cy, 0, sy, 0], [0, 1, 0, 0], [-sy, 0, cy, 0], [0, 0, 0, 1]]
    rz = [[cz, -sz, 0, 0], [sz, cz, 0, 0], [0, 0, 1, 0], [0, 0, 0, 1]]
    m = mul(rz, mul(ry, rx))
    for i in range(3):
        for j in range(3):
            m[i][j] *= s[j]
        m[i][3] = t[i]
    return m


Y_UP = [[1, 0, 0, 0], [0, 0, 1, 0], [0, -1, 0, 0], [0, 0, 0, 1]]   # Z up to glTF's Y up


class UsdNode:
    def __init__(self, name, parent, world):
        self.name, self.parent, self.world, self.mesh = name, parent, world, None


def usd_nodes(stage):
    """{node name: UsdNode}: one per Xform, a lone Mesh merged into its Xform (as in the glb)."""
    nodes, materials = {}, {}

    def visit(prim, parent, world):
        if prim.type == 'Material':
            materials[prim.name] = prim
            return
        if prim.type in ('Xform', 'Mesh'):
            world = mul(world, usd_local(prim))
            node = nodes.get(prim.parent.name) if prim.type == 'Mesh' else None
            kids = [c for c in prim.parent.children if c.type in ('Mesh', 'Xform')]
            if node and len(kids) == 1:
                node.mesh, node.world = prim, world
            else:
                if prim.name in nodes:
                    raise ValueError('two prims named %s' % prim.name)
                node = nodes[prim.name] = UsdNode(prim.name, parent, world)
                node.mesh = prim if prim.type == 'Mesh' else None
            parent = node.name
        for c in prim.children:
            visit(c, parent, world)

    for c in stage.children:
        visit(c, None, identity())
    return nodes, materials


def bound_materials(mesh):
    """[(material name, triangle count)] of a mesh: from its subsets, or its own binding."""
    subsets = [c for c in mesh.children if c.type == 'GeomSubset']
    total = len(numbers(mesh.props['faceVertexCounts']))
    out, rest = [], total
    for s in subsets:
        n = len(numbers(s.props['indices']))
        out.append((s.props['material:binding'].rsplit('/', 1)[1].rstrip('>'), n))
        rest -= n
    if rest:
        out.append((mesh.props['material:binding'].rsplit('/', 1)[1].rstrip('>'), rest))
    return out


def usd_material(prim):
    """(constant inputs, {input: texture file}) of a UsdPreviewSurface."""
    surface = next(c for c in prim.children if c.props.get('info:id') == '"UsdPreviewSurface"')
    values, textures = {}, {}
    for key, value in surface.props.items():
        if not key.startswith('inputs:'):
            continue
        name = key[7:]
        if name.endswith('.connect'):
            shader = prim.child(value.strip('<>').split('/')[-1].split('.')[0])
            textures[name[:-8]] = shader.props['inputs:file'].strip('@')
        else:
            values[name] = numbers(value)
    return values, textures


# ---------------------------------------------------------------- glb

class Glb:
    def __init__(self, path):
        data = open(path, 'rb').read()
        magic, version, length = struct.unpack_from('<III', data, 0)
        if magic != 0x46546C67 or version != 2 or length != len(data):
            raise ValueError('not a glTF 2 binary, or cut short')
        n = struct.unpack_from('<I', data, 12)[0]
        self.doc = json.loads(data[20:20 + n])
        self.blob = data[28 + n:]

    def view(self, i):
        v = self.doc['bufferViews'][i]
        o = v.get('byteOffset', 0)
        if o + v['byteLength'] > len(self.blob):
            raise ValueError('buffer view %d runs past the file' % i)
        return self.blob[o:o + v['byteLength']]

    def accessor(self, i):
        a = self.doc['accessors'][i]
        code = {5121: 'B', 5123: 'H', 5125: 'I', 5126: 'f'}[a['componentType']]
        width = {'SCALAR': 1, 'VEC2': 2, 'VEC3': 3, 'VEC4': 4}[a['type']]
        data = self.view(a['bufferView'])
        size = struct.calcsize('<' + code) * width
        stride = self.doc['bufferViews'][a['bufferView']].get('byteStride', size)
        start = a.get('byteOffset', 0)
        fmt = '<%d%s' % (width, code)
        return [struct.unpack_from(fmt, data, start + k * stride) for k in range(a['count'])]

    def local(self, node):
        if 'matrix' in node:
            raise ValueError('%s: a node matrix this check does not expect' % node['name'])
        x, y, z, w = node.get('rotation', [0, 0, 0, 1])
        s = node.get('scale', [1, 1, 1])
        t = node.get('translation', [0, 0, 0])
        r = [[1 - 2 * (y * y + z * z), 2 * (x * y - z * w), 2 * (x * z + y * w)],
             [2 * (x * y + z * w), 1 - 2 * (x * x + z * z), 2 * (y * z - x * w)],
             [2 * (x * z - y * w), 2 * (y * z + x * w), 1 - 2 * (x * x + y * y)]]
        return [[r[i][j] * s[j] for j in range(3)] + [t[i]] for i in range(3)] + [[0, 0, 0, 1]]

    def nodes(self):
        """{name: (node, parent name, world matrix)} of the default scene."""
        out = {}

        def visit(i, parent, world):
            n = self.doc['nodes'][i]
            world = mul(world, self.local(n))
            if n['name'] in out:
                raise ValueError('two nodes named %s' % n['name'])
            out[n['name']] = (n, parent, world)
            for c in n.get('children', []):
                visit(c, n['name'], world)

        for i in self.doc['scenes'][self.doc.get('scene', 0)]['nodes']:
            visit(i, None, identity())
        return out


def bounds(points):
    return [min(p[i] for p in points) for i in range(3)], [max(p[i] for p in points) for i in range(3)]


def box_off(a, b):
    """Largest difference between two boxes' faces, as a fraction of the first box's longest side."""
    side = max(a[1][i] - a[0][i] for i in range(3))
    return max(abs(a[k][i] - b[k][i]) for k in range(2) for i in range(3)) / max(side, 1e-6)


def srgb_to_linear(c):
    return c / 12.92 if c <= 0.04045 else ((c + 0.055) / 1.055) ** 2.4


def linear_to_srgb(c):
    return c * 12.92 if c <= 0.0031308 else 1.055 * c ** (1 / 2.4) - 0.055


def near(a, b, tolerance=0.002):
    return len(a) == len(b) and all(abs(x - y) <= tolerance for x, y in zip(a, b))


def png_size(data):
    return struct.unpack('>II', data[16:24]) if data[:8] == b'\x89PNG\r\n\x1a\n' else None


def png_rows(data):
    """(IHDR, the inflated scanlines); raises on a damaged PNG."""
    offset, header, idat = 8, b'', b''
    while offset < len(data):
        length = struct.unpack_from('>I', data, offset)[0]
        kind, body = data[offset + 4:offset + 8], data[offset + 8:offset + 8 + length]
        if zlib.crc32(kind + body) != struct.unpack_from('>I', data, offset + 8 + length)[0]:
            raise ValueError('a PNG chunk has a bad checksum')
        header += body if kind == b'IHDR' else b''
        idat += body if kind == b'IDAT' else b''
        offset += 12 + length
    return header, zlib.decompress(idat)


# ---------------------------------------------------------------- the checks

def check(model, usdz, path):
    errors = []
    say = errors.append
    text = subprocess.run(['usdcat', usdz], capture_output=True, text=True, check=True).stdout
    usd, usd_mats = usd_nodes(read_usda(text))
    glb = Glb(path)
    doc = glb.doc
    nodes = glb.nodes()
    archive = zipfile.ZipFile(usdz)
    fit = model in HOME_FIT

    for name in REQUIRED + [n for n in WHERE_PRESENT if n in usd]:
        if name not in nodes:
            say('node "%s" is missing' % name)
        elif 'mesh' not in nodes[name][0]:
            say('node "%s" has no mesh' % name)
    for name in sorted(set(usd) - set(nodes)):
        say('usdz node "%s" is missing' % name)
    for name in sorted(set(nodes) - set(usd)):
        say('node "%s" is not in the usdz' % name)
    for name in nodes:
        if re.search(r'\.\d{3}$', name) or (re.search(r'_\d{3}$', name) and name not in usd):
            say('node "%s" has a Blender suffix' % name)

    extensions = set(doc.get('extensionsUsed', [])) | set(doc.get('extensionsRequired', []))
    if extensions - EXTENSIONS:
        say('unexpected glTF extensions: %s' % ', '.join(sorted(extensions - EXTENSIONS)))

    for i, image in enumerate(doc.get('images', [])):
        data = glb.view(image['bufferView'])
        if not png_size(data) and data[:2] != b'\xff\xd8':
            say('image %d (%s) is not a PNG or JPEG' % (i, image.get('name')))
        elif png_size(data):
            png_rows(data)
    for t in doc.get('textures', []):
        if not 0 <= t.get('source', -1) < len(doc.get('images', [])):
            say('a texture has no image')

    def texture_image(ref):
        return glb.view(doc['images'][doc['textures'][ref['index']]['source']]['bufferView'])

    every_usd, every_glb = [], []
    for name, u in usd.items():
        if name not in nodes:
            continue
        g, parent, world = nodes[name]
        if parent != u.parent:
            say('%s: parent is %s, the usdz has %s' % (name, parent, u.parent))
        uworld = mul(Y_UP, u.world)
        # The pivot: button travel and the parent chain depend on it.
        if not near([world[i][3] for i in range(3)], [uworld[i][3] for i in range(3)], 0.001):
            say('%s: node position differs from the usdz' % name)
        if (u.mesh is None) != ('mesh' not in g):
            say('%s: mesh present on one side only' % name)
            continue
        if u.mesh is None:
            continue

        upoints = [point(uworld, p) for p in triples(u.mesh.props['points'])]
        prims = doc['meshes'][g['mesh']]['primitives']
        gpoints, triangles = [], 0
        for p in prims:
            attributes = p['attributes']
            gpoints += [point(world, v) for v in glb.accessor(attributes['POSITION'])]
            triangles += doc['accessors'][p['indices']]['count'] // 3
            if 'NORMAL' not in attributes:
                say('%s: no normals' % name)
            elif any(abs(math.hypot(*n) - 1) > 0.01 for n in glb.accessor(attributes['NORMAL'])):
                say('%s: normals are not of unit length' % name)
        every_usd += upoints
        every_glb += gpoints
        replaced = fit and name == 'home_button'
        off = box_off(bounds(upoints), bounds(gpoints))
        if replaced:
            # A new mesh in the old hole: same place, a little larger (the seat and lip hide under the glass).
            a, b = bounds(upoints), bounds(gpoints)
            if any(abs((a[0][i] + a[1][i]) - (b[0][i] + b[1][i])) / 2 > 0.02 for i in (0, 1)):
                say('home_button: the replacement is not centred on the old one (%r, %r)' % (a, b))
        elif off > 0.005:
            say('%s: bounding box is %.2f%% off the usdz' % (name, off * 100))
        count = len(numbers(u.mesh.props['faceVertexCounts']))
        if not replaced and triangles != count:
            say('%s: %d triangles, the usdz has %d' % (name, triangles, count))

        # Tangents: none without a normal map, and sound ones with it.
        for p in prims:
            normal_mapped = 'material' in p and 'normalTexture' in doc['materials'][p['material']]
            if 'TANGENT' in p['attributes']:
                if not normal_mapped:
                    say('%s: tangents on a material without a normal map' % name)
                elif bad_tangents(glb, p):
                    say('%s: tangents that are not unit length and square to the normal' % name)

        # Materials.
        used = [(p, doc['materials'][p['material']] if 'material' in p else None) for p in prims]
        if any(m is None for _, m in used):
            say('%s: a primitive has no material' % name)
            continue
        if name == 'display':
            check_display(glb, used, world, say)
            continue
        if replaced:
            names = [m['name'] for _, m in used]
            if names != ['home_dish', 'home_wall'] or 'baseColorTexture' not in used[0][1]['pbrMetallicRoughness'] \
                    or png_size(texture_image(used[0][1]['pbrMetallicRoughness']['baseColorTexture'])) != (1024, 1024):
                say('home_button: the replacement materials or its glyph texture are wrong')
            continue
        bound = bound_materials(u.mesh)
        matched = []
        for p, m in used:
            source = next((b for b, _ in bound if m['name'] == b or re.fullmatch(re.escape(b) + '_(screen|front|onesided|dim)', m['name'])), None)
            if source is None:
                say('%s: material "%s" is not one the usdz gives this mesh' % (name, m['name']))
                continue
            matched.append(source)
            count = doc['accessors'][p['indices']]['count'] // 3
            if count != dict(bound)[source]:
                say('%s: material %s covers %d triangles, usdz %d' % (name, source, count, dict(bound)[source]))
            check_material(name, source, usd_mats[source], u.mesh, m, usd, archive, texture_image, say)
        if sorted(matched) != sorted(b for b, _ in bound):
            say('%s: materials %s, usdz %s' % (name, sorted(matched), sorted(b for b, _ in bound)))

    if every_usd and every_glb:
        off = box_off(bounds(every_usd), bounds(every_glb))
        if off > 0.005:
            say('model bounding box is %.2f%% off the usdz' % (off * 100))
    return errors


def bad_tangents(glb, primitive):
    """How many corners of triangles with an area have a tangent unfit to go with the normal."""
    attributes = primitive['attributes']
    p, n, t = (glb.accessor(attributes[k]) for k in ('POSITION', 'NORMAL', 'TANGENT'))
    index = [i[0] for i in glb.accessor(primitive['indices'])]
    bad = 0
    for k in range(0, len(index), 3):
        a, b, c = (p[i] for i in index[k:k + 3])
        e, f = [b[j] - a[j] for j in range(3)], [c[j] - a[j] for j in range(3)]
        if math.hypot(e[1] * f[2] - e[2] * f[1], e[2] * f[0] - e[0] * f[2], e[0] * f[1] - e[1] * f[0]) <= 1e-9:
            continue
        for i in index[k:k + 3]:
            square = abs(sum(t[i][j] * n[i][j] for j in range(3))) <= 0.02
            bad += not (square and abs(math.hypot(*t[i][:3]) - 1) <= 0.01 and abs(t[i][3]) == 1)
    return bad


def check_material(node, source, prim, mesh, m, usd, archive, texture_image, say):
    values, textures = usd_material(prim)
    pbr = m.get('pbrMetallicRoughness', {})
    ext = m.get('extensions', {})
    what = '%s/%s' % (node, m['name'])
    black_front = node in FRONT and not any(b.startswith('Glass_White') for b, _ in bound_materials(mesh))
    double = mesh.props.get('doubleSided', '0') == '1'
    if node != 'screen_glass' and bool(m.get('doubleSided', False)) != double:
        say('%s: doubleSided differs from the usdz' % what)

    # Changes made on purpose.
    if node == 'screen_glass':
        if pbr.get('baseColorFactor') != [0, 0, 0, 0] or m.get('alphaMode') != 'BLEND' or m.get('doubleSided'):
            say('%s: screen glass is not clear, blended and single sided' % what)
        return
    if source.startswith('mat_black_mask'):
        if 'KHR_materials_unlit' not in ext or pbr.get('baseColorFactor') != [0, 0, 0, 1]:
            say('%s: the black mask is not unlit black' % what)
        return

    # Textures: each textured usdz input must still be textured, with an image of the same size.
    slots = {'diffuseColor': (pbr, 'baseColorTexture'), 'normal': (m, 'normalTexture'),
             'opacity': (pbr, 'baseColorTexture'), 'roughness': (pbr, 'metallicRoughnessTexture'),
             'metallic': (pbr, 'metallicRoughnessTexture'), 'emissiveColor': (m, 'emissiveTexture')}
    for key, file in textures.items():
        where, slot = slots.get(key, (None, None))
        if where is None or slot not in where:
            say('%s: the %s texture (%s) was lost' % (what, key, file))
            continue
        original = archive.read(file[2:] if file.startswith('./') else file)
        image = texture_image(where[slot])
        if png_size(image) != png_size(original):
            say('%s: the %s texture changed size' % (what, key))
        elif png_rows(image)[0] == png_rows(original)[0] and png_rows(image)[1] != png_rows(original)[1]:
            say('%s: the %s texture changed its pixels' % (what, key))
    for slot_owner, slot in ((pbr, 'baseColorTexture'), (m, 'normalTexture'), (pbr, 'metallicRoughnessTexture'), (m, 'emissiveTexture')):
        if slot in slot_owner and not textures:
            say('%s: has a %s the usdz does not' % (what, slot))

    def value(name, default):
        return values.get(name, default)

    color = pbr.get('baseColorFactor', [1, 1, 1, 1])
    if 'diffuseColor' not in textures:
        want = [0, 0, 0] if black_front else value('diffuseColor', [0.18, 0.18, 0.18])
        dim = 'home_glyph' in source and m['name'].endswith('_dim')
        if dim:
            want = [srgb_to_linear(0.45)] * 3
        if not near(color[:3], want):
            say('%s: colour %s, expected %s' % (what, color[:3], want))
    if 'opacity' not in textures:
        opacity = value('opacity', [1])[0]
        alpha = color[3]
        if not near([alpha], [opacity]) or (opacity < 1) != (m.get('alphaMode') == 'BLEND'):
            say('%s: opacity %s as alpha %s %s' % (what, opacity, alpha, m.get('alphaMode', 'OPAQUE')))
    for key, gltf, forced in (('metallic', 'metallicFactor', 0), ('roughness', 'roughnessFactor', 0.06)):
        if key not in textures:
            want = forced if black_front else value(key, [0 if key == 'metallic' else 0.5])[0]
            if not near([pbr.get(gltf, 1)], [want]):
                say('%s: %s %s, expected %s' % (what, key, pbr.get(gltf, 1), want))
    glow = [0, 0, 0] if black_front else value('emissiveColor', [0, 0, 0])
    strength = ext.get('KHR_materials_emissive_strength', {}).get('emissiveStrength', 1)
    if 'emissiveColor' not in textures and not near([c * strength for c in m.get('emissiveFactor', [0, 0, 0])], glow, 0.005):
        say('%s: emission %s, expected %s' % (what, m.get('emissiveFactor'), glow))
    coat = ext.get('KHR_materials_clearcoat', {}).get('clearcoatFactor', 0)
    if not near([coat], value('clearcoat', [0])):
        say('%s: clearcoat %s, expected %s' % (what, coat, value('clearcoat', [0])))
    ior = ext.get('KHR_materials_ior', {}).get('ior', 1.5)
    if not near([ior], value('ior', [1.5])):
        say('%s: ior %s, expected %s' % (what, ior, value('ior', [1.5])))


def check_display(glb, used, world, say):
    """The live picture goes on this mesh: UVs in 0..1, (0, 0) at the top left seen from the front."""
    doc = glb.doc
    if len(used) != 1:
        say('display: more than one primitive')
    primitive, material = used[0]
    pbr = material.get('pbrMetallicRoughness', {})
    if 'KHR_materials_unlit' not in material.get('extensions', {}) or 'baseColorTexture' not in pbr:
        say('display: the material is not unlit with a placeholder texture')
    attributes = primitive['attributes']
    if 'TEXCOORD_0' not in attributes:
        say('display: no UVs')
        return
    points = [point(world, p) for p in glb.accessor(attributes['POSITION'])]
    uvs = glb.accessor(attributes['TEXCOORD_0'])
    if any(not -1e-4 <= c <= 1 + 1e-4 for uv in uvs for c in uv):
        say('display: UVs leave 0..1')
    lo, hi = bounds(points)
    for p, (u, v) in zip(points, uvs):
        want = ((p[0] - lo[0]) / (hi[0] - lo[0]), (hi[1] - p[1]) / (hi[1] - lo[1]))
        if not near([u, v], want, 0.02):
            say('display: UV (%.3f, %.3f) where (%.3f, %.3f) is expected: flipped, turned or cropped' % (u, v, *want))
            break
    index = [i[0] for i in glb.accessor(primitive['indices'])]
    a, b, c = (points[i] for i in index[:3])
    if (b[0] - a[0]) * (c[1] - a[1]) - (b[1] - a[1]) * (c[0] - a[0]) <= 0:
        say('display: does not face the front (+Z)')


def shipped():
    text = open(os.path.join(ROOT, 'apprt/mac/build.sh')).read()
    return {os.path.basename(p)[:-5]: os.path.join(ROOT, p) for p in re.findall(r'^cp "\$ROOT/(3d/[^"]*\.usdz)"', text, re.M)}


def main():
    if len(sys.argv) < 2:
        sys.exit(__doc__)
    out = sys.argv[1]
    models = shipped()
    names = sys.argv[2:] or list(models)
    failed = total = 0
    for model in names:
        path = os.path.join(out, model + '.glb')
        try:
            errors = check(model, models[model], path)
        except (OSError, ValueError, KeyError, zlib.error, subprocess.CalledProcessError) as e:
            errors = ['%s: %s' % (type(e).__name__, e)]
        if errors:
            failed += 1
            print('FAIL %s (%d problems)' % (model, len(errors)))
            for e in errors[:8]:
                print('     ' + e)
        else:
            size = os.path.getsize(path)
            total += size
            print('ok   %-22s %9d bytes' % (model, size))
    print('%d of %d models passed; %d bytes' % (len(names) - failed, len(names), total))
    sys.exit(1 if failed else 0)


main()
