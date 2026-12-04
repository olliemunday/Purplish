import SwiftUI
import SceneKit
#if os(macOS)
import AppKit
#else
import UIKit
#endif

// The 3D stage: the device as a 3D model (3d/<model>/<model>.usdz, exported from 3d/<model>/<model>.blend) for the startup picker and
// for the running phone in Real Size and Free (Adaptive is the 2D PhoneView). At launch the model drops in, centred over
// the picker panel; when iOS boots it glides to its place: Real Size rests it at the bottom at real size (where the
// drawn phone sat, PhoneView.realLayout), Free floats it in the middle to turn and zoom.
// The live iOS screen is a texture on the model's display: drags on it are touches, the Home, Sleep/Wake and volume
// buttons press (and move). Off the screen: drag turns the model (picker: springs back; Free: stays), scroll/pinch
// zooms (Free), double-click / double-tap resets (Free). PhoneView stays in the tree underneath (RootView), so the
// shared screen view stays bound.

/// A carousel neighbour in the picker: device `offset` (-1 left, +1 right) and where its own layout puts it.
struct Phone3DNeighbor: Equatable {
    let offset: Int
    let model: String
    let bodyUnits: CGFloat, bodyMidY: CGFloat
    let target: CGRect
}

/// Where the stage puts the model.
/// restore: iOS is being restored (built from the IPSW, then its first boot's set-up): the phone floats in the
/// middle (as Free) showing the Apple logo and a progress bar.
enum StageMode: Equatable { case picker, restore, real, free }

struct Stage3DView: View {
    @EnvironmentObject var m: EmuModel
    @State private var menuOpen = false
    @State private var dropToken = 0          // bump = play the drop-in

    private var restoring: Bool { m.phase == .installing || m.phase == .priming }
    private var mode: StageMode { !m.showPhone ? (restoring ? .restore : .picker) : m.displayMode == .free ? .free : .real }

    /// Before anything 3D: wait for JIT (StikDebug on iPhone). The scene, and so the drop-in, only exist after it.
    private var waitingJIT: Bool { m.phase == .starting || m.phase == .jit || m.phase == .preparing }

    var body: some View {
        ZStack {
            if waitingJIT { JITWaitView().transition(.opacity) } else { stage.transition(.opacity) }
        }
        .animation(.easeInOut(duration: 0.35), value: waitingJIT)
        .background(Color.black.ignoresSafeArea())
    }

    private var stage: some View {
        GeometryReader { g in
            // Lay out in full-screen coordinates (as PhoneView): the stage ignores the safe area.
            let ins = g.safeAreaInsets
            let W = g.size.width + ins.leading + ins.trailing
            let H = g.size.height + ins.top + ins.bottom
            let target = Stage3DView.target(mode, safeWidth: g.size.width, W: W, H: H, ins: ins)
            ZStack(alignment: .topLeading) {
                Phone3DScene(phase: m.phase, backend: m.backend, mode: mode, target: target,
                             size: CGSize(width: W, height: H), model: m.device.model, device: m.device.id, dropToken: dropToken,
                             restore: restoring ? m.rootfsProgress : nil,
                             swipe: mode == .picker && m.canSwitchDevice ? { m.switchDevice(by: $0) } : nil,
                             neighbors: neighbors(safeWidth: g.size.width, W: W, H: H, ins: ins))
                    .frame(width: W, height: H)
                if mode == .picker {
                    VStack {
                        Spacer()
                        DevicePickerPanel()
                            .frame(maxWidth: 420)
                            .padding(.horizontal, 16)
                            .padding(.bottom, Stage3DView.bottomGap(ins))
                    }
                    .frame(width: W, height: H)
                    .transition(.opacity)
                } else if mode != .restore {
                    if mode == .free {
                        Text(PlatformInfo.isMac ? "Drag to turn · Scroll to zoom · Double-click to reset"
                                                : "Drag to turn · Pinch to zoom · Double-tap to reset")
                            .font(.caption).foregroundStyle(.white.opacity(0.4))
                            .frame(width: W, height: H - max(ins.bottom, 10), alignment: .bottom)
                            .allowsHitTesting(false)
                    }
                    CornerMenu(open: $menuOpen)
                        .padding(.trailing, 22)
                        .padding(.top, PlatformInfo.isMac ? 8 : ins.top > 40 ? 16 : ins.top + 8)
                        .frame(width: W, height: H, alignment: .topTrailing)
                }
            }
            .frame(width: W, height: H)
            .ignoresSafeArea()
        }
        .onAppear { if !m.showPhone { dropToken += 1 } }
    }

    /// Picker carousel: the devices either side (the list wraps), each with its own picker placement.
    private func neighbors(safeWidth: CGFloat, W: CGFloat, H: CGFloat, ins: EdgeInsets) -> [Phone3DNeighbor] {
        let n = m.devices.count
        guard mode == .picker, m.canSwitchDevice, n > 1 else { return [] }
        return [-1, 1].map { k in
            let d = m.devices[(m.deviceIndex + k + n) % n]
            return Phone3DNeighbor(offset: k, model: d.model, bodyUnits: d.spec.bodyUnits, bodyMidY: d.spec.bodyMidY,
                                   target: Stage3DView.target(.picker, safeWidth: safeWidth, W: W, H: H, ins: ins, spec: d.spec))
        }
    }

    static let panelHeight: CGFloat = 165
    /// Panel sits low: it may reach a little into the home indicator area.
    /// Clear of the home indicator: a swipe up from the bottom edge must not start on the panel's button.
    static func bottomGap(_ ins: EdgeInsets) -> CGFloat { PlatformInfo.isMac ? 12 : max(ins.bottom + 6, 10) }

    /// The model's body rect in full-screen points for each mode.
    static func target(_ mode: StageMode, safeWidth: CGFloat, W: CGFloat, H: CGFloat, ins: EdgeInsets,
                       spec: PhoneSpec = .current) -> CGRect {
        let aspect = spec.bodyH / spec.bodyW
        switch mode {
        case .picker:
            let top = PlatformInfo.isMac ? 44 : ins.top + 12
            let bottom = H - bottomGap(ins) - panelHeight
            let bh = max(120, min((bottom - top) * 0.92, (W - 72) * aspect))
            return CGRect(x: (W - bh / aspect) / 2, y: (top + bottom - bh) / 2, width: bh / aspect, height: bh)
        case .real:
            // Same place and size as the drawn phone: screen where PhoneView puts it, the body around it. The top
            // bezel is never trimmed here (a model can't be cut); on a short host it just runs off the top.
            let L = PhoneView.realLayout(width: safeWidth, W: W, H: H, ins: ins)
            let bodyTop = L.sy - L.sh / 2 - PhoneSpec.current.screenTop * L.k
            let bw = PhoneSpec.current.bodyW * L.k, bh = PhoneSpec.current.bodyH * L.k
            return CGRect(x: (W - bw) / 2, y: bodyTop, width: bw, height: bh)
        case .free, .restore:
            let top = PlatformInfo.isMac ? 50 : ins.top + 50, bottom = H - max(ins.bottom, 10) - 30
            let bh = max(120, min((bottom - top) * 0.88, (W - 80) * aspect))
            return CGRect(x: (W - bh / aspect) / 2, y: (top + bottom - bh) / 2, width: bh / aspect, height: bh)
        }
    }
}

/// First screen on launch, before the 3D stage: JIT is being enabled. After ~10 s without it (jitStuck), says so
/// and offers StikDebug.
private struct JITWaitView: View {
    @EnvironmentObject var m: EmuModel
    var body: some View {
        Group {
            if m.jitStuck {
                VStack(spacing: 14) {
                    Image(systemName: "bolt.slash.fill").font(.system(size: 40)).foregroundStyle(.secondary)
                    Text("JIT Not Enabled").font(.title2.bold())
                    Text("Purplish needs JIT. Open StikDebug and enable JIT for Purplish, or open Purplish from TrollStore with \"Open with JIT\".")
                        .font(.callout).foregroundStyle(.secondary).multilineTextAlignment(.center)
                        .frame(maxWidth: 300)
                    Button { m.backend.openJITHelper() } label: {
                        Text("Open StikDebug").fontWeight(.semibold).frame(maxWidth: 260)
                    }
                    .primaryAction()
                    .padding(.top, 6)
                }
            } else {
                VStack(spacing: 14) {
                    ProgressView().controlSize(.large)
                    Text(m.phase == .jit ? "Enabling JIT…" : "Starting…").font(.headline).foregroundStyle(.secondary)
                }
            }
        }
        .padding(24)
        .frame(maxWidth: .infinity, maxHeight: .infinity)
        .environment(\.colorScheme, .dark)
    }
}

