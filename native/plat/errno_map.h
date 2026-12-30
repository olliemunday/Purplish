// Host errno <-> guest (Darwin) errno. darwin_errno() is implemented by T22
// (plat/linux/errno_map.cpp). Inside the core errno values are HOST values; kern/kernel.cpp
// converts once, at the syscall exit. Paths that skip that exit (kevent data, aio_error, ulock
// NO_ERRNO, SO_ERROR, nstat) call darwin_errno() themselves. Thread safe, pure.
#pragma once
#include <cerrno>

namespace plat {
#ifdef __APPLE__
constexpr int errno_private(int darwin) { return darwin; }
inline int darwin_errno(int host) { return host; }
#else
constexpr int kErrnoPrivate = 1000;
// A host-side errno that means exactly this Darwin number. Use it where code has a literal Darwin
// value (fail(78) becomes fail(errno_private(78))) so it is not translated twice.
// plat/linux/compat/errno.h defines ENOATTR, EAUTH, ENOTSUP ... this way.
constexpr int errno_private(int darwin) { return kErrnoPrivate + darwin; }
// 0 -> 0; private values -> their number; host values -> the Darwin value of the same name
// (95, EOPNOTSUPP == host ENOTSUP, -> 102). Unknown -> Darwin EIO.
int darwin_errno(int host);
#endif
}
