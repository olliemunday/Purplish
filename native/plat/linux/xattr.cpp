// T03 stub for plat/xattr.h. Owner: T24.
#include "plat/xattr.h"
#include "plat/linux/stub.h"

namespace plat {
ssize_t xattr_get(const XattrTarget&, const char*, void*, size_t, uint32_t) { PLAT_STUB_ONCE("T24"); return -1; }
int xattr_set(const XattrTarget&, const char*, const void*, size_t, unsigned, uint32_t) { PLAT_STUB_ONCE("T24"); return -1; }
int xattr_remove(const XattrTarget&, const char*) { PLAT_STUB_ONCE("T24"); return -1; }
ssize_t xattr_list(const XattrTarget&, char*, size_t) { PLAT_STUB_ONCE("T24"); return -1; }
void xattr_sidecar_open(const char*) { PLAT_STUB_ONCE("T24"); }
void xattr_sidecar_renamed(const char*, const char*) {}
void xattr_sidecar_removed(const char*) {}
}
