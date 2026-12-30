// Host file manager over a guest filesystem (kern/guestfs.h). The same overlay rules as the guest's own calls in
// kern/bsd_file.cpp (sys_unlink / sys_rmdir / sys_rename / list_dir), for whole trees at a time.
#include "kern/guestfs.h"
#include "kern/gattr.h"
#include "kern/vfs.h"

#include <dirent.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <climits>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <memory>
#include <mutex>
#include <set>
#include <string>
#include <vector>

namespace {

using kern::Vfs;

std::mutex g_mu;                  // one file manager call at a time; the live Vfs cannot go away during one
const Vfs* g_live = nullptr;

std::string real(const std::string& p) {
    char b[PATH_MAX];
    return realpath(p.c_str(), b) ? std::string(b) : p;
}

// The Vfs for root + overlay: the running kernel's when it is that iOS, else `own`.
const Vfs* open_vfs(const char* root, const char* overlay, std::unique_ptr<Vfs>& own, int& err) {
    err = 0;
    if (!root || !overlay || !*root || !*overlay) { err = EINVAL; return nullptr; }
    struct stat st;
    if (stat(overlay, &st) != 0 || !S_ISDIR(st.st_mode)) { err = ENXIO; return nullptr; }   // iOS never started
    if (stat(root, &st) != 0 || !S_ISDIR(st.st_mode)) { err = ENXIO; return nullptr; }
    if (g_live && real(g_live->root) == real(root) && real(g_live->overlay) == real(overlay)) return g_live;
    own = std::make_unique<Vfs>();
    own->root = root;
    own->overlay = overlay;
    return own.get();
}

bool under(const std::string& h, const std::string& dir) {
    return !dir.empty() && h.compare(0, dir.size(), dir) == 0 && (h.size() == dir.size() || h[dir.size()] == '/');
}
bool in_overlay(const Vfs& v, const std::string& h) { return under(h, v.overlay); }
std::string child(const std::string& dir, const std::string& name) { return (dir == "/" ? "" : dir) + "/" + name; }
std::string parent_of(const std::string& g) {
    size_t s = g.rfind('/');
    return s == 0 || s == std::string::npos ? "/" : g.substr(0, s);
}

struct Ent { std::string name; char kind; uint64_t size; int64_t mtime; bool system; };

// The union listing of a guest dir (canonical path), as list_dir in bsd_file.cpp.
int list_entries(const Vfs& v, const std::string& g, std::vector<Ent>& out) {
    std::vector<std::pair<std::string, bool>> hosts;   // host dir, is the rootfs
    hosts.push_back({v.overlay + g, false});
    if (!v.is_opaque(g) && v.lower_visible(g) && !v.is_whiteout(g)) hosts.push_back({v.root + g, true});
    std::set<std::string> seen;
    bool any = false;
    for (auto& [hd, lower] : hosts) {
        DIR* d = opendir(hd.c_str());
        if (!d) continue;
        any = true;
        while (dirent* e = readdir(d)) {
            if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, "..")) continue;
            if (g == "/" && !lower && !strncmp(e->d_name, ".ios-user-", 10)) continue;   // vfs logs
            std::string nm = kern::vfs_guest_name(e->d_name);
            if (lower && v.is_whiteout(child(g, nm))) continue;
            if (!seen.insert(nm).second) continue;
            std::string cg = child(g, nm), h = v.resolve(cg, "/", false);
            struct stat st;
            if (lstat(h.c_str(), &st) != 0) continue;
            char kind = S_ISDIR(st.st_mode) ? 'd' : S_ISREG(st.st_mode) ? 'f' : 'o';
            if (S_ISLNK(st.st_mode)) {
                struct stat t;
                kind = stat(v.resolve(cg, "/", true).c_str(), &t) == 0 && S_ISDIR(t.st_mode) ? 'L' : 'l';
            }
            out.push_back({nm, kind, S_ISREG(st.st_mode) ? (uint64_t)st.st_size : 0, (int64_t)st.st_mtime,
                           !in_overlay(v, h)});
        }
        closedir(d);
    }
    if (!any) return ENOENT;
    std::sort(out.begin(), out.end(), [](const Ent& a, const Ent& b) {
        int c = strcasecmp(a.name.c_str(), b.name.c_str());
        return c ? c < 0 : a.name < b.name;
    });
    return 0;
}

