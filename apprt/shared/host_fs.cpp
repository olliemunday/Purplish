#include "host_fs.h"

#include <cerrno>
#include <cstdio>
#include <cstring>
#include <dirent.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <sys/time.h>
#include <unistd.h>

#include "plat/xattr.h"

namespace purplish::fsutil {
namespace {

bool fail(std::string* err, const std::string& what) {
    if (err) *err = what + ": " + strerror(errno);
    return false;
}

bool list_dir(const std::string& path, std::vector<std::string>* names) {
    DIR* d = opendir(path.c_str());
    if (!d) return false;
    errno = 0;
    while (dirent* e = readdir(d))
        if (strcmp(e->d_name, ".") != 0 && strcmp(e->d_name, "..") != 0) names->push_back(e->d_name);
    const bool ok = errno == 0;
    closedir(d);
    return ok;
}

void clear_flags(const std::string& path) {
#ifdef __APPLE__
    lchflags(path.c_str(), 0);
#else
    (void)path;
#endif
}

// Extended attributes of src onto dst. A file system without them has none to lose; one that has them on the source
// but cannot store them on the destination is an error, because the guest's owners and modes live there.
bool copy_xattrs(const std::string& src, const std::string& dst, bool link, std::string* err) {
    const plat::XattrTarget from{src.c_str(), -1, link}, to{dst.c_str(), -1, link};
    ssize_t n = plat::xattr_list(from, nullptr, 0);
    if (n <= 0) return true;
    std::string names((size_t)n, 0);
    n = plat::xattr_list(from, names.data(), names.size());
    if (n <= 0) return true;
    for (size_t p = 0; p < (size_t)n; p += strlen(names.c_str() + p) + 1) {
        const char* name = names.c_str() + p;
        ssize_t len = plat::xattr_get(from, name, nullptr, 0);
        if (len < 0) continue;
        std::string v((size_t)len, 0);
        if (len && (len = plat::xattr_get(from, name, v.data(), v.size())) < 0) return fail(err, "read attribute of " + src);
        if (plat::xattr_set(to, name, v.data(), (size_t)len) != 0) {
            // Apple's own attributes (com.apple.provenance, ...) may be refused; they are not the guest's.
            if (strncmp(name, "com.apple.", 10) == 0 && strncmp(name, "com.apple.Resource", 18) != 0) continue;
            return fail(err, "set attribute " + std::string(name) + " on " + dst);
        }
    }
    return true;
}

void copy_times(const struct stat& st, const std::string& dst) {
    struct timeval tv[2] = {};
#ifdef __APPLE__
    tv[0].tv_sec = st.st_atimespec.tv_sec;
    tv[1].tv_sec = st.st_mtimespec.tv_sec;
#else
    tv[0].tv_sec = st.st_atim.tv_sec;
    tv[1].tv_sec = st.st_mtim.tv_sec;
#endif
    lutimes(dst.c_str(), tv);   // best effort
}

bool copy_data(const std::string& src, const std::string& dst, mode_t mode, std::string* err) {
    const int in = open(src.c_str(), O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
    if (in < 0) return fail(err, "open " + src);
    const int out = open(dst.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
    if (out < 0) {
        fail(err, "create " + dst);
        close(in);
        return false;
    }
    std::vector<char> buf(1 << 16);
    bool ok = true;
    for (;;) {
        ssize_t n = read(in, buf.data(), buf.size());
        if (n == 0) break;
        if (n < 0) {
            if (errno == EINTR) continue;
            ok = fail(err, "read " + src);
            break;
        }
        for (ssize_t done = 0; ok && done < n;) {
            ssize_t w = write(out, buf.data() + done, (size_t)(n - done));
            if (w < 0 && errno != EINTR) ok = fail(err, "write " + dst);
            else if (w > 0) done += w;
        }
        if (!ok) break;
    }
    if (ok && fchmod(out, mode & 07777) != 0 && errno != EPERM) ok = fail(err, "chmod " + dst);
    close(in);
    if (close(out) != 0 && ok) ok = fail(err, "close " + dst);
    return ok;
}

bool copy_entry(const std::string& src, const std::string& dst, std::string* err) {
    struct stat st;
    if (lstat(src.c_str(), &st) != 0) return fail(err, "stat " + src);
    if (S_ISDIR(st.st_mode)) {
        if (mkdir(dst.c_str(), 0700) != 0) return fail(err, "mkdir " + dst);
        std::vector<std::string> names;
        if (!list_dir(src, &names)) return fail(err, "list " + src);
        for (const auto& n : names)
            if (!copy_entry(src + "/" + n, dst + "/" + n, err)) return false;
        if (!copy_xattrs(src, dst, false, err)) return false;
        if (chmod(dst.c_str(), st.st_mode & 07777) != 0 && errno != EPERM) return fail(err, "chmod " + dst);
    } else if (S_ISREG(st.st_mode)) {
        // Attributes need a writable file: set the mode after them.
        if (!copy_data(src, dst, st.st_mode | 0600, err) || !copy_xattrs(src, dst, false, err)) return false;
        if (chmod(dst.c_str(), st.st_mode & 07777) != 0 && errno != EPERM) return fail(err, "chmod " + dst);
    } else if (S_ISLNK(st.st_mode)) {
        std::string target(4096, 0);
        const ssize_t n = readlink(src.c_str(), target.data(), target.size());
        if (n < 0) return fail(err, "readlink " + src);
        target.resize((size_t)n);
        if (symlink(target.c_str(), dst.c_str()) != 0) return fail(err, "symlink " + dst);
        if (!copy_xattrs(src, dst, true, err)) return false;
    } else if (S_ISFIFO(st.st_mode)) {
        if (mkfifo(dst.c_str(), st.st_mode & 07777) != 0) return fail(err, "mkfifo " + dst);
    } else {
        return true;   // sockets and devices: nothing to keep
    }
    copy_times(st, dst);
    return true;
}

}  // namespace

bool exists(const std::string& path) {
    struct stat st;
    return lstat(path.c_str(), &st) == 0;
}

bool is_dir(const std::string& path) {
    struct stat st;
    return lstat(path.c_str(), &st) == 0 && S_ISDIR(st.st_mode);
}

bool is_file(const std::string& path) {
    struct stat st;
    return lstat(path.c_str(), &st) == 0 && S_ISREG(st.st_mode);
}

bool no_links_below(const std::string& root, const std::string& rel) {
    std::string p = root;
    size_t at = 0;
    while (at < rel.size() && rel[at] == '/') at++;
    for (;;) {
        const size_t slash = rel.find('/', at);
        if (slash == std::string::npos) return true;
        p += "/" + rel.substr(at, slash - at);
        struct stat st;
        if (lstat(p.c_str(), &st) != 0) return errno == ENOENT;
        if (!S_ISDIR(st.st_mode)) return false;
        at = slash + 1;
    }
}

bool make_dirs(const std::string& path, std::string* err) {
    if (path.empty()) {
        if (err) *err = "no folder given";
        return false;
    }
    for (size_t at = 1; at <= path.size(); at++) {
        if (at != path.size() && path[at] != '/') continue;
        const std::string p = path.substr(0, at);
        struct stat st;
        if (stat(p.c_str(), &st) == 0) {
            if (S_ISDIR(st.st_mode)) continue;
            errno = ENOTDIR;
            return fail(err, "mkdir " + p);
        }
        if (mkdir(p.c_str(), 0755) != 0 && errno != EEXIST) return fail(err, "mkdir " + p);
    }
    return true;
}

bool read_file(const std::string& path, std::string* out, size_t max) {
    const int fd = open(path.c_str(), O_RDONLY | O_CLOEXEC);
    if (fd < 0) return false;
    out->clear();
    char buf[4096];
    for (;;) {
        ssize_t n = read(fd, buf, sizeof buf);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0 || out->size() >= max) {
            close(fd);
            return n == 0;
        }
        out->append(buf, (size_t)n);
    }
}

bool write_file(const std::string& path, const std::string& data, std::string* err) {
    const std::string tmp = path + ".tmp";
    unlink(tmp.c_str());
    const int fd = open(tmp.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0644);
    if (fd < 0) return fail(err, "create " + tmp);
    bool ok = true;
    for (size_t done = 0; ok && done < data.size();) {
        ssize_t w = write(fd, data.data() + done, data.size() - done);
        if (w < 0 && errno != EINTR) ok = fail(err, "write " + tmp);
        else if (w > 0) done += (size_t)w;
    }
    if (ok && fsync(fd) != 0 && errno != EINVAL && errno != ENOTSUP) ok = fail(err, "sync " + tmp);
    if (close(fd) != 0 && ok) ok = fail(err, "close " + tmp);
    if (ok && rename(tmp.c_str(), path.c_str()) != 0) ok = fail(err, "rename " + tmp);
    if (!ok) unlink(tmp.c_str());
    return ok;
}

bool rename_path(const std::string& from, const std::string& to, std::string* err) {
    return rename(from.c_str(), to.c_str()) == 0 || fail(err, "rename " + from + " to " + to);
}

bool remove_tree(const std::string& path, std::string* err) {
    struct stat st;
    if (lstat(path.c_str(), &st) != 0) return errno == ENOENT || fail(err, "stat " + path);
    clear_flags(path);
    if (!S_ISDIR(st.st_mode)) return unlink(path.c_str()) == 0 || errno == ENOENT || fail(err, "delete " + path);
    if ((st.st_mode & 0700) != 0700) chmod(path.c_str(), (st.st_mode & 07777) | 0700);
    std::vector<std::string> names;
    if (!list_dir(path, &names)) return fail(err, "list " + path);
    bool ok = true;
    for (const auto& n : names) ok = remove_tree(path + "/" + n, err) && ok;
    if (!ok) return false;
    return rmdir(path.c_str()) == 0 || errno == ENOENT || fail(err, "delete " + path);
}

bool copy_tree(const std::string& src, const std::string& dst, std::string* err) {
    struct stat st;
    if (stat(src.c_str(), &st) != 0 || !S_ISDIR(st.st_mode)) {
        if (err) *err = "no folder " + src;
        return false;
    }
    if (exists(dst)) {
        if (err) *err = dst + " is already there";
        return false;
    }
    // src itself may be a link to the folder (a package someone moved); what is inside is copied as it is.
    std::string root = src;
    if (!is_dir(root)) root += "/.";
    return copy_entry(root, dst, err);
}

bool copy_file(const std::string& src, const std::string& dst, std::string* err) {
    struct stat st;
    if (stat(src.c_str(), &st) != 0) return fail(err, "stat " + src);
    const std::string tmp = dst + ".tmp";
    unlink(tmp.c_str());
    // src may be a link (a resource folder of links); read what it names.
    char* real = realpath(src.c_str(), nullptr);
    const bool ok = copy_data(real ? real : src, tmp, st.st_mode | 0600, err);
    free(real);
    if (!ok || rename(tmp.c_str(), dst.c_str()) != 0) {
        if (ok) fail(err, "rename " + tmp);
        unlink(tmp.c_str());
        return false;
    }
    return true;
}

bool same_bytes(const std::string& a, const std::string& b) {
    if (file_size(a) != file_size(b)) return false;
    FILE* fa = fopen(a.c_str(), "rb");
    FILE* fb = fa ? fopen(b.c_str(), "rb") : nullptr;
    bool same = fa && fb;
    char ba[4096], bb[4096];
    while (same) {
        const size_t na = fread(ba, 1, sizeof ba, fa), nb = fread(bb, 1, sizeof bb, fb);
        same = na == nb && memcmp(ba, bb, na) == 0;
        if (na < sizeof ba) break;
    }
    if (fa) fclose(fa);
    if (fb) fclose(fb);
    return same;
}

uint64_t file_size(const std::string& path) {
    struct stat st;
    return stat(path.c_str(), &st) == 0 ? (uint64_t)st.st_size : 0;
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

uint64_t free_bytes(const std::string& path) {
    std::string p = path;
    for (;;) {
        struct statvfs v;
        if (statvfs(p.empty() ? "." : p.c_str(), &v) == 0)
            return (uint64_t)v.f_bavail * (uint64_t)(v.f_frsize ? v.f_frsize : v.f_bsize);
        const size_t slash = p.find_last_of('/');
        if (errno != ENOENT || p.empty() || p == "/") return UINT64_MAX;
        p = slash == std::string::npos ? "" : slash == 0 ? "/" : p.substr(0, slash);
    }
}

KeyValues read_env_file(const std::string& path) {
    KeyValues out;
    std::string text;
    if (!read_file(path, &text)) return out;
    for (size_t p = 0; p < text.size();) {
        size_t nl = text.find('\n', p);
        if (nl == std::string::npos) nl = text.size();
        std::string line = text.substr(p, nl - p);
        p = nl + 1;
        while (!line.empty() && line.back() == '\r') line.pop_back();
        const size_t eq = line.find('=');
        if (line.empty() || line[0] == '#' || eq == std::string::npos || eq == 0) continue;
        put_value(out, line.substr(0, eq), line.substr(eq + 1));
    }
    return out;
}

bool set_env_value(const std::string& path, const std::string& key, const std::string& value, std::string* err) {
    if (key.empty() || key.find_first_of("=\n\r#") != std::string::npos || value.find_first_of("\n\r") != std::string::npos) {
        if (err) *err = "not a KEY=VALUE setting";
        return false;
    }
    std::string text, out;
    read_file(path, &text);
    for (size_t p = 0; p < text.size();) {
        size_t nl = text.find('\n', p);
        if (nl == std::string::npos) nl = text.size();
        const std::string line = text.substr(p, nl - p);
        p = nl + 1;
        if (line.compare(0, key.size() + 1, key + "=") != 0) out += line + "\n";
    }
    if (!value.empty()) out += key + "=" + value + "\n";
    return write_file(path, out, err);
}

const std::string* find_value(const KeyValues& kv, const std::string& key) {
    for (const auto& e : kv)
        if (e.first == key) return &e.second;
    return nullptr;
}

void put_value(KeyValues& kv, const std::string& key, const std::string& value) {
    for (auto& e : kv)
        if (e.first == key) {
            e.second = value;
            return;
        }
    kv.emplace_back(key, value);
}

}  // namespace purplish::fsutil
