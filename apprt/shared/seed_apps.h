// Installing apps into a guest, without a UI: what the Mac app does in apprt/mac/host.mm (seed_app_installer,
// purplish_install_ipa), in portable C++ for the Linux command line and for Android.
//
// Before iOS boots, seed() puts the guest helpers into the overlay (appinstalld, started by a syslogd wrapper, and the
// per-version dylibs), starts the IPA and App Store servers (ipa_server.h) and points itunesstored at them. While iOS
// runs, hand_over() drops a copy of an IPA into appinstalld's inbox, and follow() reads its status until it is done.
//
// Everything below the overlay is written by the guest, so no link there is ever followed.
#pragma once
#include <functional>
#include <string>

namespace ipsw { struct Bootstrap; }

namespace seed_apps {

struct Boot {
    std::string overlay, rootfs;     // the guest's writable tree and its read-only system
    std::string profile;             // "ios6.1.4:n41ap"
    std::string os_version;          // "6.1.4"
    std::string guest_dir;           // the *.guest helpers (tools/prebuild-guest.sh: <out>/guest)
    std::string store_dir, catalog;  // stock App Store: a folder of installable IPAs and a catalog.db ("" = none)
    bool queue_kept = false;         // the caller has its own copy of what was handed over and gives it again
};

// Before iOS boots, and again before a warm reboot. False: IPAs cannot be installed (*error says why).
bool seed(const Boot& boot, std::string* error);
bool seeded(const std::string& overlay);           // an earlier boot put the installer into this overlay
void set_home(std::function<void()> press);        // the App Store presses Home after a purchase
// --jailbreak. file: the user's copy of expect ("" = none given this run); nothing is ever downloaded. A checked copy
// is kept in <overlay>.jailbreak/ and unpacked once; later boots of the overlay only run the boot part of jb::apply.
bool jailbreak(const Boot& boot, const std::string& file, const ipsw::Bootstrap& expect, std::string* error);
void stopping();   // the run is ending: says which install it cuts off (signals are caught without this)

// Copies the IPA at path into the running guest's inbox; *name is what the guest's status lines call it.
// Refused while another install is in progress.
bool hand_over(const std::string& overlay, const std::string& path, std::string* name, std::string* error);
// Follows that install, logging each change. True: installed. False: *error says why.
// stop() is polled twice a second and ends the wait.
bool follow(const std::string& overlay, const std::string& name, const std::function<bool()>& stop, std::string* error);
// Empty when the IPA can be installed on os_version, else the reason ("" for os_version = not checked).
std::string check_ipa(const std::string& path, const std::string& os_version);

// ---- the ios-user command line ----
// --install <file.ipa> (may repeat), --installer (only prepare iOS, install later), --installer-if-possible (the same,
// but iOS boots without it where that fails: what `purplish boot` asks for), --guest-dir <dir>,
// --store-dir <dir>, --store-catalog <file>. True: argv[*i] was one of them (*i moves past its value).
bool take_option(int argc, char** argv, int* i);
// "ios-user --overlay <dir> --install x.ipa" with no --root and no program: send to the ios-user already running
// on that overlay.
bool is_client(const std::string& root, bool have_program);
int run_client(const std::string& overlay);       // exit code
// Before the guest starts: seeds when the options or the overlay ask for it, then installs the --install files.
// Ends the process (exit 2) when a --install file cannot be installed at all.
void boot(const std::string& root, const std::string& overlay, const std::string& profile, const std::string& os_version);

}  // namespace seed_apps
