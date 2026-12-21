import SceneKit
import CoreGraphics

/// One Home button for every 3D model, built at load in place of the model's own mesh (they differed: the 4's dish
/// was 1.3 mm deep, the 2G's sat in a step, the glyphs ranged 0.33-0.38 of the button). Real 2G-5 buttons are a
/// shallow dish: the rim flush with the front glass, the centre ~0.25 mm in, a hairline gap to the hole, the
/// rounded-square glyph printed in light grey. Glyph proportions from the freesvg.org "iPhone Home Button" drawing
/// (user pick, closer than photo measures, which blur the stroke thick): outer side 0.351 of the button, stroke 0.029.
enum HomeButton3D {
    /// Per model, in model space (Blender: Z-up, front -Y, 1 unit = 24 mm): the hole's centre (x, z), the button's
    /// radius (hole less ~0.07 mm, so a dark gap shows) and the front glass height at the hole's edge.
    /// Measured from the usdz (glass hit-tested outward from the old button).
    struct Fit {
        let cx: Float, cz: Float, r: Float, rimY: Float
        /// Outer radius of a thin dark lip over the glass's hole edge, where that edge is ragged (the 3G/3GS hole is
        /// a boolean cut with extra corners; the one at the bottom caught the light as a spot).
        var lip: Float? = nil
    }
    static let fits: [String: Fit] = [
        "iphone2g":  Fit(cx: 0.0069,  cz: -1.9715, r: 0.2188, rimY: -0.2430),   // FrontPanel bevels from -0.2430 to -0.2479
        "iphone3g":  Fit(cx: 0,       cz: -1.9599, r: 0.2320, rimY: -0.2574, lip: 0.2385),   // hole r 0.2363
        "iphone3gs": Fit(cx: 0,       cz: -1.9599, r: 0.2320, rimY: -0.2574, lip: 0.2385),
        "iphone5":   Fit(cx: -0.0014, cz: -2.2289, r: 0.2325, rimY: -0.1589),
        "ipodtouch1g": Fit(cx: 0,     cz: -1.9114, r: 0.2017, rimY: -0.1646),   // build.py
        "ipodtouch2g": Fit(cx: 0,     cz: -1.9283, r: 0.2097, rimY: -0.1751),   // hole r 0.2127 (5.04 mm), build.py
    ]

    static let depth: Float = 0.0104        // 0.25 mm dish
    static let glyphSide: CGFloat = 0.351   // of the button's diameter
    static let glyphStroke: CGFloat = 0.029
    static let glyphCorner: CGFloat = 0.217  // outer corner radius, of the side
    static let glyphInnerCorner: CGFloat = 0.153  // inner corner radius, of the outer side

    /// Replaces `node`'s geometry (keeps the node, so press travel and the "home_button" tap match still work).
    /// `space` is the node the fit's model-space coordinates are in.
    static func apply(_ fit: Fit, to node: SCNNode, in space: SCNNode) {
        node.geometry = geometry(fit, node: node, space: space)
    }

    /// Dish profile at t = ρ/r: parabolic sag to the centre, then a tiny round-over in the outer 4% so the rim
    /// catches a thin highlight, as the real edge does. Returns depth behind the rim (model +Y).
    private static func sag(_ t: Float) -> Float {
        let dish = depth * (1 - t * t)
        let roll: Float = t > 0.96 ? 0.0012 * pow((t - 0.96) / 0.04, 2) : 0   // ≤0.03 mm
        return dish + roll
    }

