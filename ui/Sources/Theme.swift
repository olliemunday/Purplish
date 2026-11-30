import SwiftUI

// iOS 6 Settings look: pinstripe background, grouped tables, glossy blue bar, Helvetica.
enum Theme {
    static let navTop = Color(red: 0.66, green: 0.73, blue: 0.82)
    static let navBottom = Color(red: 0.43, green: 0.54, blue: 0.69)
    static let navBorder = Color(red: 0.22, green: 0.30, blue: 0.42)
    static let link = Color(red: 0.22, green: 0.33, blue: 0.53)
    static let headerText = Color(red: 0.30, green: 0.34, blue: 0.42)
    static let selTop = Color(red: 0.20, green: 0.52, blue: 0.96)
    static let selBottom = Color(red: 0.00, green: 0.35, blue: 0.85)
}

func hv(_ size: CGFloat, bold: Bool = false) -> Font {
    .custom(bold ? "Helvetica-Bold" : "Helvetica", size: size)
}

struct Pinstripe: View {
    var body: some View {
        Canvas { ctx, size in
            // iWebKit body: 7pt period, 71% #c5ccd4 then #cbd2d8.
            ctx.fill(Path(CGRect(origin: .zero, size: size)), with: .color(Color(hex: 0xc5ccd4)))
            var x: CGFloat = 0
            while x < size.width {
                ctx.fill(Path(CGRect(x: x + 5, y: 0, width: 2, height: size.height)), with: .color(Color(hex: 0xcbd2d8)))
                x += 7
            }
        }
        .ignoresSafeArea()
    }
}

struct GlossShape: Shape {
    func path(in r: CGRect) -> Path {
        var p = Path()
        p.move(to: CGPoint(x: r.minX, y: r.minY))
        p.addLine(to: CGPoint(x: r.maxX, y: r.minY))
        p.addLine(to: CGPoint(x: r.maxX, y: r.height * 0.42))
        p.addQuadCurve(to: CGPoint(x: r.minX, y: r.height * 0.42), control: CGPoint(x: r.midX, y: r.height * 0.66))
        p.closeSubpath()
        return p
    }
}

extension Color {
    init(hex: UInt32) {
        self.init(red: Double((hex >> 16) & 0xff) / 255, green: Double((hex >> 8) & 0xff) / 255, blue: Double(hex & 0xff) / 255)
    }
}

/// Classic grey status bar (UIStatusBarStyleDefault), drawn behind the system status bar.
struct StatusBarBackground: View {
    var body: some View {
        LinearGradient(stops: [
            .init(color: Color(hex: 0xe1e1e1), location: 0),
            .init(color: Color(hex: 0xc4c4c4), location: 0.5),
            .init(color: Color(hex: 0xa7a7a7), location: 1)],
            startPoint: .top, endPoint: .bottom)
        .overlay(Rectangle().fill(Color(hex: 0x4a4a4a)).frame(height: 1), alignment: .bottom)
    }
}
