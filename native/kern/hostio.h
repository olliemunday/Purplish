// hostio: the fd-object layer under the guest fd table.
//
// HostFile::fd is a hostio handle. Every operation on it goes through these functions, so a
// build without host fds (ios-web: in-process vfs files, pipes, socket pairs, kqueues) can give
// the handle its own meaning and implement the same calls. Signatures and errno behaviour are the
// host's (POSIX / Darwin), so callers keep their current error handling.
//
// Native (this header): inline pass-through to the host call, so the native build is unchanged.
// A web build defines IOS_USER_HOSTIO_EXTERN and links its own definitions of everything below.
//
// Not covered yet (still host calls on real paths/fds, see web/PHASE1-NOTES.md):
// opening files and directory listing (kern/vfs.cpp, getdirentries in kern/bsd_file.cpp),
// path-based calls (stat, mkdir, rename, xattrs ...), loader/macho.cpp and the exec magic check.
#pragma once
#include <cerrno>
#include <csignal>
#include <cstdint>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#ifndef IOS_USER_HOSTIO_NO_KEVENT   // web: no <sys/event.h>; bsd_kqueue.cpp is replaced
#include <sys/event.h>
#endif
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/uio.h>
#include <unistd.h>

#include "host/perf.h"
#include "kern/yield.h"