// Guest owner for a new item in guest dir `dir`: the dir's recorded owner, else mobile under /var/mobile (where
// iOS has mobile own everything), else root.
kern::GAttr owner_in(const Vfs& v, const std::string& dir) {
    kern::GAttr a;
    std::string h = v.resolve(dir, "/", true);
    if (in_overlay(v, h) && kern::attr_read(h, -1, a)) return a;
    a = {};
    std::string c = v.canonical(dir, "/", true);
    if (under(c, "/private/var/mobile")) a.uid = a.gid = 501;
    return a;
}
void set_owner(const std::string& h, int fd, kern::GAttr owner, uint32_t mode, bool dir) {
    owner.mode = mode & 07777;
    kern::attr_store(h, fd, owner, dir, false);
}

// uchg and friends stop a remove on the Mac. Elsewhere the flags are only stored (fa::set_flags): nothing to clear.
void clear_flags(const std::string& path) {
#ifdef __APPLE__
    lchflags(path.c_str(), 0);
#else
    (void)path;
#endif
}

// Deletes a host tree the guest wrote (uchg flags and read-only dirs would stop a plain remove half way).
int remove_host_tree(const std::string& path) {
    namespace fs = std::filesystem;
    std::error_code ec;
    if (!fs::exists(fs::symlink_status(path, ec))) return 0;
    clear_flags(path);
    struct stat st;
    if (lstat(path.c_str(), &st) == 0 && S_ISDIR(st.st_mode)) {
        chmod(path.c_str(), 0755);
        for (auto it = fs::recursive_directory_iterator(path, fs::directory_options::skip_permission_denied, ec);
             !ec && it != fs::recursive_directory_iterator(); it.increment(ec)) {
            const std::string q = it->path().string();
            clear_flags(q);
            if (it->is_directory(ec) && !it->is_symlink(ec)) chmod(q.c_str(), 0755);
        }
    }
    ec.clear();
    fs::remove_all(path, ec);
    return ec ? (ec.value() ? ec.value() : EIO) : 0;
}

int copy_bytes(const std::string& from, const std::string& to, mode_t mode, int* out_fd = nullptr) {
    int in = open(from.c_str(), O_RDONLY);
    if (in < 0) return errno;
    int out = open(to.c_str(), O_WRONLY | O_CREAT | O_EXCL, mode);
    if (out < 0) { int e = errno; close(in); return e; }
    static thread_local std::vector<char> buf(1 << 20);
    int err = 0;
    for (;;) {
        ssize_t n = read(in, buf.data(), buf.size());
        if (n < 0) { if (errno == EINTR) continue; err = errno; break; }
        if (n == 0) break;
        for (ssize_t done = 0; done < n;) {
            ssize_t w = write(out, buf.data() + done, (size_t)(n - done));
            if (w < 0) { if (errno == EINTR) continue; err = errno; break; }
            done += w;
        }
        if (err) break;
    }
    close(in);
    if (err) { close(out); unlink(to.c_str()); return err; }
    if (out_fd) *out_fd = out; else close(out);
    return 0;
}

int do_remove(const Vfs& v, const std::string& path);

#ifndef __APPLE__
// Takes the names under overlay path `h` (guest `g`) one at a time: a name may hold the content of names that
// stay (Vfs::unlink_file). Directories are left for remove_host_tree.
int unlink_names(const Vfs& v, const std::string& g, const std::string& h) {
    namespace fs = std::filesystem;
    struct stat st;
    if (lstat(h.c_str(), &st) != 0) return 0;
    if (!S_ISDIR(st.st_mode)) return v.unlink_file(g, h);
    chmod(h.c_str(), 0755);
    std::vector<std::string> names;
    std::error_code ec;
    for (auto it = fs::recursive_directory_iterator(h, ec); !ec && it != fs::recursive_directory_iterator(); it.increment(ec)) {
        std::error_code te;
        if (it->is_directory(te) && !it->is_symlink(te)) chmod(it->path().c_str(), 0755);
        else names.push_back(it->path().string());
    }
    // A name not seen could hold the content of one that stays: remove nothing then.
    if (ec) return ec.value() ? ec.value() : EIO;
    for (auto& q : names)
        if (int e = v.unlink_file(q.substr(v.overlay.size()), q)) return e;
    return 0;
}
#endif

