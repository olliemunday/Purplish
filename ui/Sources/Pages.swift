import SwiftUI
import UniformTypeIdentifiers

/// Purplish's settings: one navigation stack (Settings > Graphics). A sheet over the 3D stage or
/// the phone; full screen at launch only when the app has no 3D model.
struct StartNav: View {
    @EnvironmentObject var m: EmuModel
    var inSheet = false

    var body: some View {
        NavigationStack(path: $m.path) {
            SettingsPage()
                .navigationDestination(for: Route.self) { r in
                    switch r {
                    case .graphics: GraphicsPage()
                    }
                }
                .toolbar {
                    if inSheet {
                        ToolbarItem(placement: .confirmationAction) { Button("Done") { m.showSettings = false } }
                    }
                }
        }
    }
}

// MARK: Settings

struct SettingsPage: View {
    @EnvironmentObject var m: EmuModel

    var body: some View {
        Form {
            if !Phone3DController.available { DeviceStatusSection() }   // else the picker panel shows it

            DeviceOptionsSection()

            Section {
                NavigationLink(value: Route.graphics) { Label("Graphics", systemImage: "cube") }
                ShareLink(item: RunLog(), preview: SharePreview("Purplish log", image: Image(systemName: "doc.text"))) {
                    Label("Share Log", systemImage: "doc.text")
                }
            } footer: {
                Text(m.settingsChanged ? "Saved. Quit Purplish and open it again to use the new settings."
                                       : "Share Log sends a copy of this session's log. Attach it to a bug report.")
            }

            if m.perfLog && !m.status.isEmpty && m.phase != .failed {
                Section("Status") {
                    Text(m.status).font(.system(.caption, design: .monospaced)).foregroundStyle(.secondary).lineLimit(2)
                }
            }

        }
        .formStyle(.grouped)
        .navigationTitle("Settings")
    }
}

// MARK: Log

/// Device state and restore, for the full-screen Settings when the app has no 3D model (no picker panel).
struct DeviceStatusSection: View {
    @EnvironmentObject var m: EmuModel
    var body: some View {
        Section {
            LabeledContent {
                Text("iOS \(m.osVersion)")
            } label: {
                Label(m.deviceName, systemImage: "iphone")
            }
            if m.phase == .needRootfs {
                Button { m.buildRootfs() } label: { Label("Restore iOS \(m.osVersion)", systemImage: "arrow.down.circle") }
            }
            if m.phase == .installing || m.phase == .priming {
                ProgressView(value: m.rootfsProgress)
            }
            if let e = m.startupError {
                Label {
                    VStack(alignment: .leading, spacing: 2) {
                        Text(e.title).fontWeight(.semibold)
                        Text(e.text).font(.footnote).foregroundStyle(.secondary)
                    }
                } icon: {
                    Image(systemName: "exclamationmark.triangle.fill").foregroundStyle(.red)
                }
                if m.phase == .jit {
                    Button("Open StikDebug") { m.backend.openJITHelper() }
                }
            }
        } header: {
            HStack(spacing: 6) {
                Text("Device")
                if m.startupBusy { ProgressView().controlSize(.small) }
            }
        } footer: {
            if let f = m.startupFooter { Text(f) }
        }
    }
}

/// run.log as a file to share. The copy is made when the share happens, so it holds everything up to then, with a
/// short header (app version, host model and OS) on top.
struct RunLog: Transferable {
    static let url = PlatformInfo.documentsURL.appendingPathComponent("run.log")

    static var transferRepresentation: some TransferRepresentation {
        FileRepresentation(exportedContentType: .plainText) { _ in SentTransferredFile(try snapshot()) }
    }

