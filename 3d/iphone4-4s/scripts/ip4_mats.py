# Materials per colourway. All colours are ESTIMATED (sRGB hex; start values from decisions.md M8 / brief section 7:
# white rear #E6E6E6, white front #F4F4F4, black about #0A0A0A, steel base #C8-D0 roughness about 0.3).
import bpy


def hexlin(h):
    h = h.lstrip('#')
    def c(v):
        v = v / 255.0
        return v / 12.92 if v <= 0.04045 else ((v + 0.055) / 1.055) ** 2.4
    return (c(int(h[0:2], 16)), c(int(h[2:4], 16)), c(int(h[4:6], 16)), 1.0)


# kind: metal(colour, roughness) | gloss(colour, roughness) | mesh | glass | clear | lens
def _table(cw):
    wh = cw.endswith('white')
    t = {
        'steel': ('metal', '#CCCCCC', 0.30, 'blast'),
        'steel_bright': ('metal', '#DCDCDC', 0.11),
        'button': ('metal', '#CECECE', 0.28, 'blast'),
        'button_edge': ('metal', '#DEDEDE', 0.10),
        'engrave': ('gloss', '#1C1C1C', 0.5),
        'gap': ('gloss', '#0B0B0B', 0.45),
        'frame': ('gloss', '#EDEDED' if wh else '#0D0D0D', 0.35),
        'front': ('gloss', '#F4F4F4' if wh else '#050505', 0.0),
        'back': ('gloss', '#E6E6E6' if wh else '#0A0A0A', 0.02),
        'black_mask': ('gloss', '#010101', 0.3, 'nospec'),
        'display': ('gloss', '#030304', 0.3, 'nospec'),
        'screen_glass': ('glass',),
        'home_face': ('gloss', '#F2F2F2' if wh else '#070707', 0.04),
        'home_glyph': ('gloss', '#B2B3B6' if wh else '#C4C4C6', 0.3),
        'mute_orange': ('gloss', '#E8641B', 0.4),
        'dark': ('gloss', '#040404', 0.6),
        'grille_mesh': ('mesh', '#1E1E1F', 0.45, 0.20),
        'earpiece_mesh': ('mesh', '#9A9C9F' if wh else '#2B2B2C', 0.4, 0.17),
        'jack_liner': ('gloss', '#E4E4E4' if wh else '#111111', 0.35),
        'dock_liner': ('gloss', '#E4E4E4' if wh else '#111111', 0.35),
        'dock_tongue': ('gloss', '#D8D8D8' if wh else '#151515', 0.4),
        'port_metal': ('metal', '#B9BBBC', 0.22),
        'port_dark': ('gloss', '#050505', 0.6),
        'contact': ('metal', '#C9A24A', 0.3),
        'screw': ('metal', '#BFC0C1', 0.25),
        'cam_ring': ('metal', '#D5D6D8', 0.12),
        'cam_black': ('gloss', '#030303', 0.3, 'nospec'),
        'cam_barrel': ('gloss', '#101012', 0.4),
        'lens_coat': ('lens',),
        'pupil': ('gloss', '#010101', 0.1),
        'lens_glass': ('clear', 0.0),
        'flash_lens': ('clear', 0.06),
        'flash_reflector': ('metal', '#D2D3D5', 0.22),
        'flash_led': ('gloss', '#EBCB3E', 0.3, 'glow'),
        'sensor_black': ('gloss', '#020202', 0.0),
        'fcam_ring': ('gloss', '#3C3C40' if wh else '#0B0B0C', 0.0),
        'sensor_window': ('gloss', '#18161C' if wh else '#0A0810', 0.0),
        'logo': ('metal', '#E8E8E8', 0.05),
        'wordmark': ('metal', '#D0D0D0', 0.10),
        'legal': ('gloss', '#A6A6A8' if wh else '#8E8E90', 0.4),
    }
    return t

def _principled(name):
    m = bpy.data.materials.get(name)
    if m is None: m = bpy.data.materials.new(name)
    m.use_nodes = True
    nt = m.node_tree
    for n in list(nt.nodes): nt.nodes.remove(n)
    out = nt.nodes.new('ShaderNodeOutputMaterial'); out.location = (300, 0)
    b = nt.nodes.new('ShaderNodeBsdfPrincipled'); b.location = (0, 0)
    nt.links.new(b.outputs['BSDF'], out.inputs['Surface'])
    return m, nt, b


