#include "profile/profile.h"
#include "kern/vfs.h"

#include <sys/stat.h>
#include <unistd.h>

#include <cstdio>
#include <cstring>
#include <fstream>
#include <vector>

namespace kern {

unsigned long long root_disk_bytes() { return profile::current().root_disk_bytes; }


static std::vector<std::string> split(const std::string& in) {
    std::vector<std::string> parts;
    size_t i = 0;
    while (i <= in.size()) {
        size_t j = in.find('/', i);
        if (j == std::string::npos) j = in.size();
        std::string p = in.substr(i, j - i);
        if (!p.empty() && p != ".") parts.push_back(p);
        i = j + 1;
    }
    return parts;
}

std::string Vfs::normalize(const std::string& g, const std::string& cwd) const {
    std::string in = (!g.empty() && g[0] == '/') ? g : (cwd + "/" + g);
    std::vector<std::string> parts;
    for (auto& p : split(in)) {
        if (p == "..") { if (!parts.empty()) parts.pop_back(); }
        else parts.push_back(p);
    }
    std::string out;
    for (auto& p : parts) out += "/" + p;
    return out.empty() ? "/" : out;
}

// Host device nodes the guest may open; every other /dev path resolves into the rootfs
// (where it does not exist), so e.g. /dev/dtracehelper never reaches the host.
static bool host_dev(const std::string& n) {
    return n == "/dev/null" || n == "/dev/zero" || n == "/dev/urandom" || n == "/dev/random" || n == "/dev/tty" ||
           n == "/dev/console";
}
// /dev/console goes to the host's stderr (the host console device is not ours to open).
static std::string host_dev_path(const std::string& n) { return n == "/dev/console" ? "/dev/stderr" : n; }

std::string Vfs::canonical(const std::string& g, const std::string& cwd, bool follow_last) const {
    std::string in = (!g.empty() && g[0] == '/') ? g : (cwd + "/" + g);
    if (g.size() > 1 && g.back() == '/') follow_last = true;   // "link/" names the target (POSIX), e.g. lstat("/tmp/")
    if (!overlay.empty()) wh_ensure();
    std::vector<std::string> todo = split(in);
    std::vector<std::string> done;
    int links = 0;
    for (size_t i = 0; i < todo.size(); i++) {
        const std::string& p = todo[i];
        if (p == "..") { if (!done.empty()) done.pop_back(); continue; }
        done.push_back(p);
        bool last = i + 1 == todo.size();
        if (last && !follow_last) break;
        std::string cur;
        for (auto& d : done) cur += "/" + d;
        if (host_dev(cur)) continue;
        // An overlay symlink wins (the guest replaced a rootfs link, e.g. the time zone link);
        // an overlay file stops the walk; a rootfs symlink (/var, /etc, /tmp) wins over an
        // overlay directory of the same name.
        std::string host;
        struct stat st;
        if (!overlay.empty() && lstat((overlay + cur).c_str(), &st) == 0) {
            if (S_ISLNK(st.st_mode)) host = overlay + cur;
            else if (!S_ISDIR(st.st_mode)) continue;
        }
        if (host.empty()) {
            if (wh_any.load(std::memory_order_relaxed) && is_whiteout(cur)) continue;   // deleted rootfs link
            if (lstat((root + cur).c_str(), &st) == 0 && S_ISLNK(st.st_mode)) host = root + cur;
            else continue;
        }
        if (++links > 32) break;
        char buf[1024];
        ssize_t n = readlink(host.c_str(), buf, sizeof buf - 1);
        if (n <= 0) continue;
        buf[n] = 0;
        std::string target = buf;
        done.pop_back();
        std::vector<std::string> rest(todo.begin() + i + 1, todo.end());
        std::vector<std::string> t = split(target);
        if (!target.empty() && target[0] == '/') done.clear();
        t.insert(t.end(), rest.begin(), rest.end());
        // Restart the walk over the link target plus the remaining components.
        std::vector<std::string> nt;
        for (auto& d : done) nt.push_back(d);
        done.clear();
        nt.insert(nt.end(), t.begin(), t.end());
        todo = nt;
        i = (size_t)-1;
    }
    std::string out;
    for (auto& d : done) out += "/" + d;
    return out.empty() ? "/" : out;
}

int Vfs::disk_dev(const std::string& n) {
    if (n.rfind("/dev/", 0) != 0) return 0;
    if (n == "/dev/disk0s1") return 1;
    if (n == "/dev/disk0s2") return 2;
    if (n == "/dev/rdisk0s1") return 0x11;
    if (n == "/dev/rdisk0s2") return 0x12;
    return 0;
}

unsigned Vfs::guest_dev(const std::string& n) const {
    bool data = n == "/private/var" || n.rfind("/private/var/", 0) == 0 || n == "/var" || n.rfind("/var/", 0) == 0;
    struct stat st;
    if (data) {
        if (!data_dev) data_dev = stat(overlay.empty() ? "/" : overlay.c_str(), &st) == 0 ? (unsigned)st.st_dev : 2;
        return data_dev;
    }
    if (!root_dev) root_dev = stat(root.c_str(), &st) == 0 ? (unsigned)st.st_dev : 1;
    return root_dev;
}

// --- set-user-ID marks -------------------------------------------------------------------------------
static const char* kSuidIndex = "/.ios-user-suid";

void Vfs::note_mode(const std::string& h, int fd, uint32_t mode) const {
    struct stat st;
    if (overlay.empty() || (fd >= 0 ? fstat(fd, &st) : stat(h.c_str(), &st)) != 0 || !S_ISREG(st.st_mode)) return;
    const bool want = mode & S_ISUID;
    if (want && (st.st_mode & S_ISUID)) return;   // the host kept it
    std::lock_guard<std::mutex> g(suid_mu);
    if (!suid_loaded) {
        std::ifstream f(overlay + kSuidIndex);
        uint64_t ino;
        while (f >> ino) suid.insert(ino);
        suid_loaded = true;
    }
    const uint64_t ino = (uint64_t)st.st_ino;
    if (want ? !suid.insert(ino).second : suid.erase(ino) == 0) return;
    std::ofstream f(overlay + kSuidIndex, std::ios::trunc);
    for (uint64_t i : suid) f << i << "\n";
}

bool Vfs::is_setuid(const std::string& h) const {
    struct stat st;
    if (stat(h.c_str(), &st) != 0 || !S_ISREG(st.st_mode)) return false;
    if (st.st_mode & S_ISUID) return true;
    if (overlay.empty() || h.rfind(overlay, 0) != 0) return false;
    std::lock_guard<std::mutex> g(suid_mu);
    if (!suid_loaded) {
        std::ifstream f(overlay + kSuidIndex);
        uint64_t ino;
        while (f >> ino) suid.insert(ino);
        suid_loaded = true;
    }
    return suid.count((uint64_t)st.st_ino) != 0;
}

// --- whiteouts ---------------------------------------------------------------------------------------
static const char* kWhIndex = "/.ios-user-wh";
static const char* kVoid = "/.ios-user-void";   // never exists: host path of a deleted guest path

void Vfs::wh_load() const {
    std::lock_guard<std::mutex> g(wh_mu);
    if (wh_loaded.load()) return;
    if (!overlay.empty()) {
        std::ifstream f(overlay + kWhIndex);
        std::string line;
        while (std::getline(f, line)) {
            if (line.size() < 4 || line[2] != ' ') continue;
            auto& set = line[1] == 'O' ? opq : wh;
            if (line[0] == '+') set.insert(line.substr(3)); else if (line[0] == '-') set.erase(line.substr(3));
        }
    }
    wh_any = !wh.empty() || !opq.empty();
    wh_loaded.store(true, std::memory_order_release);
}

void Vfs::reset_whiteouts() const {
    std::lock_guard<std::mutex> g(wh_mu);
    wh.clear();
    opq.clear();
    wh_any = false;
    wh_loaded.store(false, std::memory_order_release);
}

void Vfs::wh_log(char op, char kind, const std::string& p) const {
    if (overlay.empty()) return;
    if (FILE* f = fopen((overlay + kWhIndex).c_str(), "a")) {
        fprintf(f, "%c%c %s\n", op, kind, p.c_str());
        fclose(f);
    }
}

bool Vfs::is_whiteout(const std::string& n) const {
    wh_ensure();
    if (!wh_any.load(std::memory_order_relaxed)) return false;
    std::lock_guard<std::mutex> g(wh_mu);
    for (size_t i = 1; i <= n.size(); i++)
        if ((i == n.size() || n[i] == '/') && wh.count(n.substr(0, i))) return true;
    return false;
}

bool Vfs::is_opaque(const std::string& n) const {
    wh_ensure();
    if (!wh_any.load(std::memory_order_relaxed)) return false;
    std::lock_guard<std::mutex> g(wh_mu);
    return opq.count(n) != 0;
}

bool Vfs::lower_visible(const std::string& n) const {
    wh_ensure();
    if (!wh_any.load(std::memory_order_relaxed)) return true;
    std::lock_guard<std::mutex> g(wh_mu);
    for (size_t i = 1; i < n.size(); i++)
        if (n[i] == '/' && opq.count(n.substr(0, i))) return false;
    return true;
}

bool Vfs::lower_exists(const std::string& n, struct stat* st) const {
    if (is_whiteout(n) || !lower_visible(n)) return false;
    struct stat tmp;
    return lstat((root + n).c_str(), st ? st : &tmp) == 0;
}

void Vfs::add_whiteout(const std::string& n) const {
    if (overlay.empty() || n.size() < 2) return;
    wh_ensure();
    std::lock_guard<std::mutex> g(wh_mu);
    if (wh.insert(n).second) { wh_log('+', 'W', n); wh_any = true; }
}
void Vfs::remove_whiteout(const std::string& n) const {
    wh_ensure();
    if (!wh_any.load(std::memory_order_relaxed)) return;
    std::lock_guard<std::mutex> g(wh_mu);
    if (wh.erase(n)) { wh_log('-', 'W', n); wh_any = !wh.empty() || !opq.empty(); }
}
void Vfs::add_opaque(const std::string& n) const {
    if (overlay.empty() || n.size() < 2) return;
    wh_ensure();
    std::lock_guard<std::mutex> g(wh_mu);
    if (opq.insert(n).second) { wh_log('+', 'O', n); wh_any = true; }
}
void Vfs::remove_opaque(const std::string& n) const {
    wh_ensure();
    if (!wh_any.load(std::memory_order_relaxed)) return;
    std::lock_guard<std::mutex> g(wh_mu);
    if (opq.erase(n)) { wh_log('-', 'O', n); wh_any = !wh.empty() || !opq.empty(); }
}

std::string Vfs::resolve(const std::string& g, const std::string& cwd, bool follow_last, std::string* canon) const {
    std::string n = canonical(g, cwd, follow_last);
    if (canon) *canon = n;
    if (host_dev(n)) return host_dev_path(n);
    if (disk_dev(n) && !overlay.empty()) return overlay + n;
    if (!overlay.empty()) {
        wh_ensure();
        bool any = wh_any.load(std::memory_order_relaxed);
        if (any && (n == kWhIndex || is_whiteout(n))) return overlay + kVoid + n;
        std::string o = overlay + n;
        struct stat st;
        if (lstat(o.c_str(), &st) == 0) return o;
        if (any && !lower_visible(n)) return overlay + kVoid + n;
    }
    return root + n;
}

std::string Vfs::resolve_write(const std::string& g, const std::string& cwd, bool follow_last) const {
    std::string n = canonical(g, cwd, follow_last);
    if (host_dev(n)) return host_dev_path(n);
    if (disk_dev(n) && !overlay.empty()) return overlay + n;
    // Other /dev paths exist nowhere: creating one fails (ENOENT) and never touches the rootfs's /dev
    // (in the apps the rootfs is a plain host dir, so root + n would create files in it).
    if (n.rfind("/dev/", 0) == 0) return overlay.empty() ? root + n : overlay + kVoid + n;
    if (overlay.empty()) return root + n;  // will fail: rootfs is read-only
    std::string o = overlay + n;
    size_t slash = n.rfind('/');
    if (slash == 0 || slash == std::string::npos) {   // directly under /
        if (n == kWhIndex) return overlay + kVoid + n;
    } else {
        std::string parent = n.substr(0, slash);
        struct stat st;
        if (lstat((overlay + parent).c_str(), &st) == 0) {
            if (!S_ISDIR(st.st_mode)) return o;       // overlay file in the way: ENOTDIR from the host
        } else if (is_whiteout(parent)) {
            return o;                                  // deleted parent: ENOENT from the host
        } else {
            // Copy up the parent chain as directories where the rootfs has them.
            for (size_t i = 1; i <= parent.size(); i++) {
                if (i != parent.size() && parent[i] != '/') continue;
                std::string p = parent.substr(0, i);
                struct stat ls;
                if (lstat((overlay + p).c_str(), &st) == 0) {
                    if (!S_ISDIR(st.st_mode)) return o;
                    continue;
                }
                if (!lower_visible(p) || lstat((root + p).c_str(), &ls) != 0) return o;   // missing: ENOENT
                if (!S_ISDIR(ls.st_mode)) return root + n;                                // rootfs file: ENOTDIR
                mkdir((overlay + p).c_str(), (ls.st_mode & 07777) | 0700);
            }
        }
    }
    // Re-creating a deleted rootfs path: lift the whiteout; a new dir must not show the old contents.
    wh_ensure();
    if (wh_any.load(std::memory_order_relaxed)) {
        bool deleted;
        { std::lock_guard<std::mutex> lk(wh_mu); deleted = wh.count(n) != 0; }
        if (deleted) {
            struct stat ls;
            if (lstat((root + n).c_str(), &ls) == 0 && S_ISDIR(ls.st_mode)) add_opaque(n);
            remove_whiteout(n);
        }
    }
    return o;
}

std::string Vfs::to_guest(const std::string& s) const {
    if (!overlay.empty() && s.rfind(overlay, 0) == 0) return s.size() == overlay.size() ? "/" : s.substr(overlay.size());
    if (s.rfind(root, 0) == 0) return s.size() == root.size() ? "/" : s.substr(root.size());
    return s;
}

}  // namespace kern
