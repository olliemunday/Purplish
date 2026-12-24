#include "host_boot.h"

#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dirent.h>
#include <mutex>
#include <sys/stat.h>
#include <unistd.h>

#include "ipsw.h"
#include "jb_boot.h"

namespace purplish {
namespace {

using namespace fsutil;

const char* const kGlOverride = "/System/Library/Frameworks/OpenGLES.framework/OpenGLES";

std::string bootstrap_path(const Host& h) { return h.state_dir + "/cydia-bootstrap.tar.gz"; }
std::string apptapp_dir(const Host& h) { return h.state_dir + "/apptapp"; }
std::string installer_path(const Host& h) { return apptapp_dir(h) + "/Installer-2.63.zip"; }

std::vector<std::string> list_names(const std::string& dir) {
    std::vector<std::string> names;
    if (DIR* d = opendir(dir.c_str())) {
        while (dirent* e = readdir(d))
            if (strcmp(e->d_name, ".") != 0 && strcmp(e->d_name, "..") != 0) names.push_back(e->d_name);
        closedir(d);
    }
    return names;
}

// Daemon sockets and pid files a killed guest left (as mkoverlay.sh cleans them): sockets anywhere under private/var,
// *.pid directly in private/var/run. Links are not entered: the guest may point one anywhere.
void drop_stale(const std::string& dir, bool pids, size_t* n) {
    for (const auto& name : list_names(dir)) {
        const std::string p = dir + "/" + name;
        struct stat st;
        if (lstat(p.c_str(), &st) != 0) continue;
        if (S_ISDIR(st.st_mode)) drop_stale(p, false, n);
        else if (S_ISSOCK(st.st_mode) || (pids && name.size() > 4 && name.compare(name.size() - 4, 4, ".pid") == 0)) {
            if (unlink(p.c_str()) == 0) ++*n;
        }
    }
}

void clean_overlay(const Host& h, const std::string& ov) {
    const std::string var = ov + "/private/var";
    if (!is_dir(ov + "/private") || !is_dir(var)) return;
    size_t n = 0;
    for (const auto& name : list_names(var)) {
        const std::string p = var + "/" + name;
        struct stat st;
        if (lstat(p.c_str(), &st) != 0) continue;
        if (S_ISDIR(st.st_mode)) drop_stale(p, name == "run", &n);
        else if (S_ISSOCK(st.st_mode) && unlink(p.c_str()) == 0) n++;
    }
    if (n) h.say("overlay: removed " + std::to_string(n) + " stale sockets and pid files");
}

// The GL override: a package keeps the one of the build that made it, so a newer one here goes into overlay-base and
// the overlay (only where one is: its absence is how a package has GL off). A half-erased overlay gets it back.
void refresh_gl_override(const Host& h, const Layout& l, bool external) {
    const std::string mine = h.resource("OpenGLES"), rel = std::string(kGlOverride).substr(1);
    std::string err;
    auto update = [&](const std::string& root) {
        const std::string there = root + kGlOverride;
        if (!no_links_below(root, rel) || !is_file(there) || same_bytes(mine, there)) return;
        if (!copy_file(mine, there, &err)) h.say("GL override update failed: " + err);
        else {
            chmod(there.c_str(), 0755);
            h.say("GL override updated in " + root);
        }
    };
    if (!mine.empty()) {
        if (!external) update(l.overlay_base);
        update(l.overlay);
    }
    const std::string there = l.overlay + kGlOverride, base = l.overlay_base + kGlOverride;
    if (is_dir(l.overlay) && !exists(there) && is_file(base)) {
        if (no_links_below(l.overlay, rel) && make_dirs(there.substr(0, there.rfind('/')), &err) && copy_file(base, there, &err))
            h.say("GL override restored");
    }
}

// The overlay the phone keeps across starts, made from overlay-base when there is none (first start, after an erase).
// Copied under another name first, so a copy cut off half way is never taken for the phone's.
bool make_overlay(const Host& h, const Layout& l, std::string* err) {
    const std::string tmp = l.overlay + ".new", gone = l.overlay + ".gone";
    if (!make_dirs(l.state, err) || !remove_tree(tmp, err) || !remove_tree(gone, err)) return false;
    if (is_file(l.erase_flag)) {
        if (exists(l.overlay) && !rename_path(l.overlay, gone, err)) return false;
        unlink(l.primed_stamp.c_str());
        unlink(l.erase_flag.c_str());
        if (!remove_tree(gone, err)) return false;
        h.say("erased: fresh install");
    }
    if (exists(l.overlay)) {
        if (!is_dir(l.overlay)) {
            *err = l.overlay + " is not a folder";
            return false;
        }
        return true;
    }
    unlink(l.primed_stamp.c_str());
    if (!copy_tree(l.overlay_base, tmp, err)) return false;
    if (h.stop("overlay-copied")) {
        *err = "stopped";
        return false;
    }
    if (!rename_path(tmp, l.overlay, err)) return false;
    h.say("new overlay (first start: Setup)");
    return true;
}

// The jailbreak step (jb_boot.h) with this host's files: a queued .jailbreak installs now.
// What seed_apps::default_guest_dir() reads in ios-user, from the environment the plan gives it.
std::string guest_dir(const fsutil::KeyValues& env) {
    auto value = [&](const char* key) -> std::string {
        if (const std::string* v = find_value(env, key)) return *v;
        const char* e = getenv(key);
        return e ? e : "";
    };
    if (const std::string v = value("PURPLISH_GUEST_DIR"); !v.empty()) return v;
    if (const std::string v = value("PURPLISH_GUEST_PREBUILT"); !v.empty()) return v + "/guest";
#ifdef PURPLISH_GUEST_DIR_DEFAULT
    return PURPLISH_GUEST_DIR_DEFAULT;
#else
    return "";
#endif
}

void json_string(std::string& out, const std::string& s) {
    out += '"';
    for (const char c : s) {
        if (c == '"' || c == '\\') (out += '\\') += c;
        else if (c == '\n') out += "\\n";
        else if ((unsigned char)c < 0x20) {
            char u[8];
            snprintf(u, sizeof u, "\\u%04x", c);
            out += u;
        } else out += c;
    }
    out += '"';
}

void json_list(std::string& out, const std::vector<std::string>& v) {
    out += '[';
    for (size_t i = 0; i < v.size(); i++) {
        if (i) out += ',';
        json_string(out, v[i]);
    }
    out += ']';
}

void apply_jailbreak(const Host& h, const Device& d, const Layout& l, BootPlan* plan) {
    jb::Files f;
    f.rootfs = l.rootfs;
    f.overlay = l.overlay;
    f.installer = d.os.rfind("ios1.", 0) == 0;
    f.bootstrap = f.installer ? installer_path(h) : bootstrap_path(h);
    f.install = is_file(l.jailbreak_flag);
    f.syslogd_wrap = h.resource("syslogd-wrap");
    f.uicache = h.resource("uicache");
    const jb::Outcome r = jb::apply(f);
    if (f.install) {
        unlink(l.jailbreak_flag.c_str());
        if (!r.ok) {
            plan->jailbreak_error = r.error;
            h.say("jailbreak failed: " + r.error);
        } else h.say("jailbroken: " + std::to_string(r.files) + " files");
    }
    if (r.boot_job) h.say("jailbreak: boot job and uicache seeded");
}

}  // namespace

void mark_primed(const Host& h, const Device& d, const std::string& external) {
    std::string err;
    if (!write_file(layout(h, d, external).primed_stamp, "", &err)) h.say(err);
}

bool needs_build(const Host& h, const Device& d, const BootOptions& o, bool rebuild) {
    return !o.no_build && o.external.empty() && (rebuild || status(h, d).state != PackageState::Ready);
}

bool device_of_package(const std::string& dir, Device* out, std::string* why) {
    std::string board = stamp_value(dir, "board");
    const std::string build = package_build(dir);
    for (char& c : board) c = (char)tolower((unsigned char)c);
    if (!board.empty() && !build.empty())
        for (const Device& d : devices())
            if (d.board == board && d.build == build) {
                *out = d;
                return true;
            }
    if (why)
        *why = "cannot tell which device " + dir + " is for (" +
               (!is_dir(dir) ? std::string("there is no such folder")
                : board.empty() ? std::string("its stamp names no board")
                : build.empty() ? std::string("its rootfs names no iOS build")
                                : "there is no iOS " + build + " for " + board) +
               "): name the device";
    return false;
}

std::string plan_json(const BootPlan& p, const std::vector<std::string>& log) {
    std::string out = std::string("{\"ok\":") + (p.ok ? "true" : "false");
    auto text = [&](const char* key, const std::string& v) {
        out += std::string(",\"") + key + "\":";
        json_string(out, v);
    };
    text("error", p.error);
    text("device", p.device);
    out += ",\"argv\":";
    json_list(out, p.argv);
    out += ",\"env\":{";
    for (size_t i = 0; i < p.env.size(); i++) {
        if (i) out += ',';
        json_string(out, p.env[i].name);
        out += ':';
        if (p.env[i].set) json_string(out, p.env[i].value);
        else out += "null";
    }
    out += '}';
    text("overlay", p.overlay);
    text("lock", p.lock);
    out += std::string(",\"new_install\":") + (p.new_install ? "true" : "false");
    text("jailbreak_error", p.jailbreak_error);
    out += ",\"log\":";
    json_list(out, log);
    return out + "}";
}

BootPlan prepare_boot(const Host& h, const Device& d, const DeviceLock& lock, const BootOptions& o) {
    BootPlan plan;
    auto fail = [&](const std::string& m) {
        plan.error = m;
        return plan;
    };
    std::string err;
    if (!lock.held()) return fail(lock.error());
    const bool external = !o.external.empty();
    if (!external && !recover(h, d, lock, &err)) return fail(err);
    const Layout l = layout(h, d, o.external);
    plan.device = d.id;
    plan.overlay = l.overlay;
    plan.lock = lock.path();
    if (external) {
        if (!is_dir(l.rootfs) || access(l.devicetree.c_str(), R_OK) != 0 || !is_dir(l.overlay_base))
            return fail(l.package + " needs rootfs/, DeviceTree.bin and overlay-base/");
    } else if (access(l.package.c_str(), F_OK) != 0)
        return fail("there is no package for " + d.id + " at " + l.package + ": build it first (purplish build " + d.id + ")");
    else if (!is_own_package(l.package, d, &err)) return fail(err);
    else if (!ipsw::package_ready(l.package)) return fail(l.package + " is not complete: build it again");

    if (!make_overlay(h, l, &err)) return fail(err);
    plan.new_install = !is_file(l.primed_stamp);
    clean_overlay(h, l.overlay);
    refresh_gl_override(h, l, external);
    // iOS 7.0.x launchd overrides, for packages and overlays made before they existed.
    if (no_links_below(l.overlay, "private/var/db/launchd.db/com.apple.launchd/overrides.plist") &&
        !ipsw::launchd_overrides(l.rootfs, l.overlay, &err))
        h.say("overlay: " + err);
    apply_jailbreak(h, d, l, &plan);
    if (is_file(l.safemode_flag)) {
        if (ipsw::queue_substrate_safe_mode(l.overlay)) h.say("safe mode: SpringBoard starts without tweaks");
        else h.say("safe mode: could not write the Substrate marker");
        unlink(l.safemode_flag.c_str());
    }

    // The environment: the settings files, with the host's own on top.
    fsutil::KeyValues env = settings(h, &d);
    for (const auto& e : o.env) put_value(env, e.first, e.second);
    auto value = [&](const char* key, const char* fallback) -> std::string {
        const std::string* v = find_value(env, key);
        return v && !v->empty() ? *v : fallback;
    };
    for (const auto& e : env) plan.env.push_back({e.first, e.second, true});
    if (!find_value(env, "PURPLISH_APPTAPP_DIR")) plan.env.push_back({"PURPLISH_APPTAPP_DIR", apptapp_dir(h), true});
    // Precompiled system code (native/cpu/jit_pcache.cpp): off unless asked for; a value set by hand is left alone.
    if (!find_value(env, "IOSUSER_JIT_PCACHE")) {
        const bool on = value("PURPLISH_PCACHE", "0") != "0";
        plan.env.push_back({"IOSUSER_JIT_PCACHE", on ? l.pcache : "", on});
    }

    bool installer = o.installer;
    if (installer) {
        const std::string dir = guest_dir(env), v6 = version_major(d) <= 2 ? "-armv6" : "";
        installer = !dir.empty() && access((dir + "/appinstalld" + v6 + ".guest").c_str(), R_OK) == 0 &&
                    access((dir + "/syslogd-wrap" + v6 + ".guest").c_str(), R_OK) == 0;
        if (!installer) h.say("apps cannot be installed or fixed: no guest helpers in \"" + dir + "\"");
    }
    if (o.mark_primed) mark_primed(h, d, o.external);

    // iPhone OS 1.x and 2.x run without the GL override; ios-user turns GL off itself where there is none.
    plan.argv = {"ios-user", "--root", l.rootfs, "--overlay", l.overlay, "--devicetree", l.devicetree, "--profile", d.id,
                 "--net", value("PURPLISH_NET", "on"), "--gl", value("PURPLISH_GL", version_major(d) <= 2 ? "off" : "on"),
                 "--on-reboot", "warm"};
    // "if possible": a boot goes on without them where --installer would end it.
    if (installer) plan.argv.push_back("--installer-if-possible");
    if (o.png_every > 0 && !o.png_dir.empty()) {
        if (!make_dirs(o.png_dir, &err)) return fail(err);
        plan.argv.insert(plan.argv.end(), {"--png-dir", o.png_dir, "--png-every", std::to_string(o.png_every)});
    }
    if (!o.script.empty()) plan.argv.insert(plan.argv.end(), {"--script", o.script});
    plan.argv.insert(plan.argv.end(), o.extra_args.begin(), o.extra_args.end());
    plan.argv.push_back("/sbin/launchd");
    plan.ok = true;
    return plan;
}

bool request_jailbreak(const Host& h, const Device& d, const std::string& source, const ProgressFn& progress, std::string* err) {
    if (d.os.rfind("ios1.1", 0) == 0) {
        // Installer unpacks there but SpringBoard shows no icon for it; cause not found (native/README.md).
        *err = "iPhone OS 1.1 can't be jailbroken yet";
        return false;
    }
    const Layout l = layout(h, d);
    if (!is_own_package(l.package, d, err)) return false;
    const bool installer = d.os.rfind("ios1.", 0) == 0;
    const std::string dest = installer ? installer_path(h) : bootstrap_path(h);
    if (!make_dirs(dest.substr(0, dest.rfind('/')), err)) return false;
    const fsutil::KeyValues set = settings(h, &d);
    std::string from = source;
    if (from.empty())
        if (const std::string* v = find_value(set, installer ? "PURPLISH_INSTALLER" : "PURPLISH_BOOTSTRAP")) from = *v;
    const bool got = ipsw::fetch_bootstrap(installer ? ipsw::installer_ios1() : ipsw::cydia_bootstrap_ios6(), from, dest,
                                           [&](uint64_t done, uint64_t total) {
                                               Progress p;
                                               p.stage = "download";
                                               p.done = done;
                                               p.total = total;
                                               p.fraction = total ? (double)done / total : 0;
                                               return !progress || progress(p);
                                           },
                                           err);
    return got && write_file(l.jailbreak_flag, "", err);
}

bool cancel_jailbreak(const Host& h, const Device& d, std::string* err) {
    const Layout l = layout(h, d);
    if (unlink(l.jailbreak_flag.c_str()) == 0 || !exists(l.jailbreak_flag)) return true;
    *err = "cannot remove " + l.jailbreak_flag;
    return false;
}

bool request_safe_mode(const Host& h, const Device& d, std::string* err) {
    const Layout l = layout(h, d);
    return is_own_package(l.package, d, err) && write_file(l.safemode_flag, "", err);
}

}  // namespace purplish
