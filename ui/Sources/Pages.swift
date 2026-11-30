import SwiftUI
import UniformTypeIdentifiers

/// Pinstripe page with nav bar and scrolling content.
struct Page<Content: View>: View {
    let title: String
    var backTitle: String? = nil
    var onBack: (() -> Void)? = nil
    var rightTitle: String? = nil
    var onRight: (() -> Void)? = nil
    @ViewBuilder var content: Content

    var body: some View {
        ZStack {
            Pinstripe()
            VStack(spacing: 0) {
                NavBar(title: title) {
                    if let backTitle, let onBack { BarButton(title: backTitle, back: true, action: onBack) }
                } right: {
                    if let rightTitle, let onRight { BarButton(title: rightTitle, action: onRight) }
                }
                ScrollView { content.padding(.bottom, 30) }
            }
        }
    }
}

/// Startup tabs (Devices, Settings) + their subpages: full screen at launch, a sheet over the phone later.
struct StartNav: View {
    @EnvironmentObject var m: EmuModel
    var inSheet = false

    var body: some View {
        ZStack {
            Color.black.ignoresSafeArea()
            VStack(spacing: 0) {
                ZStack {
                    if let r = m.path.last {
                        switch r {
                        case .about: AboutPage(inSheet: inSheet).transition(.move(edge: .trailing))
                        }
                    } else {
                        switch m.tab {
                        case .devices: DevicesPage(inSheet: inSheet)
                        case .settings: SettingsPage(inSheet: inSheet).transition(.move(edge: .leading))
                        }
                    }
                }
                .frame(maxHeight: .infinity)
                .clipped()
                TabBar6(items: [.init(tag: Tab.devices, title: "Devices", symbol: "iphone"),
                                .init(tag: Tab.settings, title: "Settings", symbol: "gearshape.fill")],
                        selection: $m.tab)
            }
            VStack(spacing: 0) {
                Color.clear.frame(height: 0).background(StatusBarBackground().ignoresSafeArea(edges: .top))
                Spacer()
            }
            .allowsHitTesting(false)
        }
    }
}

// MARK: Devices

struct DevicesPage: View {
    @EnvironmentObject var m: EmuModel
    var inSheet = false

    /// Startup still going on its own: the header spinner is all that shows.
    private var busy: Bool {
        switch m.phase {
        case .starting, .preparing, .booting, .priming, .installing: return true
        case .jit: return !m.jitStuck
        default: return false
        }
    }

    /// The device row works once iOS is ready to start (or already up: then it shows the phone).
    private var deviceAction: (() -> Void)? {
        switch m.phase {
        case .ready, .off: return { m.start() }
        case .booting, .running: return { m.openPhone() }
        default: return nil
        }
    }

    private var footer: String? {
        switch m.phase {
        case .needRootfs:
            return "Purplish builds iOS \(m.osVersion) from Apple's restore file. It downloads about 940 MB and needs 3 GB free. An .ipsw in Purplish's Documents folder (Files app) is used instead, if there is one."
        case .installing: return "Getting iOS \(m.osVersion). Keep Purplish open."
        case .priming: return "iOS is setting itself up, like a new iPhone. This takes about two minutes, once."
        case .ready: return "Tap \(m.deviceName) to start iOS \(m.osVersion)."
        case .off: return "\(m.deviceName) is turned off. Tap it to turn it on again."
        default: return nil
        }
    }

    /// Startup errors: the host failed (memory, package, boot), or JIT never came on.
    private var error: (title: String, text: String)? {
        if m.phase == .failed {
            let s = m.status
            let title = s.localizedCaseInsensitiveContains("memory") ? "Could Not Prepare Memory" : "Could Not Start iOS"
            return (title, s.isEmpty ? "Quit Purplish and open it again." : s)
        }
        if m.phase == .jit && m.jitStuck {
            return ("JIT Not Enabled", "Purplish needs JIT from StikDebug. Open StikDebug, enable JIT for Purplish, then come back.")
        }
        return nil
    }