/// Under the model at startup, on glass: the device's name and state, the one thing to do next (download iOS,
/// power on, enable JIT, show the running phone). Options, Install App and Settings live in the cog (PickerCog).
struct DevicePickerPanel: View {
    @EnvironmentObject var m: EmuModel
    /// Bumped when the app leaves or comes back: rebuilds the button, so a press the system took over (swipe up from
    /// the bottom edge to Home) does not stay highlighted.
    @State private var pressReset = 0

    private var subtitle: String { m.firmware.title }

    /// Note under the name: only what the user needs to know before acting.
    private var note: String? {
        switch m.phase {
        case .installing, .priming: return m.startupFooter
        default: return nil   // no log lines here: the panel stays clean
        }
    }

    var body: some View {
        VStack(spacing: 0) {
            if m.devices.count > 1 { pager.padding(.bottom, 8) }
            Text(m.device.name).font(.title2.bold())
            firmwarePicker.padding(.top, 6)
            if let e = m.startupError {
                VStack(spacing: 3) {
                    Label(e.title, systemImage: "exclamationmark.triangle.fill").font(.subheadline.bold()).foregroundStyle(.red)
                    Text(e.text).font(.footnote).foregroundStyle(.secondary).multilineTextAlignment(.center).lineLimit(3)
                }
                .padding(.top, 8)
            } else if let n = note {
                Text(n).font(.footnote).foregroundStyle(.secondary).multilineTextAlignment(.center).lineLimit(3)
                    .fixedSize(horizontal: false, vertical: true)
                    .padding(.top, 8)
            }
            action.id(pressReset).frame(minHeight: 50).padding(.top, 12)
                .onReceive(NotificationCenter.default.publisher(for: PlatformInfo.willResignActive)) { _ in pressReset += 1 }
                .onReceive(NotificationCenter.default.publisher(for: PlatformInfo.didBecomeActive)) { _ in pressReset += 1 }
        }
        .padding(.horizontal, 18)
        .padding(.vertical, 14)
        .frame(maxWidth: .infinity)
        .overlay(alignment: .topTrailing) { PickerCog().padding(10) }
        .glassPanel()
        .environment(\.colorScheme, .dark)
    }

    private func wide(_ title: String) -> some View { Text(title).fontWeight(.semibold).frame(maxWidth: .infinity) }

    @ViewBuilder private var action: some View {
        switch m.phase {
        case .needRootfs:
            Button { m.buildRootfs() } label: { wide("Restore iOS \(m.osVersion)") }.primaryAction()
        case .installing, .priming:
            ProgressView(value: m.rootfsProgress).padding(.horizontal, 12)
        case .ready, .off:
            Button { m.start() } label: { wide("Power On") }.primaryAction()
        case .booting, .running:
            Button { m.openPhone() } label: { wide("Show \(m.device.name)") }.secondaryAction()
        case .jit where m.jitStuck:
            Button { m.backend.openJITHelper() } label: { wide("Open StikDebug") }.primaryAction()
        case .failed:
            EmptyView()
        default:
            HStack(spacing: 8) {
                ProgressView().controlSize(.small)
                Text("Starting…").font(.subheadline).foregroundStyle(.secondary)
            }
        }
    }

    /// Which device is shown; swipe the phone sideways to switch (Phone3DController.onSwipe).
    /// Firmware under the name: a menu pill, also for a single firmware (switch while iOS is not running).
    @ViewBuilder private var firmwarePicker: some View {
        let fws = m.device.firmwares
        do {   // the same pill with one firmware too (its menu then lists just that one)
            Menu {
                ForEach(fws.indices, id: \.self) { i in
                    Button { m.selectFirmware(i) } label: {
                        if i == m.firmwareIndex { Label(fws[i].title, systemImage: "checkmark") } else { Text(fws[i].title) }
                    }
                }
            } label: {
                // Every title laid out, only the current one shown: the pill is as wide as the longest and never
                // resizes when the firmware changes (a Menu label that resizes lags behind its text).
                ZStack {
                    ForEach(fws.indices, id: \.self) { i in
                        HStack(spacing: 6) {
                            Text(fws[i].title)
                            Image(systemName: "chevron.up.chevron.down").font(.footnote.weight(.semibold))
                        }
                        .opacity(i == m.firmwareIndex ? 1 : 0)
                    }
                }
                .transaction { $0.animation = nil }
                .font(.body.weight(.medium)).foregroundStyle(.primary.opacity(0.85))
                .padding(.horizontal, 16).frame(minHeight: 36)
                .background(Capsule().fill(.white.opacity(0.12)))
                .contentShape(Capsule())
            }
            .buttonStyle(.plain)
            .disabled(!m.canSwitchDevice)
            .opacity(m.canSwitchDevice ? 1 : 0.5)
            .accessibilityLabel("Firmware, \(subtitle)")
        }
    }

    private var pager: some View {
        HStack(spacing: 6) {
            ForEach(m.devices.indices, id: \.self) { i in
                Circle().fill(.primary.opacity(i == m.deviceIndex ? 0.9 : 0.3)).frame(width: 6, height: 6)
            }
        }
        .opacity(m.canSwitchDevice ? 1 : 0.4)   // dim while iOS runs (switch once it is off)
    }
}

/// Cog in the picker panel's corner: opens Settings (device, apps, erase, jailbreak, graphics) as one sheet.
private struct PickerCog: View {
    @EnvironmentObject var m: EmuModel
    var body: some View {
        Button { m.tab = .settings; m.path = []; m.showSettings = true } label: {
            Image(systemName: "gearshape")
                .font(.system(size: 15, weight: .semibold))
                .frame(width: 22, height: 22)
        }
        .circleAction()
        .tint(.white)
        .environment(\.colorScheme, .dark)
        .accessibilityLabel("Settings")
        .alert("Install App", isPresented: Binding(get: { m.installError != nil && !m.showSettings && !m.showPhone },
                                                   set: { if !$0 { m.installError = nil } })) {
            Button("OK", role: .cancel) {}
        } message: { Text(m.installError ?? "") }
    }
}

/// Scene, placement, animation, live screen and input. Input arrives from Phone3DSCNView in the view's own coordinates.
final class Phone3DController: NSObject, SCNSceneRendererDelegate {
    /// The model ships in the app bundle (apprt/mac/build.sh, apprt/ios/CMakeLists.txt, ui/build.sh).
    static let available = Bundle.main.url(forResource: "iphone4", withExtension: "usdz") != nil

    let scene = SCNScene()
    let backend: EmulatorBackend
    let cameraNode = SCNNode()
    private let place = SCNNode()     // where the mode puts the model (layout)
    private let drop = SCNNode()      // drop-in animation
    private let slide = SCNNode()     // picker: the carousel row, moved by the swipe
    private let cur = SCNNode()       // picker: the current phone's carousel tilt/recede (renderer)
    private let idle = SCNNode()      // picker: slow sway
    private let turn = SCNNode()      // user rotation (drag)
    private var phone: SCNNode?
    private var display: SCNMaterial?
    /// Model buttons that move when pressed: node, rest position, pressed position (node's parent space).
    private var keys: [HWButton: (node: SCNNode, rest: SCNVector3, down: SCNVector3)] = [:]
    /// Loaded models by name: switching back is instant, and carousel neighbours clone them.
    private var loaded: [String: (node: SCNNode, display: SCNMaterial?, keys: [HWButton: (node: SCNNode, rest: SCNVector3, down: SCNVector3)])] = [:]
    private(set) var modelName = ""
    /// The device shown (DeviceDef.id). Swaps key on this, not the model (two devices may share one model).
    var deviceID = ""
    var dropToken = 0

