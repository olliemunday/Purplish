# iPhone 5 / 5s geometry. build_meshes(model) -> {object_name: mesh}, model in ("5", "5s").
# Needs ip5_lib names in the namespace (exec'd after it).
import math

GASKET_IN = 0.93          # gasket / glass boundary, inset from the outline
GLASS_FLAT = 1.42         # where the glass edge round-over ends
Z_GASKET = 7.38
Z_GLASS = 7.60
DISP_DEPTH = 0.15         # LCD below the glass surface
WIN = (3.43, 16.72, W - 3.43, H - 16.72)                      # black window x0,y0,x1,y1 (51.70 x 90.39)
LCD = ((W - 49.87) / 2, (H - 88.52) / 2, (W + 49.87) / 2, (H + 88.52) / 2)
HOME_C = (29.28, H - 9.15)
EAR_C = (29.28, 10.75)
FCAM_C = (29.28, 6.07)
PROX_C = (21.27, 10.75)
HB = 3.56                 # band feature centre height


def build_meshes(model):
    is5 = (model == "5")
    OL = Outline(extra_left_right_y=(10.70, 11.50, 11.60, H - 11.60, H - 11.50, H - 10.70))
    out = {}
    sat = OL.s_at
    L = OL.L
    sTL1 = sat('left', 10.70); sTR0 = sat('right', 10.70); sTR1 = sat('right', 11.60)
    sBR0 = sat('right', H - 11.60); sBR1 = sat('right', H - 10.70)
    sBL0 = sat('left', H - 10.70); sBL1 = sat('left', H - 11.60)
    SEG = {'stripTL': (0.0, sTL1), 'utop': (sTL1, sTR0), 'stripTR': (sTR0, sTR1), 'right': (sTR1, sBR0),
           'stripBR': (sBR0, sBR1), 'ubot': (sBR1, sBL0), 'stripBL': (sBL0, sBL1), 'left': (sBL1, L)}

    def o2(s, inset):
        p, n = OL.at(s); q = p - n * inset
        return (q.x, q.y)

    FRONT = lambda u, v, dp=0.0: M(u, v, Z_GLASS - dp)
    BACK = lambda u, v, dp=0.0: M(W - u, v, dp)            # u = rear-view x (camera on the left)
    FDIR = (0, -1, 0); BDIR = (0, 1, 0)

    def bandmap(side):
        return lambda u, v, dp=0.0: OL.shell(sat(side, u), dp, v)

    def band_axis(side, c, h=HB):
        s = sat(side, c)
        return OL.shell(s, 0.0, h), tuple(OL.normal3(s))

    # ------------------------------------------------------------ band feature specs
    vol_y = (30.93, 41.22)
    mute_y = 19.86
    R_VOLH = 2.40 if is5 else 2.19
    R_VOLB = 2.15
    MUTE = (6.00, 2.52) if is5 else (5.70, 2.22)
    MUTE_LEV_W = 1.45 if is5 else 1.30
    PWR_C = (39.27 + 48.77) / 2
    PWR_G = 0.08 if is5 else 0.06
    BTN_CH = 0.08 if is5 else 0.20
    SIM_C = H - 62.65
    JACK_X = 10.46 if is5 else 10.45
    LIGHT_C = (24.75 + 33.80) / 2
    SCREW_X = (22.89, 35.68)
    GR_ROWS = (2.78, 4.34)
    MIC_X = [17.56 + (i - 2) * 1.56 for i in range(5)]
    SPK_X = [43.36 + (i - 3.5) * 1.56 for i in range(8)]

    holes = {'left': [], 'utop': [], 'right': [], 'ubot': []}    # (side, loop in (coord, h))
    for y in vol_y: holes['left'].append(('left', circle(R_VOLH, 48, y, HB)))
    holes['left'].append(('left', pill(MUTE[0], MUTE[1], 12, mute_y, HB)))
    holes['utop'].append(('top', pill(9.50 + 2 * PWR_G, 2.20 + 2 * PWR_G, 12, PWR_C, HB)))
    holes['right'].append(('right', pill(15.57, 2.30, 12, SIM_C, HB)))
    holes['ubot'].append(('bottom', circle(2.415, 48, JACK_X, HB)))
    holes['ubot'].append(('bottom', pill(9.05, 3.36, 16, LIGHT_C, HB)))
    for x in SCREW_X: holes['ubot'].append(('bottom', circle(0.80, 24, x, HB)))
    for x in MIC_X + SPK_X:
        for hh in GR_ROWS: holes['ubot'].append(('bottom', circle(0.485, 20, x, hh)))

    # ------------------------------------------------------------ shell (body + strips)
    body = MB(['alu', 'chamfer', 'dark', 'grille_mesh', 'mute_orange'])
    strips = MB(['strip', 'seam'])

    def shell_segment(mb, seg, mat_band, mat_ch, hole_list):
        s0, s1 = SEG[seg]
        ss = OL.samples(s0, s1)
        row = lambda inset, z: [OL.shell(s, inset, z) for s in ss]
        mb.loft([row(CH_W, 0.0), row(0.0, Z_RCH)], mat_ch, ('radial',), closed=False)
        mb.loft([row(0.0, Z_FCH), row(CH_W, Z_EDGE)], mat_ch, ('radial',), closed=False)
        mb.loft([row(CH_W, Z_EDGE), row(GASKET_IN + 0.1, Z_EDGE)], mat_band, ('dir', FDIR), closed=False)
        # band: CDT in (s, h)
        outer = [(s, Z_RCH) for s in ss] + [(s, Z_FCH) for s in reversed(ss)]
        hl = []
        for side, loop in hole_list:
            lp = [(sat(side, u), v) for (u, v) in loop]
            if s1 > L and max(p[0] for p in lp) < s0: lp = [(p[0] + L, p[1]) for p in lp]
            hl.append(lp)
        extra = []
        for s in ss[1:-1]:
            n3 = OL.normal3(s)
            if abs(n3.x) < 1e-5 or abs(n3.z) < 1e-5: continue      # flat run: no column needed
            blocked = []
            for lp in hl:
                a = min(p[0] for p in lp) - 0.05; b = max(p[0] for p in lp) + 0.05
                if a <= s <= b: blocked.append((min(p[1] for p in lp) - 0.05, max(p[1] for p in lp) + 0.05))
            blocked.sort()
            z = Z_RCH
            for (b0, b1) in blocked:
                if b0 > z + 1e-4: extra.append(((s, z), (s, b0)))
                z = max(z, b1)
            if z < Z_FCH - 1e-4: extra.append(((s, z), (s, Z_FCH)))
        v2, tris = cdt(outer, hl, extra)
        mb.add([OL.shell(s, 0.0, h) for (s, h) in v2], tris, mat_band, ('radial',))

    for seg in ('utop', 'right', 'ubot', 'left'):
        shell_segment(body, seg, 'alu', 'chamfer', holes.get(seg, []))
    for seg in ('stripTL', 'stripTR', 'stripBR', 'stripBL'):
        shell_segment(strips, seg, 'strip', 'strip', [])

    # back plane: main aluminium
    main = [o2(s, CH_W) for s in OL.samples(*SEG['right'])] + [o2(s, CH_W) for s in OL.samples(*SEG['left'])]
    body.planar(lambda u, v: M(u, v, 0.0), main, [], 'alu', ('dir', BDIR))
    # seams between inlays and the aluminium back (0.10 wide), and the hairline round each inlay
    INL = CH_W + 0.05
    for (ya, yb) in ((11.50, 11.60), (H - 11.60, H - 11.50)):
        quad = [o2(sat('left', ya), CH_W), o2(sat('left', yb), CH_W), o2(sat('right', yb), CH_W), o2(sat('right', ya), CH_W)]
        strips.planar(lambda u, v: M(u, v, 0.0), quad, [], 'seam', ('dir', BDIR))
    top_rng = OL.samples(sat('left', 11.50), sat('right', 11.50))
    bot_rng = OL.samples(sat('right', H - 11.50), sat('left', H - 11.50))
    for rng in (top_rng, bot_rng):
        strips.loft([[M(*o2(s, CH_W), 0.0) for s in rng], [M(*o2(s, INL), 0.0) for s in rng]], 'seam', ('dir', BDIR), closed=False)

    # ------------------------------------------------------------ band holes in the body, and the parts in them
    def stack_band(mb, side, loopf, groups, kind, c, cap=None, h=HB):
        ax, od = band_axis(side, c, h)
        mb.stack(bandmap(side), loopf, groups, kind, ax, od, cap)

    plus_w = 0.085 if is5 else 0.12
    eng_d = 0.05 if is5 else 0.09
    def plus_poly(cx, cy, a=1.2, w=plus_w):
        return [(cx - w, cy - a), (cx + w, cy - a), (cx + w, cy - w), (cx + a, cy - w), (cx + a, cy + w), (cx + w, cy + w),
                (cx + w, cy + a), (cx - w, cy + a), (cx - w, cy + w), (cx - a, cy + w), (cx - a, cy - w), (cx - w, cy - w)]
    def minus_poly(cx, cy, a=1.2, w=plus_w):          # runs across the thickness (along h)
        return [(cx - w, cy - a), (cx + w, cy - a), (cx + w, cy + a), (cx - w, cy + a)]

    def button(side, c, loopf_btn, glyph, protrude, name):
        """raised button with a chamfered rim; glyph = engraved polygon or None."""
        mb = MB(['button', 'button_edge', 'engrave', 'dark'])
        ax, od = band_axis(side, c)
        mp = bandmap(side)
        top = -protrude
        stack_band(mb, side, loopf_btn, [('button', [(0, 0.85), (0, top + BTN_CH)]),
                                         ('button_edge', [(0, top + BTN_CH), (BTN_CH, top)])], 'boss', c)
        mb.planar(lambda u, v: mp(u, v, top), loopf_btn(BTN_CH), [glyph] if glyph else [], 'button', ('dir', od))
        if glyph:
            mb.stack(mp, lambda sh: glyph, [('engrave', [(0, top), (0, top + eng_d)])], 'hole', ax, od, cap='engrave')
        out[name] = (mb, ax)

    for i, y in enumerate(vol_y):
        stack_band(body, 'left', lambda sh, y=y: circle(R_VOLH - sh, 48, y, HB),
                   [('chamfer', [(0, 0), (0.05, 0.05)]), ('dark', [(0.05, 0.05), (0.05, 0.9)])], 'hole', y, cap='dark')
        button('left', y, lambda sh, y=y: circle(R_VOLB - sh, 48, y, HB),
               plus_poly(y, HB) if i == 0 else minus_poly(y, HB), 0.58, 'volume_up' if i == 0 else 'volume_down')

    # mute
    stack_band(body, 'left', lambda sh: pill(MUTE[0] - 2 * sh, MUTE[1] - 2 * sh, 12, mute_y, HB),
               [('chamfer', [(0, 0), (0.04, 0.04)]), ('dark', [(0.04, 0.04), (0.04, 0.75)])], 'hole', mute_y, cap='dark')
    lev_h = HB + (MUTE[1] - MUTE_LEV_W) / 2 - 0.07            # ring position: lever toward the front glass
    ax, od = band_axis('left', mute_y)
    body.fan([bandmap('left')(u, v, 0.70) for (u, v) in pill(MUTE[0] - 0.5, MUTE_LEV_W - 0.1, 8, mute_y, lev_h)],
             'mute_orange', ('dir', od))
    mb = MB(['button', 'button_edge'])
    ch = 0.08 if is5 else 0.15
    lf = lambda sh: pill(5.50 - 2 * sh, MUTE_LEV_W - 2 * sh, 12, mute_y, lev_h)
    ax_l, od_l = band_axis('left', mute_y, lev_h)
    mb.stack(bandmap('left'), lf, [('button', [(0, 0.72), (0, -0.63 + ch)]), ('button_edge', [(0, -0.63 + ch), (ch, -0.63)])],
             'boss', ax_l, od_l, cap='button')
    out['mute_switch'] = (mb, ax_l)

    # power
    stack_band(body, 'top', lambda sh: pill(9.50 + 2 * PWR_G - 2 * sh, 2.20 + 2 * PWR_G - 2 * sh, 12, PWR_C, HB),
               [('chamfer', [(0, 0), (0.04, 0.04)]), ('dark', [(0.04, 0.04), (0.04, 0.9)])], 'hole', PWR_C, cap='dark')
    button('top', PWR_C, lambda sh: pill(9.50 - 2 * sh, 2.20 - 2 * sh, 12, PWR_C, HB), None, 0.58, 'lock_button')

    # SIM tray: outline groove + flush tray with pin hole
    stack_band(body, 'right', lambda sh: pill(15.57 - 2 * sh, 2.30 - 2 * sh, 12, SIM_C, HB),
               [('dark', [(0, 0), (0, 0.5)])], 'hole', SIM_C, cap='dark')
    mb = MB(['alu', 'dark'])
    ax, od = band_axis('right', SIM_C)
    mp = bandmap('right')
    tray = lambda sh: pill(15.57 - 0.09 - 2 * sh, 2.30 - 0.09 - 2 * sh, 12, SIM_C, HB)
    pin_c = SIM_C + 15.57 / 2 - 1.45
    pin = circle(0.40, 20, pin_c, HB)
    mb.stack(mp, tray, [('alu', [(0, 0.5), (0, 0.02)]), ('alu', [(0, 0.02), (0.02, 0.0)])], 'boss', ax, od)
    mb.planar(lambda u, v: mp(u, v, 0.0), tray(0.02), [pin], 'alu', ('dir', od))
    axp, odp = band_axis('right', pin_c)
    mb.stack(mp, lambda sh: circle(0.40 - sh, 20, pin_c, HB), [('alu', [(0, 0), (0.03, 0.03)]), ('dark', [(0.03, 0.03), (0.03, 0.9)])],
             'hole', axp, odp, cap='dark')
    out['sim_tray'] = (mb, ax)

    # audio jack
    jl = lambda sh: circle(2.415 - sh, 48, JACK_X, HB)
    stack_band(body, 'bottom', jl, [('chamfer', [(0, 0), (0.11, 0.11)])], 'hole', JACK_X)
    mb = MB(['jack_liner', 'port_dark', 'port_metal'])
    ax, od = band_axis('bottom', JACK_X)
    mb.stack(bandmap('bottom'), jl, [('jack_liner', [(0.11, 0.11), (0.11, 0.32)]), ('jack_liner', [(0.11, 0.32), (0.55, 0.32)]),
                                     ('jack_liner', [(0.55, 0.32), (0.615, 0.40)]),
                                     ('port_dark', [(0.615, 0.40), (0.615, 1.6)]), ('port_metal', [(0.615, 1.6), (0.67, 1.66), (0.67, 3.0)]),
                                     ('port_dark', [(0.67, 3.0), (0.67, 6.5)])], 'hole', ax, od, cap='port_dark')
    out['audio_jack'] = (mb, ax)

    # Lightning
    ll = lambda sh: pill(9.05 - 2 * sh, 3.36 - 2 * sh, 16, LIGHT_C, HB)
    stack_band(body, 'bottom', ll, [('chamfer', [(0, 0), (0.22, 0.22)])], 'hole', LIGHT_C)
    mb = MB(['port_metal', 'port_inner', 'port_dark', 'contact'])
    ax, od = band_axis('bottom', LIGHT_C)
    mp = bandmap('bottom')
    mb.stack(mp, ll, [('port_metal', [(0.22, 0.22), (0.22, 0.36)]), ('port_metal', [(0.22, 0.36), (0.60, 0.46)]),
                      ('port_inner', [(0.60, 0.46), (0.60, 5.5)])], 'hole', ax, od, cap='port_dark')
    wall_h = HB - (3.36 / 2 - 0.60) + 0.012                       # contacts on the wall toward the back
    for k in range(8):
        cx = LIGHT_C + (k - 3.5) * 0.60
        q = [mp(cx - 0.17, wall_h, 1.7), mp(cx + 0.17, wall_h, 1.7), mp(cx + 0.17, wall_h, 4.3), mp(cx - 0.17, wall_h, 4.3)]
        mb.add(q, [[0, 1, 2, 3]], 'contact', ('dir', FDIR))
    out['lightning_port'] = (mb, ax)

    # screws
    def pentalobe(cx, cy, n=40):
        return [(cx + (0.37 + 0.075 * math.cos(5 * 2 * math.pi * i / n)) * math.cos(2 * math.pi * i / n + 0.3),
                 cy + (0.37 + 0.075 * math.cos(5 * 2 * math.pi * i / n)) * math.sin(2 * math.pi * i / n + 0.3)) for i in range(n)]
    mbs = MB(['screw', 'port_dark'])
    for x in SCREW_X:
        stack_band(body, 'bottom', lambda sh, x=x: circle(0.80 - sh, 24, x, HB),
                   [('chamfer', [(0, 0), (0.06, 0.06)]), ('dark', [(0.06, 0.06), (0.06, 0.14)])], 'hole', x)
        ax, od = band_axis('bottom', x)
        pl = pentalobe(x, HB)
        mbs.planar(lambda u, v: mp(u, v, 0.14), circle(0.74, 24, x, HB), [pl], 'screw', ('dir', od))
        mbs.stack(mp, lambda sh, pl=pl: pl, [('port_dark', [(0, 0.14), (0, 0.45)])], 'hole', ax, od, cap='port_dark')
    out['screws'] = (mbs, band_axis('bottom', LIGHT_C)[0])

    # grilles
    for x in MIC_X + SPK_X:
        for hh in GR_ROWS:
            stack_band(body, 'bottom', lambda sh, x=x, hh=hh: circle(0.485 - sh, 20, x, hh),
                       [('alu', [(0, 0), (0.03, 0.03)]), ('dark', [(0.03, 0.03), (0.03, 0.8)])], 'hole', x, cap='grille_mesh', h=hh)

    out['body'] = (body, (0, 0, 0))
    out['antenna_strips'] = (strips, (0, 0, 0))

    # ------------------------------------------------------------ rear inlays
    CAM = (9.28, 7.35)
    inl_t = MB(['inlay', 'dark', 'grille_mesh', 'seam'])
    inl_b = MB(['inlay'])
    top_outer = [o2(s, INL) for s in top_rng]
    bot_outer = [o2(s, INL) for s in bot_rng]
    bx = lambda p: (W - p[0], p[1])                               # front-view -> rear-view 2D
    rear_holes = []
    if is5:
        rear_holes.append(circle(3.23, 64, *CAM))
        MICR = (14.695, 7.35); FL = (18.73, 7.35)
        rear_holes.append(pill(1.65, 1.02, 10, *MICR))
        rear_holes.append(circle(1.85, 48, *FL))
    else:
        rear_holes.append(circle(3.07, 64, *CAM))
        MICR = (14.74, 7.35); FL = ((17.24 + 19.99) / 2, 7.35)
        rear_holes.append(circle(0.575, 24, *MICR))
        rear_holes.append(pill(5.06, 2.75, 16, *FL, vertical=True))
    inl_t.planar(lambda u, v: BACK(u, v, 0.0), [bx(p) for p in top_outer], rear_holes, 'inlay', ('dir', BDIR))
    inl_b.planar(lambda u, v: M(u, v, 0.0), bot_outer, [], 'inlay', ('dir', BDIR))
    out['inlay_bottom'] = (inl_b, (0, 0, 0))
    camP = BACK(CAM[0], CAM[1], 0.0); micP = BACK(MICR[0], MICR[1], 0.0); flP = BACK(FL[0], FL[1], 0.0)

    cam = MB(['cam_black', 'cam_barrel', 'lens_coat', 'pupil'])
    camg = MB(['lens_glass'])
    if is5:
        cl = lambda sh: circle(3.23 - sh, 64, *CAM)
        inl_t.stack(BACK, cl, [('inlay', [(0, 0), (0, 0.30)]), ('seam', [(0, 0.30), (0.12, 0.30)])], 'hole', camP, BDIR)
        ring = MB(['cam_ring'])
        ring.stack(BACK, cl, [('cam_ring', [(0.10, 0.30), (0.10, -0.04)]), ('cam_ring', [(0.10, -0.04), (0.14, -0.08)]),
                              ('cam_ring', [(0.14, -0.08), (0.19, -0.08)]), ('cam_ring', [(0.19, -0.08), (0.20, -0.074)]),
                              ('cam_ring_step', [(0.20, -0.074), (0.26, -0.074)]), ('cam_ring', [(0.26, -0.074), (0.27, -0.068)]),
                              ('cam_ring_step', [(0.27, -0.068), (0.36, -0.068)])], 'boss', camP, BDIR)
        ring.stack(BACK, cl, [('cam_ring', [(0.36, -0.068), (0.50, 0.03)]), ('cam_ring', [(0.50, 0.03), (0.50, 0.25)])], 'hole', camP, BDIR)
        # flash ring
        fl = lambda sh: circle(1.85 - sh, 48, *FL)
        inl_t.stack(BACK, fl, [('inlay', [(0, 0), (0, 0.30)]), ('seam', [(0, 0.30), (0.12, 0.30)])], 'hole', flP, BDIR)
        ring.stack(BACK, fl, [('cam_ring', [(0.10, 0.30), (0.10, -0.03)]), ('cam_ring', [(0.10, -0.03), (0.13, -0.06)]),
                              ('cam_ring', [(0.13, -0.06), (0.425, -0.06)])], 'boss', flP, BDIR)
        ring.stack(BACK, fl, [('cam_ring', [(0.425, -0.06), (0.475, 0.0)]), ('cam_ring', [(0.475, 0.0), (0.475, 0.25)])], 'hole', flP, BDIR)
        out['camera_ring'] = (ring, camP)
        # cover glass + interior
        camg.stack(BACK, cl, [('lens_glass', [(0.50, 0.04)])], 'hole', camP, BDIR, cap='lens_glass')
        cam.stack(BACK, cl, [('cam_black', [(0.50, 0.12), (0.50, 0.30), (1.55, 0.45)]), ('cam_black', [(1.55, 0.45), (1.55, 0.55)]),
                             ('cam_barrel', [(1.55, 0.55), (1.95, 0.58)]), ('cam_barrel_dark', [(1.95, 0.58), (2.25, 0.62)]),
                             ('cam_barrel_dark', [(2.25, 0.62), (2.30, 0.85)])],
                  'hole', camP, BDIR)
        lens_r, lens_d = 0.93, 0.85
    else:
        cl = lambda sh: circle(3.07 - sh, 64, *CAM)
        inl_t.stack(BACK, cl, [('dark', [(0, 0), (0, 0.25)])], 'hole', camP, BDIR)
        camg.stack(BACK, cl, [('lens_glass', [(0.01, 0.25), (0.01, 0.03)]), ('lens_glass', [(0.01, 0.03), (0.125, 0.0)])],
                   'boss', camP, BDIR)
        camg.fan([BACK(u, v, 0.0) for (u, v) in cl(0.125)], 'lens_glass', ('dir', BDIR))
        cam.stack(BACK, cl, [('cam_black', [(0.01, 0.10), (1.45, 0.10)]), ('cam_barrel', [(1.45, 0.10), (1.60, 0.30)]),
                             ('cam_barrel', [(1.60, 0.30), (1.95, 0.30)]), ('cam_barrel', [(1.95, 0.30), (2.00, 0.65)])],
                  'hole', camP, BDIR)
        lens_r, lens_d = 1.07, 0.65
    # lens dome + pupil
    rings = []
    for k in range(9):
        r = lens_r - (lens_r - 0.38 * lens_r) * k / 8.0
        rings.append([BACK(u, v, lens_d - 0.16 * (1 - (r / lens_r) ** 2)) for (u, v) in circle(r, 48, *CAM)])
    cam.loft(rings, 'lens_coat', ('dir', BDIR))
    cam.fan(rings[-1], 'pupil', ('dir', BDIR))
    out['rear_camera'] = (cam, camP)
    out['camera_glass'] = (camg, camP)

    # rear mic
    if is5:
        inl_t.stack(BACK, lambda sh: pill(1.65 - 2 * sh, 1.02 - 2 * sh, 10, *MICR), [('dark', [(0, 0), (0, 0.22)])], 'hole', micP, BDIR, cap='grille_mesh')
    else:
        inl_t.stack(BACK, lambda sh: circle(0.575 - sh, 24, *MICR), [('inlay', [(0, 0), (0.2, 0.18)]), ('dark', [(0.2, 0.18), (0.2, 0.8)])],
                    'hole', micP, BDIR, cap='dark')
    out['inlay_top'] = (inl_t, (0, 0, 0))

    # flash
    fl_m = MB(['flash_reflector', 'flash_led', 'flash_led_amber'])
    fl_g = MB(['flash_lens'])
    if is5:
        fl = lambda sh: circle(1.85 - sh, 48, *FL)
        # lens with concentric ridges
        prof = []
        for k in range(0, 23):
            r = 1.375 * (1 - k / 23.0)
            prof.append((1.85 - r, 0.02 + 0.035 * (0.5 - 0.5 * math.cos(2 * math.pi * r / 0.275))))
        fl_g.stack(BACK, fl, [('flash_lens', prof)], 'hole', flP, BDIR, cap='flash_lens')
        fl_m.stack(BACK, fl, [('flash_reflector', [(0.475, 0.16), (0.475, 0.25), (1.20, 0.75)])], 'hole', flP, BDIR, cap='flash_diffuser')
        led = rrect(0.70, 0.70, 0.10, 4, *FL)
        fl_m.fan([BACK(u, v, 0.72) for (u, v) in led], 'flash_led', ('dir', BDIR))
    else:
        pl = lambda sh: pill(5.06 - 2 * sh, 2.75 - 2 * sh, 16, *FL, vertical=True)
        inl_t.stack(BACK, pl, [('dark', [(0, 0), (0, 0.30)])], 'hole', flP, BDIR)
        fl_g.stack(BACK, pl, [('flash_lens', [(0.01, 0.0)])], 'hole', flP, BDIR, cap='flash_lens')
        # two Fresnel halves: pale toward the top end, amber toward the bottom
        outer = pl(0.01)
        ymid = FL[1]
        for half, mat in ((-1, 'flash_led'), (1, 'flash_led_amber')):
            cy = ymid + half * (5.06 / 4 - 0.1)
            hp = [p for p in outer if (p[1] - ymid) * half >= -1e-9] + [(FL[0] - 1.365, ymid), (FL[0] + 1.365, ymid)]
            # order the half polygon and close it along the split line
            hp.sort(key=lambda p: math.atan2(p[1] - cy, p[0] - FL[0]))
            pts = []
            step = 0.07
            nx = int(2.8 / step); ny = int(2.7 / step)
            for i in range(nx + 1):
                for j in range(ny + 1):
                    x = FL[0] - 1.4 + i * step + (step / 2 if j % 2 else 0); y = ymid + half * (j * step * 0.866 + 0.03)
                    if pt_in_poly(x, y, hp) and min((Vector((x, y)) - Vector(q)).length for q in hp) > 0.04: pts.append((x, y))
            v2, tris = cdt(hp, [], [], points=pts)
            def dz(u, v, cy=cy):
                r = math.hypot(u - FL[0], v - cy)
                return 0.10 + 0.045 * (0.5 - 0.5 * math.cos(2 * math.pi * r / 0.30)) + 0.05 * (r / 1.4) ** 2
            fl_m.add([BACK(u, v, dz(u, v)) for (u, v) in v2], tris, mat, ('dir', BDIR))
        fl_m.stack(BACK, pl, [('flash_reflector', [(0.01, 0.02), (0.01, 0.30)])], 'hole', flP, BDIR)
    out['flash'] = (fl_m, flP)
    out['flash_lens'] = (fl_g, flP)

    # ------------------------------------------------------------ front: gasket, glass, display
    full = OL.samples(0.0, L)[:-1]
    gk = MB(['gasket'])
    gk.loft([[OL.shell(s, i, z) for s in full] for (i, z) in ((CH_W, Z_EDGE), (0.655, 7.29), (0.72, 7.365), (GASKET_IN, Z_GASKET), (GASKET_IN + 0.08, Z_GASKET))],
            'gasket', ('dir', (0, -1, 0)))
    out['front_gasket'] = (gk, (0, 0, 0))

    fg = MB(['front', 'black_mask'])
    prof = []
    for k in range(0, 9):
        th = (math.pi / 2) * k / 8
        prof.append((GASKET_IN + (GLASS_FLAT - GASKET_IN) * (1 - math.cos(th)), Z_GASKET + (Z_GLASS - Z_GASKET) * math.sin(th)))
    prof.append((GLASS_FLAT + 0.12, Z_GLASS))
    FLAT_IN = GLASS_FLAT + 0.12
    fg.loft([[OL.shell(s, i, z) for s in full] for (i, z) in prof], 'front', ('dir', FDIR))
    win = [(WIN[0], WIN[1]), (WIN[2], WIN[1]), (WIN[2], WIN[3]), (WIN[0], WIN[3])]
    home_l = lambda sh: circle(5.45 - sh, 96, *HOME_C)
    ear_l = lambda sh: pill(10.80 - 2 * sh, 2.30 - 2 * sh, 16, *EAR_C)
    fcam_l = lambda sh: circle(1.05 - sh, 40, *FCAM_C)
    prox_l = lambda sh: circle(0.60 - sh, 32, *PROX_C)
    fg.planar(lambda u, v: FRONT(u, v, 0.0), [o2(s, FLAT_IN) for s in full], [win, home_l(0), ear_l(-0.12), fcam_l(0), prox_l(0)], 'front', ('dir', FDIR))
    homeP = FRONT(HOME_C[0], HOME_C[1], 0.0); earP = FRONT(EAR_C[0], EAR_C[1], 0.0)
    fg.stack(FRONT, home_l, [('black_mask', [(0, 0), (0, 0.9)])], 'hole', homeP, FDIR, cap='black_mask')
    ear_fillet = [(-0.12 + 0.12 * math.sin(k / 6 * math.pi / 2), 0.12 - 0.12 * math.cos(k / 6 * math.pi / 2)) for k in range(7)]
    fg.stack(FRONT, ear_l, [('front', ear_fillet), ('ear_wall', [(0, 0.12), (0, 0.35)])], 'hole', earP, FDIR)
    winc = FRONT(W / 2, H / 2, 0.0)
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

    # earpiece mesh
    ep = MB(['earpiece_mesh'])
    ep.fan([FRONT(u, v, 0.35) for (u, v) in ear_l(0)], 'earpiece_mesh', ('dir', FDIR))
    out['earpiece'] = (ep, earP)

    # front camera + proximity window (flush, under the glass in reality)
    # charcoal disc dished toward a small blue lens (white 5s photo, Apple iPhone 5 render)
    fc = MB(['sensor_black', 'fcam_lens', 'pupil'])
    fcP = FRONT(FCAM_C[0], FCAM_C[1], 0.0)
    fc.stack(FRONT, fcam_l, [('sensor_black', [(0, 0), (0.15, 0.02), (0.40, 0.07), (0.63, 0.10)]),
                             ('fcam_lens', [(0.63, 0.10), (0.78, 0.115), (0.93, 0.12)])], 'hole', fcP, FDIR, cap='pupil')
    out['front_camera'] = (fc, fcP)
    px = MB(['sensor_window'])
    pxP = FRONT(PROX_C[0], PROX_C[1], 0.0)
    px.fan([FRONT(u, v, 0.0) for (u, v) in prox_l(0)], 'sensor_window', ('dir', FDIR))
    out['proximity_sensor'] = (px, pxP)

    # ------------------------------------------------------------ Home button
    hb = MB(['home_face', 'home_glyph', 'home_ring'])
    hl = lambda sh: circle(5.35 - sh, 96, *HOME_C)
    if is5:
        Rb = 5.43   # hole 5.45: hairline 0.02 gap, rim flush with the glass
        hl = lambda sh: circle(Rb - sh, 96, *HOME_C)
        hb.stack(FRONT, hl, [('home_face', [(0, 0.85), (0, 0.035)])], 'boss', homeP, FDIR)
        side = 0.36 * 10.70; stroke = 0.31
        g_out = rrect(side, side, 0.217 * side, 8, *HOME_C)
        g_in = rrect(side - 2 * stroke, side - 2 * stroke, 0.153 * side, 8, *HOME_C)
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
            return 0.25 * (1 - t * t) + (0.006 * ((t - 0.96) / 0.04) ** 2 if t > 0.96 else 0.0)
        mats = []
        for t in tris:
            cx = sum(v2[i][0] for i in t) / 3; cy = sum(v2[i][1] for i in t) / 3
            mats.append('home_glyph' if (pt_in_poly(cx, cy, g_out) and not pt_in_poly(cx, cy, g_in)) else 'home_face')
        # structured rim rings (round-over), then the CDT centre; one smooth patch each, coincident at 0.9 R
        rim = [[FRONT(u, v, sag(u, v)) for (u, v) in circle(Rb * t, 96, *HOME_C)] for t in (1.0, 0.99, 0.98, 0.97, 0.96, 0.94, 0.92, 0.9)]
        hb.loft(rim, 'home_face', ('dir', FDIR))
        hb.add([FRONT(u, v, sag(u, v)) for (u, v) in v2], tris, mats, ('dir', FDIR))
    else:
        hb.stack(FRONT, hl, [('home_ring', [(0, 0.85), (0, 0.05)]), ('home_ring', [(0, 0.05), (0.05, 0.0)]),
                             ('home_ring', [(0.05, 0.0), (0.10, 0.0)])], 'boss', homeP, FDIR)
        hb.stack(FRONT, hl, [('home_ring', [(0.10, 0.0), (0.65, 0.16)])], 'hole', homeP, FDIR)
        hb.fan([FRONT(u, v, 0.16) for (u, v) in hl(0.65)], 'home_face', ('dir', FDIR))
    out['home_button'] = (hb, homeP)
    return out, OL
