import SceneKit

/// Normal fixes for the imported phone meshes, applied at load.
///
/// USD imports keep per-corner normals: each element holds an index per source for every corner ([point, normal,
/// uv] for the usual three sources), so the sources' counts differ. Both fixes unroll the mesh to one vertex per
/// corner and rewrite the normals; everything else is copied byte for byte.
enum MeshFix3D {
    /// Flat front glass. The 2G's FrontPanel has flat front triangles whose corner normals lean 10-20° (smoothed
    /// into the bevels round it): matte, that never showed; as reflective glass it drew streaks and an X across the
    /// bezel. Every triangle lying flat in the front plane gets the plane's normal; bevels, the Home hole's
    /// countersink and the sides keep theirs. `space` is model space (front -Y).
    static func flatFront(_ node: SCNNode, in space: SCNNode) -> SCNGeometry? {
        guard let m = Unrolled(node) else { return node.geometry }
        let P = m.positions.map { p -> SIMD3<Float> in
            let w = node.convertPosition(SCNVector3(p.x, p.y, p.z), to: space); return SIMD3(Float(w.x), Float(w.y), Float(w.z))
        }
        let front = P.min(by: { $0.y < $1.y })?.y ?? 0
        let fv = node.convertVector(SCNVector3(0, -1, 0), from: space)
        let flat = simd_normalize(SIMD3<Float>(Float(fv.x), Float(fv.y), Float(fv.z)))
        var changed = 0
        let out = m.normals { el, t in
            let p = (0..<3).map { P[m.corners[el][t + $0][m.pi]] }
            guard p.allSatisfy({ $0.y < front + 0.002 }) else { return nil }
            let fn = simd_cross(p[1] - p[0], p[2] - p[0])
            guard simd_length(fn) > 0, abs(simd_normalize(fn).y) > 0.9994 else { return nil }   // within 2° of flat
            for c in 0..<3 where simd_dot(simd_normalize(m.normal(el, t + c)), flat) < 0.9994 { changed += 1 }
            return [flat, flat, flat]
        }
        return changed > 0 ? out : node.geometry
    }

    /// Angle-based smooth normals ("auto smooth"): each corner averages the faces round its point that turn less
    /// than `degrees` from its own face, so hard edges stay hard and boolean cuts don't pull the shading. The 2G's
    /// aluminium back (Body_Back) had light nicks at the corners of the side button cut-outs.
    static func autoSmooth(_ node: SCNNode, degrees: Float = 35) -> SCNGeometry? {
        guard let m = Unrolled(node) else { return node.geometry }
        let cosLimit = cos(degrees * .pi / 180)
        // Weld by position (the importer may split a point per normal), then gather area-weighted face normals.
        func key(_ p: SIMD3<Float>) -> SIMD3<Int32> { SIMD3(Int32((p.x * 1e5).rounded()), Int32((p.y * 1e5).rounded()), Int32((p.z * 1e5).rounded())) }
        var faces: [SIMD3<Int32>: [SIMD3<Float>]] = [:]          // point -> area-weighted face normals round it
        var faceN: [[SIMD3<Float>]] = []                          // element -> per-triangle area-weighted normal
        for (el, cs) in m.corners.enumerated() {
            var fn: [SIMD3<Float>] = []
            for t in stride(from: 0, to: cs.count, by: 3) {
                let p = (0..<3).map { m.positions[cs[t + $0][m.pi]] }
                let n = simd_cross(p[1] - p[0], p[2] - p[0]) / 2   // length = area
                fn.append(n)
                if simd_length(n) > 0 { for q in p { faces[key(q), default: []].append(n) } }
            }
            faceN.append(fn)
        }
        return m.normals { el, t in
            let own = faceN[el][t / 3]
            guard simd_length(own) > 0 else { return nil }
            let on = simd_normalize(own)
            return (0..<3).map { c in
                let p = m.positions[m.corners[el][t + c][m.pi]]
                var sum = SIMD3<Float>(0, 0, 0)
                for f in faces[key(p)] ?? [] where simd_dot(simd_normalize(f), on) >= cosLimit { sum += f }
                let l = simd_length(sum)
                return l > 0 ? sum / l : on
            }
        }
    }
}

/// A mesh read as corners: per element, per corner, an index into each source.
private struct Unrolled {
    let g: SCNGeometry
    let srcs: [SCNGeometrySource]
    let pi: Int, ni: Int
    let corners: [[[Int]]]
    let positions: [SIMD3<Float>]

