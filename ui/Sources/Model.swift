import SwiftUI
#if os(iOS)
import os
#endif

enum Route: Hashable { case graphics }

/// How the running phone is shown. real: the 3D model at real size, resting at the bottom (as the drawn phone was);
/// free: the 3D model centred, turned and zoomed by hand; adaptive: the screen fills the width (2D, no model).
enum DisplayMode: String, CaseIterable {
    case real, free, adaptive
    var title: String { ["Real Size", "Free", "Adaptive"][Self.allCases.firstIndex(of: self)!] }
    var symbol: String { ["iphone", "rotate.3d", "arrow.up.left.and.arrow.down.right"][Self.allCases.firstIndex(of: self)!] }
}

/// A device the startup picker shows (as its 3D model). The host boots the selected one (its --profile), each with
/// its own iOS package (App Support/.../ios6-ipsw[-<board>]).
struct DeviceDef: Identifiable, Hashable {
    let id: String          // board, e.g. n90ap
    let name: String
    let os: String          // default firmware (firmwares[0])
    let model: String       // Resources/<model>.usdz (3d/<model>/<model>.usdz)
    let profile: String     // native/profile: ios-user --profile (default firmware)
    let spec: PhoneSpec     // sizes (ui/Sources/Phone.swift)
    var extraFirmwares: [FirmwareDef] = []
    var beta = false        // the default firmware is in bring-up too (shown as beta)
    /// Firmwares the device can run; the first is the default. Each has its own iOS package (main.mm ipsw_pkg_dir).
    var firmwares: [FirmwareDef] { [FirmwareDef(os: os, profile: profile, beta: beta)] + extraFirmwares }
}
/// One iOS build for a device: its version and ios-user --profile. beta: bring-up, shown as such in the picker.
struct FirmwareDef: Hashable {
    let os: String
    let profile: String
    var beta = false
    var title: String { "iOS \(os)" + (beta ? " (beta)" : "") }
}
enum Tab: Hashable { case devices, settings }

/// IPA installs (guest installd, apprt/ios/guest/appinstalld.c): what the Install App row shows.
struct InstallState: Equatable {
    enum Kind { case none, waiting, installing, done, failed }
    var kind: Kind = .none
    var waiting = 0          // IPAs not started yet (queued until iOS runs, or behind the current one)
    var percent = 0
    var file = ""
    var detail = ""
}

/// Startup phase, as reported by the host app (apprt/ios/main.mm purplish_ui_poll).
/// ready = JIT done, waiting for the device to be picked in the startup list (raw 5; `order` gives the startup order).
/// needRootfs = no iOS package yet, waiting for buildRootfs(); installing = building it from the IPSW (after JIT).
/// priming = a new install's first boot, hidden behind the startup page; then booting/running at Setup.app.
/// off = iOS was powered off; picking the device boots it again (no app restart: the JIT stays set up).
enum Phase: Int {
    case failed = -1, starting = 0, jit = 1, preparing = 2, booting = 3, running = 4, ready = 5, needRootfs = 6, installing = 7, priming = 8, off = 9
    var order: Int {
        switch self {
        case .failed: return -1
        case .needRootfs: return 0
        case .installing: return 1
        case .starting: return 2
        case .jit: return 3
        case .preparing: return 4
        case .priming: return 5
        case .ready, .off: return 6
        case .booting: return 7
        case .running: return 8
        }
    }
}

/// Hardware buttons (native/host/display_ios.mm purplish_button ids).
enum HWButton: Int { case home = 0, power = 1, volUp = 2, volDown = 3, ringer = 4 }   // ringer: down = ring, up = silent