    static func snapshot() throws -> URL {
        let f = DateFormatter()
        f.dateFormat = "yyyyMMdd-HHmmss"
        f.locale = Locale(identifier: "en_US_POSIX")
        let dir = FileManager.default.temporaryDirectory.appendingPathComponent("logs", isDirectory: true)
        try? FileManager.default.removeItem(at: dir)   // only the newest copy is kept
        try FileManager.default.createDirectory(at: dir, withIntermediateDirectories: true)
        let out = dir.appendingPathComponent("Purplish-log-\(f.string(from: Date())).txt")
        let info = Bundle.main.infoDictionary
        let version = "\(info?["CFBundleShortVersionString"] as? String ?? "?") (\(info?["CFBundleVersion"] as? String ?? "?"))"
        var header = "Purplish \(version)\n"
        header += "Host: \(hostModel()), \(ProcessInfo.processInfo.operatingSystemVersionString)\n"
        header += "Saved: \(Date())\n\n"
        var data = Data(header.utf8)
        if let log = try? Data(contentsOf: url) { data.append(log) } else { data.append(Data("(no run.log yet)\n".utf8)) }
        // The run before this one (main.mm keeps it): the one that matters when iOS closed the app.
        if let prev = try? Data(contentsOf: url.deletingLastPathComponent().appendingPathComponent("run.prev.log")) {
            data.append(Data("\n\n===== previous run =====\n".utf8))
            data.append(prev)
        }
        try data.write(to: out)
        return out
    }

    /// hw.machine (iPhone12,5) on the iPhone, hw.model (Mac16,7) on the Mac.
    static func hostModel() -> String {
        let key = PlatformInfo.isMac ? "hw.model" : "hw.machine"
        var n = 0
        guard sysctlbyname(key, nil, &n, nil, 0) == 0, n > 0 else { return "?" }
        var b = [CChar](repeating: 0, count: n)
        guard sysctlbyname(key, &b, &n, nil, 0) == 0 else { return "?" }
        return String(cString: b)
    }
}

/// Startup state in words, for the device picker (Phone3D.swift) and the Devices list.
extension EmuModel {
    /// Startup still going on its own: the header spinner is all that shows.
    var startupBusy: Bool {
        switch phase {
        case .starting, .preparing, .booting, .priming, .installing: return true
        case .jit: return !jitStuck
        default: return false
        }
    }

    var startupFooter: String? {
        switch phase {
        case .needRootfs:
            return "Purplish builds iOS \(osVersion) from Apple's restore file. It downloads about \(osVersion.hasPrefix("7") ? "1.2 GB" : "940 MB") and needs 3 GB free. " + PlatformInfo.ipswHint
        case .installing: return "Getting iOS \(osVersion). Keep Purplish open."
        case .priming: return "iOS is setting itself up, like a new iPhone. This takes about two minutes, once."
        case .ready: return "Tap \(deviceName) to turn it on or change its options."
        case .off: return "\(deviceName) is turned off. Tap it to turn it on again."
        default: return nil
        }
    }

    /// Startup errors: the host failed (memory, package, boot), or JIT never came on.
    var startupError: (title: String, text: String)? {
        if phase == .failed {
            let s = status
            let title = s.hasPrefix("iOS stopped") ? "iOS Stopped"
                : s.localizedCaseInsensitiveContains("memory") ? "Could Not Prepare Memory" : "Could Not Start iOS"
            return (title, s.isEmpty ? "Quit Purplish and open it again." : s)
        }
        if phase == .jit && jitStuck {
            return ("JIT Not Enabled", "Purplish needs JIT. Open StikDebug and enable JIT for Purplish, or open Purplish from TrollStore with \"Open with JIT\".")
        }
        return nil
    }

}

// MARK: Device

/// Erase and Jailbreak, one section. Jailbreak: Cydia (iOS 6 bootstrap) unpacked into iOS's data; no kernel to patch.
struct DeviceOptionsSection: View {
    @EnvironmentObject var m: EmuModel
    @State private var confirmErase = false
    @State private var confirmWipe = false
    @State private var infoReset = false
    @State private var infoErase = false
    @State private var confirmJB = false

    private var up: Bool { m.phase == .booting || m.phase == .running }
    private var wipeBusy: Bool { m.phase == .installing || m.phase == .priming || m.phase == .needRootfs }
    private var erased: Bool { m.eraseQueued || m.erased }
    private var jbBusy: Bool { m.jailbreak == .downloading || m.jailbreak == .installing }

