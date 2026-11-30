import SwiftUI

// MARK: Navigation bar

struct NavBar<Left: View, Right: View>: View {
    let title: String
    @ViewBuilder var left: Left
    @ViewBuilder var right: Right

    var body: some View {
        ZStack {
            Text(title).font(hv(20, bold: true)).foregroundColor(.white)
                .shadow(color: .black.opacity(0.5), radius: 0, y: -1)
            HStack { left; Spacer(); right }.padding(.horizontal, 6)
        }
        .frame(height: 44)
        .frame(maxWidth: .infinity)
        .background(
            // iWebKit #topbar: glossy split at 50/51%.
            LinearGradient(stops: [
                .init(color: Color(hex: 0xcdd5df), location: 0),
                .init(color: Color(hex: 0xb0bccd), location: 0.03),
                .init(color: Color(hex: 0x889bb3), location: 0.50),
                .init(color: Color(hex: 0x8195af), location: 0.51),
                .init(color: Color(hex: 0x6d84a2), location: 0.97),
                .init(color: Color(hex: 0x2d3642), location: 1)],
                startPoint: .top, endPoint: .bottom)
        )
        .shadow(color: .black.opacity(0.35), radius: 2, y: 1)
        .zIndex(1)
    }
}

struct BarButton: View {
    let title: String
    var back = false
    var action: () -> Void
    var body: some View {
        Button(action: action) {
            Text(title).font(hv(12, bold: true)).foregroundColor(.white)
                .shadow(color: .black.opacity(0.5), radius: 0, y: -1)
                .lineLimit(1)
                .padding(.leading, back ? 14 : 9).padding(.trailing, 9)
                .frame(height: 30)
                .background(shape.fill(LinearGradient(colors: [Color(red: 0.50, green: 0.60, blue: 0.75), Color(red: 0.30, green: 0.42, blue: 0.60)], startPoint: .top, endPoint: .bottom)))
                .overlay(shape.stroke(Color(red: 0.18, green: 0.26, blue: 0.40), lineWidth: 1))
        }
        .buttonStyle(.plain)
    }
    var shape: AnyShape { back ? AnyShape(BackShape()) : AnyShape(RoundedRectangle(cornerRadius: 5)) }
}

struct BackShape: Shape {
    func path(in r: CGRect) -> Path {
        var p = Path()
        let t: CGFloat = 10
        p.move(to: CGPoint(x: r.minX, y: r.midY))
        p.addLine(to: CGPoint(x: r.minX + t, y: r.minY))
        p.addLine(to: CGPoint(x: r.maxX - 5, y: r.minY))
        p.addQuadCurve(to: CGPoint(x: r.maxX, y: r.minY + 5), control: CGPoint(x: r.maxX, y: r.minY))
        p.addLine(to: CGPoint(x: r.maxX, y: r.maxY - 5))
        p.addQuadCurve(to: CGPoint(x: r.maxX - 5, y: r.maxY), control: CGPoint(x: r.maxX, y: r.maxY))
        p.addLine(to: CGPoint(x: r.minX + t, y: r.maxY))
        p.closeSubpath()
        return p
    }
}

// MARK: Switch

/// iOS 5/6 UISwitch (79x27): recessed track, blue ON / grey OFF halves that slide
/// with a convex grey knob. Tap or drag.
struct IOS6Switch: View {
    @Binding var on: Bool
    @State private var drag: CGFloat? = nil   // knob travel while dragging, 0...52

    private let w: CGFloat = 79, h: CGFloat = 27
    private var travel: CGFloat { w - h }     // 52
    private var pos: CGFloat { drag ?? (on ? travel : 0) }