/// The seam to the emulator. iPhone: apprt/ios/Bridge.swift. Mac: apprt/mac/MacApp.swift. Simulator: ui/Sim/SimApp.swift (mock).
protocol EmulatorBackend: AnyObject {
    func screenView() -> PlatformView
    func button(_ b: HWButton, down: Bool)
    func openJITHelper()
    func start()        // boot iOS (phase .ready waits for it)
    func setProfile(_ p: String) -> Bool   // device picked (--profile, e.g. ios6.1.3:n41ap), before boot only; false = refused
    func buildRootfs()  // get iOS from Apple's IPSW (phase .needRootfs waits for it)
    func rootfsProgress() -> Double   // 0...1 while .installing
    func eraseDevice() -> Bool   // deletes the downloaded iOS (phase goes .needRootfs); true = iOS was running and powers off first
    func eraseIOS() -> Bool   // fresh iOS install (Setup.app at the next start), never boots; true = iOS was running and powers off
    func installIPA(path: String) -> Bool   // queue an IPA for iOS (the file at path is moved)
    func installPoll() -> (waiting: Int, status: String)   // status: "<state>\t<percent>\t<file>\t<detail>" or ""
    func poll() -> (phase: Int, status: String, frames: UInt64)
    func jailbreak()    // Cydia bootstrap into iOS's data (download, then iOS restarts for it if it runs)
    func jailbreakPoll() -> (state: Int, progress: Double, message: String)   // state: JailbreakState raw value
    func setUpscale(mode: Int, stops: Float)   // native/host/upscale.mm: 0 smooth, 1 FSR; stops 0 = sharpest
    /// Precompiled system code (iOS 8+, native/cpu/jit_pcache.cpp): iPhone only.
    var hasPrecompile: Bool { get }
    func setPrecompile(_ on: Bool)             // from the next iOS start
    func precompileInfo() -> (bytes: Int64, state: Int)   // state: 0 none, 1 ready, 2 recording now
    func resetPrecompile()                     // deletes it; the next start records it again
    func frameImage() -> CGImage?   // latest guest frame (3D phone)
    func touch(phase: Int, x: Int, y: Int)   // one finger in guest screen pixels: 0 began, 1 moved, 2 ended
    func touches(_ t: [ScreenTouch])          // multitouch: the fingers that changed in one host event (3D phone)
}

/// One guest finger in screen pixels; id stays the same while the finger is down (UITouch pointer, 0 for the mouse).
struct ScreenTouch { let id: UInt64; let phase: Int; let x: Int; let y: Int }

/// Settings > Graphics > Upscaling. Sharp = AMD FSR1 when the screen is drawn bigger than 640x960.
enum Upscaler: Int, CaseIterable { case smooth = 0, sharp = 1 }
/// FSR sharpen strength, as RCAS stops (0 = sharpest).
enum Sharpness: Int, CaseIterable {
    case low = 0, medium = 1, high = 2
    var stops: Float { [1.0, 0.2, 0.0][rawValue] }
    var title: String { ["Low", "Medium", "High"][rawValue] }
}

/// 3D phone (ui/Sources/Phone3D.swift): the live frame for the model's display, and touches from it. Defaults keep
/// other backends (the Simulator mock) building.
extension EmulatorBackend {
    func frameImage() -> CGImage? { nil }
    func touch(phase: Int, x: Int, y: Int) {}
    /// Backends without multitouch (macOS mouse, Simulator mock): the first finger only.
    func touches(_ t: [ScreenTouch]) { if let f = t.first { touch(phase: f.phase, x: f.x, y: f.y) } }
    func setProfile(_ p: String) -> Bool { true }
    var hasPrecompile: Bool { false }
    func setPrecompile(_ on: Bool) {}
    func precompileInfo() -> (bytes: Int64, state: Int) { (0, 0) }
    func resetPrecompile() {}
}

/// Settings > Jailbreak (apprt/ios/main.mm purplish_jailbreak_poll). done = Cydia is in iOS's data (Erase removes it).
enum JailbreakState: Int { case failed = -1, none = 0, downloading = 1, pending = 2, installing = 3, done = 4 }

final class EmuModel: ObservableObject {
    let backend: EmulatorBackend
    var deviceName: String { device.name }
    var osVersion: String { firmware.os }

