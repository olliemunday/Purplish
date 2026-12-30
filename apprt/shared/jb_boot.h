// The jailbreak's boot job on iOS 8 and 9 (both apps). Those releases run no Cydia startup plist here, and the
// bootstrap's 2011 uicache does nothing on them: the syslogd wrapper (apprt/ios/guest/syslogd-wrap.c) runs
// /usr/libexec/cydia/startup at boot, and our uicache (uicache.c) registers Cydia and packages with LaunchServices.
// Run on every boot of a jailbroken overlay, so an apt upgrade of uikittools does not bring the old uicache back.
#pragma once
#include <sys/stat.h>
#include <unistd.h>

#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>

#include "ipsw.h"

namespace jb {

// The whole jailbreak step for one overlay, from files the caller gives: nothing is downloaded, no state is read or
// kept (jb_boot.cpp). Call it before every boot of an overlay that is or is to be jailbroken, with install set once.
struct Files {
    std::string rootfs, overlay;   // the overlay exists
    // Cydia's bootstrap (tar.gz), or for iPhone OS 1.x AppTapp Installer's zip. Also read by later boots (setuid
    // marks); a missing file is fine when install is false.
    std::string bootstrap;
    bool installer = false;   // iPhone OS 1.x
    bool install = false;     // unpack bootstrap now
    std::string syslogd_wrap, uicache;   // the iOS 8/9 guest helpers (seed_boot below); empty: no boot job
};
struct Outcome {
    bool ok = true;          // false: install was asked and failed (error says why); the guest can still boot
    std::string error;
    uint64_t files = 0;      // unpacked now
    bool boot_job = false;   // the iOS 8/9 boot job is in place
};
Outcome apply(const Files& f);

// rootfs: the guest's system volume. wrapper / uicache: host paths of the two guest binaries. False: nothing seeded.
inline bool seed_boot(const std::string& overlay, const std::string& rootfs, const std::string& wrapper,
                      const std::string& uicache) {
    namespace fs = std::filesystem;
    if (overlay.empty() || wrapper.empty() || uicache.empty() || !ipsw::overlay_jailbroken(overlay)) return false;
    std::ifstream in(rootfs + "/System/Library/CoreServices/SystemVersion.plist", std::ios::binary);
    std::string vs((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    size_t p = vs.find("<key>ProductVersion</key>");
    if (p == std::string::npos || (p = vs.find("<string>", p)) == std::string::npos) return false;
    const std::string major = vs.substr(p + 8, 2);
    if (major != "8." && major != "9.") return false;
    std::error_code ec;
    for (const char* d : {"/usr/sbin", "/usr/bin"}) fs::create_directories(overlay + d, ec);
    const std::string syslogd = overlay + "/usr/sbin/syslogd", real = syslogd + ".real", ui = overlay + "/usr/bin/uicache";
    if (access(real.c_str(), F_OK) != 0 && !fs::copy_file(rootfs + "/usr/sbin/syslogd", real, ec)) return false;
    unlink(ui.c_str());   // the bootstrap's (or a package's) file, or a symlink: never write through it
    bool ok = fs::copy_file(wrapper, syslogd, fs::copy_options::overwrite_existing, ec) && fs::copy_file(uicache, ui, ec);
    for (const std::string& f : {syslogd, real, ui}) chmod(f.c_str(), 0755);
    // iOS 9 ships no launchctl and dpkg stops without one on PATH. The stand-in only does the two stops behind
    // Cydia's Restart SpringBoard button: a package's launch daemon is not started by it.
    const std::string lc = overlay + "/bin/launchctl";
    if (access((rootfs + "/bin/launchctl").c_str(), F_OK) != 0 && access(lc.c_str(), F_OK) != 0) {
        fs::create_directories(overlay + "/bin", ec);
        std::ofstream(lc) << "#!/bin/sh\n"
                             "[ \"$1\" = stop ] && case \"$2\" in\n"
                             "com.apple.backboardd) killall backboardd ;;\n"
                             "com.apple.SpringBoard) killall SpringBoard ;;\n"
                             "esac\nexit 0\n";
        chmod(lc.c_str(), 0755);
    }
    return ok;
}

}  // namespace jb