// Copies guest `gs` to the new guest path `gd`. owner: guest owner for the copies (nullptr: keep the source's).
int copy_guest(const Vfs& v, const std::string& gs, const std::string& gd, const kern::GAttr* owner) {
    std::string hs = v.resolve(gs, "/", false);
    struct stat st;
    if (lstat(hs.c_str(), &st) != 0) return errno;
    kern::GAttr a;
    if (!(v.keeps_attr(hs) && kern::attr_read(hs, -1, a))) a = {0, 0, (uint32_t)(st.st_mode & 07777)};
    if (owner) { a.uid = owner->uid; a.gid = owner->gid; }
    std::string hd = v.resolve_write(gd, "/", false);
    if (S_ISLNK(st.st_mode)) {
        char b[PATH_MAX];
        ssize_t n = readlink(hs.c_str(), b, sizeof b - 1);
        if (n < 0) return errno;
        b[n] = 0;
        return symlink(b, hd.c_str()) == 0 ? 0 : errno;
    }
    if (S_ISDIR(st.st_mode)) {
        if (mkdir(hd.c_str(), kern::host_mode(a.mode, true)) != 0) return errno;
        set_owner(hd, -1, a, a.mode, true);
        std::vector<Ent> ents;
        if (int e = list_entries(v, gs, ents)) return e;
        for (auto& e : ents)
            if (int r = copy_guest(v, child(gs, e.name), child(gd, e.name), owner)) return r;
        return 0;
    }
    if (!S_ISREG(st.st_mode)) return 0;   // fifos, sockets: nothing to carry
    int fd = -1;
    if (int e = copy_bytes(hs, hd, kern::host_mode(a.mode, false) & 0777, &fd)) return e;
    set_owner(hd, fd, a, a.mode, false);
    close(fd);
    return 0;
}

int do_remove(const Vfs& v, const std::string& path) {
    std::string g, h = v.resolve(path, "/", false, &g);
    if (g == "/") return EPERM;
    struct stat st;
    if (lstat(h.c_str(), &st) != 0) return errno;
    bool lower = v.lower_exists(g);
    if (in_overlay(v, h)) {
#ifndef __APPLE__
        if (int e = unlink_names(v, g, h)) return e;
#endif
        if (int e = remove_host_tree(h)) return e;
    }
    if (lower) v.add_whiteout(g);   // hides the rootfs object and everything under it
    v.remove_opaque(g);
    return 0;
}

// True when every rootfs entry of guest dir `g` has been deleted.
bool lower_all_whited(const Vfs& v, const std::string& g) {
    DIR* d = opendir((v.root + g).c_str());
    if (!d) return true;
    bool all = true;
    while (dirent* e = readdir(d)) {
        if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, "..")) continue;
        if (!v.is_whiteout(child(g, e->d_name))) { all = false; break; }
    }
    closedir(d);
    return all;
}

int do_move(const Vfs& v, const std::string& from, const std::string& to) {
    std::string gf, hf = v.resolve(from, "/", false, &gf);
    std::string gt, ht0 = v.resolve(to, "/", false, &gt);
    struct stat sf, tst;
    if (lstat(hf.c_str(), &sf) != 0) return errno;
    if (gf == "/") return EPERM;
    if (gf == gt) return 0;
    if (under(gt, gf)) return EINVAL;
    if (lstat(ht0.c_str(), &tst) == 0) return EEXIST;
    struct stat pt;
    if (stat(v.resolve(parent_of(gt), "/", true).c_str(), &pt) != 0) return errno;
    if (!S_ISDIR(pt.st_mode)) return ENOTDIR;
    struct stat lf;
    bool lower = v.lower_exists(gf, &lf);
    bool merged = S_ISDIR(sf.st_mode) && lower && S_ISDIR(lf.st_mode) && !v.is_opaque(gf) && !lower_all_whited(v, gf);
    // A rootfs item, or a dir whose contents are partly in the rootfs: copy it, then delete the old one.
    if (!in_overlay(v, hf) || merged) {
        if (int e = copy_guest(v, gf, gt, nullptr)) { do_remove(v, gt); return e; }
        return do_remove(v, gf);
    }
    std::string ht = v.resolve_write(gt, "/", false);
#ifdef __APPLE__
    if (rename(hf.c_str(), ht.c_str()) != 0) return errno;
#else
    if (int e = v.rename_file(gf, gt, hf, ht)) return e;
#endif
    if (lower) v.add_whiteout(gf);   // the rootfs object at the old name stays hidden
    if (v.is_opaque(gf)) { v.remove_opaque(gf); v.add_opaque(gt); }
    else if (S_ISDIR(sf.st_mode)) {
        struct stat lt;
        if (v.lower_exists(gt, &lt) && S_ISDIR(lt.st_mode)) v.add_opaque(gt);
    }
    return 0;
}

