import SwiftUI
import UIKit

/// An iOS app installed in the emulator (icon rows).
struct AppDef: Identifiable, Hashable {
    let id: String          // bundle id
    let name: String
    let version: String
    let size: String
    let symbol: String
    let top: Color
    let bottom: Color
}

enum Route: Hashable { case about }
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
/// needRootfs = no iOS package yet, waiting for buildRootfs(); installing = building it from the IPSW (before JIT).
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

/// The seam to the emulator. Device: apprt/ios/Bridge.swift. Simulator: ui/Sim/SimApp.swift (mock).
protocol EmulatorBackend: AnyObject {
    func screenView() -> UIView
    func button(_ b: HWButton, down: Bool)
    func openJITHelper()
    func start()        // boot iOS (phase .ready waits for it)
    func buildRootfs()  // get iOS from Apple's IPSW (phase .needRootfs waits for it)
    func rootfsProgress() -> Double   // 0...1 while .installing
    func eraseIOS() -> Bool   // fresh iOS install (Setup.app at the next start), never boots; true = iOS was running and powers off
    func installIPA(path: String) -> Bool   // queue an IPA for iOS (the file at path is moved)
    func installPoll() -> (waiting: Int, status: String)   // status: "<state>\t<percent>\t<file>\t<detail>" or ""
    func poll() -> (phase: Int, status: String, frames: UInt64)
    func jailbreak()    // Cydia bootstrap into iOS's data (download, then iOS restarts for it if it runs)
    func jailbreakPoll() -> (state: Int, progress: Double, message: String)   // state: JailbreakState raw value
}

/// Settings > Jailbreak (apprt/ios/main.mm purplish_jailbreak_poll). done = Cydia is in iOS's data (Erase removes it).
enum JailbreakState: Int { case failed = -1, none = 0, downloading = 1, pending = 2, installing = 3, done = 4 }

final class EmuModel: ObservableObject {
    let backend: EmulatorBackend
    let deviceName = "iPhone 4"
    let osVersion = "6.1.3"

    @Published var phase: Phase = .starting
    @Published var status = ""
    @Published var showPhone = false       // phone screen vs startup page
    @Published var showSettings = false    // startup page as a sheet over the phone
    @Published var path: [Route] = []
    @Published var tab: Tab = .devices { didSet { if tab != oldValue { path = [] } } }
    /// The host waits for the JIT debugger forever (main.mm); after this long in the foreground the UI calls it an error.
    @Published var jitStuck = false
    private var jitWait = 0.0

    // Saved to Documents/purplish.env, read by the app at launch (main.mm): apply next start.
    @Published var graphics: Bool { didSet { setEnv("PURPLISH_GL", graphics ? nil : "off") } }
    @Published var perfLog: Bool { didSet { setEnv("PURPLISH_PERF", perfLog ? "1" : nil) } }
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
    @Published var jailbreak = JailbreakState.none
    @Published var jailbreakProgress = 0.0
    @Published var jailbreakError = ""
    func startJailbreak() {
        backend.jailbreak()
        tick()
    }
    @Published var settingsChanged = false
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
    private let envURL: URL

    init(backend: EmulatorBackend) {
        self.backend = backend
        envURL = FileManager.default.urls(for: .documentDirectory, in: .userDomainMask)[0].appendingPathComponent("purplish.env")
        let env = EmuModel.readEnv(envURL)
        graphics = env["PURPLISH_GL"] != "off"
        perfLog = (Int(env["PURPLISH_PERF"] ?? "0") ?? 0) != 0
        // The Pushed Package switch is gone: drop a saved PURPLISH_ROOTFS so the app boots the IPSW build again.
        // (Testing with the pushed package: launch env from apprt/ios/run.sh, which purplish.env does not touch.)
        if env["PURPLISH_ROOTFS"] != nil, let s = try? String(contentsOf: envURL, encoding: .utf8) {
            let lines = s.split(whereSeparator: \.isNewline).filter { !$0.hasPrefix("PURPLISH_ROOTFS=") }
            try? (lines.joined(separator: "\n") + (lines.isEmpty ? "" : "\n")).write(to: envURL, atomically: true, encoding: .utf8)
        }
        // StikDebug sends the app to the background: count JIT wait from the app coming back, not from the start.
        NotificationCenter.default.addObserver(forName: UIApplication.didBecomeActiveNotification, object: nil, queue: .main) { [weak self] _ in
            self?.jitWait = 0
            self?.jitStuck = false
        }
        timer = Timer.scheduledTimer(withTimeInterval: 0.25, repeats: true) { [weak self] _ in self?.tick() }
        tick()
    }

    private func tick() {
        let p = backend.poll()
        var ph = Phase(rawValue: p.phase) ?? .starting
        if p.frames > 0 && ph != .failed && ph != .priming && ph != .off { ph = .running }
        if ph == .off && phase != .off {   // powered off: back to the startup page; the next boot shows the phone again
            autoShown = false
            showSettings = false
            path = []
            withAnimation(.easeInOut(duration: 0.4)) { showPhone = false }
        }
        if ph != phase { phase = ph }
        if p.status != status { status = p.status }
        if ph == .jit {
            if UIApplication.shared.applicationState == .active { jitWait += 0.25 }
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
        if ph == .running && !autoShown {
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

    /// Download tapped while .needRootfs.
    func buildRootfs() {
        guard phase == .needRootfs else { return }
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
        let old = (try? String(contentsOf: envURL, encoding: .utf8)) ?? ""
        var lines = old.split(whereSeparator: \.isNewline).map(String.init).filter { !$0.hasPrefix(key + "=") }
        if let value { lines.append("\(key)=\(value)") }
        try? (lines.joined(separator: "\n") + (lines.isEmpty ? "" : "\n")).write(to: envURL, atomically: true, encoding: .utf8)
        settingsChanged = true
    }
}

struct AppIconView: View {
    let app: AppDef
    var size: CGFloat = 57

    var body: some View {
        let radius = size * 0.225
        ZStack {
            RoundedRectangle(cornerRadius: radius)
                .fill(LinearGradient(colors: [app.top, app.bottom], startPoint: .top, endPoint: .bottom))
            Image(systemName: app.symbol)
                .font(.system(size: size * 0.5, weight: .semibold))
                .foregroundColor(.white)
                .shadow(color: .black.opacity(0.35), radius: 1, y: 1)
            GlossShape()
                .fill(LinearGradient(colors: [.white.opacity(0.6), .white.opacity(0.1)], startPoint: .top, endPoint: .bottom))
                .clipShape(RoundedRectangle(cornerRadius: radius))
                .padding(0.5)
            RoundedRectangle(cornerRadius: radius).strokeBorder(.black.opacity(0.35), lineWidth: 0.7)
        }
        .frame(width: size, height: size)
        .shadow(color: .black.opacity(size > 40 ? 0.45 : 0.2), radius: size > 40 ? 2 : 0.5, y: size > 40 ? 2 : 0)
    }
}