    @Published var phase: Phase = .starting
    @Published var status = ""
    /// Phone screen vs startup page. Showing the phone always lands in Real Size (the 3D model glides down from the
    /// picker); Free and Adaptive are picked afterwards from the corner menu.
    @Published var showPhone = false {
        didSet { if showPhone && !oldValue && Phone3DController.available { displayMode = .real } }
    }
    @Published var showSettings = false    // startup page as a sheet over the phone
    @Published var path: [Route] = []
    @Published var tab: Tab = .devices { didSet { if tab != oldValue { path = [] } } }
    /// The host waits for the JIT debugger forever (main.mm); after this long in the foreground the UI calls it an error.
    @Published var jitStuck = false
    private var jitWait = 0.0

    // Saved to Documents/purplish.env, read by the app at launch (main.mm): apply next start.
    @Published var graphics: Bool { didSet { setEnv("PURPLISH_GL", graphics ? nil : "off") } }
    @Published var perfLog: Bool { didSet { setEnv("PURPLISH_PERF", perfLog ? "1" : nil) } }
    /// JIT cache (code pool) in MB, 0 = Automatic (JitCache.auto). iPhone only: the Mac has no pool.
    @Published var jitCacheMB: Int { didSet { setEnv("PURPLISH_POOL_MB", jitCacheMB > 0 ? String(jitCacheMB) : nil) } }
    /// Precompiled system code (iOS 8+). Saved to purplish.env for later launches; the running app uses it from the
    /// next iOS start.
    @Published var precompile: Bool {
        didSet { writeEnv("PURPLISH_PCACHE", precompile ? nil : "0"); backend.setPrecompile(precompile) }
    }
    @Published var precompileBytes: Int64 = 0
    @Published var precompileState = 0   // 0 none, 1 ready, 2 recording now
    var precompileAvailable: Bool { backend.hasPrecompile && (Int(osVersion.split(separator: ".").first ?? "") ?? 0) >= 8 }
    func refreshPrecompile() {
        let i = backend.precompileInfo()
        if i.bytes != precompileBytes { precompileBytes = i.bytes }
        if i.state != precompileState { precompileState = i.state }
    }
    func resetPrecompile() { backend.resetPrecompile(); refreshPrecompile() }
    @Published var rootfsProgress = 0.0
    @Published var eraseQueued = false
    /// Erase iPhone: never starts iOS. Running = it powers off and is erased (the page shows it off); off = erased now;
    /// not started yet = erased when it starts. Either way the next start shows Setup.
    @Published var erased = false
    func eraseIOS() {
        let wasUp = phase == .running || phase == .booting || phase == .off
        _ = backend.eraseIOS()
        if wasUp { erased = true } else { eraseQueued = true }
    }
    /// Erase Device: deletes the downloaded iOS. Running = it powers off first; the page then asks to download iOS again.
    func eraseDevice() {
        _ = backend.eraseDevice()
        eraseQueued = false
        erased = false
        jailbreak = .none
    }
    @Published var jailbreak = JailbreakState.none
    @Published var jailbreakProgress = 0.0
    @Published var jailbreakError = ""
    func startJailbreak() {
        backend.jailbreak()
        tick()
    }
    @Published var settingsChanged = false
    /// Adaptive screen: the iOS screen fills the width, only the Home button below; off = iPhone 4 drawn at real size.
    /// A UI choice, applies at once (UserDefaults, not purplish.env).
    @Published var displayMode: DisplayMode = EmuModel.savedDisplayMode() {
        didSet { UserDefaults.standard.set(displayMode.rawValue, forKey: "displayMode") }
    }
    /// The 2D adaptive layout (PhoneView). Also when the 3D model is missing from the bundle: then PhoneView draws
    /// the phone for Real Size and Free too.
    var adaptive: Bool {
        get { displayMode == .adaptive }
        set { displayMode = newValue ? .adaptive : .real }
    }
    private static func savedDisplayMode() -> DisplayMode {
        let d = UserDefaults.standard
        if let s = d.string(forKey: "displayMode"), let m = DisplayMode(rawValue: s) { return m }
        return d.bool(forKey: "adaptiveScreen") ? .adaptive : d.bool(forKey: "phone3D") ? .free : .real   // older settings
    }
    /// Release order (picker left to right). The default device is `defaultProfile` (iPhone 4), not devices[0].
    let devices = [
        // iPhone (2007, a.k.a. iPhone 2G): iOS 1.0 only (bring-up).
        DeviceDef(id: "m68ap", name: "iPhone", os: "1.0", model: "iphone2g", profile: "ios1.0:m68ap", spec: .iphone2g),
        // iPhone 3G: iOS 2.0 only (bring-up). Same shell as the 3GS: own model (3d/iphone3g, grey back print), 3GS sizes.
        DeviceDef(id: "n82ap", name: "iPhone 3G", os: "2.0", model: "iphone3g", profile: "ios2.0:n82ap", spec: .iphone3gs),
        // iPhone 3GS: iOS 3.1.3 only (bring-up).
        DeviceDef(id: "n88ap", name: "iPhone 3GS", os: "3.1.3", model: "iphone3gs", profile: "ios3.1.3:n88ap", spec: .iphone3gs),
        DeviceDef(id: "n90ap", name: "iPhone 4", os: "6.1.3", model: "iphone4", profile: "ios6.1.3", spec: .iphone4,
                  extraFirmwares: [FirmwareDef(os: "7.1.2", profile: "ios7.1.2", beta: true),
                                   FirmwareDef(os: "4.2.1", profile: "ios4.2.1", beta: true)]),
        DeviceDef(id: "n41ap", name: "iPhone 5", os: "6.1.3", model: "iphone5", profile: "ios6.1.3:n41ap", spec: .iphone5,
                  extraFirmwares: [FirmwareDef(os: "7.1.2", profile: "ios7.1.2:n41ap", beta: true)]),
        // iPhone 5s: iOS 7.1.2 and 7.0.1 (A7 / arm64 bring-up). No 5s 3D model yet: the iPhone 5 one, same sizes.
        DeviceDef(id: "n51ap", name: "iPhone 5s", os: "7.1.2", model: "iphone5", profile: "ios7.1.2:n51ap", spec: .iphone5,
                  extraFirmwares: [FirmwareDef(os: "7.0.1", profile: "ios7.0.1:n51ap", beta: true),
                                   FirmwareDef(os: "8.0", profile: "ios8.0:n51ap", beta: true)], beta: true),
    ]
    let defaultProfile = "ios6.1.3"
    /// The picked device. Switching works while iOS is not running (canSwitchDevice: before the first boot or powered
    /// off; the host then starts a fresh run for it). The host checks that device's iOS package (phase .ready or .needRootfs). Saved in purplish.env (PURPLISH_PROFILE) for the next launch.
    @Published var deviceIndex = 0 {
        didSet {
            guard deviceIndex != oldValue else { return }
            let fw = firmwareIndex
            firmwareIndex = min(EmuModel.savedFirmware(device.id), device.firmwares.count - 1)
            if !backend.setProfile(profile) { deviceIndex = oldValue; firmwareIndex = fw; return }
            PhoneSpec.current = device.spec
            PhoneSpec.setFirmware(profile)
            saveProfile()
        }
    }
    var device: DeviceDef { devices[deviceIndex] }
    /// The picked firmware of the picked device (index into device.firmwares), switched like the device (canSwitchDevice).
    /// Remembered per device (UserDefaults) and, for the current one, in purplish.env (PURPLISH_PROFILE).
    @Published private(set) var firmwareIndex = 0
    var firmware: FirmwareDef { device.firmwares[min(firmwareIndex, device.firmwares.count - 1)] }
    var profile: String { firmware.profile }
    func selectFirmware(_ i: Int) {
        guard i != firmwareIndex, i >= 0, i < device.firmwares.count, canSwitchDevice else { return }
        let old = firmwareIndex
        firmwareIndex = i
        if !backend.setProfile(profile) { firmwareIndex = old; return }
        PhoneSpec.setFirmware(profile)
        UserDefaults.standard.set(i, forKey: "firmware." + device.id)
        saveProfile()
    }
    private static func savedFirmware(_ id: String) -> Int { UserDefaults.standard.integer(forKey: "firmware." + id) }
    private func saveProfile() { writeEnv("PURPLISH_PROFILE", profile == defaultProfile ? nil : profile) }
    /// Picker swipe: next (+1) or previous (-1) device, wrapping.
    func switchDevice(by d: Int) {
        guard canSwitchDevice else { return }
        withAnimation { deviceIndex = (deviceIndex + d + devices.count) % devices.count }
    }
    var canSwitchDevice: Bool { devices.count > 1 && (phase == .ready || phase == .needRootfs || phase == .off) }
    /// Screen upscaling: UI choice, applies at once (UserDefaults).
    @Published var upscaler = Upscaler(rawValue: UserDefaults.standard.object(forKey: "upscaler") as? Int ?? 1) ?? .sharp {
        didSet { UserDefaults.standard.set(upscaler.rawValue, forKey: "upscaler"); applyUpscale() }
    }
    @Published var sharpness = Sharpness(rawValue: UserDefaults.standard.object(forKey: "sharpness") as? Int ?? 1) ?? .medium {
        didSet { UserDefaults.standard.set(sharpness.rawValue, forKey: "sharpness"); applyUpscale() }
    }
    func applyUpscale() { backend.setUpscale(mode: upscaler.rawValue, stops: sharpness.stops) }
    @Published var silent = false   // ring/silent switch (the guest boots with ring)
    @Published var install = InstallState()
    @Published var installError: String?

