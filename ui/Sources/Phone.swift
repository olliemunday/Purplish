import SwiftUI
import UIKit

/// Root: the phone (always alive, so the screen view stays bound) with the startup page over it until
/// the first frame. Later the startup page comes back as a sheet from the corner menu.
struct RootView: View {
    @EnvironmentObject var m: EmuModel

    var body: some View {
        ZStack {
            PhoneView()
            if !m.showPhone {
                StartNav().transition(.move(edge: .leading))
            }
        }
        .statusBarHidden(m.showPhone)
        .sheet(isPresented: $m.showSettings) { StartNav(inSheet: true).environmentObject(m) }
    }
}

/// The emulator's screen view. Nothing above it takes touches, so every finger reaches the guest.
struct ScreenHost: UIViewRepresentable {
    let view: UIView
    func makeUIView(context: Context) -> UIView { view }
    func updateUIView(_ v: UIView, context: Context) {}
}

/// Real iPhone 4 sizes in mm (Apple spec: body 58.66 x 115.2, 3.5" 3:2 display; the rest measured on
/// an iPhone 4 front drawing, scaled to the body width).
enum IPhone4 {
    static let bodyW: CGFloat = 58.66, bodyH: CGFloat = 115.2, corner: CGFloat = 8.8
    static let screenW: CGFloat = 49.31, screenH: CGFloat = 73.97, screenTop: CGFloat = 20.0
    static let homeD: CGFloat = 10.7, homeY: CGFloat = 105.0                 // centre, from the body top
    static let earY: CGFloat = 10.3, earW: CGFloat = 9.9, earH: CGFloat = 1.3
    static let camDX: CGFloat = -10.1, camD: CGFloat = 2.3
    static let band: CGFloat = 0.75                                         // steel band seen from the front
    static let maxTrim: CGFloat = 5.0                                       // top bezel cut allowed on short hosts
    static let maxTrimChin: CGFloat = 3.0                                   // then chin cut (Home-button hosts)
}

/// Points per millimetre on this display, from its pixel density (native pixels per point).
enum HostDisplay {
    static let ptPerMM: CGFloat = {
        var u = utsname(); uname(&u)
        var model = withUnsafeBytes(of: &u.machine) { String(cString: $0.bindMemory(to: CChar.self).baseAddress!) }
        if let sim = ProcessInfo.processInfo.environment["SIMULATOR_MODEL_IDENTIFIER"] { model = sim }
        let native = UIScreen.main.nativeScale
        let ppi: CGFloat
        switch model {
        case "iPhone13,1", "iPhone14,4": ppi = 476                                           // 12 mini, 13 mini
        case "iPhone10,3", "iPhone10,6", "iPhone11,2", "iPhone11,4", "iPhone11,6",
             "iPhone12,3", "iPhone12,5": ppi = 458                                           // X, XS, 11 Pro
        default:
            if UIDevice.current.userInterfaceIdiom == .pad { ppi = 264 }
            else if native < 2.2 { ppi = 326 }                                               // 2x phones
            else if native < 2.9 { ppi = 401 }                                               // Plus (downsampled)
            else { ppi = 460 }                                                               // current 3x phones
        }
        return ppi / native / 25.4
    }()
}

/// iPhone 4 drawn at real size (1 mm on screen = 1 mm on an iPhone 4), resting just above the host's
/// home indicator; shrinks only when the host display is too small. Side buttons and the ring/silent
/// switch on the drawn phone work; the menu button (top right) has them too, plus settings.
struct PhoneView: View {
    @EnvironmentObject var m: EmuModel
    @State private var menuOpen = false

