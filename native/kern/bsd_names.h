// Private to kern/bsd_file.cpp and kern/bsd_names.cpp: what the two halves of the BSD file calls share.
// No state here: the helpers are pure, and each file gets its own copy.
#pragma once
#include <sys/param.h>

#include <cstdint>
#include <string>

#include "kern/file_abi.h"
#include "kern/gattr.h"
#include "kern/guest_abi.h"
#include "kern/hostio.h"
#include "kern/kernel.h"

namespace kern {
static bool in_overlay(Kernel& k, const std::string& h) { return !k.vfs.overlay.empty() && h.rfind(k.vfs.overlay, 0) == 0; }
static bool in_root(Kernel& k, const std::string& h) { return h.rfind(k.vfs.root, 0) == 0; }
// fd-based attribute calls follow their path twins and never change the rootfs: the host fd itself is
// touched only when it is an overlay file. In the apps the rootfs is a plain host dir owned by the user,
// so fchmod/futimens/fchflags on a read-only rootfs fd would succeed and survive Erase iPhone.
static bool fd_in_overlay(Kernel& k, int fd) {
    char p[MAXPATHLEN];
    return !k.vfs.overlay.empty() && fileabi::fd_path(fd, p) == 0 && std::string(p).rfind(k.vfs.overlay + "/", 0) == 0;
}

// Guest owner and mode of overlay files: GAttr and its xattr helpers (kern/gattr.h).
// A file the guest just created (host file `h` or open fd) with `mode`: owner is the caller.
static void attr_created(Kernel& k, const std::string& h, int fd, uint32_t mode, bool dir) {
    GAttr a{k.task().euid, k.task().egid, mode & 07777};
    attr_store(h, fd, a, dir, false);
}
// chmod / chown on an overlay file (path `h`, or fd >= 0). uid/gid of -1 keep the value.
static void attr_change(const std::string& h, int fd, int64_t mode, int64_t uid, int64_t gid, bool follow = true) {
    struct stat st;
    if ((fd >= 0 ? fstat(fd, &st) : follow ? stat(h.c_str(), &st) : lstat(h.c_str(), &st)) != 0) return;
    bool dir = S_ISDIR(st.st_mode);
    GAttr a;
    bool had = attr_read(h, fd, a);
    if (!had) a.mode = st.st_mode & 07777;
#ifndef __APPLE__
    if (!had && S_ISLNK(st.st_mode)) a.mode = 0755;   // Linux says 0777; the guest's links are 0755
#endif
    if (mode >= 0) a.mode = (uint32_t)mode & 07777;
    if (uid >= 0) a.uid = (uint32_t)uid;
    if (gid >= 0) a.gid = (uint32_t)gid;
    if (mode >= 0 && !S_ISLNK(st.st_mode)) {
        if (fd >= 0) fchmod(fd, host_mode(a.mode, dir)); else chmod(h.c_str(), host_mode(a.mode, dir));
    }
    attr_store(h, fd, a, dir, had);
}

// Copy a rootfs-only regular file (canonical guest path) into the overlay; "" = nothing to copy (kern/bsd_names.cpp).
std::string copy_up(Kernel& k, const std::string& canon, uint64_t max_bytes = UINT64_MAX);
constexpr uint64_t kAttrCopyUpMax = 256ull << 20;   // utimes/chflags/setattrlist copy up files up to this size

// Defined in kern/bsd_names.cpp, registered by register_bsd_file (kern/bsd_file.cpp).
Ret sys_mkdir(Kernel& k, const uint32_t* a);
Ret sys_rmdir(Kernel& k, const uint32_t* a);
Ret sys_unlink(Kernel& k, const uint32_t* a);
Ret sys_rename(Kernel& k, const uint32_t* a);
Ret sys_symlink(Kernel& k, const uint32_t* a);
Ret sys_link(Kernel& k, const uint32_t* a);
Ret sys_mknod(Kernel& k, const uint32_t* a);
Ret sys_mkfifo(Kernel& k, const uint32_t* a);
Ret sys_chmod(Kernel& k, const uint32_t* a);
Ret sys_fchmod(Kernel& k, const uint32_t* a);
Ret sys_chown(Kernel& k, const uint32_t* a);
Ret sys_lchown(Kernel& k, const uint32_t* a);
Ret sys_fchown(Kernel& k, const uint32_t* a);
}  // namespace kern