    static func geometry(_ f: Fit, node: SCNNode, space: SCNNode) -> SCNGeometry {
        let rings = 40, segs = 128
        var pos: [SCNVector3] = [], nrm: [SCNVector3] = [], uv: [CGPoint] = []
        func emit(_ x: Float, _ y: Float, _ z: Float, _ n: SIMD3<Float>, _ u: Float, _ v: Float) {
            pos.append(node.convertPosition(SCNVector3(x, y, z), from: space))
            let ln = node.convertVector(SCNVector3(n.x, n.y, n.z), from: space)
            let l = sqrt(Float(ln.x * ln.x + ln.y * ln.y + ln.z * ln.z))
            nrm.append(SCNVector3(Float(ln.x) / l, Float(ln.y) / l, Float(ln.z) / l))
            uv.append(CGPoint(x: CGFloat(u), y: CGFloat(v)))
        }
        // Face: centre vertex, then rings. Normal from the profile's slope (front is -Y).
        let dt: Float = 1e-3
        for i in 0...rings {
            let t = Float(i) / Float(rings)
            let s = sag(t)
            let slope = (sag(min(t + dt, 1)) - sag(max(t - dt, 0))) / ((min(t + dt, 1) - max(t - dt, 0)) * f.r)   // d(sag)/dρ
            for j in 0..<(i == 0 ? 1 : segs) {
                let a = Float(j) / Float(segs) * 2 * .pi
                let ca = cos(a), sa = sin(a)
                let x = f.cx + t * f.r * ca, z = f.cz + t * f.r * sa
                // Surface y = rimY + sag(ρ): normal ∝ (slope·ca, -1, slope·sa).
                var n = SIMD3<Float>(slope * ca, -1, slope * sa); n /= simd_length(n)
                emit(x, f.rimY + s, z, n, 0.5 + t * ca / 2, 0.5 - t * sa / 2)
            }
        }
        var face: [UInt32] = []
        func ringStart(_ i: Int) -> UInt32 { i == 0 ? 0 : UInt32(1 + (i - 1) * segs) }
        for j in 0..<segs { face += [0, ringStart(1) + UInt32((j + 1) % segs), ringStart(1) + UInt32(j)] }
        for i in 1..<rings {
            let a0 = ringStart(i), a1 = ringStart(i + 1)
            for j in 0..<segs {
                let j1 = UInt32((j + 1) % segs), jj = UInt32(j)
                face += [a0 + jj, a1 + j1, a1 + jj, a0 + jj, a0 + j1, a1 + j1]
            }
        }
        // Wall: from the rim straight back 0.5 mm, so the gap never shows through at an angle.
        let wallTop = UInt32(pos.count)
        for k in 0..<2 {
            let y = f.rimY + sag(1) + (k == 0 ? 0 : 0.02)
            for j in 0..<segs {
                let a = Float(j) / Float(segs) * 2 * .pi
                emit(f.cx + f.r * cos(a), y, f.cz + f.r * sin(a), SIMD3(cos(a), 0, sin(a)), 0, 0)
            }
        }
        var wall: [UInt32] = []
        for j in 0..<segs {
            let a = wallTop + UInt32(j), b = wallTop + UInt32((j + 1) % segs)
            let c = a + UInt32(segs), d = b + UInt32(segs)
            wall += [a, c, b, b, c, d]
        }
        // Seat: a dark flange 0.15 mm behind the rim, out under the glass, so the gap shows it and not whatever the
        // model has back there (the 3G/3GS body has a seam that showed as a spot at the bottom of the gap).
        if let lip = f.lip {   // 12 µm proud of the glass: hides the hole's edge, reads as the gap
            let l0 = UInt32(pos.count)
            for rr in [f.r + 0.0002, lip] {
                for j in 0..<segs {
                    let a = Float(j) / Float(segs) * 2 * .pi
                    emit(f.cx + rr * cos(a), f.rimY - 0.0005, f.cz + rr * sin(a), SIMD3(0, -1, 0), 0, 0)
                }
            }
            for j in 0..<segs {
                let a = l0 + UInt32(j), b = l0 + UInt32((j + 1) % segs)
                let c = a + UInt32(segs), d = b + UInt32(segs)
                wall += [a, c, b, b, c, d]
            }
        }
        let seat = UInt32(pos.count)
        for (k, rr) in [Float(0.98), 1.10].enumerated() {
            _ = k
            for j in 0..<segs {
                let a = Float(j) / Float(segs) * 2 * .pi
                emit(f.cx + rr * f.r * cos(a), f.rimY + 0.006, f.cz + rr * f.r * sin(a), SIMD3(0, -1, 0), 0, 0)
            }
        }
        for j in 0..<segs {
            let a = seat + UInt32(j), b = seat + UInt32((j + 1) % segs)
            let c = a + UInt32(segs), d = b + UInt32(segs)
            wall += [a, c, b, b, c, d]
        }
        // Winding: SceneKit is counter-clockwise front. Check against the normal and flip if the transform mirrors.
        let src = [SCNGeometrySource(vertices: pos), SCNGeometrySource(normals: nrm), SCNGeometrySource(textureCoordinates: uv)]
        let g = SCNGeometry(sources: src, elements: [SCNGeometryElement(indices: orient(face, pos, nrm), primitiveType: .triangles),
                                                    SCNGeometryElement(indices: orient(wall, pos, nrm), primitiveType: .triangles)])
        g.materials = [faceMaterial(), wallMaterial()]
        return g
    }