    var body: some View {
        GeometryReader { g in
            // g respects the safe area; the drawing ignores it, so lay out in full-screen coordinates.
            let ins = g.safeAreaInsets
            let W = g.size.width + ins.leading + ins.trailing
            let H = g.size.height + ins.top + ins.bottom
            // Host with a home indicator: the phone sits low, the Home button rests just above the
            // indicator and the chin runs off the bottom edge, so fit only needs body top to Home button
            // bottom. Host with a Home button (iPhone SE, no indicator): the whole body shows.
            // Width sets the size. If the phone (Sleep/Wake button included) then runs off a short host
            // (SE: 667 pt), the top bezel is trimmed up to maxTrim mm, then the chin up to maxTrimChin mm;
            // only past that does it shrink.
            let whole = ins.bottom == 0
            let bottomGap = whole ? 6 : max(ins.bottom, 8) + 4, topGap = ins.top + 6
            let avail = H - bottomGap - topGap
            let k0 = min(HostDisplay.ptPerMM, (g.size.width - 8) / (IPhone4.bodyW + 2))
            let shown = 0.7 + (whole ? IPhone4.bodyH : IPhone4.homeY + IPhone4.homeD / 2)   // 0.7: Sleep/Wake bump
            let over = max(0, shown - avail / k0)
            let trim = min(over, IPhone4.maxTrim)
            let trimChin = whole ? min(over - trim, IPhone4.maxTrimChin) : 0
            let k = min(k0, avail / (shown - trim - trimChin))
            let top = IPhone4.screenTop - trim                             // body top to screen top, mm
            let f = top / IPhone4.screenTop                                // squeeze for parts in the top bezel
            let chin = IPhone4.bodyH - IPhone4.screenTop - IPhone4.screenH // screen bottom to body bottom, mm
            let homeOff = (IPhone4.homeY - IPhone4.screenTop - IPhone4.screenH) * (chin - trimChin) / chin
            let bw = IPhone4.bodyW * k, bh = (IPhone4.bodyH - trim - trimChin) * k
            let by = whole ? H - bottomGap - bh
                           : H - bottomGap - IPhone4.homeD * k / 2 - (top + IPhone4.screenH + homeOff) * k
            let hy = by + (top + IPhone4.screenH + homeOff) * k
            let bx = (W - bw) / 2
            let cx = W / 2
            let sw = IPhone4.screenW * k, sh = IPhone4.screenH * k
            let sy = by + top * k + sh / 2
            ZStack(alignment: .topLeading) {
                Color.black
                PhoneBody(k: k).frame(width: bw, height: bh).position(x: cx, y: by + bh / 2)
                SideButtons(k: k, trim: trim, origin: CGPoint(x: bx, y: by))
                Earpiece(width: IPhone4.earW * k, height: IPhone4.earH * k).position(x: cx, y: by + IPhone4.earY * f * k)
                FrontCamera(size: IPhone4.camD * k).position(x: cx + IPhone4.camDX * k, y: by + IPhone4.earY * f * k)
                RoundedRectangle(cornerRadius: 0.4 * k)
                    .fill(Color(white: 0.02))
                    .overlay(RoundedRectangle(cornerRadius: 0.4 * k).stroke(Color(white: 0.17), lineWidth: 0.5))
                    .frame(width: sw + 1.4 * k, height: sh + 1.4 * k)
                    .position(x: cx, y: sy)
                ZStack {
                    ScreenHost(view: m.backend.screenView())
                    if m.phase != .running { bootOverlay }
                }
                .frame(width: sw, height: sh)
                .position(x: cx, y: sy)
                HomeButton(size: IPhone4.homeD * k) { down in m.backend.button(.home, down: down) }
                    .position(x: cx, y: hy)
                CornerMenu(open: $menuOpen)
                    .padding(.trailing, 22)
                    .padding(.top, ins.top > 40 ? 16 : ins.top + 8)
                    .frame(width: W, height: H, alignment: .topTrailing)
            }
            .frame(width: W, height: H)
            .ignoresSafeArea()
        }
        .background(Color.black.ignoresSafeArea())
        .persistentSystemOverlays(.hidden)
        .defersSystemGestures(on: .bottom)
    }

    /// Until the first frame: black while off, the Apple boot logo
    /// (ui/boot.jpeg, 640x960) while booting, a message on failure.
    @ViewBuilder private var bootOverlay: some View {
        Group {
            switch m.phase {
            case .booting:
                if let img = PhoneView.bootImage {
                    Image(uiImage: img).resizable().interpolation(.high).scaledToFill()
                } else { Color.black }
            case .failed:
                ZStack {
                    Color.black
                    Text("Could not start").font(hv(14, bold: true)).foregroundColor(.white.opacity(0.8))
                }
            default:
                Color.black
            }
        }
        .allowsHitTesting(false)
    }

    static let bootImage: UIImage? = Bundle.main.path(forResource: "boot", ofType: "jpeg").flatMap(UIImage.init(contentsOfFile:))
}