    var body: some View {
        ZStack(alignment: .leading) {
            // Sliding strip: [ON half][knob gap][OFF half], window shows 79pt of it.
            HStack(spacing: 0) {
                ZStack {
                    LinearGradient(stops: [
                        .init(color: Color(red: 0.00, green: 0.31, blue: 0.76), location: 0),
                        .init(color: Color(red: 0.11, green: 0.47, blue: 0.93), location: 0.5),
                        .init(color: Color(red: 0.30, green: 0.62, blue: 0.99), location: 1)],
                        startPoint: .top, endPoint: .bottom)
                    Text("ON").font(hv(16, bold: true)).foregroundColor(.white)
                        .shadow(color: .black.opacity(0.45), radius: 0, y: -1)
                        .offset(x: -(h / 4) + 0.5)
                }
                .frame(width: travel + h / 2)
                ZStack {
                    LinearGradient(colors: [Color(white: 0.80), Color(white: 0.93), Color(white: 0.99)],
                                   startPoint: .top, endPoint: .bottom)
                    Text("OFF").font(hv(16, bold: true)).foregroundColor(Color(white: 0.48))
                        .shadow(color: .white.opacity(0.9), radius: 0, y: 1)
                        .offset(x: h / 4 - 0.5)
                }
                .frame(width: travel + h / 2)
            }
            .frame(width: 2 * travel + h, height: h)
            .offset(x: pos - travel)

            // Recessed look: dark inner shadow along the top edge.
            Capsule()
                .fill(LinearGradient(stops: [
                    .init(color: .black.opacity(0.35), location: 0),
                    .init(color: .black.opacity(0.0), location: 0.3)],
                    startPoint: .top, endPoint: .bottom))
                .allowsHitTesting(false)

            // Knob
            Circle()
                .fill(LinearGradient(colors: [Color(white: 0.78), Color(white: 0.92), Color(white: 0.99)],
                                     startPoint: .top, endPoint: .bottom))
                .overlay(Circle().strokeBorder(Color(white: 0.52), lineWidth: 1))
                .overlay(Circle().inset(by: 1.5).stroke(.white.opacity(0.7), lineWidth: 1).mask(
                    LinearGradient(colors: [.clear, .white], startPoint: .top, endPoint: .bottom)))
                .frame(width: h + 1, height: h + 1)
                .shadow(color: .black.opacity(0.35), radius: 1, x: 0, y: 1)
                .offset(x: pos - 0.5)
        }
        .frame(width: w, height: h, alignment: .leading)
        .clipShape(Capsule())
        .overlay(Capsule().strokeBorder(LinearGradient(colors: [.black.opacity(0.55), .black.opacity(0.3)],
                                                       startPoint: .top, endPoint: .bottom), lineWidth: 1))
        .contentShape(Capsule())
        .gesture(DragGesture(minimumDistance: 0)
            .onChanged { v in
                if abs(v.translation.width) > 2 {
                    drag = min(max(0, (on ? travel : 0) + v.translation.width), travel)
                }
            }
            .onEnded { _ in
                withAnimation(.easeOut(duration: 0.15)) {
                    if let d = drag { on = d > travel / 2 } else { on.toggle() }
                    drag = nil
                }
            })
    }
}

// MARK: Grouped table

struct Section6<Content: View>: View {
    var header: String? = nil
    var footer: String? = nil
    var busy = false   // spinner after the header, like Wi-Fi's "Choose a Network…"
    @ViewBuilder var content: Content

    var body: some View {
        VStack(alignment: .leading, spacing: 0) {
            if let header {
                HStack(spacing: 8) {
                    Text(header).font(hv(17, bold: true)).foregroundColor(Theme.headerText)
                        .shadow(color: .white.opacity(0.9), radius: 0, y: 1)
                    if busy { Spinner6(size: 18, color: Theme.headerText) }
                }
                .frame(height: 20)
                .padding(.leading, 20).padding(.bottom, 7)
            }
            VStack(spacing: 0) { content }
                .background(Color.white)
                .clipShape(RoundedRectangle(cornerRadius: 8))
                .overlay(RoundedRectangle(cornerRadius: 8).stroke(Color(white: 0.67), lineWidth: 1))
                .padding(.horizontal, 9)
            if let footer {
                Text(footer).font(hv(15)).foregroundColor(Theme.headerText)
                    .shadow(color: .white.opacity(0.9), radius: 0, y: 1)
                    .multilineTextAlignment(.center)
                    .frame(maxWidth: .infinity)
                    .padding(.horizontal, 24).padding(.top, 8)
            }
        }
        .padding(.top, 17)
    }
}

private struct RowPressedKey: EnvironmentKey { static let defaultValue = false }
extension EnvironmentValues {
    fileprivate var rowPressed: Bool { get { self[RowPressedKey.self] } set { self[RowPressedKey.self] = newValue } }
}
private struct RowButtonStyle: ButtonStyle {
    func makeBody(configuration: Configuration) -> some View {
        configuration.label.environment(\.rowPressed, configuration.isPressed)
    }
}

