// Extended attributes with Darwin semantics. Implemented by T24 (plat/linux/xattr.cpp); inline
// wrappers on Apple. Names are the guest's: off Apple the implementation stores them as "user.<name>".
// A sidecar index keeps what the filesystem cannot: attributes of symlinks, FIFOs and sockets (no
// user.* on them), and values above about 3.9 KB (ENOSPC on Android). Callers keep host files
// readable and writable by their owner, or their attributes cannot be read or set.
// Errors: -1 and a host errno; a missing attribute is ENOATTR (never ENODATA), an unusable
// filesystem EOPNOTSUPP. Thread safe. position is the resource-fork offset, otherwise 0.
#pragma once
#include <cstddef>
#include <cstdint>
#include <sys/types.h>

namespace plat {
struct XattrTarget {
    const char* path = nullptr;   // used when fd < 0
    int fd = -1;
    bool nofollow = false;        // the symlink itself (path form)
};
constexpr unsigned kXattrCreate = 1, kXattrReplace = 2;   // set flags
ssize_t xattr_get(const XattrTarget& t, const char* name, void* value, size_t size, uint32_t position = 0);  // value null: size
int xattr_set(const XattrTarget& t, const char* name, const void* value, size_t size, unsigned flags = 0, uint32_t position = 0);
int xattr_remove(const XattrTarget& t, const char* name);
ssize_t xattr_list(const XattrTarget& t, char* names, size_t size);   // NUL-separated; names null: size
// Sidecar bookkeeping (no-ops on Apple). The index file's path comes from the overlay, never fixed.
void xattr_sidecar_open(const char* index_file);
void xattr_sidecar_renamed(const char* from, const char* to);
void xattr_sidecar_removed(const char* path);
}
#ifdef __APPLE__
#include "plat/darwin/xattr_inline.h"
#endif
