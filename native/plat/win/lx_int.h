// Inside of the POSIX layer (lx_*.cpp only): open file descriptions, waiting, paths. See lx.h for the outside.
// Internal functions return a value or -errno; lx_<name> functions turn that into -1 + errno (ret()).
#pragma once
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#include <mswsock.h>
#include <mstcpip.h>
#include <windows.h>
#include <winternl.h>
#include <iphlpapi.h>
#include <bcrypt.h>
#include <psapi.h>
#include <timeapi.h>
#include <limits.h>

// Winsock's numbers, before lx_const.h gives the names Linux ones.
enum {
    W_AF_INET6 = AF_INET6, W_SOL_SOCKET = SOL_SOCKET, W_SO_REUSEADDR = SO_REUSEADDR, W_SO_KEEPALIVE = SO_KEEPALIVE,
    W_SO_BROADCAST = SO_BROADCAST, W_SO_LINGER = SO_LINGER, W_SO_OOBINLINE = SO_OOBINLINE, W_SO_SNDBUF = SO_SNDBUF,
    W_SO_RCVBUF = SO_RCVBUF, W_SO_ERROR = SO_ERROR, W_SO_DONTROUTE = SO_DONTROUTE, W_FIONREAD = (int)FIONREAD,
    W_FIONBIO = (int)FIONBIO, W_MSG_OOB = MSG_OOB, W_MSG_PEEK = MSG_PEEK, W_MSG_DONTROUTE = MSG_DONTROUTE,
    W_MSG_TRUNC = MSG_TRUNC, W_MSG_CTRUNC = MSG_CTRUNC, W_POLLRDNORM = POLLRDNORM, W_POLLRDBAND = POLLRDBAND,
    W_POLLWRNORM = POLLWRNORM, W_POLLERR = POLLERR, W_POLLHUP = POLLHUP, W_POLLNVAL = POLLNVAL,
    W_IP_OPTIONS = IP_OPTIONS, W_IP_HDRINCL = IP_HDRINCL, W_IP_TOS = IP_TOS, W_IP_TTL = IP_TTL,
    W_IP_MULTICAST_IF = IP_MULTICAST_IF, W_IP_MULTICAST_TTL = IP_MULTICAST_TTL, W_IP_MULTICAST_LOOP = IP_MULTICAST_LOOP,
    W_IP_ADD_MEMBERSHIP = IP_ADD_MEMBERSHIP, W_IP_DROP_MEMBERSHIP = IP_DROP_MEMBERSHIP, W_IP_PKTINFO = IP_PKTINFO,
    W_IP_RECVTTL = IP_RECVTTL, W_IPV6_UNICAST_HOPS = IPV6_UNICAST_HOPS, W_IPV6_MULTICAST_IF = IPV6_MULTICAST_IF,
    W_IPV6_MULTICAST_HOPS = IPV6_MULTICAST_HOPS, W_IPV6_MULTICAST_LOOP = IPV6_MULTICAST_LOOP,
    W_IPV6_ADD_MEMBERSHIP = IPV6_ADD_MEMBERSHIP, W_IPV6_DROP_MEMBERSHIP = IPV6_DROP_MEMBERSHIP,
    W_IPV6_V6ONLY = IPV6_V6ONLY, W_IPV6_PKTINFO = IPV6_PKTINFO, W_IPV6_HOPLIMIT = IPV6_HOPLIMIT,
    W_IPV6_TCLASS = IPV6_TCLASS, W_IPV6_RECVTCLASS = IPV6_RECVTCLASS, W_TCP_NODELAY = TCP_NODELAY,
    W_TCP_MAXSEG = TCP_MAXSEG, W_TCP_KEEPIDLE = TCP_KEEPIDLE, W_TCP_KEEPINTVL = TCP_KEEPINTVL, W_TCP_KEEPCNT = TCP_KEEPCNT,
};

#define LX_IMPL
#include "plat/win/lx.h"
#undef CMSG_DATA
#undef CMSG_FIRSTHDR
#undef CMSG_NXTHDR
#undef CMSG_LEN
#undef CMSG_SPACE
#define CMSG_LEN(n) (sizeof(lx_cmsghdr) + (n))
#define CMSG_SPACE(n) (sizeof(lx_cmsghdr) + (((n) + 7) & ~(size_t)7))
#define CMSG_DATA(c) ((unsigned char*)((c) + 1))
#define CMSG_FIRSTHDR(m) ((m)->msg_controllen >= sizeof(lx_cmsghdr) ? (lx_cmsghdr*)(m)->msg_control : (lx_cmsghdr*)0)
#define CMSG_NXTHDR(m, c) lx_cmsg_next(m, c)
inline lx_cmsghdr* lx_cmsg_next(const lx_msghdr* m, lx_cmsghdr* c) {
    char* end = (char*)m->msg_control + m->msg_controllen;
    char* n = (char*)c + ((c->cmsg_len + 7) & ~(size_t)7);
    if (c->cmsg_len < sizeof *c || n + sizeof *c > end || n + ((((lx_cmsghdr*)n)->cmsg_len + 7) & ~(size_t)7) > end + 7) return nullptr;
    return (lx_cmsghdr*)n;
}

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <memory>
#include <set>
#include <string>
#include <utility>
#include <vector>

