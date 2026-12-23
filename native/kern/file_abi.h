// Guest file ABI on a host: open/fcntl/lseek numbers, stat and statfs, file-descriptor paths and the places where
// Linux behaves differently from xnu. Guest numbers are kern/guest_abi.h; everything a function here returns to the
// kernel layer is a host value unless its name says guest.
// On Apple the host is the guest's ABI: every function is an inline pass-through and compiles away.
// Errors: -1 and a host errno, as the calls they stand for. Thread safe.
// No Kernel dependency: plat/tests/file_abi_test.cpp tests it on its own.
// Owner: T23.
#pragma once
#include <cstdint>
#include <dirent.h>
#include <fcntl.h>
#include <sys/ioctl.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <termios.h>
#include <unistd.h>

#include "kern/guest_abi.h"
#include "kern/hostio.h"

#ifndef __APPLE__
#include <sys/file.h>
#include <sys/param.h>
#include <sys/sysmacros.h>
#include <sys/vfs.h>
#include <sys/xattr.h>

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>

#include "plat/errno_map.h"
#endif

namespace kern::fileabi {

#ifdef __APPLE__

// --- open, fcntl, lseek ---
inline int open_guest(const char* path, int gflags, mode_t mode) { return ::open(path, gflags, mode); }
inline int host_status_flags(int gflags) { return gflags; }
constexpr auto kNonblock = gabi::O_NONBLOCK_;
inline int status_fcntl(int h, int cmd, int arg) { return hostio::fcntl(h, cmd, arg); }   // F_GETFL/SETFL/GETOWN/SETOWN
inline bool status_failed(int r) { return r < 0; }
inline int host_whence(int w) { return w; }
constexpr auto kFionread = gabi::FIONREAD_;
constexpr auto kTiocgwinsz = gabi::TIOCGWINSZ_;
inline int fd_path(int h, char* out) { return hostio::fcntl(h, gabi::F_GETPATH_, out); }
inline ssize_t pwrite_at(int h, const void* b, size_t n, off_t off) { return hostio::pwrite(h, b, n, off); }

// --- stat ---
using HStat = struct stat;
inline const HStat& from_stat(const struct stat& s) { return s; }
inline int xstat(const char* p, HStat* s) { return ::stat(p, s); }
inline int xlstat(const char* p, HStat* s) { return ::lstat(p, s); }
inline int xfstat(int h, HStat* s) { return hostio::fstat(h, s); }
inline const struct timespec& atime_of(const HStat& s) { return s.st_atimespec; }
inline const struct timespec& mtime_of(const HStat& s) { return s.st_mtimespec; }
inline const struct timespec& ctime_of(const HStat& s) { return s.st_ctimespec; }
inline const struct timespec& btime_of(const HStat& s) { return s.st_birthtimespec; }
inline uint32_t flags_of(const HStat& s) { return IOS_USER_ST_FLAGS(s); }
inline dev_t make_rdev(int major, int minor) { return makedev(major, minor); }
inline int set_times(const char* p, const struct timespec* ts, int at_flags) { return ::utimensat(AT_FDCWD, p, ts, at_flags); }
inline int set_ftimes(int h, const struct timespec* ts) { return ::futimens(h, ts); }

// --- statfs: the host struct is the guest's struct statfs64 ---
using GStatfs = struct statfs;
inline int host_statfs(const char* p, GStatfs* f) { return ::statfs(p, f); }

constexpr bool kSortListings = false;   // APFS order is kept, as before

#else   // ---------------------------------------------------------------------------------------- not Apple

// --- open, fcntl, lseek ---
// Guest open flags that have a host flag of the same meaning. O_SHLOCK/O_EXLOCK/O_SYMLINK are done by open_guest;
// O_EVTONLY is a plain read open; O_ASYNC is dropped (SIGIO would kill the process).
inline int host_open_flags(int g) {
    int h = (g & gabi::O_ACCMODE_) | O_NOCTTY;   // xnu never takes a controlling terminal on open
    if (g & gabi::O_NONBLOCK_) h |= O_NONBLOCK;
    if (g & gabi::O_APPEND_) h |= O_APPEND;
    if (g & gabi::O_SYNC_) h |= O_SYNC;
    if (g & gabi::O_DSYNC_) h |= O_DSYNC;
    if (g & gabi::O_NOFOLLOW_) h |= O_NOFOLLOW;
    if (g & gabi::O_CREAT_) h |= O_CREAT | ((g & gabi::O_EXCL_) ? O_EXCL : 0);   // xnu ignores a lone O_EXCL
    if (g & gabi::O_TRUNC_) h |= O_TRUNC;
    if (g & gabi::O_DIRECTORY_) h |= O_DIRECTORY;
    if (g & gabi::O_CLOEXEC_) h |= O_CLOEXEC;
    return h;
}
// F_SETFL: what Linux can change after open (not O_SYNC/O_DSYNC).
inline int host_status_flags(int g) {
    return ((g & gabi::O_NONBLOCK_) ? O_NONBLOCK : 0) | ((g & gabi::O_APPEND_) ? O_APPEND : 0);
}
// F_GETFL: only the bits xnu reports; Linux-only ones (O_LARGEFILE, O_DIRECTORY ...) never leak.
inline int guest_status_flags(int h) {
    int g = h & O_ACCMODE;
    if (h & O_NONBLOCK) g |= gabi::O_NONBLOCK_;
    if (h & O_APPEND) g |= gabi::O_APPEND_;
    if ((h & O_SYNC) == O_SYNC) g |= gabi::O_SYNC_;   // Linux O_SYNC includes the O_DSYNC bit
    else if (h & O_DSYNC) g |= gabi::O_DSYNC_;
    return g;
}
// F_GETOWN / F_SETOWN and FIO*OWN. The number is a guest pid: it never goes to the host, which would refuse it or
// signal an unrelated process. As xnu: sockets and pipes keep it (a pipe reads it back negated), files say ENOTTY.
inline int owner_of(int h, bool set, int value) {
    static std::mutex mu;
    static std::unordered_map<uint64_t, int> owners;   // by inode: Linux never hands a socket's out again soon
    struct stat st;
    if (hostio::fstat(h, &st) != 0) return -1;
    if (!S_ISSOCK(st.st_mode) && !S_ISFIFO(st.st_mode)) { errno = ENOTTY; return -1; }
    std::lock_guard<std::mutex> g(mu);
    if (set) { owners[(uint64_t)st.st_ino] = value; return 0; }
    const auto it = owners.find((uint64_t)st.st_ino);
    const int v = it == owners.end() ? 0 : it->second;
    return S_ISFIFO(st.st_mode) ? -v : v;
}
// F_GETFL, F_SETFL, F_GETOWN, F_SETOWN by guest command number (guest 5 and 6 are F_GETLK/F_SETLK on Linux).
inline bool status_failed(int r) { return r == -1; }   // a process group reads back negative
inline int status_fcntl(int h, int cmd, int arg) {
    switch (cmd) {
    case gabi::F_GETFL_: { int r = hostio::fcntl(h, F_GETFL); return r < 0 ? r : guest_status_flags(r); }
    case gabi::F_SETFL_: return hostio::fcntl(h, F_SETFL, host_status_flags(arg));
    case gabi::F_GETOWN_: return owner_of(h, false, 0);
    case gabi::F_SETOWN_: return owner_of(h, true, arg);
    }
    errno = EINVAL;
    return -1;
}
inline int host_whence(int w) { return w == gabi::SEEK_HOLE_ ? SEEK_HOLE : w == gabi::SEEK_DATA_ ? SEEK_DATA : w; }
constexpr int kNonblock = O_NONBLOCK;
constexpr unsigned long kFionread = FIONREAD;
constexpr unsigned long kTiocgwinsz = TIOCGWINSZ;

// open() as xnu does it (open1, vn_open_auth, vn_authorize_open_existing).
inline int open_guest(const char* path, int g, mode_t mode) {
    // Darwin's /dev/stderr hands out the descriptor; Linux would reopen the file at offset 0 (and truncate it), and
    // cannot reopen a socket at all.
    if (!strcmp(path, "/dev/stderr")) return ::fcntl(STDERR_FILENO, (g & gabi::O_CLOEXEC_) ? F_DUPFD_CLOEXEC : F_DUPFD, 3);
    if ((g & gabi::O_ACCMODE_) == gabi::O_ACCMODE_ || ((g & gabi::O_CREAT_) && (g & gabi::O_DIRECTORY_))) {
        errno = EINVAL;
        return -1;
    }
    if ((g & gabi::O_SYMLINK_) && !(g & gabi::O_NOFOLLOW_)) {   // the link itself
        struct stat st;
        if (::lstat(path, &st) == 0 && S_ISLNK(st.st_mode))
            return ::open(path, O_PATH | O_NOFOLLOW | ((g & gabi::O_CLOEXEC_) ? O_CLOEXEC : 0));
    }
    const bool lock = g & (gabi::O_SHLOCK_ | gabi::O_EXLOCK_);
    int h = host_open_flags(g);
    if (lock) h &= ~O_TRUNC;   // xnu truncates only after it holds the lock
    int fd = ::open(path, h, mode);
    // xnu lets O_CREAT open an existing directory for reading; Linux says EISDIR.
    if (fd < 0 && errno == EISDIR && (g & gabi::O_CREAT_) && (g & gabi::O_ACCMODE_) == gabi::O_RDONLY_ && !(g & gabi::O_TRUNC_))
        fd = ::open(path, h & ~(O_CREAT | O_EXCL));
    if (fd < 0 || !lock) return fd;
    const int op = (g & gabi::O_EXLOCK_) ? LOCK_EX : LOCK_SH;
    for (int tries = 0; ::flock(fd, op | LOCK_NB) != 0; tries++) {
        if (errno != EWOULDBLOCK) break;   // the host cannot lock this file: lenient, as sys_flock
        if ((g & gabi::O_NONBLOCK_) || tries >= 5000) {   // blocking: ~10 s, then give up
            ::close(fd);
            errno = EWOULDBLOCK;
            return -1;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
    struct stat st;
    if ((g & gabi::O_TRUNC_) && ::fstat(fd, &st) == 0 && S_ISREG(st.st_mode)) {
        char self[40];   // by path: xnu truncates even through an O_RDONLY open
        snprintf(self, sizeof self, "/proc/self/fd/%d", fd);
        if (::truncate(self, 0) != 0) {
            const int e = errno;
            ::close(fd);
            errno = e;
            return -1;
        }
    }
    return fd;
}

// F_GETPATH through /proc/self/fd. `out` holds MAXPATHLEN bytes. A renamed file gives its new path; a deleted
// one its last path (xnu's name cache does the same). Pipes and sockets have no path: EBADF.
inline int fd_path(int h, char* out) {
    char self[40], buf[MAXPATHLEN];
    snprintf(self, sizeof self, "/proc/self/fd/%d", h);
    ssize_t n = ::readlink(self, buf, sizeof buf);
    if (n < 0) { if (errno == ENOENT) errno = EBADF; return -1; }
    if (n >= (ssize_t)sizeof buf) { errno = ENAMETOOLONG; return -1; }
    buf[n] = 0;
    if (buf[0] != '/' || !strncmp(buf, "/memfd:", 7)) { errno = EBADF; return -1; }
    static constexpr char kDeleted[] = " (deleted)";
    const ssize_t sfx = sizeof kDeleted - 1;
    if (n > sfx && !strcmp(buf + n - sfx, kDeleted)) {
        struct stat f, p;   // a file may really be named "x (deleted)": compare before cutting
        const bool fs = ::fstat(h, &f) == 0;
        if (!fs || f.st_nlink == 0 || ::lstat(buf, &p) != 0 || p.st_dev != f.st_dev || p.st_ino != f.st_ino) buf[n - sfx] = 0;
    }
    strcpy(out, buf);
    return 0;
}

// pwrite ignores O_APPEND on xnu (vn_write); Linux appends. Write through a second open without the flag: the
// guest's open file description, which dups share, is not touched.
inline ssize_t pwrite_at(int h, const void* b, size_t n, off_t off) {
    const int fl = hostio::fcntl(h, F_GETFL);
    if (fl < 0 || !(fl & O_APPEND) || (fl & O_ACCMODE) == O_RDONLY) return hostio::pwrite(h, b, n, off);
    char self[40];
    snprintf(self, sizeof self, "/proc/self/fd/%d", h);
    const int w = ::open(self, O_WRONLY | O_CLOEXEC | (fl & (O_SYNC | O_DSYNC)));
    if (w >= 0) {
        const ssize_t r = ::pwrite(w, b, n, off);
        const int e = errno;
        ::close(w);
        errno = e;
        return r;
    }
    // The file's mode refuses a second open: drop the flag for this one write.
    hostio::fcntl(h, F_SETFL, fl & ~O_APPEND);
    const ssize_t r = hostio::pwrite(h, b, n, off);
    const int e = errno;
    hostio::fcntl(h, F_SETFL, fl);
    errno = e;
    return r;
}

// --- stat ---
struct HStat : public ::stat {
    struct timespec st_birth {};
    uint32_t st_gflags = 0;   // the guest's chflags bits (UF_NODUMP, UF_HIDDEN)
};
// A struct stat made up elsewhere (pty nodes); its st_rdev is already the guest's.
inline HStat from_stat(const struct stat& s) {
    HStat h{};
    static_cast<struct stat&>(h) = s;
    h.st_birth = s.st_ctim;
    return h;
}

constexpr const char* kFlagsXattr = "user.com.purplish.flags";
constexpr uint32_t kStoredFlags = gabi::UF_NODUMP_ | gabi::UF_HIDDEN_;   // as host_chflags keeps on Apple

// chflags on a file (fd >= 0, else path). Symlinks and FIFOs cannot hold user.* attributes: dropped.
inline void set_flags(const char* path, int fd, bool follow, uint32_t want) {
    const uint32_t v = want & kStoredFlags;
    if (v) {
        if (fd >= 0) ::fsetxattr(fd, kFlagsXattr, &v, sizeof v, 0);
        else if (follow) ::setxattr(path, kFlagsXattr, &v, sizeof v, 0);
        else ::lsetxattr(path, kFlagsXattr, &v, sizeof v, 0);
    } else {
        if (fd >= 0) ::fremovexattr(fd, kFlagsXattr);
        else if (follow) ::removexattr(path, kFlagsXattr);
        else ::lremovexattr(path, kFlagsXattr);
    }
}

// A birth time pulled back by set_times. statx's own cannot be changed, and without this it would follow the next
// mtime forward again (HFS+ and APFS keep the earlier one).
constexpr const char* kBirthXattr = "user.com.purplish.btime";
struct StoredTime { int64_t sec, nsec; };
inline bool earlier(const struct timespec& a, const struct timespec& b) {
    return a.tv_sec != b.tv_sec ? a.tv_sec < b.tv_sec : a.tv_nsec < b.tv_nsec;
}

// st_rdev in an HStat is the guest's encoding (Darwin: major << 24 | minor): host nodes are converted as they are read.
inline dev_t make_rdev(int major, int minor) { return (dev_t)major << 24 | ((dev_t)minor & 0xffffff); }

// Birth time and flags of the object already in `s` (dirfd/path as statx takes them; path "" = the fd).
inline void stat_extras(HStat& s, int dirfd, const char* path, int at_flags) {
    s.st_rdev = make_rdev((int)major(s.st_rdev), (int)minor(s.st_rdev));
    if (S_ISLNK(s.st_mode)) s.st_mode = S_IFLNK | 0755;   // Linux says 0777; the Mac's links are 0755
    // No birth time (old kernel or filesystem): the older of mtime and ctime.
    s.st_birth = earlier(s.st_mtim, s.st_ctim) ? s.st_mtim : s.st_ctim;
#if !defined(__ANDROID_API__) || __ANDROID_API__ >= 30
    struct statx x;
    if (::statx(dirfd, path, at_flags, STATX_BTIME, &x) == 0 && (x.stx_mask & STATX_BTIME)) {
        const struct timespec b {(time_t)x.stx_btime.tv_sec, (long)x.stx_btime.tv_nsec};
        // HFS+ and APFS pull the birth time back when mtime is set before it (cp -p, unpacking).
        s.st_birth = earlier(s.st_mtim, b) ? s.st_mtim : b;
    }
#endif
    s.st_gflags = 0;
    if (!S_ISREG(s.st_mode) && !S_ISDIR(s.st_mode)) return;
    auto get = [&](const char* name, void* v, size_t n) {
        return ((at_flags & AT_EMPTY_PATH) && !*path ? ::fgetxattr(dirfd, name, v, n) : ::getxattr(path, name, v, n)) == (ssize_t)n;
    };
    StoredTime t;
    if (get(kBirthXattr, &t, sizeof t)) {
        const struct timespec b {(time_t)t.sec, (long)t.nsec};
        s.st_birth = earlier(s.st_mtim, b) ? s.st_mtim : b;
    }
    uint32_t v = 0;
    if (get(kFlagsXattr, &v, sizeof v)) s.st_gflags = v & kStoredFlags;
}
inline int xstat(const char* p, HStat* s) {
    const int r = ::stat(p, s);
    if (r == 0) stat_extras(*s, AT_FDCWD, p, 0);
    return r;
}
inline int xlstat(const char* p, HStat* s) {
    const int r = ::lstat(p, s);
    if (r == 0) stat_extras(*s, AT_FDCWD, p, AT_SYMLINK_NOFOLLOW);
    return r;
}
inline int xfstat(int h, HStat* s) {
    const int r = hostio::fstat(h, s);
    if (r == 0) stat_extras(*s, h, "", AT_EMPTY_PATH);
    return r;
}
// utimensat / futimens that also remember a birth time the new mtime pulls back.
inline void keep_birth(const struct timespec& mtime, const HStat& was, const char* path, int fd) {
    if (mtime.tv_nsec == UTIME_OMIT || mtime.tv_nsec == UTIME_NOW || earlier(was.st_birth, mtime)) return;   // later: nothing moves
    if (!S_ISREG(was.st_mode) && !S_ISDIR(was.st_mode)) return;
    const StoredTime t {mtime.tv_sec, mtime.tv_nsec};
    if (fd >= 0) ::fsetxattr(fd, kBirthXattr, &t, sizeof t, 0);
    else ::setxattr(path, kBirthXattr, &t, sizeof t, 0);
}
inline int set_times(const char* p, const struct timespec* ts, int at_flags) {
    HStat was;
    const bool have = ((at_flags & AT_SYMLINK_NOFOLLOW) ? xlstat(p, &was) : xstat(p, &was)) == 0;
    const int r = ::utimensat(AT_FDCWD, p, ts, at_flags);
    if (r == 0 && have && ts) keep_birth(ts[1], was, p, -1);
    return r;
}
inline int set_ftimes(int h, const struct timespec* ts) {
    HStat was;
    const bool have = xfstat(h, &was) == 0;
    const int r = ::futimens(h, ts);
    if (r == 0 && have && ts) keep_birth(ts[1], was, "", h);
    return r;
}
inline const struct timespec& atime_of(const struct stat& s) { return s.st_atim; }
inline const struct timespec& mtime_of(const struct stat& s) { return s.st_mtim; }
inline const struct timespec& ctime_of(const struct stat& s) { return s.st_ctim; }
inline const struct timespec& btime_of(const HStat& s) { return s.st_birth; }
inline uint32_t flags_of(const HStat& s) { return s.st_gflags; }

// --- statfs: xnu's struct statfs64 (2168 bytes), the field names of Darwin's struct statfs ---
struct GStatfs {
    uint32_t f_bsize;
    int32_t f_iosize;
    uint64_t f_blocks, f_bfree, f_bavail, f_files, f_ffree;
    struct { int32_t val[2]; } f_fsid;
    uint32_t f_owner, f_type, f_flags, f_fssubtype;
    char f_fstypename[16], f_mntonname[1024], f_mntfromname[1024];
    uint32_t f_reserved[8];
};
static_assert(sizeof(GStatfs) == 2168);
// Sizes and counts of the host filesystem holding `p`; names, ids and mount flags are the caller's.
inline int host_statfs(const char* p, GStatfs* f) {
    struct statfs s;
    if (::statfs(p, &s) != 0) return -1;
    memset(f, 0, sizeof *f);
    f->f_bsize = (uint32_t)(s.f_frsize ? s.f_frsize : s.f_bsize);   // block counts are in fragments
    f->f_iosize = 1 << 20;   // what APFS reports on the Mac
    f->f_blocks = s.f_blocks;
    f->f_bfree = s.f_bfree;
    f->f_bavail = s.f_bavail;
    f->f_files = s.f_files;
    f->f_ffree = s.f_ffree;
    f->f_type = 0x11;   // VT_HFS, as getattrlist says
    return 0;
}

// HFS+ lists a directory in name order; ext4 in hash order, tmpfs newest first.
constexpr bool kSortListings = true;

// Entries in a host directory without "." and ".." (ATTR_DIR_ENTRYCOUNT: ext4 nlink counts subdirectories only).
inline uint32_t dir_entries(const char* path) {
    DIR* d = opendir(path);
    if (!d) return 0;
    uint32_t n = 0;
    while (dirent* e = readdir(d))
        if (strcmp(e->d_name, ".") && strcmp(e->d_name, "..")) n++;
    closedir(d);
    return n;
}

// fsgetpath without a host call for it: the files whose ids went out through getattrlist are remembered; any
// other id is searched for in the directory tree.
class IdPaths {
public:
    void record(uint64_t ino, const std::string& host_path) {
        std::lock_guard<std::mutex> g(mu_);
        auto [a, b] = map_.equal_range(ino);
        for (; a != b; ++a)
            if (a->second == host_path) return;
        map_.emplace(ino, host_path);
    }
    // A remembered host path under `dir` that names inode `ino` now. Ask for every directory before searching one.
    bool remembered(const std::string& dir, uint64_t ino, std::string& out) {
        std::lock_guard<std::mutex> g(mu_);
        auto [a, b] = map_.equal_range(ino);
        for (; a != b; ++a)
            if ((a->second == dir || a->second.rfind(dir + "/", 0) == 0) && names(a->second, ino)) { out = a->second; return true; }
        return false;
    }
    // The same, then a search of the whole tree.
    bool find(const std::string& dir, uint64_t ino, std::string& out) {
        if (remembered(dir, ino, out)) return true;
        if (names(dir, ino)) { out = dir; return true; }
        namespace fs = std::filesystem;
        std::error_code ec;
        for (auto it = fs::recursive_directory_iterator(dir, fs::directory_options::skip_permission_denied, ec);
             !ec && it != fs::recursive_directory_iterator(); it.increment(ec)) {
            const std::string p = it->path().string();
            if (names(p, ino)) { record(ino, p); out = p; return true; }
        }
        return false;
    }
private:
    static bool names(const std::string& p, uint64_t ino) {
        struct stat st;
        return ::lstat(p.c_str(), &st) == 0 && (uint64_t)st.st_ino == ino;
    }
    std::mutex mu_;
    std::unordered_multimap<uint64_t, std::string> map_;
};
inline IdPaths& id_paths() {
    static IdPaths p;
    return p;
}

#endif

}  // namespace kern::fileabi