    var body: some View {
        Page(title: "Devices", rightTitle: inSheet ? "Done" : nil, onRight: inSheet ? { m.showSettings = false } : nil) {
            Section6(header: "Choose a Device", footer: footer, busy: busy) {
                let action = deviceAction
                Row6(m.deviceName, symbol: "iphone", color: Color(red: 0.2, green: 0.45, blue: 0.85),
                     value: m.phase == .off ? "Off" : "iOS \(m.osVersion)", chevron: action != nil, last: true, action: action)
                    .opacity(action == nil ? 0.4 : 1)
                    .animation(.easeInOut(duration: 0.25), value: action == nil)
            }
            if m.phase == .needRootfs {
                BigButton(title: "Download iOS \(m.osVersion)", style: .green) { m.buildRootfs() }
            }
            if m.phase == .installing || m.phase == .priming {
                ProgressView(value: m.rootfsProgress)
                    .tint(Theme.link)
                    .padding(.horizontal, 20).padding(.top, 10)
            }
            if let e = error {
                Section6(footer: e.text) {
                    Row6(e.title, symbol: "exclamationmark.triangle.fill", color: Color(red: 0.85, green: 0.2, blue: 0.15), last: true)
                }
                if m.phase == .jit {
                    BigButton(title: "Open StikDebug", style: .green) { m.backend.openJITHelper() }
                }
            }
            if m.perfLog && !m.status.isEmpty && m.phase != .failed {
                Text(m.status)
                    .font(.system(size: 11, design: .monospaced))
                    .foregroundColor(Theme.headerText.opacity(0.8))
                    .lineLimit(2)
                    .frame(maxWidth: .infinity, alignment: .leading)
                    .padding(.horizontal, 20).padding(.top, 10)
            }
            InstallSection()
        }
    }
}

// MARK: Settings

struct SettingsPage: View {
    @EnvironmentObject var m: EmuModel
    var inSheet = false
    @State private var confirmErase = false

    var body: some View {
        Page(title: "Settings", rightTitle: inSheet ? "Done" : nil, onRight: inSheet ? { m.showSettings = false } : nil) {
            Section6(footer: m.settingsChanged ? "Saved. Quit Purplish and open it again to use the new settings."
                                               : "Changes take effect the next time Purplish starts.") {
                Row6("Graphics (GPU)", symbol: "cube.fill", color: .purple) { IOS6Switch(on: $m.graphics) }
                Row6("Performance Log", symbol: "speedometer", color: .orange, last: true) { IOS6Switch(on: $m.perfLog) }
            }
            Group {
                Section6(footer: m.eraseQueued || m.erased ? "Erased. iOS \(m.osVersion) starts fresh, with Setup, when you start it."
                                               : "Starts iOS \(m.osVersion) fresh, like a new iPhone. Your settings and data in iOS are lost.") {
                    Row6("Erase iPhone", symbol: "trash.fill", color: Color(red: 0.8, green: 0.15, blue: 0.15),
                         check: m.eraseQueued || m.erased, last: true) { if !(m.eraseQueued || m.erased) { confirmErase = true } }
                }
                .alert("Erase iPhone?", isPresented: $confirmErase) {
                    Button("Erase", role: .destructive) { m.eraseIOS() }
                    Button("Cancel", role: .cancel) {}
                } message: { Text(m.phase == .running || m.phase == .booting ? "iOS \(m.osVersion) turns off and all its settings and data are deleted."
                                                                    : "All settings and data in iOS \(m.osVersion) are deleted.") }
            }
            JailbreakSection()
            Section6 {
                Row6("About", symbol: "info.circle.fill", color: Color(white: 0.5), chevron: true, last: true) { m.push(.about) }
            }
        }
    }
}

/// Jailbreak row: Cydia (iOS 6 bootstrap) unpacked into iOS's data. No kernel to patch: the files are the jailbreak.
struct JailbreakSection: View {
    @EnvironmentObject var m: EmuModel
    @State private var confirm = false