// Host `hs` (file, dir or symlink) to the new guest path `gd`, owned by `owner`.
int import_tree(const Vfs& v, const std::string& hs, const std::string& gd, const kern::GAttr& owner) {
    struct stat st;
    if (lstat(hs.c_str(), &st) != 0) return errno;
    std::string hd = v.resolve_write(gd, "/", false);
    if (S_ISLNK(st.st_mode)) {
        char b[PATH_MAX];
        ssize_t n = readlink(hs.c_str(), b, sizeof b - 1);
        if (n < 0) return errno;
        b[n] = 0;
        return symlink(b, hd.c_str()) == 0 ? 0 : errno;
    }
    if (S_ISDIR(st.st_mode)) {
        if (mkdir(hd.c_str(), 0755) != 0) return errno;
        set_owner(hd, -1, owner, 0755, true);
        DIR* d = opendir(hs.c_str());
        if (!d) return errno;
        std::vector<std::string> names;
        while (dirent* e = readdir(d))
            if (strcmp(e->d_name, ".") && strcmp(e->d_name, "..")) names.push_back(e->d_name);
        closedir(d);
        for (auto& n : names)
            if (int e = import_tree(v, hs + "/" + n, child(gd, kern::vfs_guest_name(n)), owner)) return e;
        return 0;
    }
    if (!S_ISREG(st.st_mode)) return 0;
    uint32_t mode = (st.st_mode & 0111) ? 0755 : 0644;   // keep "executable", drop the host's other bits
    int fd = -1;
    if (int e = copy_bytes(hs, hd, mode, &fd)) return e;
    set_owner(hd, fd, owner, mode, false);
    close(fd);
    return 0;
}

// Guest `gs` (canonical) out to the new host path `hd`.
int export_tree(const Vfs& v, const std::string& gs, const std::string& hd) {
    std::string hs = v.resolve(gs, "/", false);
    struct stat st;
    if (lstat(hs.c_str(), &st) != 0) return errno;
    if (S_ISLNK(st.st_mode)) {
        char b[PATH_MAX];
        ssize_t n = readlink(hs.c_str(), b, sizeof b - 1);
        if (n < 0) return errno;
        b[n] = 0;
        return symlink(b, hd.c_str()) == 0 ? 0 : errno;
    }
    if (S_ISDIR(st.st_mode)) {
        if (mkdir(hd.c_str(), 0755) != 0) return errno;
        std::vector<Ent> ents;
        if (int e = list_entries(v, gs, ents)) return e;
        for (auto& e : ents)
            if (int r = export_tree(v, child(gs, e.name), hd + "/" + kern::vfs_host_name("/" + e.name).substr(1))) return r;
        return 0;
    }
    if (!S_ISREG(st.st_mode)) return 0;
    return copy_bytes(hs, hd, (st.st_mode & 0111) ? 0755 : 0644);
}

// A new guest path must have an existing dir as parent and not exist itself.
int check_new(const Vfs& v, const std::string& path, std::string& g) {
    std::string h = v.resolve(path, "/", false, &g);
    if (g == "/") return EEXIST;
    struct stat st;
    if (lstat(h.c_str(), &st) == 0) return EEXIST;
    if (stat(v.resolve(parent_of(g), "/", true).c_str(), &st) != 0) return errno;
    return S_ISDIR(st.st_mode) ? 0 : ENOTDIR;
}

template <typename F>
int with_vfs(const char* root, const char* overlay, F f) {
    std::lock_guard<std::mutex> lk(g_mu);
    std::unique_ptr<Vfs> own;
    int err;
    const Vfs* v = open_vfs(root, overlay, own, err);
    return v ? f(*v) : err;
}

}  // namespace

void guestfs_set_live(const kern::Vfs* v) {
    std::lock_guard<std::mutex> lk(g_mu);
    g_live = v;
}

bool guestfs_is_live(const char* root, const char* overlay) {
    std::lock_guard<std::mutex> lk(g_mu);
    std::unique_ptr<Vfs> own;
    int err;
    return g_live && open_vfs(root, overlay, own, err) == g_live;
}

