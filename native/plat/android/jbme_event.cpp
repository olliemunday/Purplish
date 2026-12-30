// JailbreakMe (iOS 4.x, 3.1.x): Safari met the site's payload and iOS asked the host for Cydia (kern/bsd_file.cpp, /dev/purplish/jbme).
// apprt/shared/jbme_install.h does the work, in the background; the guest shows how far it is.
#include <android/log.h>

#include <cstring>
#include <mutex>
#include <string>

#include "../../../apprt/shared/jbme_install.h"

namespace {
std::string g_overlay, g_rootfs, g_state;
std::mutex g_mu;   // nothing else changes the overlay from outside while iOS runs: the device's lock is held
}  // namespace

// state: the tool's folder, which keeps the Cydia download for all devices (bootstrap_path in apprt/shared/host_boot.cpp).
void jbme_event_boot(const std::string& overlay, const std::string& rootfs, const std::string& state) {
    g_overlay = overlay;
    g_rootfs = rootfs;
    g_state = state;
}

extern "C" int ios_user_guest_event(const char* name) {
    if (strcmp(name, "jbme") != 0 || g_overlay.empty()) return -1;
    jbme::start(g_overlay, g_rootfs, g_state + "/cydia-bootstrap.tar.gz", "", g_mu,
                [](const std::string& m) { __android_log_print(ANDROID_LOG_INFO, "purplish", "%s", m.c_str()); });
    return 0;
}
