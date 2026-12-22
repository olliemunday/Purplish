import Foundation

// Built-in StikJIT, host side (apprt/ios/STIKDEBUG.md). Starts PlugIns/PurplishJIT.appex (jithelper/JITHelper.swift)
// through the private NSExtension API (ExtensionFoundation) and sends it this pid and the pairing file; the helper
// attaches over LocalDevVPN. main.mm's JIT wait (emu_thread) then sees CS_DEBUGGED as with StikDebug. The result
// comes back through purplish_builtin_jit_done (main.mm): a failure there sends main.mm to StikDebug instead.
//
// Order of JIT sources (main.mm): already granted (jailbreak, TrollStore "Open with JIT", LiveContainer, an earlier
// StikDebug) -> self-JIT helper (TrollStore) -> built-in StikJIT -> StikDebug app.

@objc private protocol NSExtensionFactoryShim {
    @objc(extensionWithIdentifier:error:) func `extension`(withIdentifier id: String) throws -> AnyObject
}
@objc private protocol NSExtensionShim {
    @objc(beginExtensionRequestWithInputItems:completion:) func begin(withInputItems items: [Any], completion: @escaping (NSUUID?) -> Void)
    @objc(setRequestCompletionBlock:) func setRequestCompletionBlock(_ b: @escaping (NSUUID?, [Any]?) -> Void)
    @objc(setRequestCancellationBlock:) func setRequestCancellationBlock(_ b: @escaping (NSUUID?, NSError?) -> Void)
    @objc(setRequestInterruptionBlock:) func setRequestInterruptionBlock(_ b: @escaping (NSUUID?) -> Void)
}

enum BuiltInJIT {
    static let helperFile = "PurplishJIT.appex"
    /// Settings: always use the StikDebug app instead (UserDefaults; main.mm reads it through here).
    static let useStikDebugKey = "jitUseStikDebug"

    /// Where the pairing file lives: Documents/StikJIT/pairingFile.plist (the Files app shows Documents).
    static var pairingURL: URL {
        FileManager.default.urls(for: .documentDirectory, in: .userDomainMask)[0]
            .appendingPathComponent("StikJIT/pairingFile.plist")
    }
    /// The pairing file, also when dropped at the top of Documents (Files app, Finder file sharing).
    static var foundPairing: URL? {
        let fm = FileManager.default
        if fm.fileExists(atPath: pairingURL.path) { return pairingURL }
        let docs = fm.urls(for: .documentDirectory, in: .userDomainMask)[0]
        let names = (try? fm.contentsOfDirectory(atPath: docs.path)) ?? []
        if let n = names.first(where: { $0.hasSuffix(".mobiledevicepairing") || $0.lowercased() == "pairingfile.plist" }) {
            return docs.appendingPathComponent(n)
        }
        return nil
    }

    static var helperIdentifier: String? {
        guard let u = Bundle.main.builtInPlugInsURL?.appendingPathComponent(helperFile) else { return nil }
        return Bundle(url: u)?.bundleIdentifier
    }

    /// Built-in JIT can work on this install: iOS 17.4+, not in LiveContainer, helper extension present.
    static var supported: Bool {
#if targetEnvironment(simulator)
        return false
#else
        guard #available(iOS 17.4, *) else { return false }
        return getenv("LC_HOME_PATH") == nil && helperIdentifier != nil
#endif
    }
    /// nil = built-in JIT can be tried now; else why not (logged).
    static var unavailableReason: String? {
        if !supported { return "not supported here (needs iOS 17.4+, not LiveContainer, the helper extension)" }
        if foundPairing == nil { return "no pairing file" }
        return nil
    }
    static var alwaysStikDebug: Bool { UserDefaults.standard.bool(forKey: useStikDebugKey) }

    private static var running: AnyObject?   // the NSExtension of the request in flight (kept alive with it)
    private static var inFlight = false        // from start() until the result: the UI keeps "Enabling JIT…"
    private static var failed = false          // the last try failed: the UI offers StikDebug / Try Again
    private static let lock = NSLock()

    static var isRunning: Bool { lock.lock(); defer { lock.unlock() }; return inFlight }
    static var lastFailed: Bool { lock.lock(); defer { lock.unlock() }; return failed }