    /// File picked in Files: copy it into the app (off the main thread: IPAs can be large), then queue it for iOS.
    func installIPA(from url: URL) {
        DispatchQueue.global(qos: .userInitiated).async { [weak self] in
            let scoped = url.startAccessingSecurityScopedResource()
            defer { if scoped { url.stopAccessingSecurityScopedResource() } }
            let tmp = FileManager.default.temporaryDirectory.appendingPathComponent(url.lastPathComponent)
            try? FileManager.default.removeItem(at: tmp)
            var err: String?
            do { try FileManager.default.copyItem(at: url, to: tmp) } catch {
                err = "Could not read \(url.lastPathComponent): \(error.localizedDescription)"
            }
            DispatchQueue.main.async {
                guard let self else { return }
                if err == nil && !self.backend.installIPA(path: tmp.path) { err = "Could not add \(url.lastPathComponent)." }
                if let err { self.installError = err }
                self.tick()
            }
        }
    }

    func toggleRinger() {
        silent.toggle()
        backend.button(.ringer, down: !silent)
    }

    private var timer: Timer?
    private var autoShown = false
    private var restoring = false     // a restore ran: its first boot shows the phone at once (Real Size)
    private let envURL: URL

    init(backend: EmulatorBackend) {
        self.backend = backend
        envURL = PlatformInfo.documentsURL.appendingPathComponent("purplish.env")
        let env = EmuModel.readEnv(envURL)
        graphics = env["PURPLISH_GL"] != "off"
        perfLog = (Int(env["PURPLISH_PERF"] ?? "0") ?? 0) != 0
        jitCacheMB = Int(env["PURPLISH_POOL_MB"] ?? "") ?? 0
        precompile = env["PURPLISH_PCACHE"] != "0"
        // The device the host boots: launch env (tests) wins over purplish.env, as in the host.
        let prof = ProcessInfo.processInfo.environment["PURPLISH_PROFILE"] ?? env["PURPLISH_PROFILE"] ?? defaultProfile
        let known = devices.contains { $0.firmwares.contains { $0.profile == prof } }
        let want = known ? prof : defaultProfile   // unknown saved profile: the default device, not devices[0]
        if let i = devices.firstIndex(where: { $0.firmwares.contains { $0.profile == want } }) {
            _deviceIndex = Published(initialValue: i)
            _firmwareIndex = Published(initialValue: devices[i].firmwares.firstIndex { $0.profile == want } ?? 0)
            PhoneSpec.current = devices[i].spec
            PhoneSpec.setFirmware(want)
        }
        applyUpscale()   // didSet does not run for the saved values
        // The Pushed Package switch is gone: drop a saved PURPLISH_ROOTFS so the app boots the IPSW build again.
        // (Testing with the pushed package: launch env from apprt/ios/run.sh, which purplish.env does not touch.)
        if env["PURPLISH_ROOTFS"] != nil, let s = try? String(contentsOf: envURL, encoding: .utf8) {
            let lines = s.split(whereSeparator: \.isNewline).filter { !$0.hasPrefix("PURPLISH_ROOTFS=") }
            try? (lines.joined(separator: "\n") + (lines.isEmpty ? "" : "\n")).write(to: envURL, atomically: true, encoding: .utf8)
        }
        // StikDebug sends the app to the background: count JIT wait from the app coming back, not from the start.
        NotificationCenter.default.addObserver(forName: PlatformInfo.didBecomeActive, object: nil, queue: .main) { [weak self] _ in
            self?.jitWait = 0
            self?.jitStuck = false
        }
        timer = Timer.scheduledTimer(withTimeInterval: 0.25, repeats: true) { [weak self] _ in self?.tick() }
        tick()
    }