private struct RowContent<T: View>: View {
    let title: String
    let symbol: String?
    let color: Color?
    let app: AppDef?
    let value: String?
    let chevron: Bool
    let check: Bool
    let last: Bool
    let destructive: Bool
    let centered: Bool
    let trailing: T
    @Environment(\.rowPressed) private var pressed

    var body: some View {
        VStack(spacing: 0) {
            HStack(spacing: 10) {
                if let symbol, let color {
                    ZStack {
                        RoundedRectangle(cornerRadius: 6).fill(LinearGradient(colors: [color.opacity(0.75), color], startPoint: .top, endPoint: .bottom))
                        Image(systemName: symbol).font(.system(size: 15, weight: .semibold)).foregroundColor(.white)
                        GlossShape().fill(.white.opacity(0.25)).clipShape(RoundedRectangle(cornerRadius: 6))
                    }
                    .overlay(RoundedRectangle(cornerRadius: 6).stroke(.black.opacity(0.3), lineWidth: 0.5))
                    .frame(width: 29, height: 29)
                }
                if let app { AppIconView(app: app, size: 29) }
                if centered { Spacer() }
                Text(title).font(hv(17, bold: !centered || true))
                    .foregroundColor(pressed ? .white : (destructive ? Color(red: 0.75, green: 0.1, blue: 0.1) : .black))
                Spacer()
                if let value { Text(value).font(hv(17)).foregroundColor(pressed ? .white : Theme.link).lineLimit(1) }
                trailing
                if check { Image(systemName: "checkmark").font(.system(size: 15, weight: .bold)).foregroundColor(Theme.link) }
                if chevron { Image(systemName: "chevron.right").font(.system(size: 13, weight: .bold)).foregroundColor(pressed ? .white : Color(white: 0.55)) }
            }
            .padding(.horizontal, 10)
            .frame(height: 44)
            .background(pressed ? AnyView(LinearGradient(colors: [Theme.selTop, Theme.selBottom], startPoint: .top, endPoint: .bottom)) : AnyView(Color.clear))
            if !last { Rectangle().fill(Color(white: 0.85)).frame(height: 1) }
        }
        .contentShape(Rectangle())
    }
}

struct Row6<Trailing: View>: View {
    let title: String
    var symbol: String? = nil
    var color: Color? = nil
    var app: AppDef? = nil
    var value: String? = nil
    var chevron = false
    var check = false
    var last = false
    var destructive = false
    var centered = false
    var action: (() -> Void)? = nil
    let trailing: Trailing

    init(_ title: String, symbol: String? = nil, color: Color? = nil, app: AppDef? = nil, value: String? = nil,
         chevron: Bool = false, check: Bool = false, last: Bool = false, destructive: Bool = false, centered: Bool = false,
         action: (() -> Void)? = nil, @ViewBuilder trailing: () -> Trailing) {
        self.title = title; self.symbol = symbol; self.color = color; self.app = app; self.value = value
        self.chevron = chevron; self.check = check; self.last = last; self.destructive = destructive
        self.centered = centered; self.action = action; self.trailing = trailing()
    }

    var body: some View {
        let content = RowContent(title: title, symbol: symbol, color: color, app: app, value: value, chevron: chevron,
                                 check: check, last: last, destructive: destructive, centered: centered, trailing: trailing)
        if let action {
            Button(action: action) { content }.buttonStyle(RowButtonStyle())
        } else {
            content
        }
    }
}

extension Row6 where Trailing == EmptyView {
    init(_ title: String, symbol: String? = nil, color: Color? = nil, app: AppDef? = nil, value: String? = nil,
         chevron: Bool = false, check: Bool = false, last: Bool = false, destructive: Bool = false, centered: Bool = false,
         action: (() -> Void)? = nil) {
        self.init(title, symbol: symbol, color: color, app: app, value: value, chevron: chevron, check: check, last: last,
                  destructive: destructive, centered: centered, action: action) { EmptyView() }
    }
}

// MARK: Big glossy button

struct BigButton: View {
    enum Style { case green, red, gray }
    let title: String
    var style: Style = .gray
    var action: () -> Void

