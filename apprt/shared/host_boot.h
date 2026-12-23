// Everything between "the package is there" and ios_user_main(): the phone's overlay, pending erase, jailbreak and
// safe mode, the arguments and the environment. Returned as data: nothing here sets a variable or starts anything, so
// an Android app can set the environment before it loads the core.
#pragma once
#include <functional>
#include <string>
#include <vector>

#include "host_install.h"

namespace purplish {

struct EnvVar {
    std::string name, value;
    bool set = true;   // false: must not be set
};

struct BootContext {
    const Host& host;
    const Device& device;
    const Layout& layout;
};

struct BootOptions {
    std::string external;   // a ready-made package folder, never written into (the Mac app's PURPLISH_PKG)
    std::string script, png_dir;
    double png_every = 0;
    std::vector<std::string> extra_args;   // before the guest program
    // The host's own environment: wins over the settings files. PURPLISH_GL, PURPLISH_NET, PURPLISH_PCACHE and
    // IOSUSER_JIT_PCACHE are read from here first.
    fsutil::KeyValues env;
    bool mark_primed = true;   // false: the host runs the first boot hidden and calls mark_primed() itself
    // Puts the app installer and app fixes into the overlay (apprt/shared/seed_apps.*) and adds their environment.
    std::function<void(const BootContext&, std::vector<EnvVar>&)> seed_apps = {};
};

struct BootPlan {
    bool ok = false;
    std::string error;
    std::string jailbreak_error;   // a queued jailbreak that failed; iOS still boots
    bool new_install = false;      // the overlay's first boot (Setup.app)
    std::vector<std::string> argv;   // "ios-user" first, "/sbin/launchd" last
    std::vector<EnvVar> env;
};
// The caller holds the device's lock, from here until iOS has stopped. Safe to call again before a warm reboot.
BootPlan prepare_boot(const Host& h, const Device& d, const DeviceLock& lock, const BootOptions& o);
void mark_primed(const Host& h, const Device& d, const std::string& external = "");

// Cydia (iPhone OS 1.x: AppTapp Installer) is downloaded now and unpacked into the overlay by the next prepare_boot().
// source: a URL or file instead of the usual one. Not on iPhone OS 1.1.
bool request_jailbreak(const Host& h, const Device& d, const std::string& source, const ProgressFn& progress, std::string* err);
// Drops a queued jailbreak. An installed one goes only with the user data (erase_user_data).
bool cancel_jailbreak(const Host& h, const Device& d, std::string* err);
// The next SpringBoard start loads no Substrate tweaks.
bool request_safe_mode(const Host& h, const Device& d, std::string* err);

}  // namespace purplish