def make(cw):
    """returns {slot: material}"""
    res = {}
    for slot, spec in _table(cw).items():
        m, nt, b = _principled("%s.%s" % (cw, slot))
        kind = spec[0]
        I = b.inputs
        if kind in ('metal', 'gloss', 'mesh'):
            col = hexlin(spec[1])
            I['Base Color'].default_value = col
            I['Roughness'].default_value = spec[2]
            I['Metallic'].default_value = 1.0 if kind == 'metal' else (0.85 if kind == 'mesh' else 0.0)
            m.diffuse_color = col; m.metallic = I['Metallic'].default_value; m.roughness = spec[2]
            if 'coat' in spec[3:]:
                I['Coat Weight'].default_value = 1.0; I['Coat Roughness'].default_value = 0.0
                I['Roughness'].default_value = max(spec[2], 0.02)
            if 'glow' in spec[3:]:
                I['Emission Color'].default_value = col; I['Emission Strength'].default_value = 0.35
            if 'nospec' in spec[3:]:
                I['Specular IOR Level'].default_value = 0.0
            if 'blast' in spec[3:]:
                tc = nt.nodes.new('ShaderNodeTexCoord'); tc.location = (-700, -200)
                nz = nt.nodes.new('ShaderNodeTexNoise'); nz.location = (-500, -200)
                nz.inputs['Scale'].default_value = 1800.0; nz.inputs['Detail'].default_value = 2.0
                bp = nt.nodes.new('ShaderNodeBump'); bp.location = (-250, -200)
                bp.inputs['Strength'].default_value = 0.035; bp.inputs['Distance'].default_value = 0.0006
                nt.links.new(tc.outputs['Object'], nz.inputs['Vector'])
                nt.links.new(nz.outputs['Fac'], bp.inputs['Height'])
                nt.links.new(bp.outputs['Normal'], I['Normal'])
            if kind == 'mesh':
                # woven steel mesh: regular dot grid (holes dark, wires lighter). Procedural: lost in USD (flat colour).
                pitch_mm = spec[3]
                tc = nt.nodes.new('ShaderNodeTexCoord'); tc.location = (-900, 100)
                vo = nt.nodes.new('ShaderNodeTexVoronoi'); vo.location = (-700, 100)
                vo.feature = 'F1'; vo.inputs['Randomness'].default_value = 0.0
                vo.inputs['Scale'].default_value = 23.71 / pitch_mm
                ramp = nt.nodes.new('ShaderNodeValToRGB'); ramp.location = (-500, 100)
                ramp.color_ramp.elements[0].position = 0.25; ramp.color_ramp.elements[0].color = (0.002, 0.002, 0.002, 1)
                ramp.color_ramp.elements[1].position = 0.42; ramp.color_ramp.elements[1].color = (col[0] * 2.2, col[1] * 2.2, col[2] * 2.2, 1)
                nt.links.new(tc.outputs['Object'], vo.inputs['Vector'])
                nt.links.new(vo.outputs['Distance'], ramp.inputs['Fac'])
                nt.links.new(ramp.outputs['Color'], I['Base Color'])
        elif kind in ('glass', 'clear'):
            # clear cover (screen cover / sapphire / flash lens). The app replaces `screen_glass`.
            I['Base Color'].default_value = (1, 1, 1, 1)
            I['Roughness'].default_value = 0.0 if kind == 'glass' else spec[1]
            I['Transmission Weight'].default_value = 1.0; I['IOR'].default_value = 1.5 if kind == 'glass' else 1.6
            m.diffuse_color = (0.8, 0.8, 0.8, 0.15)
            # let light through to what lies underneath (Cycles): shadow rays see it as transparent
            out = [n for n in nt.nodes if n.type == 'OUTPUT_MATERIAL'][0]
            lp = nt.nodes.new('ShaderNodeLightPath'); lp.location = (0, 300)
            tr = nt.nodes.new('ShaderNodeBsdfTransparent'); tr.location = (0, -400)
            mx = nt.nodes.new('ShaderNodeMixShader'); mx.location = (300, 150)
            nt.links.new(lp.outputs['Is Shadow Ray'], mx.inputs['Fac'])
            nt.links.new(b.outputs['BSDF'], mx.inputs[1]); nt.links.new(tr.outputs['BSDF'], mx.inputs[2])
            nt.links.new(mx.outputs['Shader'], out.inputs['Surface'])
        elif kind == 'lens':
            I['Base Color'].default_value = (0.002, 0.003, 0.012, 1); I['Roughness'].default_value = 0.04
            I['Coat Weight'].default_value = 1.0; I['Coat Roughness'].default_value = 0.0
            I['Coat Tint'].default_value = (0.45, 0.55, 1.0, 1.0)
            I['Specular Tint'].default_value = (0.5, 0.6, 1.0, 1.0)
            I['IOR'].default_value = 1.8
            m.diffuse_color = (0.01, 0.02, 0.08, 1)
        res[slot] = m
    return res