    // Placement (main thread).
    private static let fov: CGFloat = 30                 // vertical, degrees
    private(set) var mode: StageMode?
    private var target = CGRect.zero, size = CGSize.zero
    private var zoomF: CGFloat = 1

    // Screen content, set from SwiftUI (main) and read on the render thread.
    private let lock = NSLock()
    private var _live = false, _boot = false
    private var _restore: Double?
    private var shownBoot: Bool?
    private var shownRestore = -1.0
    private var frameW = Int(PhoneSpec.current.screenPx.width), frameH = Int(PhoneSpec.current.screenPx.height)

    // Input state (main thread).
    private enum Grab { case none, turn, swipe, screen, button(HWButton) }
    /// Picker: a sideways swipe picks the next (+1) or previous (-1) device. nil = switching not possible now.
    var onSwipe: ((Int) -> Void)?
    private var swipeX: CGFloat = 0
    private var slideStart: CGFloat = 0           // slide.x when the finger went down (a grab can catch it mid-move)
    private var swipeV: CGFloat = 0               // finger speed, points/s
    private var lastT: TimeInterval = 0
    // Carousel neighbours (picker): slot = base place, fx = tilt/recede set per frame. Read on the render thread.
    private var neighbors: [(slot: SCNNode, fx: SCNNode, baseX: CGFloat)] = []
    private var neighborKey: [Phone3DNeighbor] = []
    private var pitchUnits: CGFloat = 1           // slot spacing, model units
    private var grab = Grab.none
    private var last = CGPoint.zero
    private var yaw: CGFloat = 0, pitch: CGFloat = 0

    init(backend: EmulatorBackend) {
        self.backend = backend
        super.init()
        cameraNode.camera = SCNCamera()
        cameraNode.camera!.fieldOfView = Phone3DController.fov
        cameraNode.camera!.zNear = 0.1
        cameraNode.camera!.zFar = 400
        cameraNode.camera!.wantsHDR = false
        scene.rootNode.addChildNode(cameraNode)      // at the origin, looking down -Z
        scene.rootNode.addChildNode(place)
        place.addChildNode(drop)
        drop.addChildNode(slide)
        slide.addChildNode(cur)
        cur.addChildNode(idle)
        idle.addChildNode(turn)
        place.position = SCNVector3(0, 0, -12)
        drop.position = SCNVector3(0, 9, 0)          // out of sight until the drop-in
        lights()
    }

    /// Loads Resources/<name>.usdz (once per name).
    /// Loads Resources/<name>.usdz (once per name; kept in `loaded`).
    func setModel(_ name: String) {
        guard name != modelName else { return }
        modelName = name
        phone?.removeFromParentNode()
        phone = nil; display = nil; keys = [:]
        shownBoot = nil; shownRestore = -1
        guard let m = loaded[name] ?? load(name) else { return }
        loaded[name] = m
        turn.addChildNode(m.node)
        phone = m.node; display = m.display; keys = m.keys
    }

    private func load(_ name: String) -> (node: SCNNode, display: SCNMaterial?, keys: [HWButton: (node: SCNNode, rest: SCNVector3, down: SCNVector3)])? {
        guard let url = Bundle.main.url(forResource: name, withExtension: "usdz"),
              let model = try? SCNScene(url: url) else { return nil }
        // Model is Z-up with the front facing -Y (Blender); turn it so it stands up (+Y) facing the camera (+Z).
        let phone = SCNNode()
        phone.eulerAngles.x = -.pi / 2
        for c in model.rootNode.childNodes { phone.addChildNode(c) }

        // Button travel, in model space (Z-up, front -Y): Home sinks into the face, Sleep/Wake into the top
        // edge, volume into the left edge. ~0.3 mm (1 unit = 24 mm); the Home hole has a black surround (in 3d/iphone4/iphone4.blend).
        let travel: [(HWButton, String, SCNVector3)] = [
            (.home, "home_button", SCNVector3(0, 0.012, 0)),
            (.power, "lock_button", SCNVector3(0, 0, -0.015)),
            (.volUp, "volume_up", SCNVector3(0.015, 0, 0)),
            (.volDown, "volume_down", SCNVector3(0.015, 0, 0)),
        ]
        var keys: [HWButton: (node: SCNNode, rest: SCNVector3, down: SCNVector3)] = [:]
        for (b, name, d) in travel {
            guard let n = geometryNode(phone, name), let parent = n.parent else { continue }
            let off = parent.convertVector(d, from: phone)
            let r = n.position
            keys[b] = (n, r, SCNVector3(r.x + off.x, r.y + off.y, r.z + off.z))
        }

        var display: SCNMaterial?
        if let d = geometryNode(phone, "display")?.geometry?.firstMaterial {
            d.lightingModel = .constant
            d.diffuse.contents = PlatformColor.black
            d.emission.contents = PlatformColor.black   // a lit-LCD emissive from the model would tint the screen
            d.diffuse.magnificationFilter = .linear
            d.diffuse.minificationFilter = .linear
            d.diffuse.mipFilter = .linear
            // The screen image goes to the LCD shader's own texture (Phone3DController.show), not diffuse.
            d.shaderModifiers = [.geometry: Phone3DController.lcdGeometry, .surface: Phone3DController.lcdSurface]
            d.setValue(SCNMaterialProperty(contents: Phone3DController.blackImage(PhoneSpec.current.screenPx) as Any), forKey: "lcdTex")
            display = d
        }
        // Screen glass. The USD material comes in with transparent = 0 (from the glass's transmission), so it never
        // draws; replace it. Black, mirror-smooth and additive: the live screen shows through and the glass adds
        // the studio reflections on top.
        if let g = geometryNode(phone, "screen_glass"), let geo = g.geometry {
            g.categoryBitMask = 2     // not hit-tested: clicks go through to the display
            g.renderingOrder = 10     // after the display it covers
            let m = SCNMaterial()
            m.lightingModel = .physicallyBased
            m.diffuse.contents = PlatformColor.black
            m.metalness.contents = 0.0
            m.roughness.contents = 0.0
            m.blendMode = .add
            m.writesToDepthBuffer = false
            m.isDoubleSided = false   // the 3GS glass is a slab: both faces would add the reflection twice
            geo.materials = [m]
        }
        // Black front glass around the screen: one look on every model, matched to the 2G (black, no studio sheen).
        // The 3GS/4/5 materials are glossy dielectrics that mirror the bright studio band and read grey. Lambert drops
        // the specular; a 4/5 texture stays (it carries the camera and sensor details), a plain colour goes to black.
        // Copied per node: the 5's material is shared with its body and home button.
        let frontGlass: Set<String> = ["FrontGlass_Black", "FrontPanel", "LCD_Mask", "front_glass", "black_front_002", "front"]
        phone.enumerateHierarchy { n, _ in
            guard let name = n.name, frontGlass.contains(name), let geo = n.geometry else { return }
            geo.materials = geo.materials.map { m in
                let c = m.copy() as! SCNMaterial
                c.lightingModel = .lambert
                if c.diffuse.contents is PlatformColor { c.diffuse.contents = PlatformColor.black }
                return c
            }
        }
        return (phone, display, keys)
    }

    private func lights() {
        // Soft studio environment for the steel band and glass reflections: bright top, dark floor.
        scene.lightingEnvironment.contents = Phone3DController.studio()
        scene.lightingEnvironment.intensity = 1.4
        let key = SCNNode()
        key.light = SCNLight()
        key.light!.type = .directional
        key.light!.intensity = 900
        key.eulerAngles = SCNVector3(-0.6, 0.5, 0)
        scene.rootNode.addChildNode(key)
        let fill = SCNNode()
        fill.light = SCNLight()
        fill.light!.type = .ambient
        fill.light!.intensity = 120
        scene.rootNode.addChildNode(fill)
    }