/// Black glass front inside the steel band.
private struct PhoneBody: View {
    let k: CGFloat
    var body: some View {
        let r = IPhone4.corner * k, b = IPhone4.band * k
        ZStack {
            RoundedRectangle(cornerRadius: r, style: .continuous)
                .fill(LinearGradient(stops: [
                    .init(color: Color(hex: 0xe6e6e6), location: 0),
                    .init(color: Color(hex: 0x9a9a9a), location: 0.3),
                    .init(color: Color(hex: 0xc8c8c8), location: 0.6),
                    .init(color: Color(hex: 0x777777), location: 1)],
                    startPoint: .top, endPoint: .bottom))
            RoundedRectangle(cornerRadius: r - b, style: .continuous)
                .fill(LinearGradient(colors: [Color(hex: 0x1c1c1c), Color(hex: 0x131313)], startPoint: .top, endPoint: .bottom))
                .padding(b)
            RoundedRectangle(cornerRadius: r - b, style: .continuous)
                .stroke(Color.black.opacity(0.85), lineWidth: 0.8)
                .padding(b)
        }
        .allowsHitTesting(false)
    }
}

/// Ring/silent switch and volume buttons on the left edge, Sleep/Wake on the top edge. Each works:
/// buttons hold while touched, the switch flips on tap. Touch areas reach well past the thin bumps.
private struct SideButtons: View {
    @EnvironmentObject var m: EmuModel
    let k: CGFloat
    let trim: CGFloat       // mm cut from the top bezel (PhoneView)
    let origin: CGPoint     // body top-left

    var body: some View {
        let out = 0.7 * k
        let f = (IPhone4.screenTop - trim) / IPhone4.screenTop   // the switch sits in the top bezel: squeeze
        let drop = 0.25 * trim                                   // trimmed: nudge down, off the top corner
        ZStack(alignment: .topLeading) {
            RingerSwitch(k: k, silent: m.silent) { m.toggleRinger() }
                .position(x: origin.x - out / 2, y: origin.y + (12.4 * f + drop) * k)
            EdgeButton(k: k, vertical: true, length: 4.1) { m.backend.button(.volUp, down: $0) }
                .position(x: origin.x - out / 2, y: origin.y + (24.65 - trim + drop) * k)
            EdgeButton(k: k, vertical: true, length: 4.1) { m.backend.button(.volDown, down: $0) }
                .position(x: origin.x - out / 2, y: origin.y + (34.95 - trim + drop) * k)
            EdgeButton(k: k, vertical: false, length: 9.5) { m.backend.button(.power, down: $0) }
                .position(x: origin.x + 43.95 * k, y: origin.y - out / 2)
        }
    }
}

private let steelV = LinearGradient(colors: [Color(hex: 0xe0e0e0), Color(hex: 0x8a8a8a)], startPoint: .leading, endPoint: .trailing)
private let steelH = LinearGradient(colors: [Color(hex: 0xe0e0e0), Color(hex: 0x8a8a8a)], startPoint: .top, endPoint: .bottom)

/// A side button: steel bump just outside the body edge; real down/up.
private struct EdgeButton: View {
    let k: CGFloat
    let vertical: Bool          // on the left edge (true) or the top edge
    let length: CGFloat         // mm
    let press: (Bool) -> Void
    @GestureState private var down = false

    var body: some View {
        let out = 0.7 * k, len = length * k
        let bump = RoundedRectangle(cornerRadius: out * 0.6)   // iOS 16: no UnevenRoundedRectangle
        ZStack {
            Color.clear   // touch area
            bump.fill(vertical ? steelV : steelH)
                .overlay(bump.fill(Color.black.opacity(down ? 0.3 : 0)))
                .frame(width: vertical ? out : len, height: vertical ? len : out)
                .offset(x: vertical && down ? out * 0.4 : 0, y: !vertical && down ? out * 0.4 : 0)
        }
        .frame(width: vertical ? 30 : len + 12, height: vertical ? len + 12 : 30)
        .contentShape(Rectangle())
        .gesture(DragGesture(minimumDistance: 0).updating($down) { _, s, _ in s = true })
        .onChange(of: down) { d in
            if d { UIImpactFeedbackGenerator(style: .light).impactOccurred() }
            press(d)
        }
        .accessibilityAddTraits(.isButton)
    }
}