    init?(_ node: SCNNode) {
        guard let g = node.geometry, let ps = g.sources(for: .vertex).first,
              let ni = g.sources.firstIndex(where: { $0.semantic == .normal }),
              ps.usesFloatComponents, ps.bytesPerComponent == 4, ps.componentsPerVector >= 3,
              g.sources[ni].usesFloatComponents, g.sources[ni].bytesPerComponent == 4, g.sources[ni].componentsPerVector == 3,
              g.elements.allSatisfy({ $0.primitiveType == .triangles && $0.bytesPerIndex == 4 }) else { return nil }
        let srcs = g.sources
        var corners: [[[Int]]] = []
        for e in g.elements {
            let n = e.primitiveCount * 3
            guard n > 0, e.data.count % (n * 4) == 0 else { return nil }
            let ch = e.data.count / (n * 4)
            guard ch == 1 || ch == srcs.count else { return nil }
            corners.append(e.data.withUnsafeBytes { b in
                (0..<n).map { c in (0..<srcs.count).map { k in Int(b.loadUnaligned(fromByteOffset: (c * ch + (ch == 1 ? 0 : k)) * 4, as: UInt32.self)) } }
            })
        }
        for (k, s) in srcs.enumerated() { for el in corners { for c in el where c[k] >= s.vectorCount { return nil } } }
        self.g = g; self.srcs = srcs; self.ni = ni; self.corners = corners
        self.pi = srcs.firstIndex(where: { $0 === ps })!
        self.positions = (0..<ps.vectorCount).map { Self.vec(ps, $0) }
    }

    static func vec(_ s: SCNGeometrySource, _ i: Int) -> SIMD3<Float> {
        s.data.withUnsafeBytes { b in
            let o = s.dataOffset + i * s.dataStride
            return SIMD3(b.loadUnaligned(fromByteOffset: o, as: Float.self), b.loadUnaligned(fromByteOffset: o + 4, as: Float.self),
                         b.loadUnaligned(fromByteOffset: o + 8, as: Float.self))
        }
    }
    func normal(_ el: Int, _ c: Int) -> SIMD3<Float> { Self.vec(srcs[ni], corners[el][c][ni]) }

    /// The unrolled geometry, with each triangle's three corner normals from `f` (nil keeps the originals).
    func normals(_ f: (_ element: Int, _ firstCorner: Int) -> [SIMD3<Float>]?) -> SCNGeometry {
        var N: [[SIMD3<Float>]] = []
        for (el, cs) in corners.enumerated() {
            var n: [SIMD3<Float>] = []
            for t in stride(from: 0, to: cs.count, by: 3) { n += f(el, t) ?? (0..<3).map { normal(el, t + $0) } }
            N.append(n)
        }
        let total = corners.reduce(0) { $0 + $1.count }
        var out: [SCNGeometrySource] = []
        for (k, s) in srcs.enumerated() {
            if k == ni { out.append(SCNGeometrySource(normals: N.flatMap { $0 }.map { SCNVector3($0.x, $0.y, $0.z) })); continue }
            let size = s.componentsPerVector * s.bytesPerComponent
            var d = Data(count: total * size)
            d.withUnsafeMutableBytes { dst in
                s.data.withUnsafeBytes { src in
                    var o = 0
                    for el in corners { for c in el {
                        dst.baseAddress!.advanced(by: o).copyMemory(from: src.baseAddress!.advanced(by: s.dataOffset + c[k] * s.dataStride), byteCount: size)
                        o += size
                    } }
                }
            }
            out.append(SCNGeometrySource(data: d, semantic: s.semantic, vectorCount: total, usesFloatComponents: s.usesFloatComponents,
                                         componentsPerVector: s.componentsPerVector, bytesPerComponent: s.bytesPerComponent,
                                         dataOffset: 0, dataStride: size))
        }
        var start: UInt32 = 0
        let elements = corners.map { el -> SCNGeometryElement in
            let idx = (0..<UInt32(el.count)).map { start + $0 }
            start += UInt32(el.count)
            return SCNGeometryElement(indices: idx, primitiveType: .triangles)
        }
        let r = SCNGeometry(sources: out, elements: elements)
        r.materials = g.materials
        return r
    }
}