    private static func studio() -> CGImage? {
        let w = 256, h = 128
        guard let ctx = CGContext(data: nil, width: w, height: h, bitsPerComponent: 8, bytesPerRow: 0,
                                  space: CGColorSpaceCreateDeviceRGB(), bitmapInfo: CGImageAlphaInfo.noneSkipLast.rawValue) else { return nil }
        let colors = [CGColor(gray: 0.04, alpha: 1), CGColor(gray: 0.12, alpha: 1), CGColor(gray: 0.9, alpha: 1), CGColor(gray: 0.35, alpha: 1)]
        let grad = CGGradient(colorsSpace: CGColorSpaceCreateDeviceGray(), colors: colors as CFArray, locations: [0, 0.45, 0.62, 1])!
        ctx.drawLinearGradient(grad, start: .zero, end: CGPoint(x: 0, y: h), options: [])   // CG y-up: row h = top of sky
        // Two soft window lights.
        ctx.setFillColor(CGColor(gray: 1, alpha: 0.9))
        ctx.fill(CGRect(x: 40, y: 80, width: 40, height: 26))
        ctx.fill(CGRect(x: 170, y: 76, width: 26, height: 34))
        return ctx.makeImage()
    }

    private func geometryNode(_ root: SCNNode, _ name: String) -> SCNNode? {
        var found: SCNNode?
        root.enumerateHierarchy { n, stop in
            if n.name == name && n.geometry != nil { found = n; stop.pointee = true }
        }
        return found
    }

    // MARK: placement

    /// Puts the model's body on `target` (full-screen points) in a view of `size`: the camera sits at the origin, so
    /// the body goes at the depth where it projects to target.height, then across to target's centre. Mode changes
    /// glide there; resizes and zoom jump.
    func layout(mode newMode: StageMode, target t: CGRect, size s: CGSize) {
        guard s.width > 0, s.height > 0, t.height > 0 else { return }
        let changed = mode != nil && newMode != mode
        let first = mode == nil
        if newMode != mode {
            // Only Free keeps a pose (turn, zoom). Every other mode starts square-on, whatever came before.
            if newMode != .free { zoomF = 1 }
            if case .turn = grab { grab = .none }
            if newMode != .picker {
                // A swipe cut short (Power On mid-move) must not leave the row offset or the phone tilted.
                if case .swipe = grab { grab = .none }
                slide.removeAllActions()
                let a = SCNAction.move(to: SCNVector3Zero, duration: 0.4); a.timingMode = .easeInEaseOut
                slide.runAction(a)
            }
            switch newMode {
            case .picker: straighten(0.7); startIdle()
            case .real, .restore: stopIdle(); straighten(0.7)
            case .free: stopIdle()
            }
        }
        mode = newMode; target = t; size = s
        let pos = position()
        if changed {
            SCNTransaction.begin()
            SCNTransaction.animationDuration = 0.75
            SCNTransaction.animationTimingFunction = CAMediaTimingFunction(name: .easeInEaseOut)
            place.position = pos
            SCNTransaction.commit()
        } else if first || place.position.x != pos.x || place.position.y != pos.y || place.position.z != pos.z {
            place.position = pos
        }
    }

    private func position() -> SCNVector3 {
        let ppu = target.height / PhoneSpec.current.bodyUnits                   // points per model unit at the body
        let d = size.height / (2 * tan(Phone3DController.fov / 2 * .pi / 180) * ppu) * zoomF
        let x = (target.midX - size.width / 2) / ppu * zoomF
        let y = (size.height / 2 - target.midY) / ppu * zoomF - PhoneSpec.current.bodyMidY
        return SCNVector3(x, y, -d)
    }

    private func startIdle() {
        idle.removeAllActions()
        let a = SCNAction.rotateTo(x: 0, y: 0.28, z: 0, duration: 3.5, usesShortestUnitArc: true); a.timingMode = .easeInEaseOut
        let b = SCNAction.rotateTo(x: 0, y: -0.28, z: 0, duration: 3.5, usesShortestUnitArc: true); b.timingMode = .easeInEaseOut
        idle.runAction(.sequence([.wait(duration: 1.2), .repeatForever(.sequence([a, b]))]))
    }

    private func stopIdle(_ t: TimeInterval = 0.6) {
        idle.removeAllActions()
        let a = SCNAction.rotateTo(x: 0, y: 0, z: 0, duration: t, usesShortestUnitArc: true); a.timingMode = .easeInEaseOut
        idle.runAction(a)
    }

    private func straighten(_ t: TimeInterval) {
        yaw = 0; pitch = 0
        turn.removeAllActions()
        let a = SCNAction.rotateTo(x: 0, y: 0, z: 0, duration: t, usesShortestUnitArc: true); a.timingMode = .easeInEaseOut
        turn.runAction(a)
    }

    // MARK: swipe

    /// Model units per view point at the body (as position()).
    private var unitsPerPoint: CGFloat { target.height > 0 ? PhoneSpec.current.bodyUnits / target.height * zoomF : 0.01 }

    /// Moves the row to x (model units), easing out from the finger's speed; then `done` on the main thread.
    private func slideTo(_ x: CGFloat, done: (() -> Void)? = nil) {
        slide.removeAllActions()
        let from = CGFloat(slide.position.x)
        let left = min(1, abs(x - from) / max(pitchUnits, 0.001))
        let a = SCNAction.move(to: SCNVector3(PlatformFloat(x), 0, 0), duration: 0.28 + 0.22 * Double(left))
        a.timingFunction = { t in 1 - pow(1 - t, 3) }     // ease-out cubic: no stall after the finger lets go
        slide.runAction(a) { if let done { DispatchQueue.main.async(execute: done) } }
    }

    /// The devices either side of the current one, set from SwiftUI each update (empty outside the picker). Each
    /// slot is scaled and offset so that, at the centre, its phone sits exactly where that device's own layout will
    /// put it: the swap at the end of a swipe (update()) is then invisible.
    func setNeighbors(_ list: [Phone3DNeighbor]) {
        let key = list.isEmpty || target.height <= 0 ? [] : list
        guard key != neighborKey || (key.isEmpty == false && pitchUnits != size.width * unitsPerPoint) else { return }
        neighborKey = key
        lock.lock(); let old = neighbors; neighbors = []; lock.unlock()
        old.forEach { $0.slot.removeFromParentNode() }
        guard !key.isEmpty else { return }
        pitchUnits = size.width * unitsPerPoint
        let unitsA = PhoneSpec.current.bodyUnits, ppu = target.height / unitsA
        var built: [(slot: SCNNode, fx: SCNNode, baseX: CGFloat)] = []
        for n in key {
            guard let m = loaded[n.model] ?? load(n.model) else { continue }
            loaded[n.model] = m
            let k = n.target.height * unitsA / (target.height * n.bodyUnits)
            let ox = (n.target.midX - target.midX) / ppu
            let oy = (target.midY - n.target.midY) / ppu + PhoneSpec.current.bodyMidY - k * n.bodyMidY
            let slot = SCNNode(), fx = SCNNode()
            let baseX = CGFloat(n.offset) * pitchUnits
            slot.position = SCNVector3(PlatformFloat(baseX + ox), PlatformFloat(oy), 0)
            slot.scale = SCNVector3(PlatformFloat(k), PlatformFloat(k), PlatformFloat(k))
            slot.isHidden = true
            let c = m.node.clone()
            c.enumerateHierarchy { node, _ in node.categoryBitMask = 4 }   // never hit-tested
            fx.addChildNode(c)
            slot.addChildNode(fx)
            slide.addChildNode(slot)
            built.append((slot, fx, baseX))
        }
        lock.lock(); neighbors = built; lock.unlock()
    }

    /// After a swap: row back at 0, the new phone untilted; sway starts again.
    func recentre() {
        slide.removeAllActions()
        slide.position = SCNVector3Zero
        cur.eulerAngles = SCNVector3Zero; cur.position = SCNVector3Zero
        if mode == .picker { startIdle() }
    }