/// Ring/silent switch: tap flips it. Silent shows the orange stripe, as on the device.
private struct RingerSwitch: View {
    let k: CGFloat
    let silent: Bool
    let toggle: () -> Void

    var body: some View {
        let out = 0.7 * k, len = 4.6 * k
        ZStack {
            Color.clear
            ZStack(alignment: .top) {
                RoundedRectangle(cornerRadius: out * 0.5).fill(Color(hex: 0x0d0d0d))      // slot
                    .frame(width: out, height: len)
                if silent {
                    Rectangle().fill(Color(hex: 0xff7a1a)).frame(width: out * 0.5, height: len * 0.5)
                        .offset(x: out * 0.25, y: len * 0.1)
                }
                RoundedRectangle(cornerRadius: out * 0.4).fill(steelV)                     // toggle
                    .frame(width: out, height: len * 0.45)
                    .offset(y: silent ? len * 0.55 : 0)
            }
            .frame(width: out, height: len)
        }
        .frame(width: 30, height: len + 12)
        .contentShape(Rectangle())
        .onTapGesture {
            UIImpactFeedbackGenerator(style: .medium).impactOccurred()
            withAnimation(.easeOut(duration: 0.12)) { toggle() }
        }
        .accessibilityLabel(silent ? "Ring/Silent switch: silent" : "Ring/Silent switch: ring")
        .accessibilityAddTraits(.isButton)
    }
}

private struct Earpiece: View {
    let width: CGFloat
    var height: CGFloat = 0
    var body: some View {
        let h = max(5, height > 0 ? height : width * 0.11)
        Capsule()
            .fill(Color(hex: 0x0b0b0b))
            .overlay(
                // mesh
                Canvas { ctx, size in
                    var y: CGFloat = 1
                    while y < size.height {
                        var x: CGFloat = (Int(y) % 2 == 0) ? 1 : 2
                        while x < size.width {
                            ctx.fill(Path(ellipseIn: CGRect(x: x, y: y, width: 1, height: 1)), with: .color(Color(white: 0.28)))
                            x += 2
                        }
                        y += 1.5
                    }
                }
                .clipShape(Capsule()))
            .overlay(Capsule().stroke(LinearGradient(colors: [Color(white: 0.05), Color(white: 0.38)], startPoint: .top, endPoint: .bottom), lineWidth: 1))
            .frame(width: width, height: h)
            .allowsHitTesting(false)
    }
}

private struct FrontCamera: View {
    let size: CGFloat
    var body: some View {
        ZStack {
            Circle().fill(Color(hex: 0x0a0a0a))
            Circle().inset(by: size * 0.22).fill(RadialGradient(colors: [Color(red: 0.25, green: 0.3, blue: 0.75), Color(hex: 0x05051a)],
                                                                center: .init(x: 0.4, y: 0.4), startRadius: 0, endRadius: size * 0.35))
            Circle().stroke(Color(white: 0.25), lineWidth: 0.6)
        }
        .frame(width: size, height: size)
        .allowsHitTesting(false)
    }
}

/// iPhone 4 Home button: dark disc shaded left to right, thin light rim at the lower left, grey
/// rounded-square glyph. Real down/up, so double-click (multitasking) and hold work as on the device.
struct HomeButton: View {
    let size: CGFloat
    let press: (Bool) -> Void
    @GestureState private var down = false   // resets on cancel too, so the guest never sees a stuck button
    private let haptic = UIImpactFeedbackGenerator(style: .light)

    var body: some View {
        ZStack {
            Circle().fill(LinearGradient(colors: [Color(hex: 0x272727), Color(hex: 0x1d1d1d), Color(hex: 0x0c0c0c)],
                                         startPoint: .leading, endPoint: .trailing))
            Circle().stroke(Color.black.opacity(0.55), lineWidth: 1)
            // light catching the lower-left edge
            Circle().inset(by: 0.75)
                .stroke(AngularGradient(stops: [
                    .init(color: .clear, location: 0),
                    .init(color: .white.opacity(0.42), location: 0.5),
                    .init(color: .clear, location: 1)],
                    center: .center, startAngle: .degrees(70), endAngle: .degrees(200)), lineWidth: 1)
            RoundedRectangle(cornerRadius: size * 0.085, style: .continuous)
                .stroke(Color(hex: 0x8e8e8e), lineWidth: max(1.5, size * 0.036))
                .frame(width: size * 0.355, height: size * 0.355)
            if down { Circle().fill(Color.black.opacity(0.3)) }
        }
        .frame(width: size, height: size)
        .contentShape(Circle())
        .gesture(DragGesture(minimumDistance: 0).updating($down) { _, s, _ in s = true })
        .onChange(of: down) { d in
            if d { haptic.impactOccurred() }
            press(d)
        }
        .accessibilityLabel("Home")
        .accessibilityAddTraits(.isButton)
    }
}