    var body: some View {
        Button(action: action) {
            Text(title).font(hv(18, bold: true))
                .foregroundColor(style == .gray ? Color(white: 0.2) : .white)
                .shadow(color: style == .gray ? .white.opacity(0.8) : .black.opacity(0.5), radius: 0, y: style == .gray ? 1 : -1)
                .frame(maxWidth: .infinity).frame(height: 46)
                .background(RoundedRectangle(cornerRadius: 9).fill(LinearGradient(colors: colors, startPoint: .top, endPoint: .bottom)))
                .overlay(GlossShape().fill(.white.opacity(style == .gray ? 0.45 : 0.22)).clipShape(RoundedRectangle(cornerRadius: 9)).padding(1))
                .overlay(RoundedRectangle(cornerRadius: 9).stroke(.black.opacity(0.55), lineWidth: 1))
        }
        .buttonStyle(.plain)
        .padding(.horizontal, 9)
        .padding(.top, 17)
    }

    var colors: [Color] {
        switch style {
        case .green: return [Color(red: 0.45, green: 0.80, blue: 0.35), Color(red: 0.12, green: 0.50, blue: 0.10)]
        case .red: return [Color(red: 0.90, green: 0.35, blue: 0.30), Color(red: 0.62, green: 0.08, blue: 0.08)]
        case .gray: return [Color(white: 0.98), Color(white: 0.78)]
        }
    }
}

// MARK: Tab bar

/// iOS 6 UITabBar: black glossy bar, selected item on a lighter rounded plate with a blue icon.
struct TabBar6<Tag: Hashable>: View {
    struct Item { let tag: Tag; let title: String; let symbol: String }
    let items: [Item]
    @Binding var selection: Tag

    var body: some View {
        HStack(spacing: 4) {
            ForEach(items.indices, id: \.self) { i in
                let it = items[i]
                let on = it.tag == selection
                Button { selection = it.tag } label: {
                    VStack(spacing: 2) {
                        Image(systemName: it.symbol)
                            .font(.system(size: 24, weight: .semibold))
                            .foregroundStyle(on
                                ? LinearGradient(colors: [Color(hex: 0x9fdcff), Color(hex: 0x2a9df4), Color(hex: 0x1268c8)], startPoint: .top, endPoint: .bottom)
                                : LinearGradient(colors: [Color(white: 0.62), Color(white: 0.42)], startPoint: .top, endPoint: .bottom))
                            .shadow(color: on ? Color(hex: 0x4fb0ff).opacity(0.6) : .black, radius: on ? 2 : 0, y: on ? 0 : -1)
                            .frame(height: 30)
                        Text(it.title).font(hv(10, bold: true))
                            .foregroundColor(on ? .white : Color(white: 0.6))
                    }
                    .frame(maxWidth: .infinity).frame(height: 45)
                    .background(RoundedRectangle(cornerRadius: 3).fill(on ? Color.white.opacity(0.13) : .clear))
                    .contentShape(Rectangle())
                }
                .buttonStyle(.plain)
            }
        }
        .padding(.horizontal, 2)
        .frame(height: 49)
        .frame(maxWidth: .infinity)
        .background(
            ZStack(alignment: .top) {
                LinearGradient(stops: [
                    .init(color: Color(hex: 0x3c3c3c), location: 0),
                    .init(color: Color(hex: 0x1d1d1d), location: 0.5),
                    .init(color: Color(hex: 0x0b0b0b), location: 0.5),
                    .init(color: .black, location: 1)],
                    startPoint: .top, endPoint: .bottom)
                Rectangle().fill(Color(hex: 0x5a5a5a)).frame(height: 1)
            }
            .ignoresSafeArea(edges: .bottom)
        )
    }
}

// MARK: Activity indicator

/// iOS 6 UIActivityIndicatorView (gray): 12 spokes, stepped turn at 12 steps/s.
struct Spinner6: View {
    var size: CGFloat = 20
    var color = Color(white: 0.35)

    var body: some View {
        TimelineView(.periodic(from: .now, by: 1.0 / 12)) { ctx in
            let step = Int(ctx.date.timeIntervalSinceReferenceDate * 12) % 12
            ZStack {
                ForEach(0..<12, id: \.self) { i in
                    let d = (step - i + 12) % 12
                    Capsule()
                        .fill(color)
                        .frame(width: size * 0.1, height: size * 0.28)
                        .offset(y: -size * 0.34)
                        .rotationEffect(.degrees(Double(i) * 30))
                        .opacity(max(0.22, 1 - Double(d) / 9))
                }
            }
            .frame(width: size, height: size)
        }
    }
}
