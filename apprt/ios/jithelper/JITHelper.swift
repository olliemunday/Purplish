import Foundation

// Built-in StikJIT: the debugger half (apprt/ios/STIKDEBUG.md). Purplish cannot debug itself (the attach stops the
// thread that talks to debugserver), so apprt/ios/BuiltInJIT.swift starts this app extension and sends it Purplish's
// pid and the pairing file. StikJIT (external-sources/StikJIT, compiled into this target) attaches over LocalDevVPN
// and runs universal.js, which serves Purplish's brk #0xf00d requests (native/cpu/dual_map.cpp) until Purplish
// detaches. Only then does the request complete, so this process lives as long as the debugger.
//
// Request (first input item's userInfo): "pid" NSNumber, "pairing" Data.
// Reply (returned item's userInfo): "ok" NSNumber (Bool), "message" String.

private let workQueue = DispatchQueue(label: "purplish.jit-helper")   // one request at a time; StikJIT blocks

private func runRequest(pid: Int32, pairing: Data) -> (Bool, String) {
    let fm = FileManager.default
    let root = fm.urls(for: .libraryDirectory, in: .userDomainMask)[0].appendingPathComponent("StikJIT", isDirectory: true)
    let ddi = DDIPaths.default(in: root)
    do {
        try fm.createDirectory(at: root, withIntermediateDirectories: true)
        let pairingURL = root.appendingPathComponent("pairing-\(UUID().uuidString).plist")
        try pairing.write(to: pairingURL, options: .atomic)
        defer { try? fm.removeItem(at: pairingURL) }
        // forceScript: Purplish always speaks the brk protocol once traced, TXM or not, so the script must run.
        try StikJIT.enableJIT(targetPID: pid, pairingFile: pairingURL, ddiPaths: ddi, script: .universal, forceScript: true,
                              preparationProgress: { NSLog("[purplish-jit] prepare: %@", String(describing: $0)) },
                              progress: { NSLog("[purplish-jit] %@", $0) })
        return (true, "JIT enabled by the built-in helper")
    } catch {
        return (false, error.localizedDescription)
    }
}

@objc(PurplishJITHelper)
final class PurplishJITHelper: NSObject, NSExtensionRequestHandling {
    func beginRequest(with context: NSExtensionContext) {
        let info = (context.inputItems.first as? NSExtensionItem)?.userInfo
        let pid = (info?["pid"] as? NSNumber)?.int32Value ?? 0
        let pairing = info?["pairing"] as? Data
        workQueue.async {
            let (ok, message): (Bool, String)
            if pid <= 0 { (ok, message) = (false, "no pid in the request") }
            else if let pairing, !pairing.isEmpty { (ok, message) = runRequest(pid: pid, pairing: pairing) }
            else { (ok, message) = (false, "no pairing file in the request") }
            NSLog("[purplish-jit] pid %d: %@ (%@)", pid, ok ? "ok" : "failed", message)
            let item = NSExtensionItem()
            item.userInfo = ["ok": NSNumber(value: ok), "message": message]
            context.completeRequest(returningItems: [item], completionHandler: nil)
        }
    }
}