    /// Cover-flow look, per frame from the row's live offset: off-centre phones turn in and fall back.
    private func carouselFX() {
        lock.lock(); let nb = neighbors, p = max(pitchUnits, 0.001); lock.unlock()
        let sx = CGFloat(slide.presentation.position.x)
        func fx(_ n: SCNNode, _ u: CGFloat) {
            let c = max(-1.2, min(1.2, u))
            n.eulerAngles = SCNVector3(0, PlatformFloat(-c * 0.55), 0)
            n.position = SCNVector3(0, 0, PlatformFloat(-abs(c) * 1.4))
        }
        fx(cur, sx / p)     // slide is 0 outside the picker (layout), so this is square-on there
        for n in nb {
            let u = (n.baseX + sx) / p
            let hide = abs(u) > 0.995
            if n.slot.isHidden != hide { n.slot.isHidden = hide }
            if !hide { fx(n.fx, u) }
        }
    }

    // MARK: drop-in

    func dropIn() {
        drop.removeAllActions()
        straighten(0.01)
        drop.position = SCNVector3(0, 9, 0)
        drop.eulerAngles = SCNVector3(0.9, -1.6, 0.35)
        let fall = SCNAction.move(to: SCNVector3(0, 0, 0), duration: 0.7); fall.timingMode = .easeIn
        let up = SCNAction.move(to: SCNVector3(0, 0.45, 0), duration: 0.16); up.timingMode = .easeOut
        let down = SCNAction.move(to: SCNVector3(0, 0, 0), duration: 0.16); down.timingMode = .easeIn
        let up2 = SCNAction.move(to: SCNVector3(0, 0.1, 0), duration: 0.08); up2.timingMode = .easeOut
        let down2 = SCNAction.move(to: SCNVector3(0, 0, 0), duration: 0.08); down2.timingMode = .easeIn
        let spin = SCNAction.rotateTo(x: 0, y: 0, z: 0, duration: 1.0, usesShortestUnitArc: true); spin.timingMode = .easeOut
        drop.runAction(.group([.sequence([fall, up, down, up2, down2]), spin]))
    }

    /// Shown without the drop (the stage came back while the phone runs, e.g. from Adaptive).
    func settle() {
        drop.removeAllActions()
        drop.position = SCNVector3Zero
        drop.eulerAngles = SCNVector3Zero
    }

    /// Free: face front at the default size.
    func reset() {
        guard mode == .free || mode == .restore else { return }
        straighten(0.45)
        zoomF = 1
        SCNTransaction.begin()
        SCNTransaction.animationDuration = 0.45
        place.position = position()
        SCNTransaction.commit()
    }

    // MARK: screen

    /// Puts an image (or colour) on the display: the LCD shader's texture.
    private func show(_ contents: Any) {
        guard let display else { return }
        let px = PhoneSpec.current.screenPx
#if os(macOS)
        display.setValue(NSValue(point: CGPoint(x: px.width, y: px.height)), forKey: "lcdPx")
#else
        display.setValue(NSValue(cgPoint: CGPoint(x: px.width, y: px.height)), forKey: "lcdPx")
#endif
        // Always an image: a colour here binds as a 1x1 texture, and the off screen showed one giant "pixel".
        var c = contents
        if !(c is CGImage) { c = Phone3DController.blackImage(px) as Any }
        (display.value(forKey: "lcdTex") as? SCNMaterialProperty)?.contents = c
    }
    private static var black: CGImage?
    private static func blackImage(_ px: CGSize) -> CGImage? {
        if let b = black, b.width == Int(px.width), b.height == Int(px.height) { return b }
        let ctx = CGContext(data: nil, width: Int(px.width), height: Int(px.height), bitsPerComponent: 8, bytesPerRow: 0,
                            space: CGColorSpaceCreateDeviceRGB(), bitmapInfo: CGImageAlphaInfo.noneSkipLast.rawValue)
        // Fill it: an untouched context's image can fail to upload as a texture on iOS (lcdTex unbound -> white).
        ctx?.setFillColor(CGColor(colorSpace: CGColorSpaceCreateDeviceRGB(), components: [0, 0, 0, 1])!)
        ctx?.fill(CGRect(origin: .zero, size: px))
        black = ctx?.makeImage()
        return black
    }

    // LCD shader on the display: crisp pixels (box-filtered nearest), the panel's RGB vertical-stripe subpixels and the
    // black matrix between pixel rows, box-filtered over each screen pixel. The rows fade in once an LCD pixel spans
    // ~2 screen pixels (real size on a phone), the stripes once a subpixel does (zoomed in); smaller, the image is plain.
    // Subpixel grid = the device's screen (lcdPx); pixel snapping = the texture's (the restore art is drawn at 640 wide).
    static let lcdGeometry = """
#pragma varyings
float2 lcdUV;
#pragma body
out.lcdUV = _geometry.texcoords[0];
"""
    static let lcdSurface = """
#pragma arguments
texture2d<float, access::sample> lcdTex;
float2 lcdPx;
#pragma body
constexpr sampler lcdSmp(coord::normalized, filter::linear, address::clamp_to_edge);
float2 ts = max(float2(lcdTex.get_width(), lcdTex.get_height()), float2(1.0));
float2 t = in.lcdUV * ts;
float2 tw = max(fwidth(t), float2(1e-4));
float2 q = floor(t) + 0.5 + clamp((fract(t) - 0.5) / tw, -0.5, 0.5);
// Unbound lcdTex reads as SceneKit's tiny white placeholder: never a real frame (>= 320 px), so the screen stays off (black).
float3 c = ts.x >= 64.0 ? lcdTex.sample(lcdSmp, q / ts).rgb : float3(0.0);
float2 p = in.lcdUV * lcdPx;
float2 w = max(fwidth(p), float2(1e-4));
float x0 = p.x - w.x * 0.5, x1 = p.x + w.x * 0.5, y0 = p.y - w.y * 0.5, y1 = p.y + w.y * 0.5;
const float gx = 0.03, gy = 0.08, L = 1.0 / 3.0 - 2.0 * gx;
float3 m;
for (int i = 0; i < 3; i++) {
    float a = i / 3.0 + gx, b = a + L;
    float c1 = floor(x1) * L + clamp(fract(x1), a, b) - a;
    float c0 = floor(x0) * L + clamp(fract(x0), a, b) - a;
    m[i] = min((c1 - c0) / (w.x * L), 1.5);
}
float r1 = floor(y1) * (1.0 - 2.0 * gy) + clamp(fract(y1), gy, 1.0 - gy) - gy;
float r0 = floor(y0) * (1.0 - 2.0 * gy) + clamp(fract(y0), gy, 1.0 - gy) - gy;
float mv = (r1 - r0) / (w.y * (1.0 - 2.0 * gy));
// Fade in what the screen can show: the black-matrix rows once a pixel spans > ~2 screen pixels, the RGB stripes once a
// subpixel does (finer, they only alias into moire).
float ks = 1.0 - smoothstep(0.12, 0.22, w.x), kr = 1.0 - smoothstep(0.3, 0.55, w.y);
_surface.diffuse = float4(saturate(c * mix(float3(1.0), m, ks) * mix(1.0, mv, kr)), 1.0);   // saturate: NaN -> 0, min(NaN, 1) = 1
"""

    func setScreen(live: Bool, boot: Bool, restore: Double?) {
        lock.lock(); _live = live; _boot = boot; _restore = restore; lock.unlock()
    }

    func renderer(_ renderer: SCNSceneRenderer, updateAtTime time: TimeInterval) {
        carouselFX()
        guard let display else { return }
        lock.lock(); let live = _live, boot = _boot, restore = _restore; lock.unlock()
        if let p = restore {
            let q = (max(0, min(1, p)) * 400).rounded() / 400          // redraw in 0.25% steps
            if q != shownRestore, let img = Phone3DController.restoreImage(q) {
                show(img)
                shownRestore = q
                shownBoot = nil
            }
            return
        }
        shownRestore = -1
        if live, let img = backend.frameImage() {
            frameW = img.width; frameH = img.height
            show(img)
            shownBoot = nil
        } else if !live, shownBoot != boot {
            show(boot ? Phone3DController.restoreImage(nil) ?? PlatformColor.black : PlatformColor.black)
            shownBoot = boot
        }
    }