    private func tick() {
        let p = backend.poll()
        var ph = Phase(rawValue: p.phase) ?? .starting
        if p.frames > 0 && ph == .booting { ph = .running }   // only a boot in progress (no stale frames on the startup page)
        if ph == .off && phase != .off {   // powered off: back to the startup page; the next boot shows the phone again
            autoShown = false
            showSettings = false
            path = []
            withAnimation(.easeInOut(duration: 0.4)) { showPhone = false }
        }
        if ph != phase { phase = ph }
        if ph == .installing || ph == .priming { restoring = true }
        if restoring && (ph == .booting || ph == .running) {
            restoring = false
            autoShown = true
            withAnimation(.easeInOut(duration: 0.4)) { showPhone = true }
        } else if ph == .needRootfs || ph == .failed { restoring = false }
        if p.status != status { status = p.status }
        if ph == .jit {
            if PlatformInfo.isActive { jitWait += 0.25 }
        } else { jitWait = 0 }
        let stuck = jitWait >= 10
        if stuck != jitStuck { jitStuck = stuck }
        if ph == .installing || ph == .priming {
            let r = backend.rootfsProgress()
            if abs(r - rootfsProgress) >= 0.001 { rootfsProgress = r }
        }
        let ip = backend.installPoll()
        var st = InstallState(waiting: ip.waiting)
        let f = ip.status.split(separator: "\t", omittingEmptySubsequences: false).map(String.init)
        if f.count >= 4 {
            st.percent = Int(f[1]) ?? 0
            st.file = f[2]
            st.detail = f[3]
            switch f[0] {
            case "installing": st.kind = .installing
            case "done": st.kind = .done
            case "failed": st.kind = .failed
            default: break
            }
        }
        if st.kind == .none && st.waiting > 0 { st.kind = .waiting }
        // installd refused it: say so once (success needs no word, the icon shows up on the Home screen).
        if st.kind == .failed && (install.kind != .failed || install.file != st.file) {
            installError = "\(st.file) did not install: \(st.detail)."
        }
        if st != install { install = st }
        let jb = backend.jailbreakPoll()
        let js = JailbreakState(rawValue: jb.state) ?? .none
        if js != jailbreak { jailbreak = js }
        if abs(jb.progress - jailbreakProgress) >= 0.01 || (jb.progress == 0) != (jailbreakProgress == 0) { jailbreakProgress = jb.progress }
        if jb.message != jailbreakError { jailbreakError = jb.message }
        // iOS is on (booting or running): the phone is shown once per boot; after that Show iPhone brings it back.
        if (ph == .booting || ph == .running) && !autoShown {
            autoShown = true
            withAnimation(.easeInOut(duration: 0.4)) { showPhone = true }
        }
    }