    /// What changed, else what the rows do.
    private var footer: String {
        switch m.jailbreak {
        case .downloading: return String(format: "Downloading Cydia: %.0f%%", m.jailbreakProgress * 100)
        case .pending: return up ? "Restarting iOS to install Cydia…" : "Cydia is installed when iOS \(m.osVersion) starts."
        case .installing: return String(format: "Installing Cydia: %.0f%%", m.jailbreakProgress * 100)
        case .failed: return "Jailbreak failed: \(m.jailbreakError)"
        case .done where !erased: return "Jailbroken. Cydia is on the Home screen."
        default:
            return erased ? "Erased. iOS \(m.osVersion) starts fresh, with Setup, when you start it."
                          : "Reset starts iOS \(m.osVersion) fresh, like a new iPhone. Jailbreak installs Cydia."
        }
    }

    var body: some View {
        Section {
            Button(role: .destructive) { if !erased { confirmErase = true } } label: {
                HStack {
                    Label("Reset Device", systemImage: "arrow.counterclockwise").opacity(erased ? 0.4 : 1)
                    Spacer()
                    if erased { Image(systemName: "checkmark").foregroundStyle(.tint) }
                    Button { infoReset = true } label: { Image(systemName: "info.circle") }
                        .buttonStyle(.borderless)
                }
            }
            Button(role: .destructive) { if !wipeBusy { confirmWipe = true } } label: {
                HStack {
                    Label("Erase Device", systemImage: "trash").opacity(wipeBusy ? 0.4 : 1)
                    Spacer()
                    Button { infoErase = true } label: { Image(systemName: "info.circle") }
                        .buttonStyle(.borderless)
                }
            }
            Button { confirmJB = true } label: {
                HStack {
                    Label(m.jailbreak == .failed ? "Try Jailbreak Again" : "Jailbreak iPhone", systemImage: "lock.open")
                    Spacer()
                    if jbBusy { ProgressView().controlSize(.small) }
                    if m.jailbreak == .done { Image(systemName: "checkmark").foregroundStyle(.tint) }
                }
            }
            .disabled(!(m.jailbreak == .none || m.jailbreak == .failed))
        } header: {
            Text(m.deviceName)
        } footer: {
            Text(footer)
        }
        .alert("Reset Device", isPresented: $infoReset) {
            Button("OK", role: .cancel) {}
        } message: {
            Text("Deletes your settings, apps and data and starts iOS \(m.osVersion) fresh, like a new iPhone. iOS stays on this device.")
        }
        .alert("Erase Device", isPresented: $infoErase) {
            Button("OK", role: .cancel) {}
        } message: {
            Text("Deletes the downloaded iOS itself, so it can be downloaded again. Frees space or fixes a broken download.")
        }
        .alert("Erase Device?", isPresented: $confirmWipe) {
            Button("Erase", role: .destructive) { m.eraseDevice() }
            Button("Cancel", role: .cancel) {}
        } message: {
            Text(up ? "iOS \(m.osVersion) turns off, and it and all its settings and data are deleted. You can download iOS again afterwards."
                    : "iOS \(m.osVersion) and all its settings and data are deleted. You can download iOS again afterwards.")
        }
        .alert("Reset Device?", isPresented: $confirmErase) {
            Button("Reset", role: .destructive) { m.eraseIOS() }
            Button("Cancel", role: .cancel) {}
        } message: {
            Text(up ? "iOS \(m.osVersion) turns off and all its settings and data are deleted."
                    : "All settings and data in iOS \(m.osVersion) are deleted.")
        }
        .alert("Jailbreak iPhone?", isPresented: $confirmJB) {
            Button("Jailbreak") { m.startJailbreak() }
            Button("Cancel", role: .cancel) {}
        } message: {
            Text("Purplish downloads Cydia (8 MB) and installs it in iOS \(m.osVersion)." + (up ? " iOS restarts to finish." : ""))
        }
    }
}