    private var up: Bool { m.phase == .running || m.phase == .booting }
    private var footer: String {
        switch m.jailbreak {
        case .none: return "Installs Cydia in iOS \(m.osVersion)."
        case .downloading: return String(format: "Downloading Cydia: %.0f%%", m.jailbreakProgress * 100)
        case .pending: return up ? "Restarting iOS to install Cydia…" : "Cydia is installed when iOS \(m.osVersion) starts."
        case .installing: return String(format: "Installing Cydia: %.0f%%", m.jailbreakProgress * 100)
        case .done: return "Jailbroken. Cydia is on the Home screen."
        case .failed: return "Jailbreak failed: \(m.jailbreakError)"
        }
    }

    var body: some View {
        Section6(footer: footer, busy: m.jailbreak == .downloading || m.jailbreak == .installing) {
            Row6(m.jailbreak == .failed ? "Try Jailbreak Again" : "Jailbreak", symbol: "lock.open.fill",
                 color: Color(red: 0.55, green: 0.33, blue: 0.2), check: m.jailbreak == .done, last: true) {
                if m.jailbreak == .none || m.jailbreak == .failed { confirm = true }
            }
        }
        .alert("Jailbreak iPhone?", isPresented: $confirm) {
            Button("Jailbreak") { m.startJailbreak() }
            Button("Cancel", role: .cancel) {}
        } message: {
            Text("Purplish downloads Cydia (8 MB) and installs it in iOS \(m.osVersion)." +
                 (up ? " iOS restarts to finish." : ""))
        }
    }
}

/// IPA file types for the picker: the system's .ipa type when it has one, else any file named *.ipa.
let ipaTypes: [UTType] = [UTType("com.apple.itunes.ipa"), UTType(filenameExtension: "ipa")].compactMap { $0 }

/// Install App row: pick an .ipa in Files; iOS installs it with installd (now if it runs, else at the next boot).
struct InstallSection: View {
    @EnvironmentObject var m: EmuModel
    @State private var picking = false

    var body: some View {
        Section6(header: "Apps") {
            Row6("Install App…", symbol: "square.and.arrow.down.fill", color: Color(red: 0.15, green: 0.55, blue: 0.95),
                 last: true, action: { picking = true }) {
                if m.install.kind == .installing || (m.install.kind == .waiting && m.phase == .running) {
                    ProgressView().progressViewStyle(.circular).scaleEffect(0.85)
                }
            }
        }
        .fileImporter(isPresented: $picking, allowedContentTypes: ipaTypes, allowsMultipleSelection: true) { r in
            if case .success(let urls) = r { urls.forEach(m.installIPA(from:)) }
        }
        .alert("Install App", isPresented: Binding(get: { m.installError != nil }, set: { if !$0 { m.installError = nil } })) {
            Button("OK", role: .cancel) {}
        } message: { Text(m.installError ?? "") }
    }
}

struct AboutPage: View {
    @EnvironmentObject var m: EmuModel
    var inSheet = false
    var body: some View {
        Page(title: "About", backTitle: "Settings", onBack: m.pop,
             rightTitle: inSheet ? "Done" : nil, onRight: inSheet ? { m.showSettings = false } : nil) {
            Section6 {
                Row6("Version", value: Bundle.main.infoDictionary?["CFBundleShortVersionString"] as? String ?? "0.1")
                Row6("Core", value: "ios-user")
                Row6("Device", value: m.deviceName)
                Row6("iOS", value: m.osVersion, last: true)
            }
            Section6(header: "Buttons", footer: "Tap or hold the buttons on the edges of the drawn iPhone.") {
                Row6("Home", value: "Round button")
                Row6("Sleep/Wake", value: "Top edge")
                Row6("Volume", value: "Left edge")
                Row6("Ring/Silent", value: "Left edge", last: true)
            }
        }
    }
}
