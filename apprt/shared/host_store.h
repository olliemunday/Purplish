// What a host keeps on disk and what it may do to it: package folders, their state, erase, settings, the picked
// device. Shared by the Linux front end and (through JNI) the Android app; the folder layout is the Mac and iPhone
// apps' (apprt/ios/main.mm, apprt/mac/host.mm), so a package can move between hosts.
//
// State folder (the caller gives it; nothing is read from HOME):
//   purplish.env                    settings for every device (KEY=VALUE)
//   settings/<os>_<board>.env       settings of one device; kept when the device is erased or rebuilt
//   device                          the picked device
//   ios6-ipsw[-<board>]/            a package: rootfs/, DeviceTree.bin, overlay-base/, .purplish-package, and the
//                                   phone's own overlay/ with the .erase, .jailbreak, .safemode, overlay.primed flags
//   <package>.lock                  held while the package is booted, built or deleted
//   <package>.work, .new, .old, .gone   a build, rebuild or delete in progress (recover() finishes or undoes it)
//   downloads/                      IPSW downloads
//   cydia-bootstrap.tar.gz, apptapp/    jailbreak downloads
#pragma once
#include <cstdint>
#include <functional>
#include <string>
#include <vector>

#include "host_devices.h"
#include "host_fs.h"

namespace purplish {

struct Host {
    std::string state_dir;
    std::vector<std::string> resource_dirs;   // guest OpenGLES, GSCapabilities*.plist, guest helpers
    std::vector<std::string> ipsw_dirs;       // searched for an IPSW under Apple's file name
    std::function<void(const std::string&)> log = {};
    std::function<uint64_t(const std::string&)> free_space = {};   // empty: statvfs
    // Tests: called between the steps that change the disk; true stops right there, as a kill would.
    std::function<bool(const char* point)> stop_at = {};

    void say(const std::string& line) const {
        if (log) log(line);
    }
    uint64_t free_bytes(const std::string& path) const { return free_space ? free_space(path) : fsutil::free_bytes(path); }
    bool stop(const char* point) const { return stop_at && stop_at(point); }
    // The first resource_dirs/<name> or <name>.guest that is there; empty if none.
    std::string resource(const std::string& name) const;
};

struct Layout {
    std::string package;   // rootfs, DeviceTree.bin, overlay-base
    std::string rootfs, devicetree, overlay_base;
    std::string state;     // overlay and flags: the package itself, or <state_dir>/external/<device> for an external one
    std::string overlay, erase_flag, jailbreak_flag, jailbreak_error, safemode_flag, primed_stamp, pcache;
};
// external: a ready-made package folder that is never written into (a developer's own).
Layout layout(const Host& h, const Device& d, const std::string& external = "");

// One holder per device, across processes. Hold it while iOS runs.
class DeviceLock {
public:
    DeviceLock(const Host& h, const Device& d);   // waits a fifth of a second at most; held() says whether it got it
    ~DeviceLock();
    DeviceLock(const DeviceLock&) = delete;
    DeviceLock& operator=(const DeviceLock&) = delete;
    bool held() const { return held_; }
    const std::string& error() const { return error_; }
    const std::string& path() const { return path_; }   // the lock file
    // Keep the lock in a program this process replaces itself with (execv).
    void keep_on_exec() const;

private:
    int fd_ = -1;
    bool held_ = false;
    std::string error_, path_;
};

enum class PackageState {
    Missing,
    Incomplete,   // a folder that is not a complete package, or one too old for this build
    Ready,
};
enum class JailbreakState { None, Queued, Installed };

struct Status {
    PackageState state = PackageState::Missing;
    bool user_data = false;   // the phone's overlay is there
    bool busy = false;        // booted, being built or deleted
    std::string jailbreak_error;   // why the last queued one was not put in, "" when it was or none was
    bool erase_queued = false, safe_mode_queued = false;
    JailbreakState jailbreak = JailbreakState::None;
    uint64_t partial_download = 0;   // bytes of an unfinished IPSW download
};
Status status(const Host& h, const Device& d);

// A folder this code (or the apps) built for d: not a link, with the package stamp naming d's board.
bool is_own_package(const std::string& dir, const Device& d, std::string* why);
// The iOS build in a package: its rootfs's SystemVersion.plist, else the stamp. Empty if unknown.
std::string package_build(const std::string& dir);
std::string stamp_value(const std::string& dir, const std::string& key);

// Finishes or undoes what a killed build, rebuild or delete left. The caller holds the device's lock. Never deletes
// an overlay it cannot put into a package of the same board and build.
bool recover(const Host& h, const Device& d, const DeviceLock& lock, std::string* err);
// Puts <package>.new (complete, stamped with its build) in place of the package and carries the phone's overlay and
// flags over. install() and recover() use it.
bool swap_in_new(const Host& h, const Device& d, const DeviceLock& lock, std::string* err);

enum class Erase {
    Done,
    Queued,    // iOS is running: applied at the next start
    Nothing,   // there was nothing to erase
    Refused,   // err says why
};
// Erase iPhone / Reset: the phone's overlay goes, the next start is a fresh install. queue false: refused while the
// device is in use, instead of leaving a flag for the next start.
Erase erase_user_data(const Host& h, const Device& d, std::string* err, bool queue = true);
// Erase Device: the whole package and an unfinished download (a complete IPSW kept on purpose stays). Settings stay.
// Refused while it is in use.
Erase erase_device(const Host& h, const Device& d, std::string* err);

// Settings for every device, then the device's own on top. d may be null (the global ones alone).
fsutil::KeyValues settings(const Host& h, const Device* d);
// An empty value removes the key. d null: for every device.
bool set_setting(const Host& h, const Device* d, const std::string& key, const std::string& value, std::string* err);

bool select_device(const Host& h, const Device& d, std::string* err);
Device selected_device(const Host& h);   // ios6.1.3:n90ap until one is picked

}  // namespace purplish