    /// The restore screen as iOS draws it: the Apple logo (boot image) and under it a rounded bar, an outline that
    /// fills from the left. 640 x 960; bar 352 x 26, its top 97 px under the logo (y = 580; measured on a real restore).
    /// Taller screens (iPhone 5, 640 x 1136): the same, centred. p nil = the boot logo alone.
    /// iOS 7+ (PhoneSpec.flatBoot): the flat logo and iOS 7's bar, a 378 x 6 dark grey track at y 592 with a white
    /// fill, round ends (measured on the frame iOS 7.1.2 draws itself: 1136 tall it sits 88 px lower, i.e. centred).
    private static let bootCG: CGImage? = PhoneView.bootImage(flat: false).flatMap(cg)
    private static let bootFlatCG: CGImage? = PhoneView.bootImage(flat: true).flatMap(cg)
    static func restoreImage(_ p: Double?) -> CGImage? {
        let flat = PhoneSpec.flatBoot
        // Drawn at 640 wide (a 320x480 screen, iPhone 3GS, gets the same 640x960 picture, scaled down when shown).
        let px = PhoneSpec.current.screenPx
        let w = 640, h = max(960, Int(px.height * 640 / px.width)), dy = CGFloat(h - 960) / 2
        guard let ctx = CGContext(data: nil, width: w, height: h, bitsPerComponent: 8, bytesPerRow: 0,
                                  space: CGColorSpaceCreateDeviceRGB(), bitmapInfo: CGImageAlphaInfo.noneSkipLast.rawValue) else { return nil }
        ctx.setFillColor(CGColor(gray: 0, alpha: 1))
        ctx.fill(CGRect(x: 0, y: 0, width: w, height: h))
        if let b = flat ? bootFlatCG ?? bootCG : bootCG { ctx.draw(b, in: CGRect(x: 0, y: dy, width: CGFloat(w), height: 960)) }
        guard let p else { return ctx.makeImage() }
        if flat {
            // CG is y-up: top 592 from the top is 960 - 592 - 6 from the bottom.
            let bar = CGRect(x: 131, y: CGFloat(h) - dy - 592 - 6, width: 378, height: 6)
            let round = CGPath(roundedRect: bar, cornerWidth: 3, cornerHeight: 3, transform: nil)
            ctx.addPath(round)
            // Device RGB values, as iOS writes them (a gray CGColor is colour-matched: 77 came out 96).
            let rgb = ctx.colorSpace ?? CGColorSpaceCreateDeviceRGB()
            ctx.setFillColor(CGColor(colorSpace: rgb, components: [77.0 / 255, 77.0 / 255, 77.0 / 255, 1])!)
            ctx.fillPath()
            if p > 0 {
                // The fill is a rounded bar of its own, never narrower than its height (iOS shows a dot at 0%+).
                let fw = max(bar.height, bar.width * CGFloat(min(p, 1)))
                ctx.addPath(CGPath(roundedRect: CGRect(x: bar.minX, y: bar.minY, width: fw, height: bar.height),
                                   cornerWidth: 3, cornerHeight: 3, transform: nil))
                ctx.setFillColor(CGColor(colorSpace: rgb, components: [1, 1, 1, 1])!)
                ctx.fillPath()
            }
            return ctx.makeImage()
        }
        // CG is y-up: the bar's top at 580 from the top is 960 - 580 - 26 from the bottom.
        let bar = CGRect(x: 144, y: CGFloat(h) - dy - 580 - 26, width: 352, height: 26)
        let grey = CGColor(gray: 0.71, alpha: 1)
        let lw: CGFloat = 3.5
        let outline = bar.insetBy(dx: lw / 2, dy: lw / 2)
        ctx.setStrokeColor(grey)
        ctx.setLineWidth(lw)
        ctx.addPath(CGPath(roundedRect: outline, cornerWidth: outline.height / 2, cornerHeight: outline.height / 2, transform: nil))
        ctx.strokePath()
        if p > 0 {
            // Square leading edge that runs only along the straight part: from the end of the left cap to the start
            // of the right one, so it never cuts into the right curve. At 100% the whole bar is filled, round both ends.
            let r = bar.height / 2
            let fw = p >= 1 ? bar.width : r + (bar.width - 2 * r) * CGFloat(p)
            let fill = CGRect(x: bar.minX, y: bar.minY, width: fw, height: bar.height)
            ctx.saveGState()
            ctx.addPath(CGPath(roundedRect: bar, cornerWidth: bar.height / 2, cornerHeight: bar.height / 2, transform: nil))
            ctx.clip()
            ctx.setFillColor(grey)
            ctx.fill(fill)
            ctx.restoreGState()
        }
        return ctx.makeImage()
    }

    private static func cg(_ i: PlatformImage) -> CGImage? {
#if os(macOS)
        return i.cgImage(forProposedRect: nil, context: nil, hints: nil)
#else
        return i.cgImage
#endif
    }

    // MARK: input (view points; y grows downward in `q` for both platforms, see Phone3DSCNView)

    private var turnable: Bool { mode == .free || mode == .restore }

    /// taps: click/tap count. A double tap resets the view only off the screen and buttons, so Home double-presses
    /// (app switcher) and quick screen taps still reach iOS.
    /// id: the guest finger for a screen touch (UITouch pointer on iOS, 0 for the mouse).
    func down(_ view: SCNView, hit p: CGPoint, at q: CGPoint, taps: Int = 1, id: UInt64 = 0) {
        last = q
        let hits = view.hitTest(p, options: [.searchMode: SCNHitTestSearchMode.closest.rawValue,
                                             .categoryBitMask: 1, .ignoreHiddenNodes: true])
        let name = hits.first?.node.name ?? ""
        let up = mode == .real || mode == .free      // the phone only works once it is shown
        switch name {
        case "display" where up:
            grab = .screen
            touch(0, hits[0], id: id)
        case "home_button" where up: press(.home)
        case "lock_button" where up: press(.power)
        case "volume_up" where up: press(.volUp)
        case "volume_down" where up: press(.volDown)
        default:
            if up, let t = edgeTouch(view, p, phase: 0, id: id, band: true) {
                grab = .screen                      // just above/below the screen: an edge swipe (Control Center)
                backend.touches([t])
            }
            else if up, let b = nearKey(view, p) { press(b) }
            else if taps == 2 && (mode == .free || mode == .restore) { reset(); grab = .none }
            else if mode == .picker && onSwipe != nil {
                grab = .swipe; swipeX = q.x; swipeV = 0; lastT = CACurrentMediaTime()
                slideStart = CGFloat(slide.presentation.position.x)
                slide.removeAllActions()
                slide.position.x = PlatformFloat(slideStart)
                stopIdle(0.2)   // neighbours have no sway: the centre phone must be straight before a swap
            }
            else if turnable { grab = .turn; turn.removeAllActions() }
            else { grab = .none }
        }
    }

    func moved(_ view: SCNView, hit p: CGPoint, at q: CGPoint, id: UInt64 = 0) {
        switch grab {
        case .turn where turnable:
            yaw += (q.x - last.x) * 0.01
            pitch = max(-1.3, min(1.3, pitch + (q.y - last.y) * 0.01))
            turn.eulerAngles = SCNVector3(pitch, yaw, 0)
        case .swipe:
            let x = slideStart + (q.x - swipeX) * unitsPerPoint
            slide.position.x = PlatformFloat(max(-1.15 * pitchUnits, min(1.15 * pitchUnits, x)))
            let now = CACurrentMediaTime(), dt = now - lastT
            if dt > 0 { swipeV = swipeV * 0.4 + (q.x - last.x) / CGFloat(dt) * 0.6 }
            lastT = now
        case .screen:
            if let h = view.hitTest(p, options: [.searchMode: SCNHitTestSearchMode.closest.rawValue, .categoryBitMask: 1])
                .first(where: { $0.node.name == "display" }) { touch(1, h, id: id) }
            else if let t = edgeTouch(view, p, phase: 1, id: id, band: false) { backend.touches([t]) }
        default: break
        }
        last = q
    }

