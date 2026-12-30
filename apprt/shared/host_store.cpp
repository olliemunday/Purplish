#include "host_store.h"

#include <cerrno>
#include <cstring>
#include <fcntl.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>

#include "ipsw.h"

namespace purplish {
namespace {

using namespace fsutil;

std::string key_of(const Device& d) { return d.os + "_" + d.board; }
std::string download_path(const Host& h, const Device& d) { return h.state_dir + "/downloads/" + d.filename; }

struct Names {
    std::string package, fresh, building, old, gone, work, lock;
    Names(const Host& h, const Device& d) : package(h.state_dir + "/" + d.package) {
        fresh = package + ".new";
        building = fresh + ".building";   // ipsw::build_package's own name for what it is making
        old = package + ".old";
        gone = package + ".gone";
        work = package + ".work";
        lock = package + ".lock";
    }
};

// What moves with the phone when its package is rebuilt.
const char* const kUserState[] = {"overlay", "overlay.primed", ".erase", ".jailbreak", ".safemode"};

bool drop(const Host& h, const std::string& path) {
    std::string err;
    if (remove_tree(path, &err)) return true;
    h.say(err);
    return false;
}

}  // namespace

std::string Host::resource(const std::string& name) const {
    for (const std::string& dir : resource_dirs)
        for (const std::string& p : {dir + "/" + name, dir + "/" + name + ".guest"})
            if (access(p.c_str(), R_OK) == 0) return p;
    return "";
}

Layout layout(const Host& h, const Device& d, const std::string& external) {
    Layout l;
    l.package = external.empty() ? h.state_dir + "/" + d.package : external;
    l.state = external.empty() ? l.package : h.state_dir + "/external/" + key_of(d);
    l.rootfs = l.package + "/rootfs";
    l.devicetree = l.package + "/DeviceTree.bin";
    l.overlay_base = l.package + "/overlay-base";
    l.overlay = l.state + "/overlay";
    l.erase_flag = l.state + "/.erase";
    l.jailbreak_flag = l.state + "/.jailbreak";
    l.jailbreak_error = l.state + "/.jailbreak-error";
    l.safemode_flag = l.state + "/.safemode";
    l.primed_stamp = l.state + "/overlay.primed";
    l.pcache = l.state + "/jit.pcache";
    return l;
}

DeviceLock::DeviceLock(const Host& h, const Device& d) {
    if (!make_dirs(h.state_dir, &error_)) return;
    path_ = Names(h, d).lock;
    const std::string& path = path_;
    fd_ = open(path.c_str(), O_RDWR | O_CREAT | O_CLOEXEC, 0644);
    if (fd_ < 0) {
        error_ = path + ": " + strerror(errno);
        return;
    }
    // status() takes the lock for an instant to see whether it is free: try for a moment before giving up.
    int rc = flock(fd_, LOCK_EX | LOCK_NB);
    for (int i = 0; rc != 0 && errno == EWOULDBLOCK && i < 10; i++) {
        usleep(20000);
        rc = flock(fd_, LOCK_EX | LOCK_NB);
    }
    if (rc == 0) held_ = true;
    else if (errno == EWOULDBLOCK) error_ = d.id + " is in use (running, building or being erased)";
    else if (errno == ENOSYS || errno == ENOTSUP || errno == ENOLCK) {
        h.say("no file locks here: run one Purplish at a time");
        held_ = true;
    } else error_ = path + ": " + strerror(errno);
}

DeviceLock::~DeviceLock() {
    if (fd_ >= 0) close(fd_);
}

void DeviceLock::keep_on_exec() const {
    if (fd_ >= 0) fcntl(fd_, F_SETFD, 0);
}

std::string stamp_value(const std::string& dir, const std::string& key) {
    std::string text;
    if (!is_file(dir + "/.purplish-package") || !read_file(dir + "/.purplish-package", &text)) return "";
    for (size_t p = 0; p < text.size();) {
        const size_t nl = text.find('\n', p);
        if (nl == std::string::npos) break;   // a line without its end was cut off
        const std::string line = text.substr(p, nl - p);
        p = nl + 1;
        if (line.compare(0, key.size() + 1, key + "\t") == 0) return line.substr(key.size() + 1);
    }
    return "";
}

std::string package_build(const std::string& dir) {
    std::string xml;
    if (read_file(dir + "/rootfs/System/Library/CoreServices/SystemVersion.plist", &xml)) {
        size_t p = xml.find("<key>ProductBuildVersion</key>");
        if (p != std::string::npos && (p = xml.find("<string>", p)) != std::string::npos) {
            const size_t end = xml.find('<', p + 8);
            if (end != std::string::npos) return xml.substr(p + 8, end - p - 8);
        }
    }
    return stamp_value(dir, "build");
}

bool is_own_package(const std::string& dir, const Device& d, std::string* why) {
    const char* reason = nullptr;
    if (!exists(dir)) reason = "there is no such folder";
    else if (!is_dir(dir)) reason = "it is a link or a file, not a folder";
    else if (stamp_value(dir, "version").empty()) reason = "it has no package stamp";
    else if (stamp_value(dir, "board") != d.board) reason = "its stamp names another device";
    if (reason && why) *why = dir + " is not a package made for " + d.id + ": " + reason;
    return !reason;
}

bool swap_in_new(const Host& h, const Device& d, const DeviceLock& lock, std::string* err) {
    if (!lock.held()) {
        if (err) *err = lock.error();
        return false;
    }
    const Names n(h, d);
    if (exists(n.package) && exists(n.fresh)) {
        if (exists(n.old)) {
            if (err) *err = n.old + " is in the way";
            return false;
        }
        if (!rename_path(n.package, n.old, err)) return false;
        if (h.stop("moved-old")) return false;
    }
    if (exists(n.fresh)) {
        if (!rename_path(n.fresh, n.package, err)) return false;
        if (h.stop("moved-new")) return false;
    }
    if (!exists(n.old)) return true;
    if (!exists(n.package)) return rename_path(n.old, n.package, err);   // the new one never arrived
    if (exists(n.old + "/overlay")) {
        const std::string was = package_build(n.old), is = package_build(n.package);
        if (exists(n.package + "/overlay") || was.empty() || was != is || stamp_value(n.old, "board") != d.board) {
            h.say("user data of build " + was + " is kept in " + n.old + "; it does not belong to build " + is);
            return true;   // never deleted here
        }
    }
    for (const char* f : kUserState) {
        const std::string from = n.old + "/" + f, to = n.package + "/" + f;
        if (!exists(from) || exists(to)) continue;
        if (!rename_path(from, to, err)) return false;
        if (h.stop("moved-user-state")) return false;
    }
    if (h.stop("carried")) return false;
    return remove_tree(n.old, err);
}

bool recover(const Host& h, const Device& d, const DeviceLock& lock, std::string* err) {
    if (!lock.held()) {
        if (err) *err = lock.error();
        return false;
    }
    const Names n(h, d);
    if (!exists(n.work)) return true;   // the reserved names are only ours while this is there
    h.say("finishing what an interrupted run left of " + d.package);
    if (!drop(h, n.gone) || !drop(h, n.building)) {
        if (err) *err = "cannot clear " + n.gone;
        return false;
    }
    if (exists(n.fresh)) {
        // Complete once install() has written the build into its stamp: ipsw::build_package alone may have finished.
        if (stamp_value(n.fresh, "build") == d.build && ipsw::package_ready(n.fresh)) {
            if (!swap_in_new(h, d, lock, err)) return false;
        } else if (!drop(h, n.fresh)) {
            if (err) *err = "cannot clear " + n.fresh;
            return false;
        }
    }
    if (exists(n.old) && !swap_in_new(h, d, lock, err)) return false;
    unlink(n.work.c_str());
    return true;
}

Status status(const Host& h, const Device& d) {
    Status s;
    const Names n(h, d);
    const Layout l = layout(h, d);
    if (exists(n.package))
        s.state = is_dir(n.package) && is_own_package(n.package, d, nullptr) && ipsw::package_ready(n.package)
                      ? PackageState::Ready
                      : PackageState::Incomplete;
    s.user_data = is_dir(l.overlay);
    s.erase_queued = is_file(l.erase_flag);
    s.safe_mode_queued = is_file(l.safemode_flag);
    if (is_file(l.jailbreak_flag)) s.jailbreak = JailbreakState::Queued;
    else if (!s.erase_queued && is_dir(l.overlay) && ipsw::overlay_jailbroken(l.overlay)) s.jailbreak = JailbreakState::Installed;
    if (s.jailbreak == JailbreakState::None) read_file(l.jailbreak_error, &s.jailbreak_error);
    s.partial_download = file_size(download_path(h, d) + ".part");
    const int fd = open(n.lock.c_str(), O_RDWR | O_CLOEXEC);
    if (fd >= 0) {
        s.busy = flock(fd, LOCK_EX | LOCK_NB) != 0 && errno == EWOULDBLOCK;
        close(fd);
    }
    return s;
}

Erase erase_user_data(const Host& h, const Device& d, std::string* err, bool queue) {
    const Layout l = layout(h, d);
    const Names n(h, d);
    // Nothing built and nothing half done: do not even create the lock file.
    if (!exists(n.package) && !exists(n.work)) return Erase::Nothing;
    DeviceLock lock(h, d);
    if (lock.held() && !recover(h, d, lock, err)) return Erase::Refused;
    if (!exists(n.package)) return Erase::Nothing;
    if (!is_own_package(n.package, d, err)) return Erase::Refused;
    if (!lock.held() && !queue) {
        if (err) *err = lock.error();
        return Erase::Refused;
    }
    if (!lock.held()) return write_file(l.erase_flag, "", err) ? Erase::Queued : Erase::Refused;
    const std::string gone = l.overlay + ".gone";
    if (!remove_tree(gone, err)) return Erase::Refused;
    const bool had = exists(l.overlay);
    if (had && !rename_path(l.overlay, gone, err)) return Erase::Refused;
    unlink(l.primed_stamp.c_str());
    unlink(l.erase_flag.c_str());
    if (h.stop("erase-renamed")) return Erase::Refused;
    if (!remove_tree(gone, err)) return Erase::Refused;
    return had ? Erase::Done : Erase::Nothing;
}

Erase erase_device(const Host& h, const Device& d, std::string* err) {
    const Names n(h, d);
    const std::string part = download_path(h, d) + ".part";
    if (!exists(n.package) && !exists(n.work) && !exists(part)) return Erase::Nothing;
    DeviceLock lock(h, d);
    if (!lock.held()) {
        if (err) *err = lock.error();
        return Erase::Refused;
    }
    if (!recover(h, d, lock, err)) return Erase::Refused;
    if (exists(n.package) && !is_own_package(n.package, d, err)) return Erase::Refused;
    bool had = exists(part);
    unlink(part.c_str());
    unlink((part + ".info").c_str());
    if (exists(n.package)) {
        if (exists(n.gone)) {
            if (err) *err = n.gone + " is in the way";
            return Erase::Refused;
        }
        // Renamed first, so a delete cut off half way never leaves something that looks like a package.
        if (!write_file(n.work, "erase\n", err) || !rename_path(n.package, n.gone, err)) return Erase::Refused;
        if (h.stop("erase-renamed")) return Erase::Refused;
        if (!remove_tree(n.gone, err)) return Erase::Refused;
        unlink(n.work.c_str());
        had = true;
    }
    return had ? Erase::Done : Erase::Nothing;
}

fsutil::KeyValues settings(const Host& h, const Device* d) {
    KeyValues out = read_env_file(h.state_dir + "/purplish.env");
    if (d)
        for (const auto& e : read_env_file(h.state_dir + "/settings/" + key_of(*d) + ".env")) put_value(out, e.first, e.second);
    return out;
}

bool set_setting(const Host& h, const Device* d, const std::string& key, const std::string& value, std::string* err) {
    const std::string dir = d ? h.state_dir + "/settings" : h.state_dir;
    if (!make_dirs(dir, err)) return false;
    return set_env_value(dir + "/" + (d ? key_of(*d) + ".env" : std::string("purplish.env")), key, value, err);
}

bool select_device(const Host& h, const Device& d, std::string* err) {
    return make_dirs(h.state_dir, err) && write_file(h.state_dir + "/device", d.id + "\n", err);
}

Device selected_device(const Host& h) {
    Device d;
    std::string id;
    if (read_file(h.state_dir + "/device", &id)) {
        while (!id.empty() && (id.back() == '\n' || id.back() == '\r')) id.pop_back();
        if (find_device(id, &d)) return d;
    }
    find_device("ios6.1.3", &d);
    return d;
}

}  // namespace purplish