    /// Flips every triangle whose winding disagrees with its vertex normals (keeps it right under any node transform).
    private static func orient(_ idx: [UInt32], _ p: [SCNVector3], _ n: [SCNVector3]) -> [UInt32] {
        var out = idx
        for t in stride(from: 0, to: idx.count, by: 3) {
            let a = p[Int(idx[t])], b = p[Int(idx[t + 1])], c = p[Int(idx[t + 2])]
            let e1 = SIMD3<Float>(Float(b.x - a.x), Float(b.y - a.y), Float(b.z - a.z))
            let e2 = SIMD3<Float>(Float(c.x - a.x), Float(c.y - a.y), Float(c.z - a.z))
            let fn = simd_cross(e1, e2)
            let na = n[Int(idx[t])]
            if simd_dot(fn, SIMD3(Float(na.x), Float(na.y), Float(na.z))) < 0 { out.swapAt(t + 1, t + 2) }
        }
        return out
    }

    /// Glossy black plastic, a touch less smooth than the glass, with the glyph printed in grey.
    private static func faceMaterial() -> SCNMaterial {
        let m = SCNMaterial()
        m.lightingModel = .physicallyBased
        m.diffuse.contents = glyphImage
        m.diffuse.mipFilter = .linear
        m.diffuse.minificationFilter = .linear
        m.diffuse.magnificationFilter = .linear
        m.diffuse.wrapS = .clamp; m.diffuse.wrapT = .clamp
        m.metalness.contents = 0.0
        m.roughness.contents = 0.12
        return m
    }

    private static func wallMaterial() -> SCNMaterial {
        let m = SCNMaterial()
        m.lightingModel = .physicallyBased
        m.diffuse.contents = CGColor(gray: 0.01, alpha: 1)
        m.metalness.contents = 0.0
        m.roughness.contents = 0.5
        return m
    }

    /// Black disc texture with the rounded-square glyph outline, centred (texture spans the button's diameter).
    static let glyphImage: CGImage? = {
        let n = 1024
        guard let ctx = CGContext(data: nil, width: n, height: n, bitsPerComponent: 8, bytesPerRow: 0,
                                  space: CGColorSpace(name: CGColorSpace.sRGB)!,
                                  bitmapInfo: CGImageAlphaInfo.noneSkipLast.rawValue) else { return nil }
        let S = CGFloat(n)
        ctx.setFillColor(CGColor(gray: 0.02, alpha: 1))
        ctx.fill(CGRect(x: 0, y: 0, width: S, height: S))
        let side = glyphSide * S, stroke = glyphStroke * S
        let outer = CGRect(x: (S - side) / 2, y: (S - side) / 2, width: side, height: side)
        let inner = outer.insetBy(dx: stroke, dy: stroke)
        let ro = glyphCorner * side, ri = glyphInnerCorner * side
        let path = CGMutablePath()
        path.addRoundedRect(in: outer, cornerWidth: ro, cornerHeight: ro)
        path.addRoundedRect(in: inner, cornerWidth: ri, cornerHeight: ri)
        ctx.addPath(path)
        ctx.setFillColor(CGColor(gray: 0.78, alpha: 1))
        ctx.setShouldAntialias(true)
        ctx.fillPath(using: .evenOdd)
        return ctx.makeImage()
    }()
}