/// Small button in the top-right corner. Opens an iOS 6 style black HUD: Install App, Purplish Settings.
/// The side buttons and ring/silent switch live on the drawn phone only.
struct CornerMenu: View {
    @EnvironmentObject var m: EmuModel
    @Binding var open: Bool
    @State private var picking = false

    var body: some View {
        VStack(alignment: .trailing, spacing: 10) {
            Button {
                withAnimation(.spring(response: 0.25, dampingFraction: 0.85)) { open.toggle() }
            } label: {
                ZStack {
                    Circle().fill(LinearGradient(colors: [Color(white: 0.24), Color(white: 0.10)], startPoint: .top, endPoint: .bottom))
                    Circle().stroke(Color.white.opacity(0.18), lineWidth: 1)
                    Image(systemName: open ? "xmark" : "ellipsis")
                        .font(.system(size: 12, weight: .bold))
                        .foregroundColor(Color(white: 0.75))
                }
                .frame(width: 30, height: 30)
            }
            .buttonStyle(.plain)
            .accessibilityLabel(open ? "Close menu" : "Menu")
            if open {
                VStack(spacing: 0) {
                    Button {
                        withAnimation(.easeOut(duration: 0.15)) { open = false }
                        picking = true
                    } label: {
                        HUDLabel(title: "Install App…", symbol: "square.and.arrow.down.fill")
                    }
                    .buttonStyle(HUDButtonStyle())
                    divider
                    Button {
                        withAnimation(.easeOut(duration: 0.15)) { open = false }
                        m.tab = .settings; m.path = []
                        m.showSettings = true
                    } label: {
                        HUDLabel(title: "Purplish Settings", symbol: "gearshape.fill")
                    }
                    .buttonStyle(HUDButtonStyle())
                }
                .frame(width: 228)
                .background(
                    RoundedRectangle(cornerRadius: 12)
                        .fill(LinearGradient(colors: [Color(white: 0.20).opacity(0.94), Color(white: 0.04).opacity(0.94)],
                                             startPoint: .top, endPoint: .bottom)))
                .overlay(RoundedRectangle(cornerRadius: 12).stroke(Color.white.opacity(0.22), lineWidth: 1))
                .clipShape(RoundedRectangle(cornerRadius: 12))
                .shadow(color: .black.opacity(0.6), radius: 8, y: 3)
                .transition(.scale(scale: 0.6, anchor: .topTrailing).combined(with: .opacity))
            }
        }
        .fileImporter(isPresented: $picking, allowedContentTypes: ipaTypes, allowsMultipleSelection: true) { r in
            if case .success(let urls) = r { urls.forEach(m.installIPA(from:)) }
        }
        .alert("Install App", isPresented: Binding(get: { m.installError != nil && !m.showSettings },
                                                   set: { if !$0 { m.installError = nil } })) {
            Button("OK", role: .cancel) {}
        } message: { Text(m.installError ?? "") }
    }

    private var divider: some View { Rectangle().fill(Color.white.opacity(0.12)).frame(height: 1) }
}

private struct HUDLabel: View {
    let title: String
    let symbol: String
    var body: some View {
        HStack(spacing: 12) {
            Image(systemName: symbol).font(.system(size: 15, weight: .semibold)).frame(width: 22)
            Text(title).font(hv(16, bold: true))
            Spacer()
        }
        .foregroundColor(.white)
        .shadow(color: .black.opacity(0.6), radius: 0, y: -1)
        .padding(.horizontal, 14)
        .frame(height: 46)
        .contentShape(Rectangle())
    }
}

private struct HUDButtonStyle: ButtonStyle {
    func makeBody(configuration: Configuration) -> some View {
        configuration.label.overlay(configuration.isPressed ? Color.white.opacity(0.15) : Color.clear)
    }
}