    /// Device picked in the startup list while .ready: boot iOS and show the phone (boot logo).
    func start() {
        guard phase == .ready || phase == .off else { return }
        phase = .booting
        eraseQueued = false   // a queued erase happens in this boot
        erased = false
        backend.start()
        openPhone()
    }

    /// Restore tapped while .needRootfs.
    func buildRootfs() {
        guard phase == .needRootfs else { return }
        showSettings = false      // the restore plays on the 3D phone
        rootfsProgress = 0
        phase = .installing
        backend.buildRootfs()
    }

    func push(_ r: Route) { withAnimation(.easeInOut(duration: 0.3)) { path.append(r) } }
    func pop() { withAnimation(.easeInOut(duration: 0.3)) { _ = path.popLast() } }

    func openPhone() {
        showSettings = false
        withAnimation(.easeInOut(duration: 0.35)) { showPhone = true }
    }

    // MARK: purplish.env (KEY=VALUE lines; other keys kept as they are)

    static func readEnv(_ url: URL) -> [String: String] {
        guard let s = try? String(contentsOf: url, encoding: .utf8) else { return [:] }
        var d: [String: String] = [:]
        for line in s.split(whereSeparator: \.isNewline) {
            guard !line.hasPrefix("#"), let eq = line.firstIndex(of: "="), eq != line.startIndex else { continue }
            d[String(line[..<eq])] = String(line[line.index(after: eq)...])
        }
        return d
    }