namespace kern::hostio {

#ifdef IOS_USER_HOSTIO_EXTERN
#define HOSTIO_FN
#else
#define HOSTIO_FN inline
#endif

// --- data transfer ---
HOSTIO_FN ssize_t read(int h, void* b, size_t n);
HOSTIO_FN ssize_t write(int h, const void* b, size_t n);
HOSTIO_FN ssize_t pread(int h, void* b, size_t n, off_t off);
HOSTIO_FN ssize_t pwrite(int h, const void* b, size_t n, off_t off);
HOSTIO_FN ssize_t readv(int h, const iovec* v, int n);
HOSTIO_FN ssize_t writev(int h, const iovec* v, int n);
// --- file state ---
HOSTIO_FN int close(int h);
// dup2 over a number in use closes it: as close(), its knotes go first.
HOSTIO_FN int dup2(int from, int h);
HOSTIO_FN int fstat(int h, struct stat* st);
HOSTIO_FN off_t lseek(int h, off_t off, int whence);
HOSTIO_FN int ftruncate(int h, off_t len);
HOSTIO_FN int fchmod(int h, mode_t m);
// fcntl/ioctl: the subset kern/ uses (F_GETFL/F_SETFL/F_GETFD/F_SETFD/F_GETPATH/F_DUPFD,
// FIONREAD/FIONBIO, DKIOC* on the seeded disk images).
template <class... A> inline int fcntl(int h, int cmd, A... a);
template <class... A> inline int ioctl(int h, unsigned long req, A... a);
// --- sockets and pipes (creation returns handles) ---
HOSTIO_FN int socket(int dom, int type, int proto);
HOSTIO_FN int socketpair(int dom, int type, int proto, int sv[2]);
HOSTIO_FN int pipe(int fds[2]);
HOSTIO_FN int bind(int h, const sockaddr* a, socklen_t l);
HOSTIO_FN int connect(int h, const sockaddr* a, socklen_t l);
HOSTIO_FN int listen(int h, int backlog);
HOSTIO_FN int accept(int h, sockaddr* a, socklen_t* l);
HOSTIO_FN int shutdown(int h, int how);
HOSTIO_FN int setsockopt(int h, int lvl, int name, const void* v, socklen_t l);
HOSTIO_FN int getsockopt(int h, int lvl, int name, void* v, socklen_t* l);
HOSTIO_FN int getpeername(int h, sockaddr* a, socklen_t* l);
HOSTIO_FN int getsockname(int h, sockaddr* a, socklen_t* l);
HOSTIO_FN ssize_t sendto(int h, const void* b, size_t n, int fl, const sockaddr* a, socklen_t l);
HOSTIO_FN ssize_t recvfrom(int h, void* b, size_t n, int fl, sockaddr* a, socklen_t* l);
HOSTIO_FN ssize_t sendmsg(int h, const msghdr* m, int fl);
HOSTIO_FN ssize_t recvmsg(int h, msghdr* m, int fl);
// --- readiness ---
// poll over handles (select and poll are built on it, in time slices so kicks are seen).
HOSTIO_FN int poll(pollfd* p, nfds_t n, int timeout_ms);
// Host kqueues behind the guest kqueue (kern/bsd_kqueue.cpp: one kqueue holding the guest's
// filters on handles plus one wake kqueue per guest kqueue). A web build implements these over
// its readiness lists (EVFILT_READ/WRITE/VNODE/PROC/USER/TIMER as kern/bsd_kqueue.cpp uses them),
// or replaces bsd_kqueue.cpp outright.
#ifndef IOS_USER_HOSTIO_NO_KEVENT
HOSTIO_FN int kqueue();
HOSTIO_FN int kevent(int kq, const struct kevent* ch, int nch, struct kevent* ev, int nev, const timespec* to);
#ifndef __APPLE__
// A wait for events (no changes) that interrupt() cannot slip past: `kicked` is what the kicker sets before it calls
// interrupt(), and true means do not wait. Apple has no epoll_pwait to build it on and waits with kevent().
template <class Kicked> inline int kevent_wait(int kq, struct kevent* ev, int nev, const timespec* to, Kicked kicked);
#endif
#endif
// --- kick ---
// Make a guest thread that may be blocked inside one of the calls above return EINTR
// (native: SIGUSR2, installed without SA_RESTART by Kernel; web: wake its wait list entry).
HOSTIO_FN void interrupt(pthread_t th);

#ifndef IOS_USER_HOSTIO_EXTERN
// Linux reading SO_ERROR clears it, so the error plat/linux/kqueue.cpp took from a socket to fill an event is handed
// back here, where Darwin (whose filters leave it) would report it: to a receive that found nothing and to EPIPE.
#ifdef __APPLE__
inline ssize_t so_rx(int, size_t, ssize_t r) { return r; }
inline ssize_t so_tx(int, ssize_t r) { return r; }
#else
inline ssize_t so_rx(int h, size_t want, ssize_t r) {
    if (r > 0 || (r < 0 && errno != EAGAIN) || (!r && !want)) return r;
    if (const int e = ::plat_kqueue_so_error(h)) { errno = e; return -1; }
    return r;
}
inline ssize_t so_tx(int h, ssize_t r) {
    if (r < 0 && errno == EPIPE)
        if (const int e = ::plat_kqueue_so_error(h)) errno = e;
    return r;
}
#endif
// A guest thread asleep in one of these calls is blocked, as on the device (kern/yield.h). Counted only when the call
// is going to wait: the descriptor blocks and has nothing yet (a regular file always has). fseventsd's reader waits in
// read() for as long as iOS runs; counted as running it made every yield on a one-core device last its whole quantum.
struct MaySleep {
    bool on = false;
    MaySleep(int h, bool dontwait = false) {
        if (!yield::t_guest || dontwait || h < 0) return;
        const int e = errno;
        pollfd p{h, POLLIN, 0};
        if (::poll(&p, 1, 0) == 0) {
            const int fl = ::fcntl(h, F_GETFL);
            on = fl >= 0 && !(fl & O_NONBLOCK);
        }
        errno = e;
        if (on) yield::block_begin();
    }
    ~MaySleep() { if (on) yield::block_end(); }
    MaySleep(const MaySleep&) = delete;
    MaySleep& operator=(const MaySleep&) = delete;
};
// perf (host/perf.h io_begin / io_end): a read / recv / accept / connect that took over 1 ms on a
// non-regular file (socket, pipe, tty) counts as blocked, not as host-handler time.
inline ssize_t read(int h, void* b, size_t n) { MaySleep w(h); uint64_t t = perf::io_begin(); ssize_t r = ::read(h, b, n); perf::io_end(h, t); return so_rx(h, n, r); }
inline ssize_t write(int h, const void* b, size_t n) { return so_tx(h, ::write(h, b, n)); }
inline ssize_t pread(int h, void* b, size_t n, off_t off) { return ::pread(h, b, n, off); }
inline ssize_t pwrite(int h, const void* b, size_t n, off_t off) { return ::pwrite(h, b, n, off); }
inline ssize_t readv(int h, const iovec* v, int n) { MaySleep w(h); uint64_t t = perf::io_begin(); ssize_t r = ::readv(h, v, n); perf::io_end(h, t); return so_rx(h, 1, r); }
inline ssize_t writev(int h, const iovec* v, int n) { return so_tx(h, ::writev(h, v, n)); }
#ifdef __APPLE__
inline int close(int h) { return ::close(h); }
inline int dup2(int from, int h) { return ::dup2(from, h); }
#else
inline int close(int h) { ::plat_kqueue_fd_closed(h); return ::close(h); }   // drop knotes first (plat/linux/kqueue.cpp)
inline int dup2(int from, int h) {
    if (from != h && ::fcntl(from, F_GETFD) >= 0) ::plat_kqueue_fd_closed(h);   // a dup2 that fails closes nothing
    return ::dup2(from, h);
}
#endif
inline int fstat(int h, struct stat* st) { return ::fstat(h, st); }
inline off_t lseek(int h, off_t off, int whence) { return ::lseek(h, off, whence); }
inline int ftruncate(int h, off_t len) { return ::ftruncate(h, len); }
inline int fchmod(int h, mode_t m) { return ::fchmod(h, m); }
template <class... A> inline int fcntl(int h, int cmd, A... a) { return ::fcntl(h, cmd, a...); }
template <class... A> inline int ioctl(int h, unsigned long req, A... a) { return ::ioctl(h, req, a...); }
inline int socket(int dom, int type, int proto) { return ::socket(dom, type, proto); }
inline int socketpair(int dom, int type, int proto, int sv[2]) { return ::socketpair(dom, type, proto, sv); }
inline int pipe(int fds[2]) { return ::pipe(fds); }
inline int bind(int h, const sockaddr* a, socklen_t l) { return ::bind(h, a, l); }
inline int connect(int h, const sockaddr* a, socklen_t l) { uint64_t t = perf::io_begin(); int r = ::connect(h, a, l); perf::io_end(h, t); return r; }
inline int listen(int h, int backlog) { return ::listen(h, backlog); }
inline int accept(int h, sockaddr* a, socklen_t* l) { MaySleep w(h); uint64_t t = perf::io_begin(); int r = ::accept(h, a, l); perf::io_end(h, t); return r; }
inline int shutdown(int h, int how) { return ::shutdown(h, how); }
inline int setsockopt(int h, int lvl, int name, const void* v, socklen_t l) { return ::setsockopt(h, lvl, name, v, l); }
inline int getsockopt(int h, int lvl, int name, void* v, socklen_t* l) {
#ifndef __APPLE__
    if (lvl == SOL_SOCKET && name == SO_ERROR && v && l && *l >= sizeof(int))   // the value stays a host errno
        if (const int e = ::plat_kqueue_so_error(h)) {
            __builtin_memcpy(v, &e, sizeof e);
            *l = sizeof e;
            return 0;
        }
#endif
    return ::getsockopt(h, lvl, name, v, l);
}
inline int getpeername(int h, sockaddr* a, socklen_t* l) { return ::getpeername(h, a, l); }
inline int getsockname(int h, sockaddr* a, socklen_t* l) { return ::getsockname(h, a, l); }
inline ssize_t sendto(int h, const void* b, size_t n, int fl, const sockaddr* a, socklen_t l) { return so_tx(h, ::sendto(h, b, n, fl, a, l)); }
inline ssize_t recvfrom(int h, void* b, size_t n, int fl, sockaddr* a, socklen_t* l) { MaySleep w(h, fl & MSG_DONTWAIT); uint64_t t = perf::io_begin(); ssize_t r = ::recvfrom(h, b, n, fl, a, l); perf::io_end(h, t); return so_rx(h, n, r); }
inline ssize_t sendmsg(int h, const msghdr* m, int fl) { return so_tx(h, ::sendmsg(h, m, fl)); }
inline ssize_t recvmsg(int h, msghdr* m, int fl) { MaySleep w(h, fl & MSG_DONTWAIT); uint64_t t = perf::io_begin(); ssize_t r = ::recvmsg(h, m, fl); perf::io_end(h, t); return so_rx(h, 1, r); }
// perf: a poll / kevent that can sleep is a wait (charged to the guest's select / poll / kevent call).
inline int poll(pollfd* p, nfds_t n, int timeout_ms) {
    uint64_t t = timeout_ms ? perf::wait_begin(perf::kKeyLabel | perf::kLabelHostPoll) : 0;
    if (timeout_ms) yield::block_begin();
    int r = ::poll(p, n, timeout_ms);
    if (timeout_ms) yield::block_end();
    perf::wait_end(t);
    return r;
}
inline int kqueue() { return ::kqueue(); }
inline int kevent(int kq, const struct kevent* ch, int nch, struct kevent* ev, int nev, const timespec* to) {
    const bool can_sleep = nev && (!to || to->tv_sec || to->tv_nsec);
    uint64_t t = can_sleep ? perf::wait_begin(perf::kKeyLabel | perf::kLabelHostKevent) : 0;
    if (can_sleep) yield::block_begin();
    int r = ::kevent(kq, ch, nch, ev, nev, to);
    if (can_sleep) yield::block_end();
    perf::wait_end(t);
    return r;
}
#if !defined(IOS_USER_HOSTIO_NO_KEVENT) && !defined(__APPLE__)
// A kick between the look and the wait would be lost: hold SIGUSR2 across both. plat/linux/kqueue.cpp opens it again
// atomically while it is blocked (epoll_pwait), so a signal sent in between ends the wait at once.
template <class Kicked> inline int kevent_wait(int kq, struct kevent* ev, int nev, const timespec* to, Kicked kicked) {
    sigset_t usr2, old;
    sigemptyset(&usr2);
    sigaddset(&usr2, SIGUSR2);
    pthread_sigmask(SIG_BLOCK, &usr2, &old);
    const int r = kicked() ? 0 : hostio::kevent(kq, nullptr, 0, ev, nev, to);
    const int err = errno;
    pthread_sigmask(SIG_SETMASK, &old, nullptr);   // a kick still pending runs its (empty) handler here
    errno = err;
    return r;
}
#endif
inline void interrupt(pthread_t th) { pthread_kill(th, SIGUSR2); }
#endif

#undef HOSTIO_FN

}  // namespace kern::hostio

// Web: the fcntl/ioctl template definitions (-DIOS_USER_HOSTIO_EXTERN_HEADER='"hostio/hostio_web.h"').
#if defined(IOS_USER_HOSTIO_EXTERN) && defined(IOS_USER_HOSTIO_EXTERN_HEADER)
#include IOS_USER_HOSTIO_EXTERN_HEADER
#endif
