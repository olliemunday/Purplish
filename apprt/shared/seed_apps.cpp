// See seed_apps.h. The rules for each iOS version are those of apprt/mac/host.mm seed_app_installer.
#include "seed_apps.h"

#include <dirent.h>
#include <fcntl.h>
#include <signal.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <unistd.h>

#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <thread>
#include <vector>

#include "ipa_server.h"
#include "ipsw.h"
#include "jb_boot.h"
#include "mis_shim.h"
#include "store_server.h"
#include "store_shim.h"

extern "C" int purplish_screen_mode(unsigned* w, unsigned* h) __attribute__((weak));   // native/profile/profile.cpp; not in the tool

namespace seed_apps {
namespace {

const char* const kMedia = "private/var/mobile/Media/Purplish";

__attribute__((format(printf, 1, 2))) void logf(const char* fmt, ...) {
    char line[1024];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(line, sizeof line, fmt, ap);
    va_end(ap);
    fprintf(stderr, "[install] %s\n", line);
}

double now_s() {
    return std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count();
}

struct Fd {
    int fd;
    explicit Fd(int f = -1) : fd(f) {}
    Fd(const Fd&) = delete;
    Fd& operator=(const Fd&) = delete;
    ~Fd() { if (fd >= 0) close(fd); }
    explicit operator bool() const { return fd >= 0; }
};

// The folder root/rel, made if `create`. Links below root are refused: the guest can plant them, and they would
// lead the host outside the overlay.
int open_below(const std::string& root, const std::string& rel, bool create) {
    int fd = open(root.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    for (size_t a = 0; fd >= 0 && a < rel.size();) {
        size_t b = rel.find('/', a);
        if (b == std::string::npos) b = rel.size();
        const std::string part = rel.substr(a, b - a);
        a = b + 1;
        if (part.empty()) continue;
        if (create) mkdirat(fd, part.c_str(), 0755);
        int next = openat(fd, part.c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
        int err = errno;
        close(fd);
        errno = err;
        fd = next;
    }
    return fd;
}

bool write_fd(int fd, const char* p, size_t n) {
    while (n) {
        ssize_t w = write(fd, p, n);
        if (w < 0 && errno == EINTR) continue;
        if (w <= 0) return false;
        p += w;
        n -= (size_t)w;
    }
    return true;
}

// dir/name becomes a copy of the file at src (or holds `text` when src is null), through a temporary name, so a
// link at dir/name is replaced, not followed.
bool put_file(int dir, const std::string& name, const char* src, const std::string& text, mode_t mode) {
    const std::string tmp = "." + name + ".part";
    Fd in(src ? open(src, O_RDONLY | O_CLOEXEC) : -1);
    if (src && !in) return false;
    unlinkat(dir, tmp.c_str(), 0);
    Fd out(openat(dir, tmp.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600));
    if (!out) return false;
    bool ok = true;
    if (src) {
        std::vector<char> buf(1 << 16);
        for (;;) {
            ssize_t r = read(in.fd, buf.data(), buf.size());
            if (r < 0 && errno == EINTR) continue;
            if (r < 0) ok = false;
            if (r <= 0) break;
            if (!write_fd(out.fd, buf.data(), (size_t)r)) { ok = false; break; }
        }
    } else ok = write_fd(out.fd, text.data(), text.size());
    ok = ok && fchmod(out.fd, mode) == 0 && renameat(dir, tmp.c_str(), dir, name.c_str()) == 0;
    if (!ok) {
        int err = errno;
        unlinkat(dir, tmp.c_str(), 0);
        errno = err;
    }
    return ok;
}

std::string read_small(int dir, const char* name) {
    Fd f(openat(dir, name, O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC));
    struct stat st;
    if (!f || fstat(f.fd, &st) != 0 || !S_ISREG(st.st_mode)) return "";
    char b[1024];
    ssize_t n = read(f.fd, b, sizeof b);
    return n > 0 ? std::string(b, (size_t)n) : std::string();
}

std::vector<std::string> names_in(int dir) {
    std::vector<std::string> out;
    int copy = openat(dir, ".", O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    DIR* d = copy >= 0 ? fdopendir(copy) : nullptr;
    if (!d) { if (copy >= 0) close(copy); return out; }
    while (dirent* e = readdir(d)) out.push_back(e->d_name);
    closedir(d);
    return out;
}

// Removes everything under dir, never following a link. false: there was nothing.
bool empty_dir(int dir, int depth = 0) {
    bool any = false;
    for (const std::string& n : names_in(dir)) {
        if (n == "." || n == "..") continue;
        any = true;
        if (unlinkat(dir, n.c_str(), 0) == 0 || depth >= 8) continue;
        Fd sub(openat(dir, n.c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC));
        if (sub) empty_dir(sub.fd, depth + 1);
        unlinkat(dir, n.c_str(), AT_REMOVEDIR);
    }
    return any;
}

bool ends_with(const std::string& s, const char* suffix) {
    size_t n = strlen(suffix);
    return s.size() >= n && s.compare(s.size() - n, n, suffix) == 0;
}

std::string base_name(const std::string& p) {
    size_t a = p.find_last_of('/');
    return a == std::string::npos ? p : p.substr(a + 1);
}

// The guest's dyld gets variables added for matching programs (kern/proc.cpp IOSUSER_EXEC_ENV). Process-wide, so
// every boot clears its own rules first.
void set_exec_rule(const std::string& rule, bool on) {
    const char* cur = getenv("IOSUSER_EXEC_ENV");
    std::string v;
    for (std::string s = cur ? cur : ""; !s.empty();) {
        size_t semi = s.find(';');
        std::string part = s.substr(0, semi);
        if (!part.empty() && part != rule) v += (v.empty() ? "" : ";") + part;
        s = semi == std::string::npos ? "" : s.substr(semi + 1);
    }
    if (on) v += (v.empty() ? "" : ";") + rule;
    if (v.empty()) unsetenv("IOSUSER_EXEC_ENV");
    else setenv("IOSUSER_EXEC_ENV", v.c_str(), 1);
}

// Per-app fixes (apprt/ios/guest/appcompat.c), TLS 1.3/1.2 (tls/tlsshim.c), JailbreakMe (jbme.c), Cydia's button
// (cydiaui.c).
#define INSERT(path, lib) path ":DYLD_INSERT_LIBRARIES=/usr/lib/purplish/" lib
const char* const kAppCompatRule = INSERT("/mobile/Applications/", "appcompat.dylib");
const char* const kTlsShimRule = INSERT("/Applications/", "tlsshim.dylib");
// Cydia's apt methods are started through a setuid helper, so dyld drops an inherited variable (iOS 7).
const char* const kTlsShimAptRule = INSERT("/usr/lib/apt/methods/", "tlsshim.dylib");
const char* const kJbmeRule = INSERT("/Applications/MobileSafari.app/", "jbme.dylib");
const char* const kJbmeSbRule = INSERT("/SpringBoard.app/SpringBoard", "jbme.dylib");
const char* const kCydiaUiRule = INSERT("/Applications/Cydia.app/Cydia", "cydiaui.dylib");
#undef INSERT

// guest_dir/<res>.guest into the overlay's /usr/lib/purplish/<name>, then its rules.
void seed_dylib(const Boot& b, const char* res, const char* name, std::initializer_list<const char*> rules) {
    const std::string src = b.guest_dir + "/" + res + ".guest";
    if (access(src.c_str(), R_OK) != 0) { logf("no %s.guest in %s: %s is left out", res, b.guest_dir.c_str(), name); return; }
    Fd dir(open_below(b.overlay, "usr/lib/purplish", true));
    if (!dir || !put_file(dir.fd, name, src.c_str(), "", 0755)) { logf("%s: seed failed (%s)", name, strerror(errno)); return; }
    for (const char* r : rules) set_exec_rule(r, true);
}

// The overlay's installd (else the system's) without the segment that makes dyld ignore what is inserted into it.
bool unrestrict_installd(const Boot& b) {
    Fd dir(open_below(b.overlay, "usr/libexec", true));
    if (!dir) return false;
    const int own = openat(dir.fd, "installd", O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
    Fd f(own >= 0 ? own : open((b.rootfs + "/usr/libexec/installd").c_str(), O_RDONLY | O_CLOEXEC));
    if (!f) return false;
    std::string s;
    char buf[65536];
    ssize_t n;
    while ((n = read(f.fd, buf, sizeof buf)) > 0) s.append(buf, (size_t)n);
    if (n < 0 || s.empty()) return false;
    return !mis_shim_rename(s) || put_file(dir.fd, "installd", nullptr, s, 0755);
}

// iOS 6 with a panel of another size (native/profile/profile.cpp, PURPLISH_SCREEN and PURPLISH_SCREEN_ADAPTIVE):
// fullscreen.dylib (apprt/ios/guest/fullscreen.c) tells every app's UIKit its size in points. native/main.cpp
// g_set_screen rewrites the end of the rule when the panel changes, so an old rule goes by its start.
void seed_fullscreen(const Boot& b, int major) {
    static const std::string rule = ".app/:DYLD_INSERT_LIBRARIES=/usr/lib/purplish/fullscreen.dylib,PURPLISH_FS_PT=";
    const char* cur = getenv("IOSUSER_EXEC_ENV");
    const std::string all = cur ? cur : "";
    for (size_t at = 0; at < all.size();) {
        const size_t end = std::min(all.find(';', at), all.size());
        const std::string part = all.substr(at, end - at);
        if (part.compare(0, rule.size(), rule) == 0) set_exec_rule(part, false);
        at = end + 1;
    }
    unsigned w = 0, h = 0;
    const int mode = major == 6 && purplish_screen_mode ? purplish_screen_mode(&w, &h) : 0;
    if (!mode) return;
    // 2: the panel is the device's own until Adaptive is on, and so are the apps
    const std::string now = rule + (mode == 1 ? std::to_string(w / 2) + "x" + std::to_string(h / 2) : "0x0");
    seed_dylib(b, "fullscreen", "fullscreen.dylib", {now.c_str()});
    logf("fullscreen: apps at %ux%u points%s", w / 2, h / 2, mode == 1 ? "" : " (when Adaptive)");
}

void seed_shims(const Boot& b, bool armv6) {
    for (const char* r : {kAppCompatRule, kTlsShimRule, kTlsShimAptRule, kJbmeRule, kJbmeSbRule, kCydiaUiRule, kMisShimRule, kStoreShimRule})
        set_exec_rule(r, false);
    const std::string& v = b.os_version;
    const int major = atoi(v.c_str());
    seed_fullscreen(b, major);
    if (major >= 3 && major <= 6) seed_dylib(b, "cydiaui", "cydiaui.dylib", {kCydiaUiRule});
    // tlsshim and the iOS 4 jbme are armv7 only: dyld would kill what they are put into on an armv6 guest.
    if (major == 4 && !armv6) {
        seed_dylib(b, "tlsshim", "tlsshim.dylib", {kTlsShimRule});
        seed_dylib(b, "jbme", "jbme.dylib", {kJbmeRule, kJbmeSbRule});
    }
    if (v.compare(0, 3, "3.1") == 0) {
        seed_dylib(b, "tlsshim-armv6", "tlsshim.dylib", {kTlsShimRule});
        seed_dylib(b, "jbme-armv6", "jbme.dylib", {kJbmeRule, kJbmeSbRule});
    }
    if (major == 6) {
        seed_dylib(b, "appcompat", "appcompat.dylib", {kAppCompatRule});
        seed_dylib(b, "tlsshim", "tlsshim.dylib", {kTlsShimRule});
    }
    if (major == 7) seed_dylib(b, "tlsshim-ios7", "tlsshim.dylib", {kTlsShimRule, kTlsShimAptRule});
    // iOS 8+: installd takes decrypted IPAs.
    if (major >= 8) {
        if (unrestrict_installd(b)) seed_dylib(b, "misshim", "misshim.dylib", {kMisShimRule});
        else logf("installd: seed failed (%s), it will refuse IPAs", strerror(errno));
        // On iOS 8 and 9 appinstalld uses the App Store path only when storeshim is there: no old copy stays.
        if (Fd dir(open_below(b.overlay, "usr/lib/purplish", true)); dir) unlinkat(dir.fd, "storeshim.dylib", 0);
    }
    // The store daemon takes our unsigned bag. iOS 7 does so on an internal build too (ipa_server_seed_internal_build),
    // but not when it was started before without that mark.
    if (major >= 7 && major <= 9) seed_dylib(b, "storeshim", "storeshim.dylib", {kStoreShimRule});
}

std::atomic<unsigned> g_boots{0};   // seed() count: a restarted iOS has dropped what was handed to it

std::function<void()>& home_hook() {
    static std::function<void()> f;
    return f;
}

struct Command {
    std::vector<std::string> ipas;
    bool installer = false, try_installer = false, started = false;   // try: a failure does not end the run
    std::string guest_dir, store_dir, catalog;
    std::string jailbreak;   // --jailbreak: the user's bootstrap file
};
Command& command() {
    static Command c;
    return c;
}

std::string absolute(const std::string& p) {
    if (char* r = realpath(p.c_str(), nullptr)) {
        std::string s = r;
        free(r);
        return s;
    }
    return p;
}

std::string default_guest_dir() {
    if (const char* e = getenv("PURPLISH_GUEST_DIR"); e && *e) return absolute(e);
    if (const char* e = getenv("PURPLISH_GUEST_PREBUILT"); e && *e) return absolute(std::string(e) + "/guest");
#ifdef PURPLISH_GUEST_DIR_DEFAULT
    return PURPLISH_GUEST_DIR_DEFAULT;
#else
    return "";
#endif
}

bool locked_by_other(const std::string& overlay) {
    Fd fd(open(overlay.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC));
    if (!fd) return false;
    return flock(fd.fd, LOCK_SH | LOCK_NB) != 0 && errno == EWOULDBLOCK;
}

// The line to print if this process ends while an install is under way. A signal handler reads it.
char g_cut_line[320];
std::atomic<int> g_cut_len{0};

void say_cut() {
    const int n = g_cut_len.exchange(0);
    if (n > 0 && write(2, g_cut_line, (size_t)n) < 0) {}
}

void on_stop_signal(int sig) {
    say_cut();
    signal(sig, SIG_DFL);
    raise(sig);
}

void watch_for_stop(const std::string& name) {
    static bool hooked = false;
    if (!hooked) {
        hooked = true;
        for (int sig : {SIGINT, SIGTERM, SIGHUP}) {
            struct sigaction old{};
            if (sigaction(sig, nullptr, &old) != 0 || old.sa_handler != SIG_DFL) continue;   // taken: leave it
            struct sigaction sa{};
            sa.sa_handler = on_stop_signal;
            sigaction(sig, &sa, nullptr);
        }
    }
    g_cut_len = 0;
    int n = snprintf(g_cut_line, sizeof g_cut_line,
                     "[install] FAILED %s: ios-user was stopped before iOS reported it installed; install it again\n", name.c_str());
    g_cut_len = n < (int)sizeof g_cut_line ? n : (int)sizeof g_cut_line - 1;
}

// Added to a failure when the disk is the likely reason: iOS only says that unpacking or installing failed. At the
// peak an install holds two copies of the IPA (ours and the App Store download) and the unpacked app.
std::string space_hint(const std::string& overlay, const std::string& path) {
    struct stat st;
    struct statvfs disk;
    if (stat(path.c_str(), &st) != 0 || statvfs(overlay.c_str(), &disk) != 0) return "";
    uint64_t need = 2 * (uint64_t)st.st_size;
    ipsw::Zip zip;
    std::string error;
    if (zip.open(path, &error))
        for (const auto& e : zip.entries()) need += e.usize;
    const uint64_t left = (uint64_t)disk.f_bavail * disk.f_frsize;
    if (left >= need) return "";
    return " (the disk holding the overlay has " + std::to_string(left >> 20) + " MB free, and this install needs about " +
           std::to_string((need >> 20) + 1) + " MB)";
}

// Hand over one IPA and follow it, with the fixed DONE / FAILED lines.
bool install_one(const std::string& overlay, const std::string& path, const std::function<bool()>& stop) {
    const double t0 = now_s();
    std::string name, error, bundle, title;
    ipa_read_info(path, &bundle, nullptr, &title, nullptr);
    if (hand_over(overlay, path, &name, &error)) {
        logf("%s: %s (%s) handed to iOS", name.c_str(), title.c_str(), bundle.c_str());
        watch_for_stop(name);
        const bool ok = follow(overlay, name, stop, &error);
        g_cut_len = 0;
        if (ok) {
            logf("DONE %s: installed %s in %.0f s", name.c_str(), bundle.c_str(), now_s() - t0);
            return true;
        }
        error += space_hint(overlay, path);
    }
    logf("FAILED %s: %s", name.empty() ? base_name(path).c_str() : name.c_str(), error.c_str());
    return false;
}

}  // namespace

bool seeded(const std::string& overlay) {
    Fd dir(open_below(overlay, "usr/local/bin", false));
    struct stat st;
    return dir && fstatat(dir.fd, "appinstalld", &st, AT_SYMLINK_NOFOLLOW) == 0 && S_ISREG(st.st_mode);
}

void set_home(std::function<void()> press) {
    home_hook() = std::move(press);
    store_set_home(home_hook());
}

bool seed(const Boot& b, std::string* error) {
    auto fail = [&](const std::string& why) { *error = why; return false; };
    g_boots++;
    const int major = atoi(b.os_version.c_str());
    const std::string syslogd = b.rootfs + "/usr/sbin/syslogd";
    const bool armv6 = ipa_macho_armv6_only(syslogd);
    seed_shims(b, armv6);
    // iPhone OS 1 and 2 and the armv6 boards get the armv6 builds (apprt/ios/guest/armv6fix.py).
    const bool v6 = major == 1 || major == 2 || armv6;
    const std::string inst = b.guest_dir + (v6 ? "/appinstalld-armv6.guest" : "/appinstalld.guest");
    const std::string wrap = b.guest_dir + (v6 ? "/syslogd-wrap-armv6.guest" : "/syslogd-wrap.guest");
    if (b.guest_dir.empty() || access(inst.c_str(), R_OK) != 0 || access(wrap.c_str(), R_OK) != 0)
        return fail("no installer helpers (appinstalld.guest, syslogd-wrap.guest) in \"" + b.guest_dir +
                    "\"; give --guest-dir or PURPLISH_GUEST_PREBUILT");
    Fd sbin(open_below(b.overlay, "usr/sbin", true)), bin(open_below(b.overlay, "usr/local/bin", true));
    if (!sbin || !bin) return fail("the overlay's /usr is not a plain folder");
    struct stat st;
    if (fstatat(sbin.fd, "syslogd.real", &st, AT_SYMLINK_NOFOLLOW) != 0 &&
        !put_file(sbin.fd, "syslogd.real", syslogd.c_str(), "", 0755))
        return fail(std::string("cannot copy iOS's syslogd into the overlay (") + strerror(errno) + ")");
    if (!put_file(bin.fd, "appinstalld", inst.c_str(), "", 0755) || !put_file(sbin.fd, "syslogd", wrap.c_str(), "", 0755))
        return fail(std::string("cannot write the installer into the overlay (") + strerror(errno) + ")");

    const std::string media = kMedia;
    Fd m(open_below(b.overlay, media, true)), inbox(open_below(b.overlay, media + "/inbox", true)),
        work(open_below(b.overlay, media + "/work", true));
    if (!m || !inbox || !work) return fail("the overlay's " + media + " is not a plain folder");
    fchmod(inbox.fd, 0777);
    unlinkat(m.fd, "appinstalld.pid", 0);
    unlinkat(m.fd, "status", 0);
    // A boot never starts a pile of installs left over from an earlier run.
    for (int d : {inbox.fd, work.fd})
        for (const std::string& n : names_in(d))
            if (ends_with(n, ".ipa") || ends_with(n, ".part")) {
                unlinkat(d, n.c_str(), 0);
                if (n[0] == '.') continue;   // a half-copied file, or appinstalld's second name for one
                logf("%s: the last run ended %s; dropped, %s", n.c_str(),
                     d == work.fd ? "while installing it" : "before iOS started installing it",
                     b.queue_kept ? "it is handed over again" : "install it again");
            }

    // App Store-style installs (placeholder icon and progress): appinstalld reads the server's URL from "server".
    // itunesstored keeps its download queue across boots, and every address in it is the loopback server of an earlier
    // run, on another port: a cut-off download would stay on Home as a dead placeholder, over the app installed later.
    static bool queue_cleared = false;
    if (!queue_cleared) {
        queue_cleared = true;
        if (Fd dl(open_below(b.overlay, "private/var/mobile/Media/Downloads", false)); dl) empty_dir(dl.fd);
    }
    const std::string url = ipa_server_start(b.overlay + "/" + media + "/work");
    if (!b.store_dir.empty()) {
        mkdir(b.store_dir.c_str(), 0755);
        store_set_ipa_dir(b.store_dir);
    }
    if (!b.catalog.empty()) store_set_bundled_db(b.catalog);
    store_set_os(b.profile);
    if (home_hook()) store_set_home(home_hook());
    if (url.empty()) unlinkat(m.fd, "server", 0);
    else put_file(m.fd, "server", nullptr, url + "\n", 0644);
    put_file(m.fd, "host", nullptr, b.os_version + "\n", 0644);   // for a client's version check

    // The two server calls write by path: only when the folders are plain ones.
    Fd prefs(open_below(b.overlay, "private/var/mobile/Library/Preferences", true));
    Fd core(open_below(b.overlay, "System/Library/CoreServices", true));
    if (prefs && core) {
        ipa_server_seed_prefs(b.overlay, url);
        ipa_server_seed_internal_build(b.overlay, b.rootfs);
    } else logf("the overlay's preference folders are not plain folders: App Store installs are off");
    return true;
}

void stopping() { say_cut(); }

std::string check_ipa(const std::string& path, const std::string& os_version) {
    struct stat st;
    if (stat(path.c_str(), &st) != 0) return std::string("cannot read the file (") + strerror(errno) + ")";
    if (!S_ISREG(st.st_mode)) return "not a file";
    std::string bundle;
    if (!ipa_read_info(path, &bundle, nullptr, nullptr, nullptr)) return "not an app: no readable Payload/*.app/Info.plist";
    return ipa_check_min_os(path, os_version);
}

bool hand_over(const std::string& overlay, const std::string& path, std::string* name, std::string* error) {
    auto fail = [&](const std::string& why) { *error = why; return false; };
    const std::string media = kMedia;
    Fd m(open_below(overlay, media, false)), inbox(open_below(overlay, media + "/inbox", false)),
        work(open_below(overlay, media + "/work", false));
    if (!m || !inbox || !work) return fail("this overlay has no installer");
    // A plain name the guest and the server's "." prefixes can carry.
    std::string stem = base_name(path);
    if (ends_with(stem, ".ipa") || ends_with(stem, ".IPA")) stem.resize(stem.size() - 4);
    for (char& c : stem)
        if (!(isalnum((unsigned char)c) || c == '-' || c == '_' || c == '.')) c = '_';
    while (!stem.empty() && stem[0] == '.') stem.erase(0, 1);
    if (stem.size() > 100) stem.resize(100);
    *name = (stem.empty() ? std::string("app") : stem) + ".ipa";
    for (int d : {inbox.fd, work.fd})
        for (const std::string& n : names_in(d))
            if ((ends_with(n, ".ipa") && n.compare(0, 5, ".try-") != 0) || ends_with(n, ".part"))
                return fail("another app is installing");
    // The guest takes an app written in the 2 s before a request for that request's result, so an update that follows
    // another install at once would be reported done before it happened: let the last one age first.
    struct stat st;
    if (fstatat(m.fd, "status", &st, AT_SYMLINK_NOFOLLOW) == 0 && read_small(m.fd, "status").rfind("done", 0) == 0) {
        const time_t age = time(nullptr) - st.st_mtime;
        if (age >= 0 && age < 4) std::this_thread::sleep_for(std::chrono::seconds(4 - age));
    }
    unlinkat(m.fd, "status", 0);
    // A copy: the file given stays where it is. appinstalld ignores the name until the rename.
    if (!put_file(inbox.fd, *name, path.c_str(), "", 0644)) return fail(std::string("cannot copy the IPA (") + strerror(errno) + ")");
    return true;
}

bool follow(const std::string& overlay, const std::string& name, const std::function<bool()>& stop, std::string* error) {
    const unsigned boot = g_boots;
    const double t0 = now_s();
    double seen = 0;
    bool waiting_said = false;
    std::string last;
    for (;;) {
        std::string line;
        if (Fd m(open_below(overlay, kMedia, false)); m) line = read_small(m.fd, "status");
        line = line.substr(0, line.find('\n'));
        std::string field[4];   // state, percent, name, detail
        for (size_t a = 0, k = 0; k < 4 && a <= line.size(); k++) {
            size_t b = k < 3 ? line.find('\t', a) : std::string::npos;
            if (b == std::string::npos) b = line.size();
            field[k] = line.substr(a, b - a);
            a = b + 1;
        }
        for (std::string& f : field)
            for (char& c : f)
                if ((unsigned char)c < 0x20 || c == 0x7f) c = ' ';
        if (!line.empty() && !seen) seen = now_s();
        if (line != last && !line.empty()) {
            last = line;
            if (field[2] == name) logf("%s: %s %d%% %s", name.c_str(), field[0].c_str(), atoi(field[1].c_str()), field[3].c_str());
            else if (field[0] == "idle") logf("installer in iOS: %s", field[3].c_str());
            else if (field[0] == "failed" && field[2].empty()) { *error = field[3]; return false; }
        }
        if (field[2] == name && field[0] == "done") return true;
        if (field[2] == name && field[0] == "failed") { *error = field[3].empty() ? "iOS reported a failure" : field[3]; return false; }
        if (stop && stop()) { *error = "the ios-user running iOS ended before iOS reported it installed; install it again"; return false; }
        if (boot != g_boots) { *error = "iOS restarted during the install"; return false; }
        const double t = now_s() - t0;
        if (!waiting_said && !seen && t > 20) { logf("waiting for the installer in iOS (it starts with iOS)"); waiting_said = true; }
        if (!seen && t > 180) { *error = "the installer inside iOS did not start (did iOS boot?)"; return false; }
        if (t > 40 * 60) { *error = "no result after 40 minutes"; return false; }
        std::this_thread::sleep_for(std::chrono::milliseconds(500));
    }
}

namespace {
std::string jailbreak_dir(const std::string& overlay) { return absolute(overlay) + ".jailbreak"; }
}  // namespace

bool jailbreak(const Boot& boot, const std::string& file, const ipsw::Bootstrap& expect, std::string* error) {
    const bool installer = boot.profile.rfind("ios1.", 0) == 0;   // AppTapp Installer, as the apps do
    const char* name = installer ? "Installer-2.63.zip" : "freeze.tar.gz";
    const std::string dir = jailbreak_dir(boot.overlay), kept = dir + "/" + name, cut = dir + "/unpacking";
    struct stat st;
    const bool unfinished = stat(cut.c_str(), &st) == 0;
    const bool done = !unfinished && stat(kept.c_str(), &st) == 0;
    if (!file.empty() && boot.profile.rfind("ios1.1", 0) == 0) { *error = "iPhone OS 1.1 can't be jailbroken yet"; return false; }

    jb::Files f;
    f.rootfs = boot.rootfs;
    f.overlay = boot.overlay;
    f.bootstrap = kept;
    f.installer = installer;
    const std::string wrapper = boot.guest_dir + "/syslogd-wrap.guest", uicache = boot.guest_dir + "/uicache.guest";
    if (access(wrapper.c_str(), R_OK) == 0 && access(uicache.c_str(), R_OK) == 0) { f.syslogd_wrap = wrapper; f.uicache = uicache; }

    if (!file.empty() && !done) {
        // fetch_bootstrap would download for an empty or http source: only a local path gets there.
        if (file[0] != '/') { *error = "--jailbreak takes a local file, not " + file; return false; }
        mkdir(dir.c_str(), 0700);
        unlink(kept.c_str());   // an earlier copy would be taken without reading the file given now
        std::string why;
        if (!ipsw::fetch_bootstrap(expect, file, kept, nullptr, &why)) {
            if (!unfinished) rmdir(dir.c_str());
            *error = "cannot use " + file + " as " + name + " (" + why + ")";
            return false;
        }
        Fd mark(open(cut.c_str(), O_WRONLY | O_CREAT | O_CLOEXEC, 0600));
        if (!mark) { *error = "cannot write " + cut + " (" + strerror(errno) + ")"; return false; }
        f.install = true;
    } else if (!file.empty()) {
        logf("jailbreak: this overlay is jailbroken already; %s is not unpacked again", file.c_str());
    } else if (unfinished) {
        logf("jailbreak: the last one did not finish; run again with --jailbreak <%s>", name);
    }
    const jb::Outcome r = jb::apply(f);
    if (!r.ok) { *error = "jailbreak failed: " + r.error; return false; }
    if (f.install) {
        unlink(cut.c_str());
        logf("jailbreak: unpacked %llu files", (unsigned long long)r.files);
    }
    if (installer) setenv("PURPLISH_APPTAPP_DIR", dir.c_str(), 1);   // the folder apptapp::set_dir sets
    return true;
}

bool take_option(int argc, char** argv, int* i) {
    Command& c = command();
    const std::string a = argv[*i];
    if (a == "--installer") { c.installer = true; return true; }
    if (a == "--installer-if-possible") { c.try_installer = true; return true; }
    if (*i + 1 >= argc) return false;
    if (a == "--install") c.ipas.push_back(absolute(argv[++*i]));   // now: ios-user's folder changes later
    else if (a == "--guest-dir") c.guest_dir = absolute(argv[++*i]);
    else if (a == "--jailbreak") c.jailbreak = absolute(argv[++*i]);
    else if (a == "--store-dir") {
        const char* d = argv[++*i];
        mkdir(d, 0755);
        c.store_dir = absolute(d);
        c.installer = true;
    } else if (a == "--store-catalog") {
        c.catalog = absolute(argv[++*i]);
        c.installer = true;
    } else return false;
    return true;
}

bool is_client(const std::string& root, bool have_program) {
    return root.empty() && !have_program && !command().ipas.empty();
}

int run_client(const std::string& overlay_arg) {
    if (overlay_arg.empty()) { logf("FAILED: --install needs --overlay"); return 2; }
    const std::string overlay = absolute(overlay_arg);
    if (!locked_by_other(overlay) || !seeded(overlay)) {
        logf("FAILED: no ios-user started with --install or --installer is running on %s", overlay.c_str());
        return 1;
    }
    std::string os;
    if (Fd m(open_below(overlay, kMedia, false)); m) os = read_small(m.fd, "host");
    os = os.substr(0, os.find('\n'));
    int rc = 0;
    for (const std::string& ipa : command().ipas) {
        if (std::string why = check_ipa(ipa, os); !why.empty()) {
            logf("FAILED %s: %s", base_name(ipa).c_str(), why.c_str());
            rc = 1;
        } else if (!install_one(overlay, ipa, [&] { return !locked_by_other(overlay); })) rc = 1;
    }
    return rc;
}

void boot(const std::string& root, const std::string& overlay, const std::string& profile, const std::string& os_version) {
    Command& c = command();
    const bool asked = c.installer || !c.ipas.empty();
    const bool first = !c.started;
    const bool breaking = !c.jailbreak.empty();
    struct stat st;
    const bool broken = !overlay.empty() &&
                        (ipsw::overlay_jailbroken(overlay) || stat(jailbreak_dir(overlay).c_str(), &st) == 0);
    if (!asked && !c.try_installer && !breaking && !broken && (overlay.empty() || !seeded(overlay))) return;
    // Errors before the first boot end the run; a warm reboot only reports them.
    auto give_up = [&](const std::string& why) {
        logf(c.try_installer && !asked && !breaking ? "apps cannot be installed: %s" : "FAILED: %s", why.c_str());
        if ((asked || breaking) && first) exit(2);
    };
    if (overlay.empty()) return give_up("--install and --jailbreak need --overlay");
    // One ios-user per overlay: a second one would seed under the first and drop its files. Held until the process
    // ends, which also tells run_client that someone is here.
    static int lock = -1;
    if (lock < 0) {
        lock = open(overlay.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
        if (lock >= 0 && flock(lock, LOCK_EX | LOCK_NB) != 0) {
            close(lock);
            lock = -1;
            return give_up("another ios-user is running on " + overlay);
        }
    }
    // A restarted boot (--on-reboot restart) runs the same command line again: install only once.
    const bool restarted = getenv("IOSUSER_RESTARTED") != nullptr;
    if (first && !restarted)
        for (const std::string& ipa : c.ipas)
            if (std::string why = check_ipa(ipa, os_version); !why.empty()) return give_up(base_name(ipa) + ": " + why);

    Boot b;
    b.overlay = overlay;
    b.rootfs = root;
    b.profile = profile;
    b.os_version = os_version;
    b.guest_dir = c.guest_dir.empty() ? default_guest_dir() : c.guest_dir;
    b.store_dir = c.store_dir;
    b.catalog = c.catalog;
    std::string error;
    if (breaking || broken) {   // before the installer: both may wrap syslogd
        const ipsw::Bootstrap& expect = profile.rfind("ios1.", 0) == 0 ? ipsw::installer_ios1() : ipsw::cydia_bootstrap_ios6();
        if (!jailbreak(b, c.jailbreak, expect, &error)) return give_up(error);
    }
    if (!asked && !c.try_installer && !seeded(overlay)) { c.started = true; return; }
    if (!seed(b, &error)) return give_up(error);
    if (!first) return;
    c.started = true;
    logf("apps can be installed (helpers from %s)", b.guest_dir.c_str());
    if (restarted || c.ipas.empty()) return;
    std::thread([overlay, ipas = c.ipas] {
        for (const std::string& ipa : ipas) install_one(overlay, ipa, nullptr);
    }).detach();
}

}  // namespace seed_apps
