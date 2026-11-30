// Draws the Purplish icon: the iPhone Home button's rounded-square glyph on a purple gradient.
//   swift art/make-icon.swift
// Writes apprt/ios/Assets.xcassets/AppIcon.appiconset/icon-1024.png (full bleed, opaque: iOS masks it)
// and art/icon-512.png (rounded corners, transparent outside: for the README).
// art/icon.svg is the same drawing by hand; keep the numbers in step.
import CoreGraphics
import Foundation
import ImageIO
import UniformTypeIdentifiers

let top = (0.66, 0.42, 1.00)      // #A86BFF
let bottom = (0.29, 0.11, 0.62)   // #4A1C9E
let glyphSide = 0.42              // of the icon side
let glyphRadius = 0.24            // of the glyph side (HomeButton: 0.085 / 0.355)
let glyphStroke = 0.12            // of the glyph side

func draw(_ ctx: CGContext, side s: CGFloat, rounded: Bool) {
    let rgb = CGColorSpace(name: CGColorSpace.sRGB)!
    let rect = CGRect(x: 0, y: 0, width: s, height: s)
    if rounded {   // iOS-like corner, 22.37% of the side
        ctx.addPath(CGPath(roundedRect: rect, cornerWidth: s * 0.2237, cornerHeight: s * 0.2237, transform: nil))
        ctx.clip()
    }
    // CG origin is bottom left: gradient runs bottom -> top
    let g = CGGradient(colorsSpace: rgb, colors: [
        CGColor(srgbRed: bottom.0, green: bottom.1, blue: bottom.2, alpha: 1),
        CGColor(srgbRed: top.0, green: top.1, blue: top.2, alpha: 1)] as CFArray, locations: [0, 1])!
    ctx.drawLinearGradient(g, start: CGPoint(x: s * 0.7, y: 0), end: CGPoint(x: s * 0.3, y: s),
                           options: [.drawsBeforeStartLocation, .drawsAfterEndLocation])
    // soft light at the top left
    let glow = CGGradient(colorsSpace: rgb, colors: [
        CGColor(srgbRed: 1, green: 1, blue: 1, alpha: 0.22),
        CGColor(srgbRed: 1, green: 1, blue: 1, alpha: 0)] as CFArray, locations: [0, 1])!
    ctx.drawRadialGradient(glow, startCenter: CGPoint(x: s * 0.25, y: s * 0.85), startRadius: 0,
                           endCenter: CGPoint(x: s * 0.25, y: s * 0.85), endRadius: s * 0.75, options: [])
    // glyph
    let gs = s * glyphSide, lw = gs * glyphStroke
    let gr = CGRect(x: (s - gs) / 2, y: (s - gs) / 2, width: gs, height: gs).insetBy(dx: lw / 2, dy: lw / 2)
    let path = CGPath(roundedRect: gr, cornerWidth: gs * glyphRadius - lw / 2, cornerHeight: gs * glyphRadius - lw / 2,
                      transform: nil)
    ctx.setShadow(offset: CGSize(width: 0, height: -s * 0.008), blur: s * 0.03,
                  color: CGColor(srgbRed: 0.12, green: 0.02, blue: 0.30, alpha: 0.45))
    ctx.addPath(path)
    ctx.setLineWidth(lw)
    ctx.setStrokeColor(CGColor(srgbRed: 1, green: 1, blue: 1, alpha: 1))
    ctx.strokePath()
}

func write(_ path: String, side: Int, rounded: Bool) {
    let ctx = CGContext(data: nil, width: side, height: side, bitsPerComponent: 8, bytesPerRow: 0,
                        space: CGColorSpace(name: CGColorSpace.sRGB)!,
                        bitmapInfo: rounded ? CGImageAlphaInfo.premultipliedLast.rawValue
                                            : CGImageAlphaInfo.noneSkipLast.rawValue)!
    draw(ctx, side: CGFloat(side), rounded: rounded)
    let url = URL(fileURLWithPath: path)
    try? FileManager.default.createDirectory(at: url.deletingLastPathComponent(), withIntermediateDirectories: true)
    let dst = CGImageDestinationCreateWithURL(url as CFURL, UTType.png.identifier as CFString, 1, nil)!
    CGImageDestinationAddImage(dst, ctx.makeImage()!, nil)
    guard CGImageDestinationFinalize(dst) else { fatalError("write \(path)") }
    print(path)
}

let root = URL(fileURLWithPath: #filePath).deletingLastPathComponent().deletingLastPathComponent().path
write("\(root)/apprt/ios/Assets.xcassets/AppIcon.appiconset/icon-1024.png", side: 1024, rounded: false)
write("\(root)/art/icon-512.png", side: 512, rounded: true)
