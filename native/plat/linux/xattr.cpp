// plat/xattr.h on Linux and Android.
//
// Small values of files and directories are host "user.<name>" attributes. What the host cannot keep
// (symlinks, FIFOs and sockets have no user.*; one value is at most kHostMax bytes) goes to a sidecar:
// one append-only log, keyed by the path relative to the directory the log is in (so a copied overlay
// keeps it). A sidecar value wins over a host value of the same name.
//
// Kill at any moment: a record is one write() with a length and a checksum, a torn tail is cut off when
// the log is opened, and compaction writes a second file and renames it over. One process per overlay,
// as for the whiteout log (kern/vfs.cpp).
#include <fcntl.h>
#include <limits.h>
#include <sys/stat.h>
#include <sys/xattr.h>
#include <unistd.h>

#include <atomic>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <mutex>
#include <string>
#include <vector>

#include "plat/errno_map.h"
#include "plat/xattr.h"

namespace plat {
namespace {

constexpr size_t kHostMax = 3968;        // largest value Android's filesystems take
constexpr size_t kNameMax = 127;         // Darwin XATTR_MAXNAMELEN
constexpr size_t kValueMax = 64u << 20;  // larger than any guest resource fork; bounds a damaged length
constexpr int kNoAttr = errno_private(93);
const char kResourceFork[] = "com.apple.ResourceFork";
const char kHeader[8] = {'P', 'X', 'A', 'T', 'T', 'R', '1', '\n'};

struct Entry {
    mode_t type = 0;   // S_IFMT bits: an entry left behind never applies to a different kind of file
    std::map<std::string, std::string> attrs;
};

struct Sidecar {
    std::mutex mu;
    std::string index, base, base_real;   // log path; its directory, as given and resolved
    std::map<std::string, Entry> entries;   // ordered: a directory rename moves a whole prefix
    std::atomic<size_t> count{0};
    int fd = -1;
    size_t log_bytes = 0, live_bytes = 0;
};
Sidecar& side() { static Sidecar* s = new Sidecar; return *s; }   // never destroyed: used during exit

uint32_t fnv(const void* p, size_t n, uint32_t h = 2166136261u) {
    for (size_t i = 0; i < n; i++) h = (h ^ ((const unsigned char*)p)[i]) * 16777619u;
    return h;
}
void put32(std::string& s, uint32_t v) { s.append((const char*)&v, 4); }
void put_str(std::string& s, const std::string& v) { put32(s, (uint32_t)v.size()); s += v; }

// A record: length, checksum, then op, file type, path, name, value.
std::string record(char op, mode_t type, const std::string& path, const std::string& name, const std::string& value) {
    std::string body(1, op);
    put32(body, (uint32_t)type);
    put_str(body, path);
    put_str(body, name);
    put_str(body, value);
    std::string r;
    put32(r, (uint32_t)body.size());
    put32(r, fnv(body.data(), body.size()));
    return r + body;
}

size_t entry_bytes(const std::string& path, const Entry& e) {
    size_t n = 0;
    for (auto& [name, v] : e.attrs) n += 25 + path.size() + name.size() + v.size();
    return n;
}

// --- the table (s.mu held) ---------------------------------------------------------------------------
using Iter = std::map<std::string, Entry>::iterator;
void erase_entry(Sidecar& s, Iter it) {
    s.live_bytes -= entry_bytes(it->first, it->second);
    s.entries.erase(it);
}
// The keys `path` and everything below it.
std::vector<std::string> subtree(Sidecar& s, const std::string& path) {
    std::vector<std::string> out;
    if (s.entries.count(path)) out.push_back(path);
    const std::string dir = path + "/";
    for (auto it = s.entries.lower_bound(dir); it != s.entries.end() && it->first.compare(0, dir.size(), dir) == 0; ++it)
        out.push_back(it->first);
    return out;
}
void apply(Sidecar& s, char op, mode_t type, const std::string& path, const std::string& name, const std::string& value) {
    if (op == 'S') {
        Entry& e = s.entries[path];
        s.live_bytes -= entry_bytes(path, e);
        if (e.type != type) e.attrs.clear();
        e.type = type;
        e.attrs[name] = value;
        s.live_bytes += entry_bytes(path, e);
    } else if (op == 'R') {
        auto it = s.entries.find(path);
        if (it == s.entries.end()) return;
        s.live_bytes -= entry_bytes(path, it->second);
        it->second.attrs.erase(name);
        s.live_bytes += entry_bytes(path, it->second);
        if (it->second.attrs.empty()) s.entries.erase(it);
    } else if (op == 'D') {
        for (auto& p : subtree(s, path)) erase_entry(s, s.entries.find(p));
    } else if (op == 'M') {   // `name` is the new path
        if (path == name) return;
        std::vector<std::pair<std::string, Entry>> moved;
        for (auto& p : subtree(s, path)) {
            auto it = s.entries.find(p);
            moved.emplace_back(name + p.substr(path.size()), it->second);
            erase_entry(s, it);
        }
        for (auto& p : subtree(s, name)) erase_entry(s, s.entries.find(p));
        for (auto& [p, e] : moved) {
            s.live_bytes += entry_bytes(p, e);
            s.entries[p] = std::move(e);
        }
    }
    s.count.store(s.entries.size(), std::memory_order_release);
}

// --- the log (s.mu held) -----------------------------------------------------------------------------
bool write_all(int fd, const std::string& d) {
    size_t at = 0;
    while (at < d.size()) {
        ssize_t n = write(fd, d.data() + at, d.size() - at);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) return false;
        at += (size_t)n;
    }
    return true;
}
void compact(Sidecar& s) {
    const std::string tmp = s.index + ".tmp";
    std::string out(kHeader, sizeof kHeader);
    for (auto& [path, e] : s.entries)
        for (auto& [name, v] : e.attrs) out += record('S', e.type, path, name, v);
    int fd = open(tmp.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
    if (fd < 0) return;
    if (!write_all(fd, out) || fsync(fd) != 0 || rename(tmp.c_str(), s.index.c_str()) != 0) {
        close(fd);
        unlink(tmp.c_str());
        return;   // the old log is still complete
    }
    close(fd);
    if (s.fd >= 0) close(s.fd);
    s.fd = -1;   // reopened by the next append
    s.log_bytes = out.size();
}
// Appends one record and applies it. false (errno set) when it could not be written.
bool commit(Sidecar& s, char op, mode_t type, const std::string& path, const std::string& name, const std::string& value) {
    if (s.index.empty()) { errno = EOPNOTSUPP; return false; }
    if (s.fd < 0) {
        s.fd = open(s.index.c_str(), O_WRONLY | O_APPEND | O_CREAT | O_CLOEXEC, 0600);
        if (s.fd < 0) return false;
        struct stat st;
        if (fstat(s.fd, &st) == 0 && st.st_size == 0) {
            if (!write_all(s.fd, std::string(kHeader, sizeof kHeader))) return false;
            s.log_bytes = sizeof kHeader;
        }
    }
    const std::string r = record(op, type, path, name, value);
    if (!write_all(s.fd, r)) {   // disk full: take the half record off again
        const int e = errno;
        if (ftruncate(s.fd, (off_t)s.log_bytes) != 0) {}
        errno = e;
        return false;
    }
    s.log_bytes += r.size();
    apply(s, op, type, path, name, value);
    if (s.log_bytes > 2 * s.live_bytes + (1u << 20)) compact(s);
    return true;
}

void load(Sidecar& s) {
    s.entries.clear();
    s.live_bytes = s.log_bytes = 0;
    s.count.store(0, std::memory_order_release);
    unlink((s.index + ".tmp").c_str());   // a compaction that was killed
    int fd = open(s.index.c_str(), O_RDWR | O_CLOEXEC);
    if (fd < 0) return;
    std::string d;
    char buf[1 << 16];
    ssize_t n;
    while ((n = read(fd, buf, sizeof buf)) > 0 || (n < 0 && errno == EINTR))
        if (n > 0) d.append(buf, (size_t)n);
    if (n < 0) { close(fd); s.index.clear(); return; }   // unreadable: never cut what was not read
    if (d.size() < sizeof kHeader || memcmp(d.data(), kHeader, sizeof kHeader) != 0) {
        // Killed while the header was written, or not ours. Keep a copy of anything longer.
        close(fd);
        if (d.size() >= sizeof kHeader) rename(s.index.c_str(), (s.index + ".bad").c_str());
        else unlink(s.index.c_str());
        return;
    }
    size_t at = sizeof kHeader;
    while (d.size() - at >= 8) {
        uint32_t len, sum;
        memcpy(&len, d.data() + at, 4);
        memcpy(&sum, d.data() + at + 4, 4);
        if (len < 17 || len > d.size() - at - 8 || fnv(d.data() + at + 8, len) != sum) break;
        const char* p = d.data() + at + 8;
        const char* end = p + len;
        const char op = *p++;
        uint32_t type;
        memcpy(&type, p, 4);
        p += 4;
        auto str = [&](std::string& out) {
            uint32_t l;
            if (end - p < 4) return false;
            memcpy(&l, p, 4);
            p += 4;
            if ((size_t)(end - p) < l) return false;
            out.assign(p, l);
            p += l;
            return true;
        };
        std::string path, name, value;
        if (!str(path) || !str(name) || !str(value)) break;
        apply(s, op, (mode_t)type, path, name, value);
        at += 8 + len;
    }
    if (at != d.size() && ftruncate(fd, (off_t)at) != 0) s.index.clear();   // never append after garbage
    s.log_bytes = at;
    close(fd);
}

// Table key of a host path: relative to the log's directory when it is inside, else the path itself.
std::string key_of(const Sidecar& s, const std::string& p) {
    std::string c;
    c.reserve(p.size());
    for (char ch : p)
        if (ch != '/' || c.empty() || c.back() != '/') c += ch;
    while (c.size() > 1 && c.back() == '/') c.pop_back();
    for (const std::string* b : {&s.base, &s.base_real})
        if (!b->empty() && c.size() > b->size() && c.compare(0, b->size(), *b) == 0 && c[b->size()] == '/')
            return c.substr(b->size() + 1);
    return c;
}

// The file a target names: its type and, for the sidecar, its path.
struct File {
    const XattrTarget& t;
    struct stat st{};
    std::string path;   // resolved when the last symlink is followed
    bool hostable() const { return S_ISREG(st.st_mode) || S_ISDIR(st.st_mode); }
    bool open() {   // false: errno set
        if (t.fd >= 0) return fstat(t.fd, &st) == 0;
        if (!t.path) { errno = EFAULT; return false; }
        if (lstat(t.path, &st) != 0) return false;
        path = t.path;
        if (!S_ISLNK(st.st_mode) || t.nofollow) return true;
        char real[PATH_MAX];
        if (!realpath(t.path, real)) return false;
        path = real;
        return lstat(real, &st) == 0;
    }
    std::string key(const Sidecar& s) const {
        if (t.fd < 0) return key_of(s, path);
        char link[64], buf[PATH_MAX + 16];
        snprintf(link, sizeof link, "/proc/self/fd/%d", t.fd);
        ssize_t n = readlink(link, buf, sizeof buf - 1);
        struct stat now;
        if (n <= 0) return "";
        buf[n] = 0;
        // " (deleted)", "pipe:[…]" and the like do not name the file any more
        if (buf[0] != '/' || lstat(buf, &now) != 0 || now.st_ino != st.st_ino || now.st_dev != st.st_dev) return "";
        return key_of(s, buf);
    }
    // Host calls, on the name the guest uses.
    ssize_t host_get(const std::string& n, void* v, size_t size) const {
        return t.fd >= 0 ? fgetxattr(t.fd, n.c_str(), v, size) : lgetxattr(path.c_str(), n.c_str(), v, size);
    }
    int host_set(const std::string& n, const void* v, size_t size, int flags) const {
        return t.fd >= 0 ? fsetxattr(t.fd, n.c_str(), v, size, flags) : lsetxattr(path.c_str(), n.c_str(), v, size, flags);
    }
    int host_remove(const std::string& n) const {
        return t.fd >= 0 ? fremovexattr(t.fd, n.c_str()) : lremovexattr(path.c_str(), n.c_str());
    }
    ssize_t host_list(char* v, size_t size) const {
        return t.fd >= 0 ? flistxattr(t.fd, v, size) : llistxattr(path.c_str(), v, size);
    }
};

std::string host_name(const char* name) { return std::string("user.") + name; }

bool name_ok(const char* name) {
    if (!name || !*name) { errno = EINVAL; return false; }
    if (strnlen(name, kNameMax + 1) > kNameMax) { errno = ENAMETOOLONG; return false; }
    return true;
}

// The sidecar value of f, or null. s.mu held.
const std::string* side_value(Sidecar& s, const File& f, const std::string& key, const char* name) {
    auto it = s.entries.find(key);
    if (it == s.entries.end() || it->second.type != (f.st.st_mode & S_IFMT)) return nullptr;
    auto a = it->second.attrs.find(name);
    return a == it->second.attrs.end() ? nullptr : &a->second;
}

// The whole value, wherever it is. 0, or -1 with errno. s.mu held.
int read_all(Sidecar& s, const File& f, const std::string& key, const char* name, std::string& out) {
    if (const std::string* v = side_value(s, f, key, name)) { out = *v; return 0; }
    if (!f.hostable()) { errno = kNoAttr; return -1; }
    const std::string h = host_name(name);
    for (;;) {
        ssize_t n = f.host_get(h, nullptr, 0);
        if (n < 0) break;
        out.resize((size_t)n);
        n = f.host_get(h, out.data(), out.size());
        if (n >= 0) { out.resize((size_t)n); return 0; }
        if (errno != ERANGE) break;
    }
    // EOPNOTSUPP: a file system without user.* (tmpfs before 6.6, FAT, Android's shared storage). The host
    // has no attribute there, and xattr_set puts new ones in the sidecar.
    if (errno == ENODATA || errno == EOPNOTSUPP) errno = kNoAttr;
    return -1;
}

ssize_t give(const std::string& v, void* value, size_t size, uint32_t position, bool fork) {
    if (fork) {   // the resource fork reads in pieces
        const size_t left = position < v.size() ? v.size() - position : 0;
        if (!value) return (ssize_t)left;
        const size_t n = left < size ? left : size;
        if (n) memcpy(value, v.data() + position, n);
        return (ssize_t)n;
    }
    if (!value) return (ssize_t)v.size();
    if (size < v.size()) { errno = ERANGE; return -1; }
    if (!v.empty()) memcpy(value, v.data(), v.size());
    return (ssize_t)v.size();
}

}  // namespace

ssize_t xattr_get(const XattrTarget& t, const char* name, void* value, size_t size, uint32_t position) {
    if (!name_ok(name)) return -1;
    const bool fork = !strcmp(name, kResourceFork);
    if (position && !fork) { errno = EINVAL; return -1; }
    File f{t};
    Sidecar& s = side();
    // Fast path: nothing in the sidecar, so the host has the last word on a hit.
    if (!fork && s.count.load(std::memory_order_acquire) == 0) {
        const std::string h = host_name(name);
        ssize_t n = t.fd >= 0 ? fgetxattr(t.fd, h.c_str(), value, value ? size : 0)
                    : !t.path ? (errno = EFAULT, -1)
                    : t.nofollow ? lgetxattr(t.path, h.c_str(), value, value ? size : 0)
                                 : getxattr(t.path, h.c_str(), value, value ? size : 0);
        if (n >= 0) {
            if (value && !size && n) { errno = ERANGE; return -1; }   // a zero size asked the host for the length
            return n;
        }
        if (errno != ENODATA && errno != EPERM && errno != EOPNOTSUPP) return -1;
        // Still nothing there: an entry is in the table before its host value goes, so this miss is final.
        if (s.count.load(std::memory_order_acquire) == 0) { errno = kNoAttr; return -1; }
    }
    if (!f.open()) return -1;
    std::string v;
    {
        std::lock_guard<std::mutex> g(s.mu);
        if (read_all(s, f, s.count.load() ? f.key(s) : std::string(), name, v) != 0) return -1;
    }
    return give(v, value, size, position, fork);
}

int xattr_set(const XattrTarget& t, const char* name, const void* value, size_t size, unsigned flags, uint32_t position) {
    if (!name_ok(name)) return -1;
    const bool fork = !strcmp(name, kResourceFork);
    if (position && !fork) { errno = EINVAL; return -1; }
    if (size > kValueMax || position > kValueMax - size) { errno = E2BIG; return -1; }
    if (size && !value) { errno = EFAULT; return -1; }
    File f{t};
    if (!f.open()) return -1;
    Sidecar& s = side();
    std::lock_guard<std::mutex> g(s.mu);
    const std::string key = f.hostable() && s.entries.empty() ? std::string() : f.key(s);
    std::string v;
    const bool exists = read_all(s, f, key, name, v) == 0;
    if (!exists && errno != kNoAttr) return -1;
    if (exists && (flags & kXattrCreate)) { errno = EEXIST; return -1; }
    if (!exists && (flags & kXattrReplace)) { errno = kNoAttr; return -1; }
    if (fork) {   // a write at `position` into what is there; Darwin never shortens the fork this way
        if (!exists) v.clear();
        if (v.size() < (size_t)position + size) v.resize((size_t)position + size);
        if (size) v.replace(position, size, (const char*)value, size);
    } else {
        v.assign((const char*)value, size);
    }
    const std::string h = host_name(name);
    const bool in_side = side_value(s, f, key, name) != nullptr;
    if (f.hostable() && v.size() <= kHostMax) {
        if (f.host_set(h, v.data(), v.size(), 0) == 0) {
            // The sidecar wins on read: drop its value only now that the host has the new one.
            if (in_side && !commit(s, 'R', f.st.st_mode & S_IFMT, key, name, "")) return -1;
            return 0;
        }
        if (errno != ENOSPC && errno != E2BIG && errno != ERANGE && errno != EOPNOTSUPP) return -1;
    }
    const std::string k = key.empty() ? f.key(s) : key;
    if (k.empty()) { errno = EOPNOTSUPP; return -1; }   // an unlinked file: nothing to key the value on
    if (!commit(s, 'S', f.st.st_mode & S_IFMT, k, name, v)) return -1;
    if (f.hostable()) f.host_remove(h);
    return 0;
}

int xattr_remove(const XattrTarget& t, const char* name) {
    if (!name_ok(name)) return -1;
    File f{t};
    if (!f.open()) return -1;
    Sidecar& s = side();
    std::lock_guard<std::mutex> g(s.mu);
    const std::string key = s.entries.empty() ? std::string() : f.key(s);
    bool found = false;
    if (f.hostable()) {   // host first: a kill in between must not bring an older value back
        if (f.host_remove(host_name(name)) == 0) found = true;
        else if (errno != ENODATA && errno != EOPNOTSUPP) return -1;
    }
    if (side_value(s, f, key, name)) {
        if (!commit(s, 'R', f.st.st_mode & S_IFMT, key, name, "")) return -1;
        found = true;
    }
    if (!found) { errno = kNoAttr; return -1; }
    return 0;
}

ssize_t xattr_list(const XattrTarget& t, char* names, size_t size) {
    File f{t};
    if (!f.open()) return -1;
    std::string out;
    Sidecar& s = side();
    std::lock_guard<std::mutex> g(s.mu);
    const Entry* e = nullptr;
    if (!s.entries.empty()) {
        auto it = s.entries.find(f.key(s));
        if (it != s.entries.end() && it->second.type == (f.st.st_mode & S_IFMT)) e = &it->second;
    }
    if (f.hostable()) {
        std::vector<char> all;
        ssize_t n;
        for (;;) {
            n = f.host_list(nullptr, 0);
            if (n <= 0) break;
            all.resize((size_t)n);
            n = f.host_list(all.data(), all.size());
            if (n >= 0 || errno != ERANGE) break;
        }
        if (n < 0 && errno != EOPNOTSUPP) return -1;
        for (ssize_t i = 0; i < n;) {
            const std::string nm(all.data() + i);
            i += (ssize_t)nm.size() + 1;
            if (nm.compare(0, 5, "user.") == 0 && !(e && e->attrs.count(nm.substr(5)))) out += nm.substr(5) + '\0';
        }
    }
    if (e)
        for (auto& a : e->attrs) out += a.first + '\0';
    if (!names) return (ssize_t)out.size();
    if (size < out.size()) { errno = ERANGE; return -1; }
    if (!out.empty()) memcpy(names, out.data(), out.size());
    return (ssize_t)out.size();
}

void xattr_sidecar_open(const char* index_file) {
    const int saved = errno;
    Sidecar& s = side();
    std::lock_guard<std::mutex> g(s.mu);
    if (s.fd >= 0) close(s.fd);
    s.fd = -1;
    s.index = index_file ? index_file : "";
    const size_t slash = s.index.rfind('/');
    s.base = slash == std::string::npos ? "" : s.index.substr(0, slash);
    s.base_real.clear();
    char real[PATH_MAX];
    if (!s.base.empty() && realpath(s.base.c_str(), real) && s.base != real) s.base_real = real;
    if (!s.index.empty()) load(s);
    errno = saved;
}

void xattr_sidecar_renamed(const char* from, const char* to) {
    const int saved = errno;
    Sidecar& s = side();
    if (s.count.load(std::memory_order_acquire)) {
        std::lock_guard<std::mutex> g(s.mu);
        const std::string a = key_of(s, from), b = key_of(s, to);
        if (a != b && (!subtree(s, a).empty() || !subtree(s, b).empty())) commit(s, 'M', 0, a, b, "");
    }
    errno = saved;
}

void xattr_sidecar_removed(const char* path) {
    const int saved = errno;
    Sidecar& s = side();
    if (s.count.load(std::memory_order_acquire)) {
        std::lock_guard<std::mutex> g(s.mu);
        const std::string a = key_of(s, path);
        if (!subtree(s, a).empty()) commit(s, 'D', 0, a, "", "");
    }
    errno = saved;
}

}  // namespace plat