    /// value nil = remove the key (use the app default).
    private func setEnv(_ key: String, _ value: String?) {
        writeEnv(key, value)
        settingsChanged = true
    }

    /// Saves without the "quit and open again" note (the host already uses the value).
    private func writeEnv(_ key: String, _ value: String?) {
        let old = (try? String(contentsOf: envURL, encoding: .utf8)) ?? ""
        var lines = old.split(whereSeparator: \.isNewline).map(String.init).filter { !$0.hasPrefix(key + "=") }
        if let value { lines.append("\(key)=\(value)") }
        try? (lines.joined(separator: "\n") + (lines.isEmpty ? "" : "\n")).write(to: envURL, atomically: true, encoding: .utf8)
    }
}

/// JIT cache sizes for Settings. Automatic matches auto_pool_mb() in apprt/ios/main.mm: tier by RAM
/// (7 GB+ 384 (8 GB phones report ~7.4), 6 GB 256, 4 GB 192, less 128), capped so pool + ~1.2 GB emulator + 300 MB spare fit under the
/// memory iOS lets the app use (os_proc_available_memory).
enum JitCache {
    static let choices = [128, 192, 256, 384, 512]
    static var ramGB: Int { Int((ProcessInfo.processInfo.physicalMemory + (512 << 20)) >> 30) }
    static var availableMB: Int {
        #if os(iOS)
        return Int(os_proc_available_memory() >> 20)
        #else
        return 0
        #endif
    }
    static var auto: Int {
        var mb = ramGB >= 7 ? 384 : ramGB >= 6 ? 256 : ramGB >= 4 ? 192 : 128
        let avail = availableMB
        if avail > 0 { while mb > 96 && mb > avail - 1500 { mb -= 32 } }
        return mb
    }
    /// A fixed size that leaves less than 300 MB spare now: may be killed by iOS (jetsam) under load.
    static func risky(_ mb: Int) -> Bool { availableMB > 0 && mb > availableMB - 1500 }
}