namespace lx {
template <class T> inline T ret(T r) {
    if (r < 0) { errno = (int)-r; return (T)-1; }
    return r;
}

struct Lock {
    SRWLOCK l = SRWLOCK_INIT;
    void lock() { AcquireSRWLockExclusive(&l); }
    void unlock() { ReleaseSRWLockExclusive(&l); }
    void lock_shared() { AcquireSRWLockShared(&l); }
    void unlock_shared() { ReleaseSRWLockShared(&l); }
};
struct Hold {
    Lock& l;
    explicit Hold(Lock& x) : l(x) { l.lock(); }
    ~Hold() { l.unlock(); }
    Hold(const Hold&) = delete;
};
struct HoldShared {
    Lock& l;
    explicit HoldShared(Lock& x) : l(x) { l.lock_shared(); }
    ~HoldShared() { l.unlock_shared(); }
    HoldShared(const HoldShared&) = delete;
};

// ---- threads (lx_sys.cpp) ----
struct Thr {
    std::atomic<uint32_t> seq{0};      // bumped by every wake; what the thread sleeps on
    std::atomic<uint64_t> mask{0}, pending{0};
    std::atomic<int> waiting{0}, intr{0};
    uintptr_t pth = 0;
    DWORD tid = 0;
    void wake() { seq.fetch_add(1); WakeByAddressSingle(&seq); }
    bool take_intr() { return intr.load(std::memory_order_relaxed) && intr.exchange(0); }
};
Thr& me();
int64_t now_ns(int clock = CLOCK_MONOTONIC);
void sleep_ns(int64_t ns);

// ---- waiting ----
// One lock for every observer list and epoll. Order: g_watch, then an object's own lock. Never notify with an
// object's lock held.
extern Lock g_watch;
struct Obj;
struct Observer {
    Observer *next = nullptr, *prev = nullptr;
    virtual void fire(unsigned mask) = 0;       // g_watch held
    virtual Obj* target() { return nullptr; }   // an epoll item's object
    virtual ~Observer() {}
};
struct WaitQ {
    std::atomic<int> n{0};
    Observer* head = nullptr;
    void add(Observer* o);      // g_watch held, as for the next two
    void remove(Observer* o);
    void fire(unsigned mask);
    void notify(unsigned mask) {
        std::atomic_thread_fence(std::memory_order_seq_cst);
        if (n.load(std::memory_order_seq_cst) == 0) return;
        Hold g(g_watch);
        fire(mask);
    }
};

enum class Kind { File, Pipe, Unix, Inet, Epoll, Event, Timer, Inotify, Std, Null };
struct Obj {
    std::atomic<int> refs{1};
    std::atomic<int> flags{0};   // accmode | O_NONBLOCK | O_APPEND | O_SYNC ...
    const Kind kind;
    const uint64_t ino;          // made up; files have their own
    WaitQ own_q;
    explicit Obj(Kind k);
    virtual ~Obj() {}
    virtual WaitQ& q() { return own_q; }
    // Never block: -EAGAIN instead.
    virtual ssize_t readv(const lx_iovec*, int) { return -EINVAL; }
    virtual ssize_t writev(const lx_iovec*, int) { return -EINVAL; }
    virtual unsigned poll_mask(bool watch_held) { (void)watch_held; return POLLIN | POLLOUT; }
    virtual void watched() {}    // an observer was added (g_watch held): start reporting changes
    virtual int stat(struct lx_stat* st);
    virtual int64_t ioctl(unsigned long req, void* arg);
    virtual std::string name();  // what /proc/self/fd/N points to
    virtual bool pollable() { return true; }
    bool nonblock() const { return flags.load(std::memory_order_relaxed) & O_NONBLOCK; }
    void ref() { refs.fetch_add(1, std::memory_order_relaxed); }
    bool try_ref() {
        int r = refs.load();
        while (r > 0) if (refs.compare_exchange_weak(r, r + 1)) return true;
        return false;
    }
    void unref();
};
struct Ref {
    Obj* p = nullptr;
    Ref() {}
    explicit Ref(Obj* o) : p(o) {}   // takes the reference over
    Ref(Ref&& o) noexcept : p(o.p) { o.p = nullptr; }
    Ref(const Ref& o) : p(o.p) { if (p) p->ref(); }
    Ref& operator=(Ref o) { std::swap(p, o.p); return *this; }
    ~Ref() { if (p) p->unref(); }
    Obj* operator->() const { return p; }
    Obj* get() const { return p; }
    explicit operator bool() const { return p; }
};
Ref get(int fd);                                   // empty: EBADF
int install(Obj* o, bool cloexec, int from = 0);   // takes the reference over; -EMFILE
int close_fd(int fd);

struct Waiter : Observer {
    Thr& t;
    WaitQ* on = nullptr;
    unsigned want;
    explicit Waiter(unsigned w = ~0u) : t(me()), want(w) {}
    void start(Obj* o) {
        Hold g(g_watch);
        on = &o->q();
        on->add(this);
        o->watched();
    }
    void stop() {
        if (!on) return;
        Hold g(g_watch);
        on->remove(this);
        on = nullptr;
    }
    void fire(unsigned m) override { if (m & (want | POLLERR | POLLHUP)) t.wake(); }
    ~Waiter() { stop(); }
};
// Runs op() until it stops saying -EAGAIN, sleeping on o between tries. ns < 0: for ever.
template <class F> int64_t wait_on(Obj* o, F op, int64_t ns = -1) {
    Thr& t = me();
    Waiter w;
    w.start(o);
    const int64_t end = ns < 0 ? 0 : now_ns() + ns;
    t.waiting++;
    int64_t r;
    for (;;) {
        uint32_t s = t.seq.load();
        r = op();
        if (r != -EAGAIN) break;
        if (t.take_intr()) { r = -EINTR; break; }
        DWORD ms = INFINITE;
        if (ns >= 0) {
            const int64_t left = end - now_ns();
            if (left <= 0) break;
            ms = (DWORD)std::min<int64_t>((left + 999999) / 1000000, 0x7fffffff);
        }
        WaitOnAddress(&t.seq, &s, 4, ms);
    }
    if (--t.waiting == 0) t.intr = 0;
    return r;
}
template <class F> int64_t blocking(Obj* o, F op, int64_t ns = -1) {
    int64_t r = op();
    if (r != -EAGAIN || o->nonblock()) return r;
    return wait_on(o, op, ns);
}

// ---- files (lx_file.cpp) ----
int64_t file_pread(Obj* o, void* b, size_t n, int64_t off);
int64_t file_pwrite(Obj* o, const void* b, size_t n, int64_t off);
HANDLE file_handle(Obj* o);               // null: not a disk file
int make_socket_node(const char* path, uint32_t mode, uint64_t* ino);   // bind() of a local socket
int node_id(const char* path, uint32_t* mode, uint64_t* ino);           // follows links
std::string posix_path(const std::wstring& win);   // "C:\\x", "x\\y" -> "/x", "/cwd/x/y"
std::wstring native(const char* path);    // "C:\..." for system calls that want one
int nt_errno(NTSTATUS s);
int win_errno(DWORD e);
std::string utf8(const wchar_t* w, size_t n);
std::wstring wide(const char* s, size_t n);

// ---- pipes and sockets (lx_pipe.cpp, lx_sock.cpp) ----
int open_fifo(uint64_t ino, int flags);
int unix_socket(int type, bool cloexec, bool nonblock);
int inet_socket(int dom, int type, int proto, bool cloexec, bool nonblock);
struct SockOps {   // what Unix and Inet sockets answer
    virtual int64_t bind(const lx_sockaddr*, uint32_t) = 0;
    virtual int64_t connect(const lx_sockaddr*, uint32_t) = 0;
    virtual int64_t listen(int) = 0;
    virtual int64_t accept(Obj** out) = 0;                   // -EAGAIN
    virtual int64_t shutdown(int) = 0;
    virtual int64_t sockname(void* to, uint32_t* l, bool peer) = 0;
    virtual int64_t setopt(int lvl, int name, const void* v, uint32_t l) = 0;
    virtual int64_t getopt(int lvl, int name, void* v, uint32_t* l) = 0;
    virtual int64_t sendmsg(const lx_msghdr*, int fl) = 0;   // -EAGAIN
    virtual int64_t recvmsg(lx_msghdr*, int fl) = 0;         // -EAGAIN
    int64_t rcvtimeo = -1, sndtimeo = -1;
    bool stream = true;
    virtual ~SockOps() {}
};
SockOps* sock_ops(Obj* o);   // null: not a socket

// ---- memory (lx_mem.cpp) ----
// A system call that said ERROR_NOACCESS for this buffer: was the memory only being swapped for other memory?
bool mem_settled(const void* p, size_t n, bool write);
bool safe_copy(void* to, const void* from, size_t n);   // false: EFAULT

inline size_t iov_len(const lx_iovec* v, size_t n) {
    size_t t = 0;
    for (size_t i = 0; i < n; i++) t += v[i].iov_len;
    return t;
}
// Copies between a flat buffer and an iovec from byte `skip` on; returns the bytes copied.
size_t iov_put(const lx_iovec* v, size_t n, size_t skip, const void* b, size_t len);
size_t iov_get(const lx_iovec* v, size_t n, size_t skip, void* b, size_t len);
// The same for all of `len`; false: EFAULT.
bool iov_give(const lx_iovec* v, size_t n, size_t skip, const void* b, size_t len);
bool iov_take(const lx_iovec* v, size_t n, size_t skip, void* b, size_t len);
// Appends one control message at `used` (MSG_CTRUNC when it does not fit); an address, cut to *l.
void put_cmsg(lx_msghdr* m, size_t& used, int level, int type, const void* data, size_t len);
void put_name(void* to, uint32_t* l, const void* from, size_t n);
}  // namespace lx
