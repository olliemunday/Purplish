// Apple side of plat/xattr.h: today's calls. Included only from there.
#pragma once
#include <sys/xattr.h>

namespace plat {
inline ssize_t xattr_get(const XattrTarget& t, const char* name, void* value, size_t size, uint32_t position) {
    return t.fd >= 0 ? fgetxattr(t.fd, name, value, size, position, 0)
                     : getxattr(t.path, name, value, size, position, t.nofollow ? XATTR_NOFOLLOW : 0);
}
inline int xattr_set(const XattrTarget& t, const char* name, const void* value, size_t size, unsigned flags, uint32_t position) {
    const int o = (flags & kXattrCreate ? XATTR_CREATE : 0) | (flags & kXattrReplace ? XATTR_REPLACE : 0);
    return t.fd >= 0 ? fsetxattr(t.fd, name, value, size, position, o)
                     : setxattr(t.path, name, value, size, position, o | (t.nofollow ? XATTR_NOFOLLOW : 0));
}
inline int xattr_remove(const XattrTarget& t, const char* name) {
    return t.fd >= 0 ? fremovexattr(t.fd, name, 0) : removexattr(t.path, name, t.nofollow ? XATTR_NOFOLLOW : 0);
}
inline ssize_t xattr_list(const XattrTarget& t, char* names, size_t size) {
    return t.fd >= 0 ? flistxattr(t.fd, names, size, 0) : listxattr(t.path, names, size, t.nofollow ? XATTR_NOFOLLOW : 0);
}
inline void xattr_sidecar_open(const char*) {}
inline void xattr_sidecar_renamed(const char*, const char*) {}
inline void xattr_sidecar_removed(const char*) {}
}
