// Guest owner and mode of an overlay file. The host user owns every host file and honours the mode bits;
// guest root owns what it likes and ignores them (dpkg creates dirs and files with mode 0 and fills them
// before chmod). So the host file always carries owner rw (rwx for dirs) on top of the guest mode, and the
// guest values live in a host xattr (it follows the inode: rename, link, rootfs copy-up keep it). A file
// without the xattr is root:root with its host mode. Rootfs files have one only off Apple, where the package gives a
// file the owner rw bits its image mode lacks (rule 9 of the port plan); the rootfs folder is then marked
// (kWidenedXattr) and Vfs::keeps_attr() says which paths to ask.
// Used by the guest kernel (bsd_file.cpp) and the host's file manager (guestfs.cpp).
#pragma once
#include <sys/stat.h>
#include <sys/types.h>
#ifdef __APPLE__
#include <sys/xattr.h>
#else
#include "plat/xattr.h"
#endif

#include <cstdint>
#include <string>

namespace kern {

struct GAttr { uint32_t uid = 0, gid = 0, mode = 0; };
static constexpr const char* kAttrXattr = "com.purplish.attr";
static constexpr const char* kWidenedXattr = "com.purplish.widened";   // on the rootfs folder; any value
inline mode_t host_mode(uint32_t m, bool dir) { return (mode_t)((m & 07777) | (dir ? 0700 : 0600)); }
inline bool attr_needed(const GAttr& a, bool dir) {   // does the host file not say it all?
    const uint32_t need = dir ? 0700 : 0600;
    return a.uid != 0 || a.gid != 0 || (a.mode & need) != need;
}
#ifdef __APPLE__
inline bool attr_read(const std::string& h, int fd, GAttr& a) {
    uint32_t v[3];
    ssize_t r = fd >= 0 ? fgetxattr(fd, kAttrXattr, v, sizeof v, 0, 0) : getxattr(h.c_str(), kAttrXattr, v, sizeof v, 0, XATTR_NOFOLLOW);
    if (r != (ssize_t)sizeof v) return false;
    a.uid = v[0]; a.gid = v[1]; a.mode = v[2];
    return true;
}
inline void attr_store(const std::string& h, int fd, const GAttr& a, bool dir, bool had) {
    if (attr_needed(a, dir)) {
        uint32_t v[3] = {a.uid, a.gid, a.mode};
        if (fd >= 0) fsetxattr(fd, kAttrXattr, v, sizeof v, 0, 0); else setxattr(h.c_str(), kAttrXattr, v, sizeof v, 0, XATTR_NOFOLLOW);
    } else if (had) {
        if (fd >= 0) fremovexattr(fd, kAttrXattr, 0); else removexattr(h.c_str(), kAttrXattr, XATTR_NOFOLLOW);
    }
}
#else
// The same record through plat/xattr.h: "user.com.purplish.attr", or the sidecar for symlinks and FIFOs.
inline bool attr_read(const std::string& h, int fd, GAttr& a) {
    uint32_t v[3];
    if (plat::xattr_get({h.c_str(), fd, true}, kAttrXattr, v, sizeof v) == (ssize_t)sizeof v) {
        a.uid = v[0]; a.gid = v[1]; a.mode = v[2];
        return true;
    }
    return false;
}
inline void attr_store(const std::string& h, int fd, const GAttr& a, bool dir, bool had) {
    if (attr_needed(a, dir)) {
        uint32_t v[3] = {a.uid, a.gid, a.mode};
        plat::xattr_set({h.c_str(), fd, true}, kAttrXattr, v, sizeof v);
    } else if (had) {
        plat::xattr_remove({h.c_str(), fd, true}, kAttrXattr);
    }
}
#endif

}  // namespace kern
