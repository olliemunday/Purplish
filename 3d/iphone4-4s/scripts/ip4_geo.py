# iPhone 4 (GSM, A1332) / 4S (A1387) geometry. build_meshes(model, white) -> ({object_name: (MB, origin_mm)}, Outline)
# model in ("4", "4s"). Needs ip4_lib names in the namespace (exec'd after it). All values mm, from model-brief.md
# (M = measured on S01, D = derived, E = estimated); see model/NOTES.md for the status of each value.
import math

Z_B0, Z_B1 = 1.58, 7.76   # steel band: back edge, front edge (M; band flat 6.17 + two glass layers = 9.34)
BCH = 0.22                # band edge chamfer (E)
G_IN = 0.60               # glass assembly starts 0.60 inside the band outline (M)
FR_H, FR_W = 0.50, 0.28   # plastic frame between band and glass: height above the band, width (E, photos)
GL_IN, GL_R = 0.90, 0.45  # glass edge inset, glass edge round-over (E; S01 inner line at about 1.21)
FLAT_IN = GL_IN + GL_R + 0.08
HB = 4.67                 # mid thickness: centre of all band features (M)
DISP_DEPTH = 0.15         # LCD below the glass surface (E)
LCD = ((W - 49.92) / 2, 20.13, (W + 49.92) / 2, 20.13 + 74.88)     # active area, 640 x 960 (M; 4.31 from each side)
WIN_M = 0.60              # black window is 0.60 larger than the LCD each side (D: ink edge 3.71 / 19.53 from the band edge)
HOME_C = (W / 2, 104.79)
HOME_R_HOLE, HOME_R = 5.60, 5.50     # 11.20 opening in the glass (M), button 11.00 (E)
HOME_RIM, HOME_SAG = 0.05, 0.32      # button edge below the glass, dish depth at the centre (E)
EAR_C = (W / 2, 10.35)
EAR = (9.70, 1.30)        # visible slot in the glass (D); S01's 11.20 x 2.70 capsule is the keep-out
FCAM_C = (19.27, 10.35)
FCAM_R = 1.35             # visible lens recess 2.7 (E +-0.5) inside the 4.80 keep-out
CAM = (8.77, 8.77)        # rear camera centre, rear view: from the SIM-side edge, from the top (M)
CAM_R = 3.46              # 6.92 opening (M, keep-out; visible ring about 7)
FLASH = (14.93, 8.77)
FLASH_R = 1.455           # 2.91 (M, keep-out)

GAPS = {  # (side, centre, width) : antenna gaps
    "4": [('top', 19.4, 0.65), ('right', 100.9, 0.85), ('left', 100.9, 0.56)],                       # D (3 sources)
    "4s": [('left', 7.4, 0.5), ('right', 7.4, 0.5), ('right', H - 12.5, 0.5), ('left', H - 12.5, 0.5)],  # E (decisions M4)
}


