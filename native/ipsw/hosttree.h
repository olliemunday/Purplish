// What both unpackers (hfsplus.cpp, apfs.cpp) need to write an image's tree on the host.
#pragma once
#include <cerrno>
#include <cstdint>
#include <string>
#include <sys/stat.h>
#include <unistd.h>
#ifndef __APPLE__
#include <cstdlib>

#include "kern/gattr.h"
#endif

namespace ipsw {

// write() until all is out. Returns the errno of what stopped it (a full disk may first write less), or 0.
inline int write_all(int fd, const uint8_t* p, size_t n) {
    while (n) {
        const ssize_t done = ::write(fd, p, n);
        if (done < 0 && errno == EINTR) continue;
        if (done <= 0) return done < 0 ? errno : ENOSPC;
        p += done;
        n -= (size_t)done;
    }
    return 0;
}

#ifndef __APPLE__
// Rule 9 of the port plan: the owner can read and write every host file (and search every folder), and the image's
// mode goes into the guest's attribute (kern/gattr.h) where the host mode can no longer say it. attr_store writes
// nothing when the two agree, so only those entries carry one.
// widened counts them: with any, the rootfs folder is marked so that the core reads its attributes.
inline mode_t host_mode_keeping(const std::string& path, int fd, mode_t mode, bool dir, int* widened) {
    if (kern::attr_needed({0, 0, (uint32_t)mode}, dir)) ++*widened;
    kern::attr_store(path, fd, {0, 0, (uint32_t)mode}, dir, false);
    return kern::host_mode((uint32_t)mode, dir);
}
// Android refuses link() to apps, so a hard link becomes a copy there. Linux does the same unless
// IOSUSER_HARDLINKS=1, as the core does (kern/vfs.cpp): one tree on both.
inline bool use_host_links() {
    const char* e = getenv("IOSUSER_HARDLINKS");
    return e && *e && *e != '0';
}
#else
inline bool use_host_links() { return true; }
#endif

} // namespace ipsw
