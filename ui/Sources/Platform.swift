import SwiftUI

// The few things the shared views need that differ between the iPhone app (UIKit) and the Mac app (AppKit,
// apprt/mac). Everything else in ui/Sources is plain SwiftUI and builds for both.

#if os(macOS)
import AppKit
typealias PlatformView = NSView
typealias PlatformImage = NSImage

/// The emulator's screen view. Nothing above it takes clicks, so every drag reaches the guest.
struct ScreenHost: NSViewRepresentable {
    let view: NSView
    func makeNSView(context: Context) -> NSView { view }
    func updateNSView(_ v: NSView, context: Context) {}
}

extension Image {
    init(platformImage: NSImage) { self.init(nsImage: platformImage) }
}

enum Haptic {
    static func light() {}
    static func medium() {}
}

enum PlatformInfo {
    static let isMac = true
    static let isPad = false
    /// Where an IPSW can be dropped in to skip the download (apprt/mac/host.mm ipsw_source).
    static let ipswHint = "An .ipsw in Downloads or in Purplish's Application Support folder is used instead, if there is one."
    static let hostName = "this Mac"
    static let documentsURL: URL = {
        let u = FileManager.default.urls(for: .applicationSupportDirectory, in: .userDomainMask)[0].appendingPathComponent("Purplish")
        try? FileManager.default.createDirectory(at: u, withIntermediateDirectories: true)
        return u
    }()
    /// The app is in front (the JIT wait only counts then; the Mac never waits for JIT).
    static var isActive: Bool { NSApplication.shared.isActive }
    static let didBecomeActive = NSApplication.didBecomeActiveNotification
    static let willResignActive = NSApplication.willResignActiveNotification
}

extension View {
    /// Full-screen phone chrome on the iPhone; nothing on the Mac.
    func phoneChrome(hidden: Bool) -> some View { self }
    func phoneScreenChrome() -> some View { self }
    /// Sheets need a size on the Mac.
    func sheetFrame() -> some View { frame(width: 420, height: 680) }
}

#else
import UIKit
typealias PlatformView = UIView
typealias PlatformImage = UIImage

/// The emulator's screen view. Nothing above it takes touches, so every finger reaches the guest.
struct ScreenHost: UIViewRepresentable {
    let view: UIView
    func makeUIView(context: Context) -> UIView { view }
    func updateUIView(_ v: UIView, context: Context) {}
}

extension Image {
    init(platformImage: UIImage) { self.init(uiImage: platformImage) }
}

enum Haptic {
    // Button presses: medium at full strength (light felt too faint on the Home button).
    static func light() { UIImpactFeedbackGenerator(style: .medium).impactOccurred(intensity: 1.0) }
    static func medium() { UIImpactFeedbackGenerator(style: .heavy).impactOccurred() }   // ring switch: a step above buttons
}

enum PlatformInfo {
    static let isMac = false
    /// iPad host: the window can be any size (Split View, Stage Manager) and turn to landscape; there is room for the
    /// whole phone at real size.
    static let isPad = UIDevice.current.userInterfaceIdiom == .pad
    static let ipswHint = "An .ipsw in Purplish's Documents folder (Files app) is used instead, if there is one."
    static let hostName = isPad ? "this iPad" : "this iPhone"
    static let documentsURL = FileManager.default.urls(for: .documentDirectory, in: .userDomainMask)[0]
    static var isActive: Bool { UIApplication.shared.applicationState == .active }
    static let didBecomeActive = UIApplication.didBecomeActiveNotification
    static let willResignActive = UIApplication.willResignActiveNotification
}

extension View {
    func phoneChrome(hidden: Bool) -> some View { statusBarHidden(hidden) }
    func phoneScreenChrome() -> some View { persistentSystemOverlays(.hidden).defersSystemGestures(on: .vertical) }   // edge swipes reach iOS first (Control Center, Notification Center)
    func sheetFrame() -> some View { self }
}
#endif
