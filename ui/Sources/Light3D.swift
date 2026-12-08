import SceneKit

/// Light quality on the 3D stage: the studio environment and the dither.
///
/// Banding: the dark glass and the steel carry wide, shallow gradients (the studio reflection,
/// the key light's falloff) that an 8-bit frame can only show as rings one level apart. Each phone material ends
/// with ±1 level of triangular noise, added in sRGB steps (so it is the same strength in the darks as in the lights)
/// before the frame quantizes it: the rings turn into grain far below what the eye picks up. Done per material, not
/// as a full-screen pass, so the view's multisampling keeps the edges smooth.
enum Light3D {
    static let fragment = """
    #pragma body
    {
        float2 dpx = in.fragmentPosition.xy;
        float3 dq = fract(float3(dpx.xyx) * 0.1031); dq += dot(dq, dq.yzx + 33.33);
        float3 dr = fract(float3(dpx.xyx + 17.17) * 0.1031); dr += dot(dr, dr.yzx + 33.33);
        float dn = fract((dq.x + dq.y) * dq.z) + fract((dr.x + dr.y) * dr.z) - 1.0;   // triangular, -1..1
        float3 dc = max(_output.color.rgb, float3(0.0));
        float3 ds = select(1.055 * pow(dc, float3(1.0 / 2.4)) - 0.055, dc * 12.92, dc <= 0.0031308) + dn / 255.0;
        ds = max(ds, float3(0.0));
        _output.color.rgb = select(pow((ds + 0.055) / 1.055, float3(2.4)), ds / 12.92, ds <= 0.04045);
    }
    """

    /// Adds the dither to every material under `root` but the live screen's (its pixels stay exact); materials that
    /// already have a fragment modifier keep theirs.
    static func dither(_ root: SCNNode) {
        root.enumerateHierarchy { n, _ in
            guard n.name != "display" else { return }
            for m in n.geometry?.materials ?? [] {
                var mods = m.shaderModifiers ?? [:]
                guard mods[.fragment] == nil else { continue }
                mods[.fragment] = fragment
                m.shaderModifiers = mods
            }
        }
    }

    /// Studio environment for the steel and glass reflections: dark floor, bright band above the horizon, two window
    /// lights. 16 bits a channel at 512x256 (it was 8-bit 256x128, whose steps showed in the glass), and the windows
    /// have soft edges, as a real softbox does, so their reflections fall off instead of cutting out.
    static func studio() -> CGImage? {
        let w = 512, h = 256
        guard let ctx = CGContext(data: nil, width: w, height: h, bitsPerComponent: 16, bytesPerRow: 0,
                                  space: CGColorSpace(name: CGColorSpace.sRGB)!,
                                  bitmapInfo: CGImageAlphaInfo.noneSkipLast.rawValue | CGBitmapInfo.byteOrder16Little.rawValue) else { return nil }
        let colors = [CGColor(gray: 0.04, alpha: 1), CGColor(gray: 0.12, alpha: 1), CGColor(gray: 0.9, alpha: 1), CGColor(gray: 0.35, alpha: 1)]
        let grad = CGGradient(colorsSpace: CGColorSpaceCreateDeviceGray(), colors: colors as CFArray, locations: [0, 0.45, 0.62, 1])!
        ctx.drawLinearGradient(grad, start: .zero, end: CGPoint(x: 0, y: h), options: [])   // CG y-up: row h = top of sky
        let s = CGFloat(w) / 256   // the old layout, scaled
        ctx.setShadow(offset: .zero, blur: 10 * s, color: CGColor(gray: 1, alpha: 0.9))
        ctx.setFillColor(CGColor(gray: 1, alpha: 0.9))
        ctx.fill(CGRect(x: 42 * s, y: 82 * s, width: 36 * s, height: 22 * s))
        ctx.fill(CGRect(x: 172 * s, y: 78 * s, width: 22 * s, height: 30 * s))
        return ctx.makeImage()
    }
}