extern "C" int purplish_fs_list(const char* root, const char* overlay, const char* dir, char** out, size_t* len) {
    if (!dir || !out || !len) return EINVAL;
    *out = nullptr;
    *len = 0;
    return with_vfs(root, overlay, [&](const Vfs& v) {
        std::string g, h = v.resolve(dir, "/", true, &g);
        struct stat st;
        if (stat(h.c_str(), &st) != 0) return errno;
        if (!S_ISDIR(st.st_mode)) return ENOTDIR;
        std::vector<Ent> ents;
        if (int e = list_entries(v, g, ents)) return e;
        std::string s;
        for (auto& e : ents) {
            char head[80];
            snprintf(head, sizeof head, "%c\t%llu\t%lld\t%s\t", e.kind, (unsigned long long)e.size, (long long)e.mtime,
                     e.system ? "s" : "-");
            s += head;
            s += e.name;
            s += '\0';
        }
        char* p = (char*)malloc(s.size() + 1);
        if (!p) return ENOMEM;
        memcpy(p, s.data(), s.size());
        p[s.size()] = 0;
        *out = p;
        *len = s.size();
        return 0;
    });
}

extern "C" void purplish_fs_free(char* p) { free(p); }

extern "C" int purplish_fs_mkdir(const char* root, const char* overlay, const char* path) {
    if (!path) return EINVAL;
    return with_vfs(root, overlay, [&](const Vfs& v) {
        std::string g;
        if (int e = check_new(v, path, g)) return e;
        std::string h = v.resolve_write(g, "/", false);
        if (mkdir(h.c_str(), 0755) != 0) return errno;
        set_owner(h, -1, owner_in(v, parent_of(g)), 0755, true);
        return 0;
    });
}

extern "C" int purplish_fs_remove(const char* root, const char* overlay, const char* path) {
    if (!path) return EINVAL;
    return with_vfs(root, overlay, [&](const Vfs& v) { return do_remove(v, path); });
}

extern "C" int purplish_fs_move(const char* root, const char* overlay, const char* from, const char* to) {
    if (!from || !to) return EINVAL;
    return with_vfs(root, overlay, [&](const Vfs& v) { return do_move(v, from, to); });
}

extern "C" int purplish_fs_import(const char* root, const char* overlay, const char* host_from, const char* to) {
    if (!host_from || !to) return EINVAL;
    return with_vfs(root, overlay, [&](const Vfs& v) {
        std::string g;
        if (int e = check_new(v, to, g)) return e;
        int e = import_tree(v, host_from, g, owner_in(v, parent_of(g)));
        if (e) do_remove(v, g);   // no half copy left behind
        return e;
    });
}

extern "C" int purplish_fs_export(const char* root, const char* overlay, const char* from, const char* host_to) {
    if (!from || !host_to) return EINVAL;
    return with_vfs(root, overlay, [&](const Vfs& v) {
        std::string g, h = v.resolve(from, "/", false, &g);
        struct stat st;
        if (lstat(h.c_str(), &st) != 0) return errno;
        if (lstat(host_to, &st) == 0) return EEXIST;
        int e = export_tree(v, g, host_to);
        if (e) remove_host_tree(host_to);
        return e;
    });
}

extern "C" int purplish_fs_read(const char* root, const char* overlay, const char* path, size_t max, char** out, size_t* len) {
    if (!path || !out || !len) return EINVAL;
    *out = nullptr;
    *len = 0;
    return with_vfs(root, overlay, [&](const Vfs& v) {
        std::string h = v.resolve(path, "/", true);
        int fd = open(h.c_str(), O_RDONLY);
        if (fd < 0) return errno;
        struct stat st;
        if (fstat(fd, &st) != 0 || !S_ISREG(st.st_mode)) { close(fd); return S_ISDIR(st.st_mode) ? EISDIR : EINVAL; }
        if ((uint64_t)st.st_size > max) { close(fd); return EFBIG; }
        char* p = (char*)malloc((size_t)st.st_size + 1);
        if (!p) { close(fd); return ENOMEM; }
        size_t got = 0;
        while (got < (size_t)st.st_size) {
            ssize_t n = read(fd, p + got, (size_t)st.st_size - got);
            if (n < 0 && errno == EINTR) continue;
            if (n <= 0) break;
            got += (size_t)n;
        }
        close(fd);
        p[got] = 0;
        *out = p;
        *len = got;
        return 0;
    });
}
