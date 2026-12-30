// Everything between "the package is there" and ios_user_main(): the phone's overlay, pending erase, jailbreak and
// safe mode, the arguments and the environment. Returned as data: nothing here sets a variable or starts anything, so
// an Android app can set the environment before it starts the core.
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

struct BootOptions {
    std::string external;   // a ready-made package folder, never written into (the Mac app's PURPLISH_PKG)
    std::string script, png_dir;
    double png_every = 0;
    std::vector<std::string> extra_args;   // before the guest program
    // The host's own environment: wins over the settings files. PURPLISH_GL, PURPLISH_NET, PURPLISH_PCACHE and
    // IOSUSER_JIT_PCACHE are read from here first.
    fsutil::KeyValues env;
    bool mark_primed = true;   // false: the host runs the first boot hidden and calls mark_primed() itself
    // The app installer and the app fixes (apprt/shared/seed_apps.*), which ios-user puts into the overlay before
    // every boot. Left out, with a line saying so, where there are no guest helpers to put in.
    bool installer = true;
    bool no_build = false;   // use what is there: never build or download (needs_build)
};

struct BootPlan {
    bool ok = false;
    std::string error;
    std::string jailbreak_error;   // a queued jailbreak that failed; iOS still boots
    bool new_install = false;      // the overlay's first boot (Setup.app)
    std::string device, overlay, lock;   // "ios6.1.3:n90ap", the folder iOS writes, the device's lock file
    std::vector<std::string> argv;   // "ios-user" first, "/sbin/launchd" last
    std::vector<EnvVar> env;
};
// Whether `boot` has a package to build first (rebuild: asked to build it again). Never with no_build.
bool needs_build(const Host& h, const Device& d, const BootOptions& o, bool rebuild);
// The device a package folder was built for: the board in its stamp and the iOS build in its rootfs. False: *why.
bool device_of_package(const std::string& dir, Device* out, std::string* why);
// What `purplish plan` prints: one JSON object, on one line. ok, error, device, argv, env (null: must not be set),
// overlay, lock, new_install, jailbreak_error, log. It holds every PURPLISH_* variable the caller had.
std::string plan_json(const BootPlan& plan, const std::vector<std::string>& log);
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