    func up(_ view: SCNView, hit p: CGPoint, id: UInt64 = 0) {
        switch grab {
        case .screen:
            if let h = view.hitTest(p, options: [.searchMode: SCNHitTestSearchMode.closest.rawValue, .categoryBitMask: 1])
                .first(where: { $0.node.name == "display" }) { touch(2, h, id: id) }
            else { let l = lastTouch[id] ?? (0, 0); backend.touches([ScreenTouch(id: id, phase: 2, x: l.x, y: l.y)]) }
            lastTouch[id] = nil
        case .button(let b):
            backend.button(b, down: false)
            move(b, down: false)
        case .swipe:
            // Throw: where the row would coast to decides the slot (-1 / 0 / +1 device).
            let x = CGFloat(slide.position.x) + (CACurrentMediaTime() - lastT < 0.1 ? swipeV * 0.18 * unitsPerPoint : 0)
            let k = max(-1, min(1, Int((-x / max(pitchUnits, 0.001)).rounded())))
            if k != 0, let go = onSwipe, !neighbors.isEmpty {
                let was = deviceID
                slideTo(-CGFloat(k) * pitchUnits) { [weak self] in
                    go(k)   // update() swaps the model in place, no visible change
                    // Refused: roll back.
                    DispatchQueue.main.async { if let self, self.deviceID == was { self.slideTo(0) { self.startIdle() } } }
                }
            } else {
                slideTo(0) { [weak self] in self?.startIdle() }
            }
        default: break
        }
        grab = .none
    }

    func zoom(_ by: CGFloat) {
        guard mode == .free || mode == .restore else { return }
        zoomF = max(0.45, min(2.5, zoomF * by))
        place.position = position()
    }

    /// The display is grabbed: the first finger went down on it (iOS: more fingers then join through screen()).
    var onScreen: Bool { if case .screen = grab { return true }; return false }
    /// The first finger lifted inside screen(), which already sent its end.
    func screenDone() { grab = .none }

    /// Fingers on the display (iOS multitouch): phase 0 began, 1 moved, 2 ended, all of one UIKit event in one guest
    /// frame. A finger off the display keeps its last point (ended) or is skipped (moved).
    func screen(_ view: SCNView, _ fs: [(id: UInt64, p: CGPoint, phase: Int)]) {
        var out: [ScreenTouch] = []
        for f in fs {
            if let h = view.hitTest(f.p, options: [.searchMode: SCNHitTestSearchMode.closest.rawValue, .categoryBitMask: 1])
                .first(where: { $0.node.name == "display" }) {
                out.append(screenTouch(f.phase, h, id: f.id))
            } else if f.phase == 1, let t = edgeTouch(view, f.p, phase: 1, id: f.id, band: false) {
                out.append(t)
            } else if f.phase == 2, let l = lastTouch[f.id] {
                out.append(ScreenTouch(id: f.id, phase: 2, x: l.x, y: l.y))
            }
            if f.phase == 2 { lastTouch[f.id] = nil }
        }
        if !out.isEmpty { backend.touches(out) }
    }

    private var lastTouch: [UInt64: (x: Int, y: Int)] = [:]
    private func touch(_ phase: Int, _ h: SCNHitTestResult, id: UInt64) {
        backend.touches([screenTouch(phase, h, id: id)])
    }
    private func screenTouch(_ phase: Int, _ h: SCNHitTestResult, id: UInt64) -> ScreenTouch {
        let uv = h.textureCoordinates(withMappingChannel: 0)
        let x = max(0, min(frameW - 1, Int(uv.x * CGFloat(frameW))))
        let y = max(0, min(frameH - 1, Int(uv.y * CGFloat(frameH))))
        lastTouch[id] = (x, y)
        return ScreenTouch(id: id, phase: phase, x: x, y: y)
    }

    /// Edge swipes: iOS opens Control Center (bottom) and Notification Center (top) only for a touch that starts at the
    /// screen's edge, which a finger can hardly hit on the glass. A touch that starts in a band just above or below
    /// the display (band: true; 6% of the screen height, at most 32 pt, short of the home button) goes down at the
    /// nearest edge pixel. While the display is held, a finger off it (band: false) keeps moving, clamped to the edge.
    /// Mapped through the display's projected box: exact face-on (Real Size), close enough when turned.
    private func edgeTouch(_ view: SCNView, _ p: CGPoint, phase: Int, id: UInt64, band: Bool) -> ScreenTouch? {
        guard frameW > 0, frameH > 0, let ph = phone, let d = geometryNode(ph, "display") else { return nil }
        let n = d.presentation
        let (a, c) = n.boundingBox
        var lo = CGPoint(x: CGFloat.infinity, y: .infinity), hi = CGPoint(x: -CGFloat.infinity, y: -.infinity)
        for i in 0..<8 {
            let l = SCNVector3(i & 1 == 0 ? a.x : c.x, i & 2 == 0 ? a.y : c.y, i & 4 == 0 ? a.z : c.z)
            let s = view.projectPoint(n.convertPosition(l, to: nil))
            lo.x = min(lo.x, CGFloat(s.x)); lo.y = min(lo.y, CGFloat(s.y))
            hi.x = max(hi.x, CGFloat(s.x)); hi.y = max(hi.y, CGFloat(s.y))
        }
        let r = CGRect(x: lo.x, y: lo.y, width: hi.x - lo.x, height: hi.y - lo.y)
        guard r.width > 1, r.height > 1 else { return nil }
        if band {
            let pad = min(32, r.height * 0.06)
            let above = p.y < r.minY && p.y >= r.minY - pad, below = p.y > r.maxY && p.y <= r.maxY + pad
            guard (above || below), p.x >= r.minX, p.x <= r.maxX else { return nil }
        }
        // Projected y grows downward on iOS like the touch point; macOS views are y-up, so flip there.
#if os(macOS)
        let fy = (r.maxY - p.y) / r.height
#else
        let fy = (p.y - r.minY) / r.height
#endif
        let x = max(0, min(frameW - 1, Int((p.x - r.minX) / r.width * CGFloat(frameW))))
        let y = max(0, min(frameH - 1, Int(fy * CGFloat(frameH))))
        lastTouch[id] = (x, y)
        return ScreenTouch(id: id, phase: phase, x: x, y: y)
    }

    /// Buttons are a few mm at real size (side keys show as a sliver edge-on): a touch that misses every part but lands
    /// within `keyPad` points of a button's on-screen box presses it. Nearest box wins. The display is hit first, so
    /// screen touches never get here.
    private static let keyPad: CGFloat = 18
    private func nearKey(_ view: SCNView, _ p: CGPoint) -> HWButton? {
        var best: (b: HWButton, d: CGFloat)?
        for (b, k) in keys {
            let n = k.node.presentation
            let (a, c) = n.boundingBox
            var lo = CGPoint(x: CGFloat.infinity, y: .infinity), hi = CGPoint(x: -CGFloat.infinity, y: -.infinity)
            for i in 0..<8 {
                let l = SCNVector3(i & 1 == 0 ? a.x : c.x, i & 2 == 0 ? a.y : c.y, i & 4 == 0 ? a.z : c.z)
                let s = view.projectPoint(n.convertPosition(l, to: nil))
                lo.x = min(lo.x, CGFloat(s.x)); lo.y = min(lo.y, CGFloat(s.y))
                hi.x = max(hi.x, CGFloat(s.x)); hi.y = max(hi.y, CGFloat(s.y))
            }
            let dx = max(lo.x - p.x, 0, p.x - hi.x), dy = max(lo.y - p.y, 0, p.y - hi.y)
            let d = (dx * dx + dy * dy).squareRoot()
            // The home button faces the user and is big enough to hit: only a little slop, or it eats the bezel.
            if d <= (b == .home ? 3 : Self.keyPad), d < (best?.d ?? .infinity) { best = (b, d) }
        }
        return best?.b
    }

    private func press(_ b: HWButton) {
        grab = .button(b)
        Haptic.light()
        backend.button(b, down: true)
        move(b, down: true)
    }

