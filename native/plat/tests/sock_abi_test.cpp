// plat/sock_abi.h test. Usage: sock_abi_test [fuzz seconds, default 20].
//
// On macOS this calls PURE FUNCTIONS ONLY: no sockets, nothing reaches the kernel. Never add a test that
// sends a malformed, truncated or oddly aligned control message on macOS: xnu panics on some of them.
// Socket round trips, truncation and the fuzzer are Linux only.
#include "plat/sock_abi.h"

#include <fcntl.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

#include "kern/guest_abi.h"

#ifdef __APPLE__
#include <sys/ucred.h>
static_assert(sizeof(struct xucred) == sizeof(kern::gabi::xucred_) && sizeof(struct linger) == sizeof(kern::gabi::linger_));
static_assert(sizeof(struct in_pktinfo) == 12 && sizeof(struct in6_pktinfo) == 20 && sizeof(struct cmsghdr) == 12);
#else
#include <dirent.h>
#include <sys/ioctl.h>
#include <sys/time.h>
#include <chrono>
#include <random>
#include "plat/errno_map.h"
#endif

using namespace kern::gabi;
namespace ps = plat::sock;

static int g_fail, g_checks;
#define CHECK(c) do { g_checks++; if (!(c)) { g_fail++; printf("FAIL %s:%d: %s (errno %d)\n", __FILE__, __LINE__, #c, errno); } } while (0)
#define EQ(a, b) do { g_checks++; long long a_ = (long long)(a), b_ = (long long)(b); \
    if (a_ != b_) { g_fail++; printf("FAIL %s:%d: %s = %lld, want %s = %lld\n", __FILE__, __LINE__, #a, a_, #b, b_); } } while (0)

// ---- guest-side builders ----

static std::vector<uint8_t> gcmsg(int level, int type, const void* data, size_t n, uint32_t len = 0) {
    std::vector<uint8_t> v((sizeof(cmsghdr_) + n + 3) & ~(size_t)3);
    cmsghdr_ h{len ? len : (uint32_t)(sizeof h + n), level, type};
    memcpy(v.data(), &h, sizeof h);
    if (n) memcpy(v.data() + sizeof h, data, n);
    return v;
}
static std::vector<uint8_t> grights(const std::vector<int>& fds) { return gcmsg(SOL_SOCKET_, SCM_RIGHTS_, fds.data(), 4 * fds.size()); }

static sockaddr_in_ gin(uint32_t ip_host_order, uint16_t port_net) {
    sockaddr_in_ a{};
    a.sin_len = sizeof a;
    a.sin_family = AF_INET_;
    a.sin_port = port_net;
    a.sin_addr = htonl(ip_host_order);
    return a;
}
static sockaddr_in6_ gin6(uint16_t port_net) {
    sockaddr_in6_ a{};
    a.sin6_len = sizeof a;
    a.sin6_family = AF_INET6_;
    a.sin6_port = port_net;
    a.sin6_addr[15] = 1;
    return a;
}

// ---- pure tests, both platforms ----

static void test_numbers() {
    struct { int g, h; } fam[] = {{AF_UNSPEC_, AF_UNSPEC}, {AF_UNIX_, AF_UNIX}, {AF_INET_, AF_INET}, {AF_INET6_, AF_INET6}};
    for (auto f : fam) { EQ(ps::family_to_host(f.g), f.h); EQ(ps::family_to_guest(f.h), f.g); }

    struct { int g, h; } flags[] = {{MSG_OOB_, MSG_OOB}, {MSG_PEEK_, MSG_PEEK}, {MSG_DONTROUTE_, MSG_DONTROUTE},
        {MSG_EOR_, MSG_EOR}, {MSG_WAITALL_, MSG_WAITALL}, {MSG_DONTWAIT_, MSG_DONTWAIT}, {MSG_NOSIGNAL_, MSG_NOSIGNAL}};
    for (auto f : flags) {
        int un = -1;
        EQ(ps::msg_flags_to_host(f.g, &un), f.h); EQ(un, 0); EQ(ps::msg_flags_to_guest(f.h), f.g);
    }
    EQ(ps::msg_flags_to_guest(MSG_TRUNC), MSG_TRUNC_);
    EQ(ps::msg_flags_to_guest(MSG_CTRUNC), MSG_CTRUNC_);

    struct { short g, h; } poll[] = {{POLLIN_, POLLIN}, {POLLPRI_, POLLPRI}, {POLLOUT_, POLLOUT}, {POLLERR_, POLLERR},
        {POLLHUP_, POLLHUP}, {POLLNVAL_, POLLNVAL}, {POLLRDNORM_, POLLRDNORM}, {POLLRDBAND_, POLLRDBAND}, {POLLWRBAND_, POLLWRBAND}};
    for (auto p : poll) { EQ(ps::poll_to_host(p.g), p.h); EQ(ps::poll_to_guest(p.h) & p.g, p.g); }
}

static void test_addr_pure() {
    sockaddr_storage h;
    socklen_t hl = 0;

    sockaddr_in_ a = gin(0x7f000001, htons(1234));
    CHECK(ps::addr_to_host(&a, sizeof a, &h, &hl));
    EQ(h.ss_family, AF_INET); EQ(((sockaddr_in*)&h)->sin_port, htons(1234));
    a.sin_len = 0;   // the length argument wins over sa_len
    CHECK(ps::addr_to_host(&a, sizeof a, &h, &hl));
    a.sin_len = sizeof a;   // the Apple identity keeps the guest's byte (the kernel overwrites it)
    CHECK(ps::addr_to_host(&a, sizeof a, &h, &hl));
    sockaddr_in_ back{};
    EQ(ps::addr_to_guest((sockaddr*)&h, hl, &back, sizeof back), 16);
    EQ(back.sin_len, 16); EQ(back.sin_family, AF_INET_); EQ(back.sin_addr, a.sin_addr); EQ(back.sin_port, a.sin_port);
    uint8_t small[4] = {9, 9, 9, 9};
    EQ(ps::addr_to_guest((sockaddr*)&h, hl, small, 2), 16);   // full length, two bytes written
    EQ(small[0], 16); EQ(small[1], AF_INET_); EQ(small[2], 9);
    EQ(ps::addr_to_guest((sockaddr*)&h, hl, nullptr, 0), 16);

    sockaddr_in6_ a6 = gin6(htons(80));
    a6.sin6_flowinfo = 0x01020304; a6.sin6_scope_id = 7;
    CHECK(ps::addr_to_host(&a6, sizeof a6, &h, &hl));
    EQ(h.ss_family, AF_INET6); EQ(((sockaddr_in6*)&h)->sin6_scope_id, 7);
    sockaddr_in6_ b6{};
    EQ(ps::addr_to_guest((sockaddr*)&h, hl, &b6, sizeof b6), 28);
    EQ(b6.sin6_len, 28); EQ(b6.sin6_family, AF_INET6_); EQ(b6.sin6_scope_id, 7); EQ(b6.sin6_flowinfo, a6.sin6_flowinfo);
    CHECK(!memcmp(b6.sin6_addr, a6.sin6_addr, 16));

    uint8_t big[255] = {};
    big[1] = AF_UNIX_; memcpy(big + 2, "a.sock", 7);
    CHECK(ps::addr_to_host(big, 210, &h, &hl));   // lockdown_connect's length
    CHECK(!ps::addr_to_host(big, 1, &h, &hl)); EQ(errno, EINVAL);
    CHECK(!ps::addr_to_host(big, 256, &h, &hl)); EQ(errno, ENAMETOOLONG);
}

// What the guest may not send. The same answers on both platforms; none of this reaches a kernel.
static void test_control_refused() {
    std::vector<uint8_t> out;
    auto id = [](int fd) { return fd; };
    auto run = [&](const std::vector<uint8_t>& v, size_t n) { return ps::control_to_host(v.data(), n, out, id); };
    int fds[4] = {100000, 100001, 100002, 100003};
    auto one = gcmsg(SOL_SOCKET_, SCM_RIGHTS_, fds, 4);
    EQ(run(one, one.size()), 0); CHECK(!out.empty());
    EQ(run(one, 0), 0); CHECK(out.empty());
    for (size_t n = 1; n < 12; n++) EQ(run(one, n), EINVAL);
    for (uint32_t len : {1u, 4u, 11u, 17u, 100u, 0xffffffffu}) {   // out of range
        auto v = gcmsg(SOL_SOCKET_, SCM_RIGHTS_, fds, 4, len);
        EQ(run(v, v.size()), EINVAL); CHECK(out.empty());
    }
    auto zero = one;
    memset(zero.data(), 0, 4);
    EQ(run(zero, zero.size()), EINVAL);
    for (uint32_t len : {13u, 14u, 15u}) {   // accepted by xnu, which then panics
        auto v = gcmsg(SOL_SOCKET_, SCM_RIGHTS_, fds, 4, len);
        v.resize(len);
        EQ(run(v, len), EINVAL);
    }
    auto two = one;
    two.insert(two.end(), one.begin(), one.end());
    EQ(run(two, two.size()), EINVAL);   // xnu: one rights message per send
    auto pad = one;
    pad.resize(32);
    EQ(run(pad, pad.size()), EINVAL);   // xnu: it must cover the whole buffer
    std::vector<uint8_t> huge(4096);
    cmsghdr_ hh{4096, SOL_SOCKET_, SCM_RIGHTS_};
    memcpy(huge.data(), &hh, sizeof hh);
    EQ(run(huge, huge.size()), EINVAL);
    EQ(ps::control_to_host(one.data(), one.size(), out, [](int) { return -1; }), EBADF);
}

#ifdef __APPLE__
static void test_apple_options() {   // converters only, no socket
    ps::HostOpt h;
    int32_t tv32[2] = {3, 500};
    EQ(ps::opt_set_to_host(SOL_SOCKET_, SO_RCVTIMEO_, tv32, 8, {}, &h), 0);
    timeval tv;
    EQ(h.len, sizeof tv); memcpy(&tv, h.data(), sizeof tv); EQ(tv.tv_sec, 3); EQ(tv.tv_usec, 500);
    EQ(ps::opt_set_to_host(SOL_SOCKET_, SO_RCVTIMEO_, tv32, 4, {}, &h), EINVAL);
    int32_t back[2] = {};
    uint32_t n = 0;
    EQ(ps::opt_value_to_guest(SOL_SOCKET_, SO_SNDTIMEO_, &tv, sizeof tv, {}, back, 8, &n), 0);
    EQ(n, 8); EQ(back[0], 3); EQ(back[1], 500);
    uint8_t big[100] = {1, 2, 3};
    EQ(ps::opt_set_to_host(IPPROTO_IP_, IP_OPTIONS_, big, sizeof big, {}, &h), 0);
    EQ(h.len, 100); CHECK(h.data() == big); EQ(h.level, IPPROTO_IP_);
    ps::OptQuery q;
    EQ(ps::opt_get_query(SOL_SOCKET_, SO_TYPE_, {}, &q), 0); EQ(q.name, SO_TYPE_); EQ(q.len, ps::kOptValueMax);
    uint8_t two[2];
    EQ(ps::opt_value_to_guest(SOL_SOCKET_, SO_TYPE_, big, 4, {}, two, 2, &n), 0); EQ(n, 2); EQ(two[1], 2);
}

static void test_apple_control_to_guest() {   // the inline on a made-up msghdr, no socket
    int fds[3] = {100000, 100001, 100002};   // no such descriptors: close() just fails
    auto in = gcmsg(SOL_SOCKET_, SCM_RIGHTS_, fds, 12);
    msghdr m{};
    m.msg_control = in.data();
    m.msg_controllen = (socklen_t)in.size();
    for (size_t cap : {0, 11, 12, 16, 19, 20, 24, 64}) {
        std::vector<uint8_t> g(cap);
        std::vector<int> got;
        bool trunc = false;
        size_t n = ps::control_to_guest(m, g.data(), cap, [&](int fd) { got.push_back(fd); return fd + 1; }, &trunc);
        const size_t fit = cap < 12 ? 0 : std::min<size_t>(3, (cap - 12) / 4);
        EQ(got.size(), fit);
        EQ(trunc, cap > 0 && cap < 24);
        if (cap >= 12) {
            cmsghdr_ h;
            memcpy(&h, g.data(), sizeof h);
            EQ(h.cmsg_len, 12 + 4 * fit); EQ(n, h.cmsg_len);
        }
    }
}
#else

// errno_map.cpp is T22's; until it lands the stub aborts. A weak definition keeps it out of the link.
namespace plat {
__attribute__((weak)) int darwin_errno(int host) { return host == 0 ? 0 : host == ECONNREFUSED ? ECONNREFUSED_ : -1; }
}

// ---- close() wrapper (sock_abi_test.cmake): records what the translation closes ----
static bool g_record_close;
static std::vector<int> g_closed;
extern "C" int __real_close(int fd);
extern "C" int __wrap_close(int fd) {
    if (g_record_close) { g_closed.push_back(fd); return 0; }
    return __real_close(fd);
}

static int open_fds() {
    int n = 0;
    DIR* d = opendir("/proc/self/fd");
    while (d && readdir(d)) n++;
    if (d) closedir(d);
    return n;
}

struct Fd {
    int fd = -1;
    Fd() = default;
    explicit Fd(int f) : fd(f) {}
    Fd(const Fd&) = delete;
    Fd& operator=(const Fd&) = delete;
    ~Fd() { if (fd >= 0) close(fd); }
    operator int() const { return fd; }
};

static int set_opt(int fd, int level, int name, const void* v, uint32_t n, ps::OptCtx ctx = {}) {
    ps::HostOpt h;
    int e = ps::opt_set_to_host(level, name, v, n, ctx, &h);
    if (e == ps::kOptIgnore) return 0;
    if (e) return e;
    return setsockopt(fd, h.level, h.name, h.data(), h.len) ? errno : 0;
}
static int set_int(int fd, int level, int name, int v) { return set_opt(fd, level, name, &v, 4); }

static int get_opt(int fd, int level, int name, void* g, uint32_t cap, uint32_t* len, ps::OptCtx ctx = {}) {
    ps::OptQuery q;
    int e = ps::opt_get_query(level, name, ctx, &q);
    if (e && e != ps::kOptIgnore) return e;
    uint8_t h[64] = {};
    socklen_t hl = 0;
    if (!e) {
        if (q.ioctl) {
            int v = 0;
            if (ioctl(fd, q.ioctl, &v)) return errno;
            memcpy(h, &v, hl = 4);
        } else {
            hl = q.len;
            if (getsockopt(fd, q.level, q.name, h, &hl)) return errno;
        }
    }
    return ps::opt_value_to_guest(level, name, h, hl, ctx, g, cap, len);
}
static int get_int(int fd, int level, int name, ps::OptCtx ctx = {}) {
    int v = -12345;
    uint32_t n = 0;
    int e = get_opt(fd, level, name, &v, 4, &n, ctx);
    if (e) { printf("get %d/%d: %s\n", level, name, strerror(e)); return -12345; }
    return v;
}

// ---- tables ----

static void test_option_table() {
    const int S = SOL_SOCKET_, IP = IPPROTO_IP_, V6 = IPPROTO_IPV6_, T = IPPROTO_TCP_;
    const int h6 = IPPROTO_IPV6, ht = IPPROTO_TCP;
    struct { int gl, gn, hl, hn; } map[] = {
        {S, SO_REUSEADDR_, SOL_SOCKET, SO_REUSEADDR}, {S, SO_KEEPALIVE_, SOL_SOCKET, SO_KEEPALIVE},
        {S, SO_DONTROUTE_, SOL_SOCKET, SO_DONTROUTE}, {S, SO_BROADCAST_, SOL_SOCKET, SO_BROADCAST},
        {S, SO_LINGER_, SOL_SOCKET, SO_LINGER}, {S, SO_LINGER_SEC_, SOL_SOCKET, SO_LINGER},
        {S, SO_OOBINLINE_, SOL_SOCKET, SO_OOBINLINE}, {S, SO_REUSEPORT_, SOL_SOCKET, SO_REUSEPORT},
        {S, SO_TIMESTAMP_, SOL_SOCKET, SO_TIMESTAMP}, {S, SO_SNDBUF_, SOL_SOCKET, SO_SNDBUF},
        {S, SO_RCVBUF_, SOL_SOCKET, SO_RCVBUF}, {S, SO_RCVLOWAT_, SOL_SOCKET, SO_RCVLOWAT},
        {S, SO_SNDTIMEO_, SOL_SOCKET, SO_SNDTIMEO}, {S, SO_RCVTIMEO_, SOL_SOCKET, SO_RCVTIMEO},
        {S, SO_ERROR_, SOL_SOCKET, SO_ERROR}, {S, SO_TYPE_, SOL_SOCKET, SO_TYPE},
        {IP, IP_OPTIONS_, IPPROTO_IP, IP_OPTIONS}, {IP, IP_HDRINCL_, IPPROTO_IP, IP_HDRINCL},
        {IP, IP_TOS_, IPPROTO_IP, IP_TOS}, {IP, IP_TTL_, IPPROTO_IP, IP_TTL}, {IP, IP_RECVOPTS_, IPPROTO_IP, IP_RECVOPTS},
        {IP, IP_RECVDSTADDR_, IPPROTO_IP, 20 /* IP_RECVORIGDSTADDR */}, {IP, IP_MULTICAST_IF_, IPPROTO_IP, IP_MULTICAST_IF},
        {IP, IP_MULTICAST_TTL_, IPPROTO_IP, IP_MULTICAST_TTL}, {IP, IP_MULTICAST_LOOP_, IPPROTO_IP, IP_MULTICAST_LOOP},
        {IP, IP_ADD_MEMBERSHIP_, IPPROTO_IP, IP_ADD_MEMBERSHIP}, {IP, IP_DROP_MEMBERSHIP_, IPPROTO_IP, IP_DROP_MEMBERSHIP},
        {IP, IP_RECVTTL_, IPPROTO_IP, IP_RECVTTL}, {IP, IP_PKTINFO_, IPPROTO_IP, IP_PKTINFO},
        {V6, IPV6_UNICAST_HOPS_, h6, IPV6_UNICAST_HOPS}, {V6, IPV6_MULTICAST_IF_, h6, IPV6_MULTICAST_IF},
        {V6, IPV6_MULTICAST_HOPS_, h6, IPV6_MULTICAST_HOPS}, {V6, IPV6_MULTICAST_LOOP_, h6, IPV6_MULTICAST_LOOP},
        {V6, IPV6_JOIN_GROUP_, h6, IPV6_ADD_MEMBERSHIP}, {V6, IPV6_LEAVE_GROUP_, h6, IPV6_DROP_MEMBERSHIP},
        {V6, IPV6_V6ONLY_, h6, IPV6_V6ONLY}, {V6, IPV6_RECVTCLASS_, h6, IPV6_RECVTCLASS}, {V6, IPV6_TCLASS_, h6, IPV6_TCLASS},
        {V6, IPV6_RECVHOPLIMIT_, h6, IPV6_RECVHOPLIMIT}, {V6, IPV6_HOPLIMIT_, h6, IPV6_HOPLIMIT},
        {V6, IPV6_RECVPKTINFO_, h6, IPV6_RECVPKTINFO}, {V6, IPV6_PKTINFO_, h6, IPV6_PKTINFO},
        {V6, IPV6_2292PKTINFO_, h6, 2}, {V6, IPV6_2292HOPLIMIT_, h6, 8},
        {T, TCP_NODELAY_, ht, TCP_NODELAY}, {T, TCP_MAXSEG_, ht, TCP_MAXSEG}, {T, TCP_NOPUSH_, ht, TCP_CORK},
        {T, TCP_KEEPALIVE_, ht, TCP_KEEPIDLE}, {T, TCP_KEEPINTVL_, ht, TCP_KEEPINTVL}, {T, TCP_KEEPCNT_, ht, TCP_KEEPCNT},
    };
    for (auto& m : map) {
        int hl = -1, hn = -1;
        CHECK(ps::sockopt_to_host(m.gl, m.gn, &hl, &hn));
        EQ(hl, m.hl); EQ(hn, m.hn);
    }
    // accepted, no host call
    struct { int gl, gn; } ignored[] = {{S, SO_DEBUG_}, {S, SO_USELOOPBACK_}, {S, SO_TIMESTAMP_MONOTONIC_}, {S, SO_DONTTRUNC_},
        {S, SO_WANTMORE_}, {S, SO_WANTOOBFLAG_}, {S, SO_NOWAKEFROMSLEEP_}, {S, SO_SNDLOWAT_}, {S, SO_NOSIGPIPE_}, {S, SO_NOADDRERR_},
        {S, SO_REUSESHAREUID_}, {S, SO_NOTIFYCONFLICT_}, {S, SO_RANDOMPORT_}, {S, SO_NP_EXTENSIONS_}, {S, SO_NET_SERVICE_TYPE_},
        {IP, IP_PORTRANGE_}, {IP, IP_BOUND_IF_}, {IP, IP_RECVIF_}, {V6, IPV6_BOUND_IF_}, {T, TCP_NOOPT_}, {T, TCP_CONNECTIONTIMEOUT_}, {T, TCP_FASTOPEN_}};
    for (auto& o : ignored) {
        int hl, hn, one = 1;
        CHECK(!ps::sockopt_to_host(o.gl, o.gn, &hl, &hn));
        ps::HostOpt h;
        EQ(ps::opt_set_to_host(o.gl, o.gn, &one, 4, {}, &h), ps::kOptIgnore);
        ps::OptQuery q;
        EQ(ps::opt_get_query(o.gl, o.gn, {}, &q), ps::kOptIgnore);
    }
    // no host equivalent
    struct { int gl, gn; } none[] = {{S, SO_ACCEPTCONN_}, {S, SO_LABEL_}, {S, SO_ISDEFUNCT_}, {S, SO_DELEGATED_}, {S, SO_TRAFFIC_CLASS_},
        {S, SO_NECP_ATTRIBUTES_}, {S, SO_NUMRCVPKT_}, {S, SO_NKE_}, {T, TCP_INFO_}, {V6, 0x7fff}, {17, 1}, {S, 29}};
    for (auto& o : none) {
        int hl, hn, one = 1;
        CHECK(!ps::sockopt_to_host(o.gl, o.gn, &hl, &hn));
        ps::HostOpt h;
        EQ(ps::opt_set_to_host(o.gl, o.gn, &one, 4, {}, &h), ENOPROTOOPT);
    }
    // families Linux has under other numbers or not at all
    for (int f : {AF_ROUTE_, AF_LINK_, AF_NDRV_, AF_SYSTEM_, 10, -1}) EQ(ps::family_to_host(f), -1);
    for (int f : {AF_NETLINK, AF_PACKET, 30}) EQ(ps::family_to_guest(f), -1);
    for (int f : {AF_ROUTE_, AF_LINK_, AF_SYSTEM_, 10}) {
        uint8_t b[20] = {20, (uint8_t)f};
        sockaddr_storage h;
        socklen_t hl;
        CHECK(!ps::addr_to_host(b, sizeof b, &h, &hl)); EQ(errno, EAFNOSUPPORT);
    }
    sockaddr_storage nl{};
    nl.ss_family = AF_NETLINK;
    EQ(ps::addr_to_guest((sockaddr*)&nl, 12, nullptr, 0), 0);

    EQ(ps::poll_to_host(POLLWRBAND_), 0x200);
    EQ(ps::poll_to_guest(0x100 /* Linux POLLWRNORM */), POLLOUT_);
    EQ(ps::poll_to_guest(0x2000 /* POLLRDHUP */), 0);
    int un = 0;
    EQ(ps::msg_flags_to_host(MSG_TRUNC_ | MSG_EOF_ | MSG_HAVEMORE_ | MSG_PEEK_, &un), MSG_PEEK);
    EQ(un, MSG_TRUNC_ | MSG_EOF_ | MSG_HAVEMORE_);
    EQ(ps::recv_flags_to_guest(MSG_PEEK_ | MSG_DONTWAIT_, MSG_TRUNC), MSG_PEEK_ | MSG_DONTWAIT_ | MSG_TRUNC_);
}

// ---- options on real sockets ----

static void test_options_live() {
    Fd t(socket(AF_INET, SOCK_STREAM, 0)), u(socket(AF_INET, SOCK_DGRAM, 0)), u6(socket(AF_INET6, SOCK_DGRAM, 0));
    // xnu reads a SOL_SOCKET boolean back as the option's own bit (probed on macOS).
    for (int o : {SO_REUSEADDR_, SO_KEEPALIVE_, SO_REUSEPORT_, SO_OOBINLINE_, SO_DONTROUTE_}) {
        EQ(get_int(t, SOL_SOCKET_, o), 0);
        EQ(set_int(t, SOL_SOCKET_, o, 1), 0);
        EQ(get_int(t, SOL_SOCKET_, o), o);
    }
    for (int o : {SO_BROADCAST_, SO_TIMESTAMP_}) { EQ(set_int(u, SOL_SOCKET_, o, 1), 0); EQ(get_int(u, SOL_SOCKET_, o), o); }
    EQ(set_int(t, IPPROTO_TCP_, TCP_NODELAY_, 1), 0); EQ(get_int(t, IPPROTO_TCP_, TCP_NODELAY_), 4);
    EQ(set_int(t, IPPROTO_TCP_, TCP_NOPUSH_, 1), 0); EQ(get_int(t, IPPROTO_TCP_, TCP_NOPUSH_), 0x1000);
    EQ(set_int(t, IPPROTO_TCP_, TCP_KEEPALIVE_, 55), 0); EQ(get_int(t, IPPROTO_TCP_, TCP_KEEPALIVE_), 55);
    EQ(set_int(t, IPPROTO_TCP_, TCP_KEEPINTVL_, 9), 0); EQ(get_int(t, IPPROTO_TCP_, TCP_KEEPINTVL_), 9);
    EQ(set_int(t, IPPROTO_TCP_, TCP_KEEPCNT_, 4), 0); EQ(get_int(t, IPPROTO_TCP_, TCP_KEEPCNT_), 4);
    CHECK(get_int(t, IPPROTO_TCP_, TCP_MAXSEG_) > 0);
    for (int o : {SO_SNDBUF_, SO_RCVBUF_}) { EQ(set_int(t, SOL_SOCKET_, o, 40000), 0); EQ(get_int(t, SOL_SOCKET_, o), 40000); }
    EQ(get_int(t, SOL_SOCKET_, SO_TYPE_), SOCK_STREAM_);
    EQ(get_int(u, SOL_SOCKET_, SO_TYPE_), SOCK_DGRAM_);
    EQ(get_int(t, SOL_SOCKET_, SO_ERROR_), 0);
    EQ(get_int(t, SOL_SOCKET_, SO_NOSIGPIPE_), 0);
    EQ(set_int(u, IPPROTO_IP_, IP_TTL_, 33), 0); EQ(get_int(u, IPPROTO_IP_, IP_TTL_), 33);
    EQ(set_int(u, IPPROTO_IP_, IP_TOS_, 0x10), 0); EQ(get_int(u, IPPROTO_IP_, IP_TOS_), 0x10);
    for (int o : {IP_RECVDSTADDR_, IP_RECVTTL_, IP_PKTINFO_}) { EQ(set_int(u, IPPROTO_IP_, o, 1), 0); EQ(get_int(u, IPPROTO_IP_, o), 1); }
    uint8_t c = 5;
    EQ(set_opt(u, IPPROTO_IP_, IP_MULTICAST_TTL_, &c, 1), 0); EQ(get_int(u, IPPROTO_IP_, IP_MULTICAST_TTL_), 5);
    EQ(set_int(u, IPPROTO_IP_, IP_MULTICAST_LOOP_, 0), 0); EQ(get_int(u, IPPROTO_IP_, IP_MULTICAST_LOOP_), 0);
    in_addr lo{htonl(INADDR_LOOPBACK)};
    EQ(set_opt(u, IPPROTO_IP_, IP_MULTICAST_IF_, &lo, 4), 0); EQ(get_int(u, IPPROTO_IP_, IP_MULTICAST_IF_), lo.s_addr);
    ip_mreq m{{htonl(0xe00000fb)}, lo};
    EQ(set_opt(u, IPPROTO_IP_, IP_ADD_MEMBERSHIP_, &m, sizeof m), 0);
    EQ(set_opt(u, IPPROTO_IP_, IP_DROP_MEMBERSHIP_, &m, sizeof m), 0);
    EQ(set_int(u6, IPPROTO_IPV6_, IPV6_V6ONLY_, 1), 0); EQ(get_int(u6, IPPROTO_IPV6_, IPV6_V6ONLY_), 1);
    EQ(set_int(u6, IPPROTO_IPV6_, IPV6_UNICAST_HOPS_, 7), 0); EQ(get_int(u6, IPPROTO_IPV6_, IPV6_UNICAST_HOPS_), 7);
    EQ(set_int(u6, IPPROTO_IPV6_, IPV6_MULTICAST_IF_, 1), 0); EQ(get_int(u6, IPPROTO_IPV6_, IPV6_MULTICAST_IF_), 1);
    for (int o : {IPV6_RECVPKTINFO_, IPV6_RECVHOPLIMIT_, IPV6_RECVTCLASS_}) EQ(set_int(u6, IPPROTO_IPV6_, o, 1), 0);

    // linger: ticks (100 a second) against seconds
    auto lg = [&](int set, int val, int want_ticks, int want_sec) {
        linger_ in{1, val}, out{};
        uint32_t n = 0;
        EQ(set_opt(t, SOL_SOCKET_, set, &in, sizeof in), 0);
        EQ(get_opt(t, SOL_SOCKET_, SO_LINGER_, &out, sizeof out, &n), 0); EQ(n, 8); EQ(out.l_onoff, 1); EQ(out.l_linger, want_ticks);
        EQ(get_opt(t, SOL_SOCKET_, SO_LINGER_SEC_, &out, sizeof out, &n), 0); EQ(out.l_linger, want_sec);
    };
    lg(SO_LINGER_SEC_, 3, 300, 3);
    lg(SO_LINGER_, 300, 300, 3);
    lg(SO_LINGER_, 3, 100, 1);   // rounded up: never a reset. xnu keeps the 3 ticks.
    // ticks clamp, no overflow. Kernels up to 5.4 at least (Android 11) overflow seconds * HZ in 32 bits
    // themselves, so there is nothing to see on them.
    int h = socket(AF_INET, SOCK_STREAM, 0);
    linger big{1, INT32_MAX}, kept{};
    socklen_t kl = sizeof kept;
    setsockopt(h, SOL_SOCKET, SO_LINGER, &big, sizeof big);
    getsockopt(h, SOL_SOCKET, SO_LINGER, &kept, &kl);
    close(h);
    if (kept.l_linger == INT32_MAX) lg(SO_LINGER_SEC_, INT32_MAX, INT32_MAX, INT32_MAX);
    else printf("linger clamp: skipped, this kernel cuts a host linger of INT32_MAX to %d\n", kept.l_linger);

    // timeouts, both guest sizes
    timeval32_ t32{0, 30000};
    EQ(set_opt(u, SOL_SOCKET_, SO_RCVTIMEO_, &t32, sizeof t32), 0);
    char buf[8];
    auto before = std::chrono::steady_clock::now();
    CHECK(recv(u, buf, sizeof buf, 0) < 0 && errno == EAGAIN);
    CHECK(std::chrono::steady_clock::now() - before >= std::chrono::milliseconds(20));
    uint32_t n = 0;
    timeval32_ g32{};
    EQ(get_opt(u, SOL_SOCKET_, SO_RCVTIMEO_, &g32, sizeof g32, &n), 0);
    EQ(n, 8); EQ(g32.tv_sec, 0); CHECK(g32.tv_usec >= 30000 && g32.tv_usec < 50000);
    timeval64_ t64{2, 0, 0}, g64{};
    EQ(set_opt(u, SOL_SOCKET_, SO_SNDTIMEO_, &t64, sizeof t64, {true, AF_INET_}), 0);
    EQ(get_opt(u, SOL_SOCKET_, SO_SNDTIMEO_, &g64, sizeof g64, &n, {true, AF_INET_}), 0);
    EQ(n, 16); EQ(g64.tv_sec, 2);
    EQ(set_opt(u, SOL_SOCKET_, SO_RCVTIMEO_, &t32, sizeof t32, {true, AF_INET_}), EINVAL);
    timeval32_ bad{0, 2000000};
    EQ(set_opt(u, SOL_SOCKET_, SO_RCVTIMEO_, &bad, sizeof bad), EDOM);
    uint8_t two[2] = {9, 9};
    EQ(get_opt(t, SOL_SOCKET_, SO_TYPE_, two, 2, &n), 0); EQ(n, 2); EQ(two[0], 1);
    int one = 1;
    EQ(set_opt(t, SOL_SOCKET_, SO_KEEPALIVE_, &one, 2), EINVAL);
    EQ(set_int(t, SOL_SOCKET_, SO_ERROR_, 1), ENOPROTOOPT);

    // SO_ERROR comes back with a Darwin number
    Fd dead(socket(AF_INET, SOCK_STREAM, 0)), c2(socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK, 0));
    sockaddr_in a{};
    a.sin_family = AF_INET;
    a.sin_addr = lo;
    socklen_t al = sizeof a;
    CHECK(!bind(dead, (sockaddr*)&a, al));   // bound, not listening: connect is refused
    CHECK(!getsockname(dead, (sockaddr*)&a, &al));
    CHECK(connect(c2, (sockaddr*)&a, al) < 0);
    pollfd p{c2, POLLOUT, 0};
    poll(&p, 1, 1000);
    EQ(get_int(c2, SOL_SOCKET_, SO_ERROR_), ECONNREFUSED_);
    EQ(get_int(c2, SOL_SOCKET_, SO_ERROR_), 0);
}

// ---- traffic ----

struct Recv {
    int n = -1, flags = 0;
    bool trunc = false;
    std::vector<uint8_t> ctl;   // guest form
    std::vector<int> fds;       // what fd_to_guest was given
    sockaddr_storage from{};
    socklen_t fromlen = 0;
};

// recvmsg the way T25 will do it. fd_to_guest keeps the host number.
static Recv recv_guest(int s, size_t cap, bool is64 = false, int gflags = 0, size_t dcap = 64) {
    Recv r;
    char data[64] = {};
    iovec iov{data, dcap};
    alignas(8) uint8_t hctl[ps::kHostControlCap];
    msghdr m{};
    m.msg_iov = &iov;
    m.msg_iovlen = 1;
    m.msg_control = hctl;
    m.msg_controllen = sizeof hctl;
    m.msg_name = &r.from;
    m.msg_namelen = sizeof r.from;
    r.n = (int)recvmsg(s, &m, ps::msg_flags_to_host(gflags, nullptr));
    if (r.n < 0) return r;
    r.fromlen = m.msg_namelen;
    r.flags = ps::recv_flags_to_guest(gflags, m.msg_flags);
    r.ctl.resize(cap);
    size_t n = ps::control_to_guest_abi(m, r.ctl.data(), cap, [&](int fd) { r.fds.push_back(fd); return fd; }, &r.trunc, is64);
    r.ctl.resize(n);
    return r;
}

static ssize_t send_guest(int s, const std::vector<uint8_t>& gctl, const void* gto = nullptr, uint32_t gtolen = 0,
                          const ps::FdMap& map = [](int fd) { return fd; }) {
    std::vector<uint8_t> h;
    int e = ps::control_to_host(gctl.data(), gctl.size(), h, map);
    if (e) { errno = e; return -1; }
    char d = 'x';
    iovec iov{&d, 1};
    sockaddr_storage to;
    socklen_t tl = 0;
    msghdr m{};
    if (gto && !ps::addr_to_host(gto, gtolen, &to, &tl)) return -1;
    if (gto) { m.msg_name = &to; m.msg_namelen = tl; }
    m.msg_iov = &iov;
    m.msg_iovlen = 1;
    if (!h.empty()) { m.msg_control = h.data(); m.msg_controllen = h.size(); }
    return sendmsg(s, &m, MSG_NOSIGNAL);
}

struct Cm { int level, type; uint32_t len; std::vector<uint8_t> data; };
static std::vector<Cm> parse(const std::vector<uint8_t>& v) {
    std::vector<Cm> out;
    for (size_t off = 0; off + sizeof(cmsghdr_) <= v.size();) {
        cmsghdr_ h;
        memcpy(&h, v.data() + off, sizeof h);
        if (h.cmsg_len < sizeof h) break;
        size_t end = std::min<size_t>(off + h.cmsg_len, v.size());
        out.push_back({h.cmsg_level, h.cmsg_type, h.cmsg_len, {v.begin() + off + sizeof h, v.begin() + end}});
        off += (h.cmsg_len + 3) & ~3u;
    }
    return out;
}
static const Cm* find(const std::vector<Cm>& v, int level, int type) {
    for (auto& c : v)
        if (c.level == level && c.type == type) return &c;
    return nullptr;
}
template <class T> static T as(const Cm* c, size_t at = 0) {
    T t{};
    if (c && at + sizeof t <= c->data.size()) memcpy(&t, c->data.data() + at, sizeof t);
    return t;
}

static void roundtrip_inet(bool v6, bool stream) {
    Fd s(socket(v6 ? AF_INET6 : AF_INET, stream ? SOCK_STREAM : SOCK_DGRAM, 0));
    Fd c(socket(v6 ? AF_INET6 : AF_INET, stream ? SOCK_STREAM : SOCK_DGRAM, 0));
    sockaddr_in_ a4 = gin(INADDR_LOOPBACK, 0);
    sockaddr_in6_ a6 = gin6(0);
    const void* ga = v6 ? (const void*)&a6 : (const void*)&a4;
    const uint32_t gl = v6 ? sizeof a6 : sizeof a4;
    sockaddr_storage h, got;
    socklen_t hl, n = sizeof got;
    CHECK(ps::addr_to_host(ga, gl, &h, &hl));
    CHECK(!bind(s, (sockaddr*)&h, hl));
    CHECK(!getsockname(s, (sockaddr*)&got, &n));
    uint8_t name[28] = {};
    EQ(ps::addr_to_guest((sockaddr*)&got, n, name, sizeof name), gl);
    EQ(name[0], gl); EQ(name[1], v6 ? AF_INET6_ : AF_INET_);
    CHECK(name[2] || name[3]);   // the port
    CHECK(ps::addr_to_host(name, gl, &h, &hl));   // connect to what the guest was told
    if (stream) CHECK(!listen(s, 1));
    CHECK(!connect(c, (sockaddr*)&h, hl));
    int peer = s;
    Fd acc;
    if (stream) { acc.fd = accept(s, nullptr, nullptr); peer = acc; }
    EQ(send(c, "hello", 5, MSG_NOSIGNAL), 5);
    Recv r = recv_guest(peer, 0);
    EQ(r.n, 5); EQ(r.flags, 0);
    uint8_t from[28] = {};
    EQ(ps::addr_to_guest((sockaddr*)&r.from, r.fromlen, from, sizeof from), stream ? 0 : gl);
    if (!stream) EQ(from[1], v6 ? AF_INET6_ : AF_INET_);
    n = sizeof got;
    CHECK(!getpeername(c, (sockaddr*)&got, &n));
    uint8_t pn[28] = {};
    EQ(ps::addr_to_guest((sockaddr*)&got, n, pn, sizeof pn), gl);
    CHECK(!memcmp(pn, name, gl));
    if (!stream) {
        EQ(send(c, "abcdef", 6, 0), 6);
        r = recv_guest(peer, 0, false, MSG_PEEK_, 2);
        EQ(r.n, 2); EQ(r.flags, MSG_PEEK_ | MSG_TRUNC_);
        r = recv_guest(peer, 0, false, 0, 2);
        EQ(r.n, 2); EQ(r.flags, MSG_TRUNC_);
    } else {
        EQ(send(c, "abc", 3, MSG_NOSIGNAL), 3);
        pollfd p{peer, ps::poll_to_host(POLLIN_ | POLLRDNORM_), 0};
        EQ(poll(&p, 1, 1000), 1);
        EQ(ps::poll_to_guest(p.revents), POLLIN_ | POLLRDNORM_);
        EQ(get_int(peer, SOL_SOCKET_, SO_NREAD_), 3);
        EQ(get_int(c, SOL_SOCKET_, SO_NWRITE_), 0);
        p = {c, ps::poll_to_host(POLLOUT_), 0};
        EQ(poll(&p, 1, 1000), 1);
        EQ(ps::poll_to_guest(p.revents), POLLOUT_);
    }
}

static void roundtrip_unix(bool stream) {
    const char* t = getenv("TMPDIR");
    std::string tmpl = std::string(t && *t ? t : "/tmp") + "/t14XXXXXX";
    char* dir = &tmpl[0];
    CHECK(mkdtemp(dir));
    const std::string path = std::string(dir) + "/s";
    const int type = stream ? SOCK_STREAM : SOCK_DGRAM;
    for (int form = 0; form < 3; form++) {   // no NUL; whole struct; sa_len 0
        Fd s(socket(AF_UNIX, type, 0)), c(socket(AF_UNIX, type, 0));
        sockaddr_un_ a{};
        a.sun_family = AF_UNIX_;
        memcpy(a.sun_path, path.c_str(), path.size());
        const uint32_t len = form == 1 ? sizeof a : (uint32_t)(2 + path.size());
        a.sun_len = form == 2 ? 0 : (uint8_t)len;
        sockaddr_storage h, got;
        socklen_t hl, n = sizeof got;
        CHECK(ps::addr_to_host(&a, len, &h, &hl));
        CHECK(!bind(s, (sockaddr*)&h, hl));
        CHECK(!getsockname(s, (sockaddr*)&got, &n));
        uint8_t name[108] = {};
        const uint32_t full = ps::addr_to_guest((sockaddr*)&got, n, name, sizeof name);
        EQ(full, 2 + path.size() + 1); EQ(name[0], full); EQ(name[1], AF_UNIX_);
        CHECK(!strcmp((char*)name + 2, path.c_str()));
        if (stream) {
            CHECK(!listen(s, 1));
            CHECK(!connect(c, (sockaddr*)&h, hl));
            Fd acc(accept(s, nullptr, nullptr));
            EQ(send(c, "hi", 2, MSG_NOSIGNAL), 2);
            Recv r = recv_guest(acc, 0);
            EQ(r.n, 2);
            EQ(ps::addr_to_guest((sockaddr*)&r.from, r.fromlen, nullptr, 0), 0);
        } else {
            EQ(sendto(c, "hi", 2, 0, (sockaddr*)&h, hl), 2);
            Recv r = recv_guest(s, 0);
            EQ(r.n, 2);
            // Linux gives no address for an unnamed datagram sender; xnu gives 16 bytes (T25).
            EQ(r.fromlen, 0);
        }
        unlink(path.c_str());
    }
    rmdir(dir);
    int sv[2];
    CHECK(!socketpair(AF_UNIX, type, 0, sv));
    Fd a(sv[0]), b(sv[1]);
    sockaddr_storage got;
    socklen_t n = sizeof got;
    CHECK(!getsockname(a, (sockaddr*)&got, &n));
    uint8_t name[20] = {};
    EQ(ps::addr_to_guest((sockaddr*)&got, n, name, sizeof name), 16);
    EQ(name[0], 16); EQ(name[1], AF_UNIX_);
    // empty names must not autobind or reach the abstract space
    uint8_t e[10] = {10, AF_UNIX_};
    sockaddr_storage h;
    socklen_t hl;
    CHECK(!ps::addr_to_host(e, sizeof e, &h, &hl)); EQ(errno, ENOENT);
    CHECK(!ps::addr_to_host(e, 2, &h, &hl)); EQ(errno, EINVAL);
}

static void test_rights(bool stream) {
    const int before = open_fds();
    {
        int sv[2];
        CHECK(!socketpair(AF_UNIX, stream ? SOCK_STREAM : SOCK_DGRAM, 0, sv));
        Fd a(sv[0]), b(sv[1]);
        int p[3][2];
        for (auto& x : p) CHECK(!pipe(x));
        // guest fd 100+i is the read end of pipe i
        const ps::FdMap map = [&](int g) { return g >= 100 && g < 103 ? p[g - 100][0] : -1; };
        const auto three = grights({100, 101, 102});
        const auto one = grights({101});
        EQ(send_guest(a, three, nullptr, 0, map), 1);   // several descriptors, several messages queued
        EQ(send_guest(a, one, nullptr, 0, map), 1);
        Recv r = recv_guest(b, 256);
        EQ(r.n, 1); EQ(r.fds.size(), 3); CHECK(!r.trunc);
        auto c = parse(r.ctl);
        EQ(c.size(), 1); EQ(r.ctl.size(), 24);
        EQ(c[0].level, SOL_SOCKET_); EQ(c[0].type, SCM_RIGHTS_); EQ(c[0].len, 24);
        for (int i = 0; i < 3 && r.fds.size() == 3; i++) {
            EQ(as<int>(&c[0], 4 * i), r.fds[i]);
            char m = 'a' + i, got = 0;
            EQ(write(p[i][1], &m, 1), 1);
            EQ(read(r.fds[i], &got, 1), 1);
            EQ(got, m);
            close(r.fds[i]);
        }
        r = recv_guest(b, 256);
        EQ(r.fds.size(), 1);
        for (int fd : r.fds) close(fd);
        EQ(send_guest(a, grights({999}), nullptr, 0, map), -1); EQ(errno, EBADF);
        // no descriptors: xnu delivers an empty message, Linux delivers none
        EQ(send_guest(a, grights({}), nullptr, 0, map), 1);
        r = recv_guest(b, 64);
        EQ(r.n, 1); EQ(r.ctl.size(), 0);

        // truncated receive: only what fits is handed over, the rest is closed
        const int base = open_fds();
        for (size_t cap : {0, 1, 11, 12, 15, 16, 19, 20, 23, 24, 28}) {
            EQ(send_guest(a, three, nullptr, 0, map), 1);
            r = recv_guest(b, cap);
            const size_t fit = cap < 12 ? 0 : std::min<size_t>(3, (cap - 12) / 4);
            EQ(r.fds.size(), fit);
            EQ(r.trunc, cap > 0 && cap < 24);
            EQ(r.ctl.size(), cap < 12 ? 0 : 12 + 4 * fit);
            if (cap >= 12) { c = parse(r.ctl); EQ(c[0].len, 12 + 4 * fit); }
            for (int fd : r.fds) close(fd);
            EQ(open_fds(), base);
        }
        // fd_to_guest refuses one: the message lists the others (it owns the refused one)
        EQ(send_guest(a, three, nullptr, 0, map), 1);
        {
            alignas(8) uint8_t hctl[ps::kHostControlCap];
            char d;
            iovec iov{&d, 1};
            msghdr m{};
            m.msg_iov = &iov; m.msg_iovlen = 1; m.msg_control = hctl; m.msg_controllen = sizeof hctl;
            EQ(recvmsg(b, &m, 0), 1);
            uint8_t g[64];
            int k = 0;
            bool trunc;
            size_t n = ps::control_to_guest(m, g, sizeof g, [&](int fd) { close(fd); return k++ == 1 ? -1 : 7; }, &trunc);
            EQ(n, 20); CHECK(!trunc);
        }
        // a host buffer that was too small still reports truncation
        EQ(send_guest(a, three, nullptr, 0, map), 1);
        {
            alignas(8) uint8_t hctl[CMSG_SPACE(4)];
            char d;
            iovec iov{&d, 1};
            msghdr m{};
            m.msg_iov = &iov; m.msg_iovlen = 1; m.msg_control = hctl; m.msg_controllen = sizeof hctl;
            EQ(recvmsg(b, &m, 0), 1);
            uint8_t g[64];
            bool trunc = false;
            ps::control_to_guest(m, g, sizeof g, [&](int fd) { close(fd); return 7; }, &trunc);
            CHECK(trunc);
        }
        EQ(open_fds(), base);
        for (auto& x : p) { close(x[0]); close(x[1]); }
    }
    EQ(open_fds(), before);
}

static void test_credentials() {
    int sv[2];
    CHECK(!socketpair(AF_UNIX, SOCK_STREAM, 0, sv));
    Fd a(sv[0]), b(sv[1]);
    const ps::OptCtx unx{false, AF_UNIX_};
    xucred_ x{};
    uint32_t n = 0;
    EQ(get_opt(a, SOL_LOCAL_, LOCAL_PEERCRED_, &x, sizeof x, &n, unx), 0);
    EQ(n, 76); EQ(x.cr_version, 0); EQ(x.cr_uid, geteuid()); EQ(x.cr_ngroups, 1); EQ(x.cr_groups[0], getegid());
    EQ(get_int(a, SOL_LOCAL_, LOCAL_PEERPID_, unx), getpid());
    // level 0 on an internet socket is IPPROTO_IP
    Fd u(socket(AF_INET, SOCK_DGRAM, 0));
    ps::OptQuery q;
    EQ(ps::opt_get_query(0, 1, {false, AF_INET_}, &q), 0); EQ(q.level, IPPROTO_IP); EQ(q.name, IP_OPTIONS);
    EQ(ps::opt_get_query(0, 1, unx, &q), 0); EQ(q.level, SOL_SOCKET); EQ(q.name, SO_PEERCRED);
    // SCM_CREDS: xnu refuses to send it
    uint8_t creds[92] = {};
    std::vector<uint8_t> out;
    auto c = gcmsg(SOL_SOCKET_, SCM_CREDS_, creds, sizeof creds);
    EQ(ps::control_to_host(c.data(), c.size(), out, [](int f) { return f; }), EINVAL);
}

static int udp_bound(bool v6, sockaddr_in_* a4, sockaddr_in6_* a6) {
    int s = socket(v6 ? AF_INET6 : AF_INET, SOCK_DGRAM, 0);
    sockaddr_storage h;
    socklen_t hl;
    sockaddr_in_ i4 = gin(INADDR_LOOPBACK, 0);
    sockaddr_in6_ i6 = gin6(0);
    CHECK(ps::addr_to_host(v6 ? (void*)&i6 : (void*)&i4, v6 ? sizeof i6 : sizeof i4, &h, &hl));
    CHECK(!bind(s, (sockaddr*)&h, hl));
    CHECK(!getsockname(s, (sockaddr*)&h, &hl));
    if (v6) ps::addr_to_guest((sockaddr*)&h, hl, a6, sizeof *a6);
    else ps::addr_to_guest((sockaddr*)&h, hl, a4, sizeof *a4);
    return s;
}

static void test_ip_control() {
    sockaddr_in_ a{};
    sockaddr_in6_ a6{};
    Fd s(udp_bound(false, &a, nullptr)), c(socket(AF_INET, SOCK_DGRAM, 0));
    for (int o : {IP_RECVDSTADDR_, IP_RECVTTL_, IP_PKTINFO_}) EQ(set_int(s, IPPROTO_IP_, o, 1), 0);
    EQ(set_int(s, SOL_SOCKET_, SO_TIMESTAMP_, 1), 0);
    for (bool is64 : {false, true}) {
        EQ(send_guest(c, {}, &a, sizeof a), 1);
        Recv r = recv_guest(s, 256, is64);
        EQ(r.n, 1); CHECK(!r.trunc);
        auto v = parse(r.ctl);
        EQ(v.size(), 4);
        const Cm* ts = find(v, SOL_SOCKET_, SCM_TIMESTAMP_);
        CHECK(ts && ts->len == (is64 ? 28u : 20u));
        const long long sec = is64 ? as<int64_t>(ts) : as<int32_t>(ts);
        CHECK(llabs(sec - (long long)time(nullptr)) < 5);
        CHECK(as<int32_t>(ts, is64 ? 8 : 4) >= 0 && as<int32_t>(ts, is64 ? 8 : 4) < 1000000);
        const Cm* dst = find(v, IPPROTO_IP_, IP_RECVDSTADDR_);
        CHECK(dst && dst->len == 16); EQ(as<uint32_t>(dst), htonl(INADDR_LOOPBACK));
        const Cm* pi = find(v, IPPROTO_IP_, IP_PKTINFO_);
        CHECK(pi && pi->len == 24); EQ(as<uint32_t>(pi), 1); EQ(as<uint32_t>(pi, 8), htonl(INADDR_LOOPBACK));
        const Cm* ttl = find(v, IPPROTO_IP_, IP_RECVTTL_);
        CHECK(ttl && ttl->len == 13); EQ(as<uint8_t>(ttl), 64);
    }
    // cut off in the middle: partial bytes, MSG_CTRUNC, nothing after
    EQ(send_guest(c, {}, &a, sizeof a), 1);
    Recv r = recv_guest(s, 24);
    CHECK(r.trunc); EQ(r.ctl.size(), 24);

    // IP_PKTINFO on send picks the source; an unknown guest interface goes to the default route
    for (uint32_t ifx : {0u, 1u, 2u}) {
        in_pktinfo pi{};
        pi.ipi_ifindex = (int)ifx;
        pi.ipi_spec_dst.s_addr = htonl(0x7f000002);
        EQ(send_guest(c, gcmsg(IPPROTO_IP_, IP_PKTINFO_, &pi, sizeof pi), &a, sizeof a), 1);
        r = recv_guest(s, 256);
        uint8_t from[16] = {};
        ps::addr_to_guest((sockaddr*)&r.from, r.fromlen, from, sizeof from);
#ifdef _WIN32
        EQ(from[7], 1);   // 127.0.0.2 is not an address of the loopback interface there
#else
        EQ(from[7], 2);   // 127.0.0.2
#endif
    }

    for (bool old : {false, true}) {   // RFC 3542 and RFC 2292 numbers
        Fd s6(udp_bound(true, nullptr, &a6)), c6(socket(AF_INET6, SOCK_DGRAM, 0));
        const int want_pi = old ? IPV6_2292PKTINFO_ : IPV6_PKTINFO_, want_hl = old ? IPV6_2292HOPLIMIT_ : IPV6_HOPLIMIT_;
        EQ(set_int(s6, IPPROTO_IPV6_, old ? IPV6_2292PKTINFO_ : IPV6_RECVPKTINFO_, 1), 0);
        EQ(set_int(s6, IPPROTO_IPV6_, old ? IPV6_2292HOPLIMIT_ : IPV6_RECVHOPLIMIT_, 1), 0);
        if (!old) EQ(set_int(s6, IPPROTO_IPV6_, IPV6_RECVTCLASS_, 1), 0);
        const int hops = 9, tclass = 0x20;
        auto ctl = gcmsg(IPPROTO_IPV6_, want_hl, &hops, 4);
        auto tc = gcmsg(IPPROTO_IPV6_, IPV6_TCLASS_, &tclass, 4);
        ctl.insert(ctl.end(), tc.begin(), tc.end());   // several messages in one send
        EQ(send_guest(c6, ctl, &a6, sizeof a6), 1);
        r = recv_guest(s6, 256);
        EQ(r.n, 1); CHECK(!r.trunc);
        auto v = parse(r.ctl);
        const Cm* pi = find(v, IPPROTO_IPV6_, want_pi);
        CHECK(pi && pi->len == 32); EQ(as<uint8_t>(pi, 15), 1); EQ(as<uint32_t>(pi, 16), 1);
        const Cm* hl = find(v, IPPROTO_IPV6_, want_hl);
        CHECK(hl && hl->len == 16); EQ(as<int>(hl), 9);
        if (!old) EQ(as<int>(find(v, IPPROTO_IPV6_, IPV6_TCLASS_)), 0x20);
    }
    std::vector<uint8_t> out;
    int x = 0;
    auto id = [](int f) { return f; };
    auto unknown = gcmsg(IPPROTO_IPV6_, 99, &x, 4);
    EQ(ps::control_to_host(unknown.data(), unknown.size(), out, id), ENOPROTOOPT);
    unknown = gcmsg(IPPROTO_IP_, 99, &x, 4);
    EQ(ps::control_to_host(unknown.data(), unknown.size(), out, id), 0); CHECK(out.empty());
}

// ---- fuzz ----

static void fuzz(double seconds) {
    std::mt19937 rng(0x7141);
    auto pick = [&](std::initializer_list<uint32_t> l) { return *(l.begin() + rng() % l.size()); };
    auto fill = [&](uint8_t* p, size_t n) { for (size_t i = 0; i < n; i++) p[i] = (uint8_t)rng(); };
    const auto end = std::chrono::steady_clock::now() + std::chrono::duration<double>(seconds);
    long rounds = 0;
    const int failed = g_fail;
    while (std::chrono::steady_clock::now() < end && g_fail < failed + 20) {
        for (int i = 0; i < 500; i++, rounds++) {
            {   // control_to_host: exact-size heap input, so an over-read traps
                const size_t n = rng() % 8 == 0 ? rng() % 2200 : rng() % 128;
                uint8_t* in = new uint8_t[n];
                fill(in, n);
                for (size_t off = 0; off + 12 <= n;) {
                    cmsghdr_ h{};
                    h.cmsg_len = rng() % 4 ? (uint32_t)(12 + rng() % 40) : pick({0, 11, 12, 13, 15, 16, (uint32_t)(n - off), (uint32_t)rng()});
                    h.cmsg_level = (int)pick({(uint32_t)SOL_SOCKET_, 0, 41, 6});
                    h.cmsg_type = (int)pick({1, 2, 3, 19, 20, 26, 36, 46, 47, 0x1086, (uint32_t)rng()});
                    memcpy(in + off, &h, 12);
                    off += h.cmsg_len >= 12 && h.cmsg_len < 4096 ? (h.cmsg_len + 3) & ~3u : 4;
                }
                std::vector<uint8_t> out;
                int e = ps::control_to_host(n ? in : nullptr, n, out, [&](int fd) { return rng() % 8 ? (fd & 0xff) : -1; });
                CHECK(e == 0 || e == EINVAL || e == EBADF || e == ENOPROTOOPT);
                if (e) CHECK(out.empty());
                size_t off = 0;
                while (off + sizeof(cmsghdr) <= out.size()) {
                    cmsghdr h;
                    memcpy(&h, out.data() + off, sizeof h);
                    CHECK(h.cmsg_len >= CMSG_LEN(0) && h.cmsg_len <= out.size() - off);
                    if (h.cmsg_len < CMSG_LEN(0)) break;
                    off += CMSG_ALIGN(h.cmsg_len);
                }
                EQ(off, out.size());
                delete[] in;
            }
            {   // control_to_guest: a host buffer of random messages; every descriptor ends up somewhere
                std::vector<uint8_t> hv;
                size_t nfds = 0;
                bool rights_seen = false;
                for (int k = rng() % 4; k > 0; k--) {
                    cmsghdr h{};
                    h.cmsg_level = (int)pick({1, 0, 41, 7});
                    h.cmsg_type = (int)pick({1, 2, 8, 20, 29, 50, 52, 67, (uint32_t)rng() % 70});
                    const size_t dn = rng() % 40;
                    h.cmsg_len = CMSG_LEN(dn);
                    const size_t at = hv.size();
                    hv.resize(at + CMSG_SPACE(dn));
                    fill(hv.data() + at, CMSG_SPACE(dn));
                    memcpy(hv.data() + at, &h, sizeof h);
                    if (h.cmsg_level == SOL_SOCKET && h.cmsg_type == SCM_RIGHTS) { nfds += dn / 4; rights_seen = true; }
                }
                // sometimes damage a header (only when no descriptor count is checked)
                bool damaged = false;
                if (!rights_seen && !hv.empty() && rng() % 3 == 0) {
                    const size_t bad = pick({0, 1, 15, 16, 24, 0x7fffffff});
                    memcpy(hv.data(), &bad, sizeof bad);
                    hv.resize(hv.size() - rng() % std::min<size_t>(hv.size(), 17));
                    damaged = true;
                }
                uint8_t* hb = new uint8_t[hv.size()];
                if (!hv.empty()) memcpy(hb, hv.data(), hv.size());
                msghdr m{};
                m.msg_control = hv.empty() ? nullptr : hb;
                m.msg_controllen = hv.size();
                const size_t cap = rng() % 4 ? rng() % 96 : rng() % 400;
                uint8_t* gb = new uint8_t[cap];
                size_t given = 0;
                bool trunc = false;
                g_closed.clear();
                g_record_close = true;
                const size_t n = ps::control_to_guest_abi(m, gb, cap, [&](int fd) { given++; return rng() % 8 ? (fd & 0xffff) : -1; },
                                                          &trunc, rng() & 1);
                g_record_close = false;
                CHECK(n <= cap);
                if (!damaged) EQ(given + g_closed.size(), nfds);
                for (size_t off = 0; off + 12 <= n;) {
                    cmsghdr_ h;
                    memcpy(&h, gb + off, sizeof h);
                    CHECK(h.cmsg_len >= 12);
                    if (h.cmsg_len < 12) break;
                    if (h.cmsg_level == SOL_SOCKET_ && h.cmsg_type == SCM_RIGHTS_) CHECK(off + h.cmsg_len <= n);
                    else CHECK(off + h.cmsg_len <= n || trunc);
                    off += (h.cmsg_len + 3) & ~3u;
                }
                delete[] gb;
                delete[] hb;
            }
            {   // addresses, both ways
                const uint32_t n = rng() % 300;
                uint8_t* in = new uint8_t[n];
                fill(in, n);
                if (n > 1) in[1] = (uint8_t)pick({0, 1, 2, 30, 18, (uint32_t)rng()});
                if (n > 2 && in[1] == 1 && rng() % 2) for (uint32_t k = 2; k < n; k++) if (!in[k]) in[k] = 'a';
                sockaddr_storage h;
                socklen_t hl = 0;
                const uint32_t cap = rng() % 130;
                uint8_t* out = new uint8_t[cap];
                if (ps::addr_to_host(in, n, &h, &hl)) {
                    CHECK(hl <= sizeof h);
                    const uint32_t full = ps::addr_to_guest((sockaddr*)&h, hl, out, cap);
                    CHECK(full <= 111);
                }
                // any host bytes, exact size
                const socklen_t rn = rng() % 120;
                uint8_t* raw = new uint8_t[rn];
                fill(raw, rn);
                if (rn >= 2) { const uint16_t f = (uint16_t)pick({0, 1, 2, 10, 16, (uint32_t)rng()}); memcpy(raw, &f, 2); }
                CHECK(ps::addr_to_guest((sockaddr*)raw, rn, out, cap) <= 111);
                delete[] raw;
                delete[] out;
                delete[] in;
            }
            {   // option values
                const int level = (int)pick({(uint32_t)SOL_SOCKET_, 0, 6, 41});
                const int name = (int)(rng() % 2 ? rng() % 0x480 : 0x1000 + rng() % 0x120);
                const ps::OptCtx ctx{(rng() & 1) != 0, (int)pick({1, 2, 30})};
                const uint32_t n = rng() % 80;
                uint8_t* in = new uint8_t[n];
                fill(in, n);
                ps::HostOpt h;
                const int e = ps::opt_set_to_host(level, name, in, n, ctx, &h);
                if (!e) CHECK(h.len <= sizeof h.val);
                const uint32_t cap = rng() % 90;
                uint8_t* out = new uint8_t[cap];
                uint32_t got = 0;
                if (!ps::opt_value_to_guest(level, name, in, n, ctx, out, cap, &got)) CHECK(got <= cap);
                delete[] out;
                delete[] in;
            }
        }
    }
    printf("fuzz: %ld rounds in %.0f s\n", rounds, seconds);
}
#endif

int main(int argc, char** argv) {
    setvbuf(stdout, nullptr, _IONBF, 0);
    test_numbers();
    test_addr_pure();
    test_control_refused();
#ifdef __APPLE__
    (void)argc; (void)argv;
    test_apple_control_to_guest();
    test_apple_options();
#else
    alarm(120);
    test_option_table();
    test_options_live();
    for (bool v6 : {false, true})
        for (bool stream : {false, true}) roundtrip_inet(v6, stream);
    for (bool stream : {false, true}) { roundtrip_unix(stream); test_rights(stream); }
    test_credentials();
    test_ip_control();
    const double secs = argc > 1 ? atof(argv[1]) : 20;
    if (secs > 0) fuzz(secs);
#endif
    printf("sock_abi_test: %d checks, %d failed\n", g_checks, g_fail);
    return g_fail != 0;
}