def build_meshes(model, white=False):
    is4 = (model == "4")
    ex = []
    for side, c, w in GAPS[model]: ex += [(side, c - w / 2), (side, c + w / 2)]
    OL = Outline(extra=ex)
    out = {}
    sat = OL.s_at
    L = OL.L
    gap_iv = sorted(tuple(sorted((sat(side, c - w / 2), sat(side, c + w / 2)))) for side, c, w in GAPS[model])
    SEGS = []
    for i, (a, b) in enumerate(gap_iv):
        nxt = gap_iv[(i + 1) % len(gap_iv)][0]
        if nxt <= b: nxt += L
        SEGS.append((b, nxt))

    def o2(s, inset):
        p, n = OL.at(s); q = p - n * inset
        return (q.x, q.y)

    FRONT = lambda u, v, dp=0.0: M(u, v, D - dp)
    BACK = lambda u, v, dp=0.0: M(W - u, v, dp)            # u = rear-view x (from the SIM-side edge)
    FDIR = (0, -1, 0); BDIR = (0, 1, 0)
    bx = lambda p: (W - p[0], p[1])

    def bandmap(side):
        return lambda u, v, dp=0.0: OL.shell(sat(side, u), dp, v)

    def band_axis(side, c, h=HB):
        s = sat(side, c)
        return OL.shell(s, 0.0, h), tuple(OL.normal3(s))

    # ------------------------------------------------------------ band feature positions
    vol_y = (24.63, 34.92)                                 # M (4); same on the 4S (E)
    mute_y = 13.15 if is4 else 15.0                        # M / E
    MUTE = (5.90, 2.95)                                    # slot: S01 5.96 x 3.00; S38 A1332 photo 5.86 x 2.95 (51.2 px/mm)
    MUTE_R = 0.81                                          # slot corners = lever end radius (user, 12-08); flat ends (S38)
    MUTE_LEV = (5.50, 1.62)                                # lever: round-ended bar, nearly full slot length (S38 5.5 x 1.63)
    MUTE_OR = (3.40, 0.60)                                 # orange stripe on the slot floor along the front wall (S38)
    mute_loop = lambda sh=0.0: rrect(MUTE[0] - 2 * sh, MUTE[1] - 2 * sh, max(MUTE_R - sh, 0.05), 12, mute_y, HB)
    R_VOLH, R_VOLB = 2.52, 2.40                            # hole E, cap dia 4.80 M
    PWR_C = (39.01 + 49.11) / 2                            # 44.06 (M)
    PWR_HOLE = (10.10, 2.64); PWR_CAP = (9.86, 2.40)       # slot length M, cap thickness M, visible gap 0.12 E
    PROT = 0.60                                            # button protrusion (M)
    SIM_C = (52.01 + 69.98) / 2; SIM = (17.97, 2.30)       # M
    SIM_PIN = 68.8                                         # D
    JACK_X = 12.04; MIC2_X = 16.73                         # M
    DOCK = (22.01, 3.06); DOCK_C = W / 2; DOCK_R = 0.60    # M, corner radius E
    GR = (6.98, 2.29); GR_X = ((7.29 + 14.27) / 2, (44.28 + 51.26) / 2)     # M
    SCREW_X = (16.25, 42.30)                               # M
    BTN_CH = 0.12

    cuts = []                                              # (side, loop in (coord, h))
    for y in vol_y: cuts.append(('left', circle(R_VOLH, 48, y, HB)))
    cuts.append(('left', mute_loop()))
    cuts.append(('top', pill(PWR_HOLE[0], PWR_HOLE[1], 12, PWR_C, HB)))
    cuts.append(('top', circle(2.50, 48, JACK_X, HB)))
    cuts.append(('top', circle(0.45, 20, MIC2_X, HB)))
    cuts.append(('right', pill(SIM[0], SIM[1], 12, SIM_C, HB)))
    cuts.append(('bottom', rrect(DOCK[0], DOCK[1], DOCK_R, 8, DOCK_C, HB)))
    for x in GR_X: cuts.append(('bottom', pill(GR[0], GR[1], 14, x, HB)))
    for x in SCREW_X: cuts.append(('bottom', circle(1.00, 28, x, HB)))

    # ------------------------------------------------------------ band shell: steel segments + gap fillers
    band = MB(['steel', 'steel_bright', 'dark', 'grille_mesh', 'mute_orange'])
    gapm = MB(['gap'])

    def shell_segment(mb, s0, s1, m_face, m_ch, hole_loops):
        ss = OL.samples(s0, s1)
        row = lambda inset, z: [OL.shell(s, inset, z) for s in ss]
        mb.loft([row(BCH, Z_B0), row(0.0, Z_B0 + BCH)], m_ch, ('radial',), closed=False)
        mb.loft([row(0.0, Z_B1 - BCH), row(BCH, Z_B1)], m_ch, ('radial',), closed=False)
        mb.loft([row(BCH, Z_B1), row(G_IN + 0.05, Z_B1)], m_face, ('dir', FDIR), closed=False)
        mb.loft([row(BCH, Z_B0), row(G_IN + 0.05, Z_B0)], m_face, ('dir', BDIR), closed=False)
        z0, z1 = Z_B0 + BCH, Z_B1 - BCH
        outer = [(s, z0) for s in ss] + [(s, z1) for s in reversed(ss)]
        hl = hole_loops
        extra = []
        for s in ss[1:-1]:
            n3 = OL.normal3(s)
            if abs(n3.x) < 1e-5 or abs(n3.z) < 1e-5: continue      # flat run: no column needed
            blocked = []
            for lp in hl:
                a = min(p[0] for p in lp) - 0.05; b = max(p[0] for p in lp) + 0.05
                if a <= s <= b: blocked.append((min(p[1] for p in lp) - 0.05, max(p[1] for p in lp) + 0.05))
            blocked.sort()
            z = z0
            for (b0, b1) in blocked:
                if b0 > z + 1e-4: extra.append(((s, z), (s, b0)))
                z = max(z, b1)
            if z < z1 - 1e-4: extra.append(((s, z), (s, z1)))
        v2, tris = cdt(outer, hl, extra)
        mb.add([OL.shell(s, 0.0, h) for (s, h) in v2], tris, m_face, ('radial',))

    seg_holes = [[] for _ in SEGS]
    for side, loop in cuts:
        lp = [(sat(side, u), v) for (u, v) in loop]
        lo = min(p[0] for p in lp); hi = max(p[0] for p in lp)
        done = False
        for k, (s0, s1) in enumerate(SEGS):
            for sh in (0.0, L):
                if s0 < lo + sh and hi + sh < s1:
                    seg_holes[k].append([(p[0] + sh, p[1]) for p in lp]); done = True; break
            if done: break
        if not done: raise ValueError("band cut crosses an antenna gap: %s" % side)
    for k, (s0, s1) in enumerate(SEGS):
        shell_segment(band, s0, s1, 'steel', 'steel_bright', seg_holes[k])
    for (a, b) in gap_iv:
        shell_segment(gapm, a, b, 'gap', 'gap', [])
    out['antenna_gaps'] = (gapm, (0, 0, 0))

    def stack_band(mb, side, loopf, groups, kind, c, cap=None, h=HB):
        ax, od = band_axis(side, c, h)
        mb.stack(bandmap(side), loopf, groups, kind, ax, od, cap)

    plus_w, eng_d = 0.115, 0.09
    def plus_poly(cx, cy, a=1.25, w=plus_w):
        return [(cx - w, cy - a), (cx + w, cy - a), (cx + w, cy - w), (cx + a, cy - w), (cx + a, cy + w), (cx + w, cy + w),
                (cx + w, cy + a), (cx - w, cy + a), (cx - w, cy + w), (cx - a, cy + w), (cx - a, cy - w), (cx - w, cy - w)]
    def minus_poly(cx, cy, a=1.25, w=plus_w):
        # 4 and 4S: bar across the thickness (S38 side photo, press side view; user 12-08: 4S same as 4)
        return [(cx - w, cy - a), (cx + w, cy - a), (cx + w, cy + a), (cx - w, cy + a)]

    def button(side, c, loopf_btn, glyph, name):
        """raised steel cap with a bright bevelled rim; glyph = engraved polygon or None."""
        mb = MB(['button', 'button_edge', 'engrave', 'dark'])
        ax, od = band_axis(side, c)
        mp = bandmap(side)
        top = -PROT
        stack_band(mb, side, loopf_btn, [('button', [(0, 0.85), (0, top + BTN_CH)]),
                                         ('button_edge', [(0, top + BTN_CH), (BTN_CH, top)])], 'boss', c)
        mb.planar(lambda u, v: mp(u, v, top), loopf_btn(BTN_CH), [glyph] if glyph else [], 'button', ('dir', od))
        if glyph:
            mb.stack(mp, lambda sh: glyph, [('engrave', [(0, top), (0, top + eng_d)])], 'hole', ax, od, cap='engrave')
        out[name] = (mb, ax)

    def well(side, loopf, c, depth=0.9, ch=0.05, cap='dark'):
        stack_band(band, side, loopf, [('steel_bright', [(0, 0), (ch, ch)]), ('dark', [(ch, ch), (ch, depth)])], 'hole', c, cap=cap)

    # volume buttons
    for i, y in enumerate(vol_y):
        well('left', lambda sh, y=y: circle(R_VOLH - sh, 48, y, HB), y)
        button('left', y, lambda sh, y=y: circle(R_VOLB - sh, 48, y, HB),
               plus_poly(y, HB) if i == 0 else minus_poly(y, HB), 'volume_up' if i == 0 else 'volume_down')

    # ring/silent switch: lever toward the front glass = ring; the app slides it toward the back (+Y) for silent
    well('left', mute_loop, mute_y, depth=0.75, ch=0.07)
    lev_h = HB + (MUTE[1] - MUTE_LEV[1]) / 2 - 0.09
    ax, od = band_axis('left', mute_y)
    or_h = HB + MUTE[1] / 2 - 0.07 - 0.05 - MUTE_OR[1] / 2
    band.fan([bandmap('left')(u, v, 0.72) for (u, v) in rrect(MUTE_OR[0], MUTE_OR[1], 0.2, 6, mute_y, or_h)],
             'mute_orange', ('dir', od))
    mb = MB(['button', 'button_edge'])
    lf = lambda sh: rrect(MUTE_LEV[0] - 2 * sh, MUTE_LEV[1] - 2 * sh, max(MUTE_R - sh, 0.05), 12, mute_y, lev_h)
    ax_l, od_l = band_axis('left', mute_y, lev_h)
    mb.stack(bandmap('left'), lf, [('button', [(0, 0.74), (0, -PROT + 0.15)]), ('button_edge', [(0, -PROT + 0.15), (0.15, -PROT)])],
             'boss', ax_l, od_l, cap='button')
    out['mute_switch'] = (mb, ax_l)

    # sleep/wake
    well('top', lambda sh: pill(PWR_HOLE[0] - 2 * sh, PWR_HOLE[1] - 2 * sh, 12, PWR_C, HB), PWR_C)
    button('top', PWR_C, lambda sh: pill(PWR_CAP[0] - 2 * sh, PWR_CAP[1] - 2 * sh, 12, PWR_C, HB), None, 'lock_button')

    # SIM tray: outline groove + flush tray with the eject hole (tray unengraved)
    stack_band(band, 'right', lambda sh: pill(SIM[0] - 2 * sh, SIM[1] - 2 * sh, 12, SIM_C, HB),
               [('dark', [(0, 0), (0, 0.5)])], 'hole', SIM_C, cap='dark')
    mb = MB(['steel', 'steel_bright', 'dark'])
    ax, od = band_axis('right', SIM_C)
    mp = bandmap('right')
    tray = lambda sh: pill(SIM[0] - 0.10 - 2 * sh, SIM[1] - 0.10 - 2 * sh, 12, SIM_C, HB)
    pin = circle(0.55, 24, SIM_PIN, HB)
    mb.stack(mp, tray, [('steel', [(0, 0.5), (0, 0.03)]), ('steel_bright', [(0, 0.03), (0.03, 0.0)])], 'boss', ax, od)
    mb.planar(lambda u, v: mp(u, v, 0.0), tray(0.03), [pin], 'steel', ('dir', od))
    axp, odp = band_axis('right', SIM_PIN)
    mb.stack(mp, lambda sh: circle(0.55 - sh, 24, SIM_PIN, HB), [('steel_bright', [(0, 0), (0.04, 0.04)]), ('dark', [(0.04, 0.04), (0.04, 1.79)])],
             'hole', axp, odp, cap='dark')
    out['sim_tray'] = (mb, ax)

    # headphone jack (top): 5.00 opening in the band, plastic liner, 3.6 socket
    jl = lambda sh: circle(2.50 - sh, 48, JACK_X, HB)
    stack_band(band, 'top', jl, [('steel_bright', [(0, 0), (0.07, 0.07)])], 'hole', JACK_X)
    mb = MB(['jack_liner', 'port_dark', 'port_metal'])
    ax, od = band_axis('top', JACK_X)
    mb.stack(bandmap('top'), jl, [('jack_liner', [(0.07, 0.07), (0.07, 0.16)]), ('jack_liner', [(0.07, 0.16), (0.50, 0.16)]),
                                  ('port_metal', [(0.50, 0.16), (0.50, 0.10), (0.62, 0.10), (0.70, 0.20)]),
                                  ('port_dark', [(0.70, 0.20), (0.70, 1.6)]), ('port_metal', [(0.70, 1.6), (0.76, 1.66), (0.76, 3.0)]),
                                  ('port_dark', [(0.76, 3.0), (0.76, 7.0)])], 'hole', ax, od, cap='port_dark')
    out['audio_jack'] = (mb, ax)

    # mic 2 pinhole (top edge)
    stack_band(band, 'top', lambda sh: circle(0.45 - sh, 20, MIC2_X, HB),
               [('steel', [(0, 0), (0.04, 0.04)]), ('dark', [(0.04, 0.04), (0.04, 1.0)])], 'hole', MIC2_X, cap='dark')

    # 30-pin dock connector
    dl = lambda sh: rrect(DOCK[0] - 2 * sh, DOCK[1] - 2 * sh, max(DOCK_R - sh, 0.12), 8, DOCK_C, HB)
    stack_band(band, 'bottom', dl, [('steel_bright', [(0, 0), (0.06, 0.06)])], 'hole', DOCK_C)
    mb = MB(['dock_liner', 'port_metal', 'port_dark', 'dock_tongue', 'contact'])
    ax, od = band_axis('bottom', DOCK_C)
    mp = bandmap('bottom')
    mb.stack(mp, dl, [('dock_liner', [(0.06, 0.06), (0.06, 0.20)]), ('dock_liner', [(0.06, 0.20), (0.36, 0.20)]),
                      ('dock_liner', [(0.36, 0.20), (0.40, 0.26)]), ('port_metal', [(0.40, 0.26), (0.40, 4.2)])],
             'hole', ax, od, cap='port_dark')
    tl = lambda sh: rrect(19.2 - 2 * sh, 0.62 - 2 * sh, max(0.2 - sh, 0.05), 4, DOCK_C, HB - 0.10)
    mb.stack(mp, tl, [('dock_tongue', [(0, 4.2), (0, 1.25)]), ('dock_tongue', [(0, 1.25), (0.12, 1.10)])], 'boss', ax, od, cap='dock_tongue')
    for k in range(30):
        cx = DOCK_C + (k - 14.5) * 0.60
        hq = HB - 0.10 + 0.31 + 0.012                       # contacts on the tongue face toward the front glass
        q = [mp(cx - 0.17, hq, 1.35), mp(cx + 0.17, hq, 1.35), mp(cx + 0.17, hq, 4.0), mp(cx - 0.17, hq, 4.0)]
        mb.add(q, [[0, 1, 2, 3]], 'contact', ('dir', FDIR))
    out['dock_connector'] = (mb, ax)

    # grilles (left = mic 1, right = speaker; same slots)
    for x in GR_X:
        well('bottom', lambda sh, x=x: pill(GR[0] - 2 * sh, GR[1] - 2 * sh, 14, x, HB), x, depth=0.55, ch=0.06, cap='grille_mesh')

    # bottom screws: Phillips on the 4, pentalobe on the 4S
    def screw_recess(cx, cy):
        if is4:
            return plus_poly(cx, cy, a=0.56, w=0.12)
        n = 50
        return [(cx + (0.40 + 0.09 * math.cos(5 * 2 * math.pi * i / n)) * math.cos(2 * math.pi * i / n + 0.3),
                 cy + (0.40 + 0.09 * math.cos(5 * 2 * math.pi * i / n)) * math.sin(2 * math.pi * i / n + 0.3)) for i in range(n)]
    mbs = MB(['screw', 'port_dark'])
    for x in SCREW_X:
        stack_band(band, 'bottom', lambda sh, x=x: circle(1.00 - sh, 28, x, HB),
                   [('steel_bright', [(0, 0), (0.10, 0.10)]), ('dark', [(0.10, 0.10), (0.10, 0.20)])], 'hole', x)
        ax, od = band_axis('bottom', x)
        pl = screw_recess(x, HB)
        mbs.planar(lambda u, v: mp(u, v, 0.20), circle(0.90, 28, x, HB), [pl], 'screw', ('dir', od))
        mbs.stack(mp, lambda sh, pl=pl: pl, [('port_dark', [(0, 0.20), (0, 0.55)])], 'hole', ax, od, cap='port_dark')
    out['screws'] = (mbs, band_axis('bottom', DOCK_C)[0])
    out['band'] = (band, (0, 0, 0))

    # ------------------------------------------------------------ plastic frames + glass edges (front and back)
    full = OL.samples(0.0, L)[:-1]
    AWAY = ('away', (0, 0, 0))
    def ring(mb, prof, zf, mat):
        mb.loft([[OL.shell(s, i, zf(d)) for s in full] for (i, d) in prof], mat, AWAY)
    def edge_layers(zf, T, frame_mb, glass_mb, glass_mat):
        ring(frame_mb, [(G_IN, -0.01), (G_IN, FR_H - 0.07)], zf, 'frame')
        ring(frame_mb, [(G_IN, FR_H - 0.07), (G_IN + 0.07, FR_H)], zf, 'frame')
        ring(frame_mb, [(G_IN + 0.07, FR_H), (G_IN + FR_W, FR_H)], zf, 'frame')
        ring(frame_mb, [(G_IN + FR_W, FR_H), (G_IN + FR_W, FR_H - 0.12), (GL_IN, FR_H - 0.12)], zf, 'frame')
        prof = [(GL_IN, FR_H - 0.12), (GL_IN, T - GL_R - 0.25)]
        for k in range(0, 11):
            th = (math.pi / 2) * k / 10
            prof.append((GL_IN + GL_R * (1 - math.cos(th)), T - GL_R + GL_R * math.sin(th)))
        prof.append((FLAT_IN, T))
        ring(glass_mb, prof, zf, glass_mat)

    ff = MB(['frame']); bf = MB(['frame'])
    fg = MB(['front', 'black_mask', 'dark'])
    bg = MB(['back', 'dark'])
    edge_layers(lambda d: Z_B1 + d, D - Z_B1, ff, fg, 'front')
    edge_layers(lambda d: Z_B0 - d, Z_B0, bf, bg, 'back')
    out['front_frame'] = (ff, (0, 0, 0)); out['back_frame'] = (bf, (0, 0, 0))

    # ------------------------------------------------------------ back glass, rear camera, LED flash
    cl = lambda sh: circle(CAM_R - sh, 72, *CAM)
    fl = lambda sh: circle(FLASH_R - sh, 48, *FLASH)
    bg.planar(lambda u, v: M(u, v, 0.0), [o2(s, FLAT_IN) for s in full], [[bx(p) for p in cl(0)], [bx(p) for p in fl(0)]], 'back', ('dir', BDIR))
    camP = BACK(CAM[0], CAM[1], 0.0); flP = BACK(FLASH[0], FLASH[1], 0.0)
    bg.stack(BACK, cl, [('dark', [(0, 0), (0, 0.35)])], 'hole', camP, BDIR)
    bg.stack(BACK, fl, [('dark', [(0, 0), (0, 0.30)])], 'hole', flP, BDIR)
    out['back_glass'] = (bg, (0, 0, 0))

    ringm = MB(['cam_ring'])
    RO, RI = 0.10, 0.48           # steel ring: from 0.10 inside the opening, 0.38 wide (E, S24)
    ringm.stack(BACK, cl, [('cam_ring', [(RO, 0.35), (RO, 0.00)]), ('cam_ring', [(RO, 0.00), (RO + 0.05, -0.05)]),
                           ('cam_ring', [(RO + 0.05, -0.05), (RI - 0.06, -0.05)])], 'boss', camP, BDIR)
    ringm.stack(BACK, cl, [('cam_ring', [(RI - 0.06, -0.05), (RI, 0.02)]), ('cam_ring', [(RI, 0.02), (RI, 0.30)])], 'hole', camP, BDIR)
    out['camera_ring'] = (ringm, camP)
    cam = MB(['cam_black', 'cam_barrel', 'lens_coat', 'pupil'])
    camg = MB(['lens_glass'])
    camg.stack(BACK, cl, [('lens_glass', [(RI, 0.05)])], 'hole', camP, BDIR, cap='lens_glass')
    cam.stack(BACK, cl, [('cam_black', [(0.0, 0.01), (RO, 0.01)])], 'hole', camP, BDIR)          # dark line round the ring
    cam.stack(BACK, cl, [('cam_black', [(RI, 0.14), (RI, 0.30), (1.55, 0.50)]), ('cam_black', [(1.55, 0.50), (1.55, 0.70)]),
                         ('cam_barrel', [(1.55, 0.70), (1.95, 0.70)]), ('cam_barrel', [(1.95, 0.70), (2.10, 0.95)])],
              'hole', camP, BDIR)
    lens_r, lens_d = CAM_R - 2.10, 0.95
    rings = []
    for k in range(9):
        r = lens_r - (lens_r - 0.50) * k / 8.0
        rings.append([BACK(u, v, lens_d - 0.18 * (1 - (r / lens_r) ** 2)) for (u, v) in circle(r, 48, *CAM)])
    cam.loft(rings, 'lens_coat', ('dir', BDIR))
    cam.fan(rings[-1], 'pupil', ('dir', BDIR))
    out['rear_camera'] = (cam, camP)
    out['camera_glass'] = (camg, camP)

    fl_m = MB(['flash_reflector', 'flash_led', 'dark'])
    fl_g = MB(['flash_lens'])
    prof = []
    for k in range(0, 21):                                   # lens with fine concentric ridges
        r = (FLASH_R - 0.12) * (1 - k / 21.0)
        prof.append((FLASH_R - r, 0.0 + 0.03 * (0.5 - 0.5 * math.cos(2 * math.pi * r / 0.22))))
    fl_g.stack(BACK, fl, [('flash_lens', [(0.02, 0.0), (0.12, 0.0)]), ('flash_lens', prof)], 'hole', flP, BDIR, cap='flash_lens')
    fl_m.stack(BACK, fl, [('flash_reflector', [(0.02, 0.14), (0.25, 0.18), (0.80, 0.62)])], 'hole', flP, BDIR, cap='flash_reflector')
    led = rrect(0.95, 0.95, 0.12, 4, *FLASH)
    fl_m.fan([BACK(u, v, 0.60) for (u, v) in led], 'flash_led', ('dir', BDIR))
    out['flash'] = (fl_m, flP)
    out['flash_lens'] = (fl_g, flP)

    # ------------------------------------------------------------ front glass, display, earpiece, camera, sensor
    win = [(LCD[0] - WIN_M, LCD[1] - WIN_M), (LCD[2] + WIN_M, LCD[1] - WIN_M), (LCD[2] + WIN_M, LCD[3] + WIN_M), (LCD[0] - WIN_M, LCD[3] + WIN_M)]
    home_l = lambda sh: circle(HOME_R_HOLE - sh, 96, *HOME_C)
    ear_l = lambda sh: pill(EAR[0] - 2 * sh, EAR[1] - 2 * sh, 16, *EAR_C)
    fcam_l = lambda sh: circle(FCAM_R - sh, 48, *FCAM_C)
    PROX_C = (W / 2, 5.25)                                   # 4: M; 4S: also centred over the earpiece (user, 12-08)
    if white and is4:                                        # S01 Detail A, white phone: 3 x 13 round-hole mesh (assumed)
        nx, ny = 13, 3; px, py = 5.96 / nx, 1.43 / ny
        prox_loops = [circle(0.185, 14, PROX_C[0] + (i - (nx - 1) / 2) * px, PROX_C[1] + (j - (ny - 1) / 2) * py)
                      for j in range(ny) for i in range(nx)]
    else:                                                    # S01 Detail A, black phone: slot 5.86 x 1.20
        prox_loops = [pill(5.86, 1.20, 12, *PROX_C)]
    fg.planar(lambda u, v: FRONT(u, v, 0.0), [o2(s, FLAT_IN) for s in full],
              [win, home_l(0), ear_l(0), fcam_l(0)] + prox_loops, 'front', ('dir', FDIR))
    homeP = FRONT(HOME_C[0], HOME_C[1], 0.0); earP = FRONT(EAR_C[0], EAR_C[1], 0.0)
    fg.stack(FRONT, home_l, [('black_mask', [(0, 0), (0, 0.9)])], 'hole', homeP, FDIR, cap='black_mask')
    fg.stack(FRONT, ear_l, [('front', [(0, 0), (0.05, 0.06)]), ('dark', [(0.05, 0.06), (0.05, 0.45)])], 'hole', earP, FDIR)
    winc = FRONT(W / 2, (LCD[1] + LCD[3]) / 2, 0.0)
    fg.stack(FRONT, lambda sh: win, [('black_mask', [(0, 0), (0, DISP_DEPTH)])], 'hole', winc, FDIR)
    out['front_glass'] = (fg, (0, 0, 0))

    lcd = [(LCD[0], LCD[1]), (LCD[2], LCD[1]), (LCD[2], LCD[3]), (LCD[0], LCD[3])]
    bd = MB(['black_mask'])
    bd.planar(lambda u, v: FRONT(u, v, DISP_DEPTH), win, [lcd], 'black_mask', ('dir', FDIR))
    out['display_border'] = (bd, (0, 0, 0))
    sg = MB(['screen_glass'])
    sg.add([FRONT(*p, 0.0) for p in win], [[0, 1, 2, 3]], 'screen_glass', ('dir', FDIR))
    out['screen_glass'] = (sg, (0, 0, 0))
    out['display'] = ('display', [FRONT(LCD[0], LCD[3], DISP_DEPTH), FRONT(LCD[2], LCD[3], DISP_DEPTH), FRONT(LCD[2], LCD[1], DISP_DEPTH), FRONT(LCD[0], LCD[1], DISP_DEPTH)])

    ep = MB(['earpiece_mesh'])
    ep.fan([FRONT(u, v, 0.45) for (u, v) in ear_l(0.05)], 'earpiece_mesh', ('dir', FDIR))
    out['earpiece'] = (ep, earP)

    # front camera and sensor window sit under the glass in reality; modelled flush with the glass face
    fc = MB(['fcam_ring', 'sensor_black', 'lens_coat', 'pupil'])
    fcP = FRONT(FCAM_C[0], FCAM_C[1], 0.0)
    fc.stack(FRONT, fcam_l, [('fcam_ring', [(0, 0), (0.17, 0)]), ('sensor_black', [(0.17, 0), (0.55, 0)]),
                             ('lens_coat', [(0.55, 0), (0.95, 0)])], 'hole', fcP, FDIR, cap='pupil')
    out['front_camera'] = (fc, fcP)
    px = MB(['sensor_window'])
    pxP = FRONT(PROX_C[0], PROX_C[1], 0.0)
    for lp in prox_loops:
        px.fan([FRONT(u, v, 0.0) for (u, v) in lp], 'sensor_window', ('dir', FDIR))
    out['proximity_sensor'] = (px, pxP)

    # ------------------------------------------------------------ Home button: concave dish, rounded-square glyph
    hb = MB(['home_face', 'home_glyph'])
    Rb = HOME_R
    hl = lambda sh: circle(Rb - sh, 96, *HOME_C)
    hb.stack(FRONT, hl, [('home_face', [(0, 0.85), (0, HOME_RIM)])], 'boss', homeP, FDIR)
    side = 3.80; stroke = 0.30                                # E (brief: glyph about 3.8)
    g_out = rrect(side, side, 0.85, 8, *HOME_C)
    g_in = rrect(side - 2 * stroke, side - 2 * stroke, 0.55, 8, *HOME_C)
    extra = []
    for loop in (g_out, g_in):
        extra += [(loop[i], loop[(i + 1) % len(loop)]) for i in range(len(loop))]
    def loop_dist(p, loop):
        best = 1e9; P = Vector(p)
        for i in range(len(loop)):
            a = Vector(loop[i]); b = Vector(loop[(i + 1) % len(loop)])
            ab = b - a; t = max(0.0, min(1.0, (P - a).dot(ab) / max(ab.length_squared, 1e-12)))
            best = min(best, (P - (a + ab * t)).length)
        return best
    pts = [HOME_C]
    for t in (0.8, 0.7, 0.6, 0.5, 0.4, 0.3, 0.2, 0.1):
        for q in circle(Rb * t, 96 if t > 0.45 else 48, *HOME_C, a0=0.013):
            if loop_dist(q, g_out) > 0.07 and loop_dist(q, g_in) > 0.07: pts.append(q)
    v2, tris = cdt(circle(Rb * 0.9, 96, *HOME_C), [], extra, points=pts)
    def sag(u, v):
        t = min(math.hypot(u - HOME_C[0], v - HOME_C[1]) / Rb, 1.0)
        return HOME_SAG * (1 - t * t) + (HOME_RIM * ((t - 0.96) / 0.04) ** 2 if t > 0.96 else 0.0)
    mats = []
    for t in tris:
        cx = sum(v2[i][0] for i in t) / 3; cy = sum(v2[i][1] for i in t) / 3
        mats.append('home_glyph' if (pt_in_poly(cx, cy, g_out) and not pt_in_poly(cx, cy, g_in)) else 'home_face')
    rim = [[FRONT(u, v, sag(u, v)) for (u, v) in circle(Rb * t, 96, *HOME_C)] for t in (1.0, 0.99, 0.98, 0.97, 0.96, 0.94, 0.92, 0.9)]
    hb.loft(rim, 'home_face', ('dir', FDIR))
    hb.add([FRONT(u, v, sag(u, v)) for (u, v) in v2], tris, mats, ('dir', FDIR))
    out['home_button'] = (hb, homeP)
    return out, OL
