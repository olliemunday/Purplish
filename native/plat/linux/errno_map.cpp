// T03 stub for plat/errno_map.h: private values only. Owner: T22.
#include "plat/errno_map.h"
#include "plat/linux/stub.h"

namespace plat {
int darwin_errno(int host) {
    if (!host) return 0;
    if (host > kErrnoPrivate) return host - kErrnoPrivate;
    PLAT_STUB_ABORT("T22");
}
}
