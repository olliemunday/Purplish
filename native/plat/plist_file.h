// Files that are read, changed and written back: overlay settings, and plists through plat/plist.h.
// A rewrite never leaves a file half written (a temporary file beside it, then rename) and otherwise does what
// fopen(path, "wb") did: it keeps the file's mode, group and extended attributes (the guest's owner and mode are
// in com.purplish.attr, kern/gattr.h), follows a symlink, and refuses a file that is not writable or not a
// regular file. A file with other hard links is written in place, so that they stay one file.
#pragma once
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include <atomic>
#include <cerrno>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#include "plat/plist.h"
#include "plat/xattr.h"

namespace plat {

// The whole file into *out. 0, or the errno (ENOENT: there is none; anything else: something is there that
// could not be read, which a caller should not replace with a new one).
inline int read_whole(const std::string& path, std::string* out) {
    out->clear();
    FILE* f = fopen(path.c_str(), "rb");
    if (!f) return errno == ENOTDIR ? ENOENT : errno;
    char tmp[16384];
    for (size_t n; (n = fread(tmp, 1, sizeof tmp, f)) > 0;) out->append(tmp, n);
    const int e = ferror(f) ? (errno ? errno : EIO) : 0;
    fclose(f);
    return e;
}

namespace detail {
inline bool write_all(int fd, const void* data, size_t n) {
    for (size_t at = 0; at < n;) {
        const ssize_t w = ::write(fd, (const char*)data + at, n - at);
        if (w > 0) at += (size_t)w;
        else if (!(w < 0 && errno == EINTR)) return false;
    }
    return true;
}
// Extended attributes of `from` onto `to`. false only if the guest's owner and mode could not be carried over.
inline bool copy_xattrs(const std::string& from, const std::string& to) {
    static const char kGuest[] = "com.purplish.attr";
    const XattrTarget src{from.c_str()}, dst{to.c_str()};
    auto copy = [&](const char* name) {
        const ssize_t n = xattr_get(src, name, nullptr, 0);
        if (n < 0) return false;
        std::vector<char> v((size_t)n + 1);
        const ssize_t got = xattr_get(src, name, v.data(), (size_t)n);
        return got >= 0 && !xattr_set(dst, name, v.data(), (size_t)got);
    };
    const ssize_t len = xattr_list(src, nullptr, 0);
    if (len > 0) {
        std::vector<char> names((size_t)len);
        const ssize_t got = xattr_list(src, names.data(), names.size());
        for (ssize_t at = 0; at < got; at += (ssize_t)strnlen(&names[at], (size_t)(got - at)) + 1)
            if (strcmp(&names[at], kGuest)) copy(&names[at]);   // the system's own may refuse; that loses nothing
    }
    return xattr_get(src, kGuest, nullptr, 0) < 0 || copy(kGuest);
}
}  // namespace detail

// mode >= 0 sets the permission bits; otherwise an existing file keeps its own and a new one gets 0666 & umask.
inline bool replace_file(const std::string& path, const void* data, size_t n, int mode = -1, std::string* err = nullptr) {
    auto fail = [&](int e) {
        if (err) *err = strerror(e);
        return false;
    };
    std::string p = path;
    struct stat st;
    bool exists = false;
    for (int hops = 0;; hops++) {
        if (lstat(p.c_str(), &st)) {
            if (errno != ENOENT) return fail(errno);
            break;
        }
        if (!S_ISLNK(st.st_mode)) { exists = true; break; }
        char to[4096];
        const ssize_t k = readlink(p.c_str(), to, sizeof to - 1);
        if (k < 0 || hops >= 32) return fail(k < 0 ? errno : ELOOP);
        to[k] = 0;
        const size_t slash = p.rfind('/');
        p = to[0] == '/' || slash == std::string::npos ? std::string(to) : p.substr(0, slash + 1) + to;
    }
    if (exists) {
        if (!S_ISREG(st.st_mode)) return fail(S_ISDIR(st.st_mode) ? EISDIR : EINVAL);
        if (access(p.c_str(), W_OK)) return fail(errno);
        if (st.st_nlink > 1) {
            const int fd = open(p.c_str(), O_WRONLY | O_TRUNC | O_CLOEXEC);
            if (fd < 0) return fail(errno);
            bool ok = detail::write_all(fd, data, n);
            if (ok && mode >= 0) ok = !fchmod(fd, (mode_t)mode);
            const int e = errno;
            close(fd);
            return ok || fail(e);
        }
    }
    static std::atomic<unsigned> serial;
    const std::string tmp = p + ".tmp" + std::to_string(getpid()) + "." + std::to_string(serial++);
    const int fd = open(tmp.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0666);
    if (fd < 0) return fail(errno);
    bool ok = detail::write_all(fd, data, n);
    int e = errno;
    if (ok && exists) {
        if (fchown(fd, (uid_t)-1, st.st_gid)) {}   // best effort: a group we are not in stays ours
        ok = detail::copy_xattrs(p, tmp);
        if (ok) ok = !fchmod(fd, st.st_mode & 07777);
        e = errno;
    }
    if (ok && mode >= 0) { ok = !fchmod(fd, (mode_t)mode); e = errno; }
    if (close(fd) && ok) { ok = false; e = errno; }
    if (ok && !rename(tmp.c_str(), p.c_str())) {
        xattr_sidecar_renamed(tmp.c_str(), p.c_str());
        return true;
    }
    if (ok) e = errno;
    unlink(tmp.c_str());
    xattr_sidecar_removed(tmp.c_str());
    return fail(e);
}

namespace plist {
// The plist at path. false when there is none, or it is empty or damaged, or (then *unreadable) it could not
// be read at all.
inline bool load(const std::string& path, Value* out, bool* unreadable = nullptr) {
    std::string bytes;
    const int e = read_whole(path, &bytes);
    if (unreadable) *unreadable = e && e != ENOENT;
    return !e && parse(bytes.data(), bytes.size(), out);
}
// write_file with a mode (as replace_file) and, in front, `head` bytes of the caller's.
inline bool save(const std::string& path, const Value& v, Format f, int mode = -1, const std::string& head = std::string()) {
    std::string bytes;
    if (!write(v, f, &bytes)) return false;
    bytes.insert(0, head);
    return replace_file(path, bytes.data(), bytes.size(), mode);
}
}  // namespace plist
}  // namespace plat