/// Settings > Graphics: precompiled system code (iOS 8+, native/cpu/jit_pcache.cpp). On/off applies at the next iOS
/// start; Reset deletes the file (a recording in progress stops) and the next start records it again.
struct PrecompileSection: View {
    @EnvironmentObject var m: EmuModel
    @State private var confirmReset = false

    private var sizeText: String {
        let mb = ByteCountFormatter.string(fromByteCount: m.precompileBytes, countStyle: .file)
        switch m.precompileState {
        case 2: return "Recording… \(mb)"
        case 1: return mb
        default: return m.precompile ? "None yet" : "None"
        }
    }

    var body: some View {
        Section {
            Toggle(isOn: $m.precompile) { Label("Precompiled System Code", systemImage: "bolt") }
            LabeledContent("Size", value: sizeText)
            Button(role: .destructive) { confirmReset = true } label: {
                Label("Reset Precompiled Code", systemImage: "arrow.counterclockwise")
            }
            .disabled(m.precompileState == 0)
        } footer: {
            Text("Keeps iOS \(m.osVersion)'s translated system code after the first start, so later starts use less CPU. Takes about 300 MB. It is made again after each Purplish update. On or off applies the next time iOS starts.")
        }
        .task {
            while !Task.isCancelled {
                m.refreshPrecompile()
                try? await Task.sleep(nanoseconds: 2_000_000_000)
            }
        }
        .alert("Reset Precompiled Code?", isPresented: $confirmReset) {
            Button("Reset", role: .destructive) { m.resetPrecompile() }
            Button("Cancel", role: .cancel) {}
        } message: {
            Text("Deletes the precompiled system code for iOS \(m.osVersion). It is made again the next time iOS starts\(m.precompile ? "" : " with it on").")
        }
    }
}

/// IPA file types for the picker: the system's .ipa type when it has one, else any file named *.ipa.
let ipaTypes: [UTType] = [UTType("com.apple.itunes.ipa"), UTType(filenameExtension: "ipa")].compactMap { $0 }

// MARK: Graphics

struct GraphicsPage: View {
    @EnvironmentObject var m: EmuModel
    var body: some View {
        Form {
            Section {
                Toggle(isOn: $m.graphics) { Label("Graphics (GPU)", systemImage: "cube") }
            } footer: {
                Text(m.settingsChanged ? "Saved. Quit Purplish and open it again to use the new settings."
                                       : "Takes effect the next time Purplish starts.")
            }
            #if os(iOS)
            Section {
                Picker("JIT Cache", selection: $m.jitCacheMB) {
                    Text("Automatic (\(JitCache.auto) MB)").tag(0)
                    ForEach(JitCache.choices, id: \.self) { mb in
                        Text(JitCache.risky(mb) ? "\(mb) MB (may run out of memory)" : "\(mb) MB").tag(mb)
                    }
                }
            } header: {
                Text("Performance")
            } footer: {
                Text("Memory for translated code. Bigger means fewer slowdowns in big games; too big and iOS may close Purplish. Automatic picks from this iPhone's \(JitCache.ramGB) GB of RAM. Takes effect the next time Purplish starts.")
            }
            if m.precompileAvailable { PrecompileSection() }
            #endif
            Section {
                Picker("Upscaling", selection: $m.upscaler) {
                    Text("Sharp (FSR)").tag(Upscaler.sharp)
                    Text("Smooth").tag(Upscaler.smooth)
                }
                .pickerStyle(.inline)
                .labelsHidden()
            } header: {
                Text("Upscaling")
            } footer: {
                Text(m.upscaler == .sharp
                     ? "Sharp uses AMD FSR to keep edges and text crisp when the screen is shown bigger than 640 x 960."
                     : "Smooth scales with simple filtering. Softer, but never adds sharpening.")
            }
            if m.upscaler == .sharp {
                Section("Sharpness") {
                    Picker("Sharpness", selection: $m.sharpness) {
                        ForEach(Sharpness.allCases, id: \.self) { Text($0.title).tag($0) }
                    }
                    .pickerStyle(.inline)
                    .labelsHidden()
                }
            }
        }
        .formStyle(.grouped)
        .navigationTitle("Graphics")
    }
}
