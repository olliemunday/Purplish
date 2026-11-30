// Guest (Darwin, armv7 iOS) ABI constants the kernel compares or passes through by host macro
// name. On the native (Darwin) host they equal the host macros (static_assert below), so native
// code is unchanged; a web build (Emscripten/musl) has other values or none at all.
#pragma once

namespace kern::gabi {

constexpr int F_GETPATH_ = 50;
constexpr int F_DUPFD_CLOEXEC_ = 67, F_GETOWN_ = 5, F_SETOWN_ = 6, F_GETLK_ = 7, F_SETLK_ = 8, F_SETLKW_ = 9;
constexpr int O_NONBLOCK_ = 0x4;
constexpr int O_CREAT_ = 0x200, O_EXCL_ = 0x800;
constexpr unsigned long FIONREAD_ = 0x4004667f;
constexpr unsigned long TIOCGWINSZ_ = 0x40087468;
constexpr int SOL_SOCKET_ = 0xffff;
constexpr int SO_NOSIGPIPE_ = 0x1022;
constexpr int SO_SNDTIMEO_ = 0x1005;
constexpr int SO_RCVTIMEO_ = 0x1006;
constexpr int SCM_RIGHTS_ = 1;
constexpr short POLLWRNORM_ = 0x4;
constexpr short POLLWRBAND_ = 0x100;

}  // namespace kern::gabi

// struct stat st_flags (UF_*): Apple only; musl has none.
#ifdef __APPLE__
#define IOS_USER_ST_FLAGS(s) ((s).st_flags)
#else
#define IOS_USER_ST_FLAGS(s) 0u
#endif

#ifdef __APPLE__
#include <fcntl.h>
#include <poll.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
static_assert(kern::gabi::F_GETPATH_ == F_GETPATH && kern::gabi::O_NONBLOCK_ == O_NONBLOCK);
static_assert(kern::gabi::F_DUPFD_CLOEXEC_ == F_DUPFD_CLOEXEC && kern::gabi::F_GETOWN_ == F_GETOWN && kern::gabi::F_SETOWN_ == F_SETOWN);
static_assert(kern::gabi::F_GETLK_ == F_GETLK && kern::gabi::F_SETLK_ == F_SETLK && kern::gabi::F_SETLKW_ == F_SETLKW);
static_assert(kern::gabi::FIONREAD_ == FIONREAD && kern::gabi::TIOCGWINSZ_ == TIOCGWINSZ);
static_assert(kern::gabi::SOL_SOCKET_ == SOL_SOCKET && kern::gabi::SO_NOSIGPIPE_ == SO_NOSIGPIPE);
static_assert(kern::gabi::SO_SNDTIMEO_ == SO_SNDTIMEO && kern::gabi::SO_RCVTIMEO_ == SO_RCVTIMEO);
static_assert(kern::gabi::SCM_RIGHTS_ == SCM_RIGHTS);
static_assert(kern::gabi::O_CREAT_ == O_CREAT && kern::gabi::O_EXCL_ == O_EXCL);
static_assert(kern::gabi::POLLWRNORM_ == POLLWRNORM && kern::gabi::POLLWRBAND_ == POLLWRBAND);
#endif