    private func move(_ b: HWButton, down: Bool) {
        guard let k = keys[b] else { return }
        k.node.removeAction(forKey: "key")
        let a = SCNAction.move(to: down ? k.down : k.rest, duration: down ? 0.05 : 0.12)
        a.timingMode = down ? .easeIn : .easeOut
        k.node.runAction(a, forKey: "key")
    }
}

#if os(macOS)
typealias PlatformColor = NSColor
typealias PlatformFloat = CGFloat   // SCNVector3 component

final class Phone3DSCNView: SCNView {
    weak var ctl: Phone3DController?
    override var acceptsFirstResponder: Bool { true }
    override func acceptsFirstMouse(for event: NSEvent?) -> Bool { true }
    override var mouseDownCanMoveWindow: Bool { false }
    /// View point (AppKit, y up) for hit tests, and the same flipped (y down) for drag deltas.
    private func pts(_ e: NSEvent) -> (CGPoint, CGPoint) {
        let p = convert(e.locationInWindow, from: nil)
        return (p, CGPoint(x: p.x, y: bounds.height - p.y))
    }
    override func mouseDown(with e: NSEvent) {
        let (p, q) = pts(e)
        ctl?.down(self, hit: p, at: q, taps: e.clickCount)
    }
    override func mouseDragged(with e: NSEvent) { let (p, q) = pts(e); ctl?.moved(self, hit: p, at: q) }
    override func mouseUp(with e: NSEvent) { ctl?.up(self, hit: pts(e).0) }
    override func scrollWheel(with e: NSEvent) { ctl?.zoom(1 - e.scrollingDeltaY * (e.hasPreciseScrollingDeltas ? 0.004 : 0.04)) }
    override func magnify(with e: NSEvent) { ctl?.zoom(1 - e.magnification) }
}

struct Phone3DScene: NSViewRepresentable {
    let phase: Phase
    let backend: EmulatorBackend
    let mode: StageMode
    let target: CGRect
    let size: CGSize
    let model: String
    let device: String      // DeviceDef.id: two devices can share one model
    let dropToken: Int
    let restore: Double?
    let swipe: ((Int) -> Void)?
    let neighbors: [Phone3DNeighbor]
    func makeCoordinator() -> Phone3DController { Phone3DController(backend: backend) }
    func makeNSView(context: Context) -> SCNView {
        let v = Phone3DSCNView(frame: .zero, options: nil)
        configure(v, context.coordinator)
        return v
    }
    func updateNSView(_ v: SCNView, context: Context) { update(context.coordinator, self) }
}
#else
typealias PlatformColor = UIColor
typealias PlatformFloat = Float

final class Phone3DSCNView: SCNView, UIGestureRecognizerDelegate {
    weak var ctl: Phone3DController?
    private var finger: UITouch?               // first finger: turn, swipe, buttons or the display (Phone3DController.down)
    private var onDisplay = Set<UITouch>()     // every finger on the display, the first included: guest multitouch
    override init(frame: CGRect, options: [String: Any]? = nil) {
        super.init(frame: frame, options: options)
        isMultipleTouchEnabled = true
        let pinch = UIPinchGestureRecognizer(target: self, action: #selector(pinch(_:)))
        pinch.delaysTouchesEnded = false   // else every release (Home double-press) arrives late
        pinch.delegate = self   // gestureRecognizerShouldBegin: never while a finger is on the display
        addGestureRecognizer(pinch)
    }
    required init?(coder: NSCoder) { fatalError() }
    @objc private func pinch(_ g: UIPinchGestureRecognizer) {
        ctl?.zoom(1 / g.scale)
        g.scale = 1
    }
    /// A pinch on the display is iOS's (Maps, Photos): the model only zooms from pinches off it.
    override func gestureRecognizerShouldBegin(_ g: UIGestureRecognizer) -> Bool { onDisplay.isEmpty }
    private static func id(_ f: UITouch) -> UInt64 { UInt64(UInt(bitPattern: Unmanaged.passUnretained(f).toOpaque())) }
    override func touchesBegan(_ t: Set<UITouch>, with e: UIEvent?) {
        var more: [(id: UInt64, p: CGPoint, phase: Int)] = []
        for f in t {
            let p = f.location(in: self)
            if finger == nil && onDisplay.isEmpty {
                finger = f
                ctl?.down(self, hit: p, at: p, taps: f.tapCount, id: Self.id(f))
                if ctl?.onScreen == true { onDisplay.insert(f) }
            } else if !onDisplay.isEmpty {   // another finger while the display is held: one more guest finger
                onDisplay.insert(f)
                more.append((Self.id(f), p, 0))
            }
        }
        if !more.isEmpty { ctl?.screen(self, more) }
    }
    override func touchesMoved(_ t: Set<UITouch>, with e: UIEvent?) {
        let s = t.filter { onDisplay.contains($0) }
        if !s.isEmpty { ctl?.screen(self, s.map { (Self.id($0), $0.location(in: self), 1) }) }
        guard let f = finger, t.contains(f), !onDisplay.contains(f) else { return }
        let p = f.location(in: self)
        ctl?.moved(self, hit: p, at: p)
    }
    override func touchesEnded(_ t: Set<UITouch>, with e: UIEvent?) {
        let s = t.filter { onDisplay.contains($0) }
        if !s.isEmpty {
            ctl?.screen(self, s.map { (Self.id($0), $0.location(in: self), 2) })
            onDisplay.subtract(s)
        }
        guard let f = finger, t.contains(f) else { return }
        if s.contains(f) { ctl?.screenDone() } else { ctl?.up(self, hit: f.location(in: self)) }
        finger = nil
    }
    override func touchesCancelled(_ t: Set<UITouch>, with e: UIEvent?) { touchesEnded(t, with: e) }
}

struct Phone3DScene: UIViewRepresentable {
    let phase: Phase
    let backend: EmulatorBackend
    let mode: StageMode
    let target: CGRect
    let size: CGSize
    let model: String
    let device: String      // DeviceDef.id: two devices can share one model
    let dropToken: Int
    let restore: Double?
    let swipe: ((Int) -> Void)?
    let neighbors: [Phone3DNeighbor]
    func makeCoordinator() -> Phone3DController { Phone3DController(backend: backend) }
    func makeUIView(context: Context) -> SCNView {
        let v = Phone3DSCNView(frame: .zero, options: nil)
        configure(v, context.coordinator)
        return v
    }
    func updateUIView(_ v: SCNView, context: Context) { update(context.coordinator, self) }
}
#endif

private func configure(_ v: Phone3DSCNView, _ c: Phone3DController) {
    v.ctl = c
    v.scene = c.scene
    v.delegate = c
    v.backgroundColor = .black
    v.antialiasingMode = .multisampling4X
    v.rendersContinuously = true
    v.preferredFramesPerSecond = 60
    v.allowsCameraControl = false
    v.pointOfView = c.cameraNode
}

private func update(_ c: Phone3DController, _ s: Phone3DScene) {
    let fresh = c.modelName.isEmpty
    let switched = !fresh && c.deviceID != s.device   // another device picked in the pager (may share the model)
    c.deviceID = s.device
    if switched {
        // The carousel brought the new device to the centre: swap it in, re-base the row and re-place the stage in
        // one transaction, so nothing on screen moves.
        SCNTransaction.begin()
        SCNTransaction.disableActions = true
        c.setModel(s.model)
        c.layout(mode: s.mode, target: s.target, size: s.size)
        c.recentre()
        c.setNeighbors(s.neighbors)
        SCNTransaction.commit()
    } else {
        c.setModel(s.model)
        c.layout(mode: s.mode, target: s.target, size: s.size)
        c.setNeighbors(s.neighbors)
    }
    c.setScreen(live: s.phase == .running, boot: s.phase == .booting, restore: s.restore)
    c.onSwipe = s.swipe
    if s.dropToken != c.dropToken {          // first sight in the picker: drop in
        c.dropToken = s.dropToken
        c.dropIn()
    } else if fresh && s.mode != .picker {   // came back over a running phone: just be there
        c.settle()
    }
}