    /// Starts the helper for this pid. false = not tried (unavailable, user chose StikDebug). true while one runs.
    /// Any thread; the NSExtension calls run on the main thread (as LiveContainer and others do).
    static func start(force: Bool = false) -> Bool {
        if !force && alwaysStikDebug { return false }
        if let r = unavailableReason { log(r); return false }
        guard let id = helperIdentifier, let pairingFile = foundPairing,
              let pairing = try? Data(contentsOf: pairingFile), !pairing.isEmpty else {
            log("could not read the pairing file"); return false
        }
        lock.lock()
        if inFlight { lock.unlock(); return true }
        inFlight = true; failed = false
        lock.unlock()
        DispatchQueue.main.async { launch(id: id, pairing: pairing) }
        return true
    }

    /// Main thread. Never holds the lock while calling NSExtension: its blocks may run at once and take it.
    private static func launch(id: String, pairing: Data) {
        if NSClassFromString("NSExtension") == nil {
            dlopen("/System/Library/Frameworks/ExtensionFoundation.framework/ExtensionFoundation", RTLD_NOW)
        }
        guard let cls = NSClassFromString("NSExtension") else { finish(false, "no NSExtension API on this iOS"); return }
        let ext: AnyObject
        do { ext = try unsafeBitCast(cls as AnyObject, to: NSExtensionFactoryShim.self).extension(withIdentifier: id) }
        catch { finish(false, "helper \(id) not found: \(error.localizedDescription)"); return }
        let shim = unsafeBitCast(ext, to: NSExtensionShim.self)
        lock.lock(); running = ext; lock.unlock()
        shim.setRequestCompletionBlock { _, items in
            let info = (items?.first as? NSExtensionItem)?.userInfo
            finish((info?["ok"] as? NSNumber)?.boolValue ?? false, info?["message"] as? String ?? "the helper gave no answer")
        }
        shim.setRequestCancellationBlock { _, err in finish(false, "the helper stopped: \(err?.localizedDescription ?? "cancelled")") }
        shim.setRequestInterruptionBlock { _ in finish(false, "the helper quit unexpectedly") }
        let item = NSExtensionItem()
        item.userInfo = ["pid": NSNumber(value: getpid()), "pairing": pairing]
        log("starting the built-in JIT helper (\(id))")
        shim.begin(withInputItems: [item]) { uuid in
            if uuid == nil { finish(false, "the helper did not start (keep app extensions when sideloading)") }
        }
    }

    private static func finish(_ ok: Bool, _ message: String) {
        lock.lock()
        let was = inFlight; inFlight = false; running = nil
        if was && !ok { failed = true }
        lock.unlock()
        guard was else { return }   // the first result counts
        message.withCString { purplish_builtin_jit_done(ok, $0) }
    }

    private static func log(_ s: String) { s.withCString { purplish_builtin_jit_log($0) } }

    /// Copies a picked pairing file to pairingURL. nil = done, else why not.
    static func importPairing(from src: URL) -> String? {
        let scoped = src.startAccessingSecurityScopedResource()
        defer { if scoped { src.stopAccessingSecurityScopedResource() } }
        guard let d = try? Data(contentsOf: src), !d.isEmpty else { return "Could not read that file." }
        guard let p = try? PropertyListSerialization.propertyList(from: d, format: nil) as? [String: Any],
              p["HostID"] != nil || p["DeviceCertificate"] != nil else { return "That is not a pairing file." }
        do {
            try FileManager.default.createDirectory(at: pairingURL.deletingLastPathComponent(), withIntermediateDirectories: true)
            try d.write(to: pairingURL, options: .atomic)
        } catch { return error.localizedDescription }
        return nil
    }
}

/// main.mm, when JIT is not on by itself: 0 = built-in helper started (result through purplish_builtin_jit_done),
/// 1 = the user always uses StikDebug (open it), 2 = neither: the UI asks (StikDebug or a pairing file).
@_cdecl("purplish_builtin_jit_start")
func purplish_builtin_jit_start() -> Int32 {
    if BuiltInJIT.alwaysStikDebug { return 1 }
    // LiveContainer: no built-in helper possible; go straight to StikDebug at startup (no manual button press).
    if getenv("LC_HOME_PATH") != nil { return 1 }
    return BuiltInJIT.start() ? 0 : 2
}
