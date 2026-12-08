# Materials per colourway. All colours are ESTIMATED (sRGB hex from Apple product renders / photos, brief section 7).
import bpy


def hexlin(h):
    h = h.lstrip('#')
    def c(v):
        v = v / 255.0
        return v / 12.92 if v <= 0.04045 else ((v + 0.055) / 1.055) ** 2.4
    return (c(int(h[0:2], 16)), c(int(h[2:4], 16)), c(int(h[4:6], 16)), 1.0)


# kind: metal(colour, roughness) | gloss(colour, roughness) | plastic | glass | special names handled in make()
def _table(cw):
    black_front = cw in ('slate', 'spacegray')
    alu = {'slate': '#2A333A', 'white': '#CDCFCE', 'spacegray': '#7E7D82', 'silver': '#CED0CF', 'gold': '#CFBEAA'}[cw]
    chamfer = {'slate': '#3E4853', 'white': '#F2F4F3', 'spacegray': '#B5B4B9', 'silver': '#EEF0EF', 'gold': '#F5E4D0'}[cw]
    button = {'slate': '#2F3741', 'white': '#DCDEDD', 'spacegray': '#8C8B8E', 'silver': '#E5E7E6', 'gold': '#E3D2BC'}[cw]
    edge = {'slate': '#4A545F', 'white': '#F2F4F3', 'spacegray': '#B8B7BC', 'silver': '#EEF0EF', 'gold': '#F3E3CF'}[cw]
    engrave = {'slate': '#A9B3BF', 'white': '#8E9091', 'spacegray': '#3A3A3D', 'silver': '#8E9091', 'gold': '#9A8A75'}[cw]
    logo = {'slate': '#6C7682', 'white': '#DCDDDE', 'spacegray': '#9A9A9F', 'silver': '#DCDDDE', 'gold': '#E0CDB2'}[cw]
    wordmark = {'slate': '#6C7682', 'white': '#DCDDDE', 'spacegray': '#47474B', 'silver': '#8C8E90', 'gold': '#9C8B76'}[cw]
    legal = {'slate': '#12171C', 'white': '#8E9092', 'spacegray': '#47474B', 'silver': '#8C8E90', 'gold': '#9C8B76'}[cw]
    screw = {'slate': '#30353B', 'white': '#C9CACB', 'spacegray': '#C4C4C7', 'silver': '#C9CACB', 'gold': '#D6C3A4'}[cw]
    ring = {'slate': '#39424C', 'white': '#DADCDB', 'spacegray': '#56565A', 'silver': '#D5D6D8', 'gold': '#D9C39E'}[cw]
    port_metal = {'slate': '#3A3E44', 'white': '#B9BBBC', 'spacegray': '#B4B4B8', 'silver': '#B9BBBC', 'gold': '#C9B696'}[cw]
    liner = '#151617' if black_front else '#D8D9DA'
    t = {
        'alu': ('metal', alu, 0.36, 'blast'),
        'chamfer': ('metal', chamfer, 0.10),
        'button': ('metal', button, 0.34, 'blast'),
        'button_edge': ('metal', edge, 0.10),
        'engrave': ('gloss', engrave, 0.45),
        'strip': ('gloss', '#050505' if black_front else '#F1F2F3', 0.30),
        'seam': ('gloss', '#030303' if black_front else '#A9ABAD', 0.6),
        'inlay': ('gloss', '#020202' if black_front else '#F5F6F8', 0.02),
        'gasket': ('gloss', '#060606' if black_front else '#E9EAEC', 0.35),
        'front': ('gloss', '#020202' if black_front else '#F4F5F6', 0.0),
        'black_mask': ('gloss', '#010101', 0.3, 'nospec'),
        'ear_wall': ('gloss', '#020202', 0.3, 'nospec') if black_front else ('gloss', '#DCDDE0', 0.35),
        'display': ('gloss', '#030304', 0.3, 'nospec'),
        'screen_glass': ('glass',),
        'home_face': ('gloss', '#020202' if black_front else '#F4F5F6', 0.02),
        'home_glyph': ('gloss', '#8A8A8C' if black_front else '#C5C6C9', 0.25),
        'home_ring': ('metal', ring, 0.09),
        'mute_orange': ('gloss', '#E8641B', 0.4),
        'dark': ('gloss', '#040404', 0.6),
        'grille_mesh': ('mesh', '#1E1E1F', 0.45, 0.20),
        'earpiece_mesh': ('mesh', '#2B2B2C' if black_front else '#8D8F92', 0.4, 0.17),
        'jack_liner': ('gloss', liner, 0.35),
        'port_metal': ('metal', port_metal, 0.22),
        'port_inner': ('metal', '#55585C', 0.4),
        'port_dark': ('gloss', '#050505', 0.6),
        'contact': ('metal', '#C9A24A', 0.3),
        'screw': ('metal', screw, 0.25),
        'cam_ring': ('metal', {'slate': '#4A525C', 'white': '#E2E4E5'}.get(cw, ring), 0.06),
        'cam_ring_step': ('metal', {'slate': '#2E353D', 'white': '#B9BBBD'}.get(cw, ring), 0.18),
        'cam_black': ('gloss', '#040404', 0.3, 'nospec'),
        'cam_barrel': ('gloss', '#2C2A28', 0.45) if cw in ('slate', 'white') else ('gloss', '#4A4A4D', 0.35),
        'cam_barrel_dark': ('gloss', '#121212', 0.4),
        'lens_coat': ('lens',),
        'pupil': ('gloss', '#010101', 0.1),
        'lens_glass': ('clear', 0.0),
        'flash_lens': ('clear', 0.06),
        'flash_reflector': ('metal', '#D2D3D5', 0.22) if cw in ('slate', 'white') else ('metal', '#C9CACC', 0.18),
        'flash_diffuser': ('gloss', '#F2F2EE', 0.35),
        'flash_led': ('gloss', '#EFE2A6', 0.4) if cw in ('slate', 'white') else ('metal', '#E4E5E1', 0.14),
        'flash_led_amber': ('metal', '#E9D2B0', 0.14),
        'sensor_black': ('gloss', '#141416' if black_front else '#222225', 0.5),
        'fcam_lens': ('gloss', '#0E2E96', 0.05),
        'sensor_window': ('gloss', '#06040A' if black_front else '#141218', 0.0),
        'logo': ('metal', logo, 0.07),
        'wordmark': ('metal', wordmark, 0.07) if cw in ('slate', 'white') else ('gloss', wordmark, 0.45),
        'legal': ('gloss', legal, 0.5),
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
            I['Base Color'].default_value = (0.006, 0.010, 0.045, 1); I['Roughness'].default_value = 0.04; I['Metallic'].default_value = 0.35
            I['Coat Weight'].default_value = 1.0; I['Coat Roughness'].default_value = 0.0
            I['Coat Tint'].default_value = (0.45, 0.55, 1.0, 1.0)
            I['Specular Tint'].default_value = (0.5, 0.6, 1.0, 1.0)
            I['IOR'].default_value = 1.8
            m.diffuse_color = (0.01, 0.02, 0.08, 1)
        res[slot] = m
    return res
