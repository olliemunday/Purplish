// Darwin guest <-> Linux/Android host socket ABI (plat/sock_abi.h).
// Everything here is a whitelist: an unknown guest number never reaches the host (guest AF 17 is
// AF_ROUTE, host 17 is AF_PACKET). "xnu:" comments come from reading xnu-2782.1.97, not from probes.
//
// Interface indexes: the guest sees lo0 = 1 and en0 = 2 (kern/bsd_net.cpp). Host loopback is 1 too; any
// other guest index is sent as 0 (the default route) and any other host index is reported as en0.
#include "plat/sock_abi.h"

#include <linux/filter.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <sys/ioctl.h>
#include <sys/time.h>
#include <sys/un.h>
#include <unistd.h>
#include <linux/sockios.h>

#include <algorithm>
#include <cerrno>
#include <cstring>

#include "kern/guest_abi.h"
#include "plat/errno_map.h"

#ifndef IP_RECVORIGDSTADDR
#define IP_RECVORIGDSTADDR 20
#endif
#ifndef IP_ORIGDSTADDR
#define IP_ORIGDSTADDR IP_RECVORIGDSTADDR
#endif
#ifndef IPV6_2292PKTINFO
#define IPV6_2292PKTINFO 2
#endif
#ifndef IPV6_2292HOPLIMIT
#define IPV6_2292HOPLIMIT 8
#endif

namespace plat::sock {
bool local_only(int hfd) {
    const uint32_t net = (uint32_t)SKF_NET_OFF;
    sock_filter f[] = {
        BPF_STMT(BPF_LD | BPF_B | BPF_ABS, net),            // IP version
        BPF_STMT(BPF_ALU | BPF_RSH | BPF_K, 4),
        BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, 6, 2, 0),
        BPF_STMT(BPF_LD | BPF_B | BPF_ABS, net + 12),       // IPv4 source: 127.x.x.x
        BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, 127, 8, 9),
        BPF_STMT(BPF_LD | BPF_W | BPF_ABS, net + 8),        // IPv6 source: ::1
        BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, 0, 0, 7),
        BPF_STMT(BPF_LD | BPF_W | BPF_ABS, net + 12),
        BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, 0, 0, 5),
        BPF_STMT(BPF_LD | BPF_W | BPF_ABS, net + 16),
        BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, 0, 0, 3),
        BPF_STMT(BPF_LD | BPF_W | BPF_ABS, net + 20),
        BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, 1, 0, 1),
        BPF_STMT(BPF_RET | BPF_K, 0xffffffff),
        BPF_STMT(BPF_RET | BPF_K, 0),
    };
    const sock_fprog p{(unsigned short)(sizeof f / sizeof f[0]), f};
    if (setsockopt(hfd, SOL_SOCKET, SO_ATTACH_FILTER, &p, sizeof p) == 0) return true;
    // No filters here (some containers): only what arrives over the loopback device. Linux 5.7+ without privileges.
    return setsockopt(hfd, SOL_SOCKET, SO_BINDTODEVICE, "lo", 3) == 0;
}

namespace {

using namespace kern::gabi;

constexpr int kTfNodelay = 4, kTfNopush = 0x1000;   // xnu tcp_var.h: getsockopt returns the flag bit
constexpr int kLingerHz = 100;                      // SO_LINGER counts ticks, SO_LINGER_SEC seconds

constexpr uint32_t align4(uint32_t n) { return (n + 3) & ~3u; }

uint32_t ifindex_to_host(uint32_t guest) { return guest == 1 ? 1 : 0; }
uint32_t ifindex_to_guest(uint32_t host) { return host <= 1 ? host : 2; }

// ---- options ----

enum class Kind : uint8_t {
    Int,          // same int both ways
    SockFlag,     // SOL_SOCKET boolean: xnu reads back so_options & name, i.e. the option number
    NodelayFlag, NopushFlag,
    LingerTicks, LingerSec,
    Timeval,
    Error,        // SO_ERROR: host errno -> Darwin
    Type,         // SO_TYPE: read only
    BufSize,      // Linux reads back twice what was set
    Bytes,        // same layout: ip_options, in_addr
    CharOrInt,    // IP_MULTICAST_TTL / LOOP: u_char or int
    Mreq, Mreq6, IfIndex, PktInfo6,
    Nread, Nwrite,
    PeerCred, PeerPid,
    Ignore        // no host equivalent, harmless to accept; reads back 0
};

struct Opt { int glevel, gname, hlevel, hname; Kind kind; };

constexpr Opt kOpts[] = {
    {SOL_SOCKET_, SO_DEBUG_, 0, 0, Kind::Ignore},   // Linux needs CAP_NET_ADMIN
    {SOL_SOCKET_, SO_REUSEADDR_, SOL_SOCKET, SO_REUSEADDR, Kind::SockFlag},
    {SOL_SOCKET_, SO_KEEPALIVE_, SOL_SOCKET, SO_KEEPALIVE, Kind::SockFlag},
    {SOL_SOCKET_, SO_DONTROUTE_, SOL_SOCKET, SO_DONTROUTE, Kind::SockFlag},
    {SOL_SOCKET_, SO_BROADCAST_, SOL_SOCKET, SO_BROADCAST, Kind::SockFlag},
    {SOL_SOCKET_, SO_USELOOPBACK_, 0, 0, Kind::Ignore},
    {SOL_SOCKET_, SO_LINGER_, SOL_SOCKET, SO_LINGER, Kind::LingerTicks},
    {SOL_SOCKET_, SO_LINGER_SEC_, SOL_SOCKET, SO_LINGER, Kind::LingerSec},
    {SOL_SOCKET_, SO_OOBINLINE_, SOL_SOCKET, SO_OOBINLINE, Kind::SockFlag},
    {SOL_SOCKET_, SO_REUSEPORT_, SOL_SOCKET, SO_REUSEPORT, Kind::SockFlag},
    {SOL_SOCKET_, SO_TIMESTAMP_, SOL_SOCKET, SO_TIMESTAMP, Kind::SockFlag},
    {SOL_SOCKET_, SO_TIMESTAMP_MONOTONIC_, 0, 0, Kind::Ignore},   // no such control message will arrive
    {SOL_SOCKET_, SO_DONTTRUNC_, 0, 0, Kind::Ignore},
    {SOL_SOCKET_, SO_WANTMORE_, 0, 0, Kind::Ignore},
    {SOL_SOCKET_, SO_WANTOOBFLAG_, 0, 0, Kind::Ignore},
    {SOL_SOCKET_, SO_NOWAKEFROMSLEEP_, 0, 0, Kind::Ignore},   // iOS 9 lockdownd drops a connection that refuses it
    {SOL_SOCKET_, SO_SNDBUF_, SOL_SOCKET, SO_SNDBUF, Kind::BufSize},
    {SOL_SOCKET_, SO_RCVBUF_, SOL_SOCKET, SO_RCVBUF, Kind::BufSize},
    {SOL_SOCKET_, SO_SNDLOWAT_, 0, 0, Kind::Ignore},   // not settable on Linux
    {SOL_SOCKET_, SO_RCVLOWAT_, SOL_SOCKET, SO_RCVLOWAT, Kind::Int},
    {SOL_SOCKET_, SO_SNDTIMEO_, SOL_SOCKET, SO_SNDTIMEO, Kind::Timeval},
    {SOL_SOCKET_, SO_RCVTIMEO_, SOL_SOCKET, SO_RCVTIMEO, Kind::Timeval},
    {SOL_SOCKET_, SO_ERROR_, SOL_SOCKET, SO_ERROR, Kind::Error},
    {SOL_SOCKET_, SO_TYPE_, SOL_SOCKET, SO_TYPE, Kind::Type},   // SOCK_* values are equal
    {SOL_SOCKET_, SO_NREAD_, 0, 0, Kind::Nread},
    {SOL_SOCKET_, SO_NWRITE_, 0, 0, Kind::Nwrite},
    {SOL_SOCKET_, SO_NOSIGPIPE_, 0, 0, Kind::Ignore},   // the caller sends with MSG_NOSIGNAL
    {SOL_SOCKET_, SO_NOADDRERR_, 0, 0, Kind::Ignore},
    {SOL_SOCKET_, SO_REUSESHAREUID_, 0, 0, Kind::Ignore},
    {SOL_SOCKET_, SO_NOTIFYCONFLICT_, 0, 0, Kind::Ignore},
    {SOL_SOCKET_, SO_RANDOMPORT_, 0, 0, Kind::Ignore},
    {SOL_SOCKET_, SO_NP_EXTENSIONS_, 0, 0, Kind::Ignore},
    {SOL_SOCKET_, SO_NET_SERVICE_TYPE_, 0, 0, Kind::Ignore},

    {IPPROTO_IP_, IP_OPTIONS_, IPPROTO_IP, IP_OPTIONS, Kind::Bytes},
    {IPPROTO_IP_, IP_HDRINCL_, IPPROTO_IP, IP_HDRINCL, Kind::Int},
    {IPPROTO_IP_, IP_TOS_, IPPROTO_IP, IP_TOS, Kind::Int},
    {IPPROTO_IP_, IP_TTL_, IPPROTO_IP, IP_TTL, Kind::Int},
    {IPPROTO_IP_, IP_RECVOPTS_, IPPROTO_IP, IP_RECVOPTS, Kind::Int},
    // Not IP_PKTINFO: a guest may ask for both, and each has to come back as itself.
    {IPPROTO_IP_, IP_RECVDSTADDR_, IPPROTO_IP, IP_RECVORIGDSTADDR, Kind::Int},
    {IPPROTO_IP_, IP_MULTICAST_IF_, IPPROTO_IP, IP_MULTICAST_IF, Kind::Bytes},   // struct in_addr
    {IPPROTO_IP_, IP_MULTICAST_TTL_, IPPROTO_IP, IP_MULTICAST_TTL, Kind::CharOrInt},
    {IPPROTO_IP_, IP_MULTICAST_LOOP_, IPPROTO_IP, IP_MULTICAST_LOOP, Kind::CharOrInt},
    {IPPROTO_IP_, IP_ADD_MEMBERSHIP_, IPPROTO_IP, IP_ADD_MEMBERSHIP, Kind::Mreq},
    {IPPROTO_IP_, IP_DROP_MEMBERSHIP_, IPPROTO_IP, IP_DROP_MEMBERSHIP, Kind::Mreq},
    {IPPROTO_IP_, IP_PORTRANGE_, 0, 0, Kind::Ignore},
    {IPPROTO_IP_, IP_BOUND_IF_, 0, 0, Kind::Ignore},   // the caller keeps the guest's interface choice
    // No sockaddr_dl source on Linux. Accepted (mDNSResponder gives up on a socket if it fails).
    {IPPROTO_IP_, IP_RECVIF_, 0, 0, Kind::Ignore},
    {IPPROTO_IP_, IP_RECVTTL_, IPPROTO_IP, IP_RECVTTL, Kind::Int},
    {IPPROTO_IP_, IP_PKTINFO_, IPPROTO_IP, IP_PKTINFO, Kind::Int},

    {IPPROTO_IPV6_, IPV6_UNICAST_HOPS_, IPPROTO_IPV6, IPV6_UNICAST_HOPS, Kind::Int},
    {IPPROTO_IPV6_, IPV6_MULTICAST_IF_, IPPROTO_IPV6, IPV6_MULTICAST_IF, Kind::IfIndex},
    {IPPROTO_IPV6_, IPV6_MULTICAST_HOPS_, IPPROTO_IPV6, IPV6_MULTICAST_HOPS, Kind::Int},
    {IPPROTO_IPV6_, IPV6_MULTICAST_LOOP_, IPPROTO_IPV6, IPV6_MULTICAST_LOOP, Kind::Int},
    {IPPROTO_IPV6_, IPV6_JOIN_GROUP_, IPPROTO_IPV6, IPV6_ADD_MEMBERSHIP, Kind::Mreq6},
    {IPPROTO_IPV6_, IPV6_LEAVE_GROUP_, IPPROTO_IPV6, IPV6_DROP_MEMBERSHIP, Kind::Mreq6},
    {IPPROTO_IPV6_, IPV6_V6ONLY_, IPPROTO_IPV6, IPV6_V6ONLY, Kind::Int},
    {IPPROTO_IPV6_, IPV6_RECVTCLASS_, IPPROTO_IPV6, IPV6_RECVTCLASS, Kind::Int},
    {IPPROTO_IPV6_, IPV6_TCLASS_, IPPROTO_IPV6, IPV6_TCLASS, Kind::Int},
    {IPPROTO_IPV6_, IPV6_RECVHOPLIMIT_, IPPROTO_IPV6, IPV6_RECVHOPLIMIT, Kind::Int},
    {IPPROTO_IPV6_, IPV6_HOPLIMIT_, IPPROTO_IPV6, IPV6_HOPLIMIT, Kind::Int},
    {IPPROTO_IPV6_, IPV6_RECVPKTINFO_, IPPROTO_IPV6, IPV6_RECVPKTINFO, Kind::Int},
    {IPPROTO_IPV6_, IPV6_PKTINFO_, IPPROTO_IPV6, IPV6_PKTINFO, Kind::PktInfo6},
    {IPPROTO_IPV6_, IPV6_2292PKTINFO_, IPPROTO_IPV6, IPV6_2292PKTINFO, Kind::Int},
    {IPPROTO_IPV6_, IPV6_2292HOPLIMIT_, IPPROTO_IPV6, IPV6_2292HOPLIMIT, Kind::Int},
    {IPPROTO_IPV6_, IPV6_BOUND_IF_, 0, 0, Kind::Ignore},

    {IPPROTO_TCP_, TCP_NODELAY_, IPPROTO_TCP, TCP_NODELAY, Kind::NodelayFlag},
    {IPPROTO_TCP_, TCP_MAXSEG_, IPPROTO_TCP, TCP_MAXSEG, Kind::Int},
    {IPPROTO_TCP_, TCP_NOPUSH_, IPPROTO_TCP, TCP_CORK, Kind::NopushFlag},
    {IPPROTO_TCP_, TCP_NOOPT_, 0, 0, Kind::Ignore},
    {IPPROTO_TCP_, TCP_KEEPALIVE_, IPPROTO_TCP, TCP_KEEPIDLE, Kind::Int},   // both in seconds
    {IPPROTO_TCP_, TCP_CONNECTIONTIMEOUT_, 0, 0, Kind::Ignore},   // TCP_USER_TIMEOUT is a different timer
    {IPPROTO_TCP_, TCP_KEEPINTVL_, IPPROTO_TCP, TCP_KEEPINTVL, Kind::Int},
    {IPPROTO_TCP_, TCP_KEEPCNT_, IPPROTO_TCP, TCP_KEEPCNT, Kind::Int},
    {IPPROTO_TCP_, TCP_FASTOPEN_, 0, 0, Kind::Ignore},   // the Linux value is a queue length
    // TCP_INFO: struct tcp_info differs entirely; no translation.
};

// SOL_LOCAL has the number of IPPROTO_IP: only the socket's domain tells them apart.
constexpr Opt kLocalOpts[] = {
    {SOL_LOCAL_, LOCAL_PEERCRED_, SOL_SOCKET, SO_PEERCRED, Kind::PeerCred},
    {SOL_LOCAL_, LOCAL_PEERPID_, SOL_SOCKET, SO_PEERCRED, Kind::PeerPid},
};

const Opt* find_opt(int glevel, int gname, const OptCtx& ctx) {
    if (ctx.domain == AF_UNIX_ && glevel == SOL_LOCAL_) {
        for (const Opt& o : kLocalOpts)
            if (o.gname == gname) return &o;
        return nullptr;
    }
    for (const Opt& o : kOpts)
        if (o.glevel == glevel && o.gname == gname) return &o;
    return nullptr;
}

template <class T> void put(HostOpt* out, const T& v) {
    static_assert(sizeof(T) <= sizeof out->val);
    memcpy(out->val, &v, sizeof v);
    out->len = sizeof v;
}

// ifindex sits after the in6_addr in both struct ipv6_mreq and struct in6_pktinfo.
void map_index_at(uint8_t* p, uint32_t (*map)(uint32_t)) {
    uint32_t ix;
    memcpy(&ix, p, 4);
    ix = map(ix);
    memcpy(p, &ix, 4);
}

// ---- control messages ----

void host_cmsg(std::vector<uint8_t>& out, int level, int type, const void* data, size_t n) {
    cmsghdr h{};
    h.cmsg_len = CMSG_LEN(n);
    h.cmsg_level = level;
    h.cmsg_type = type;
    const size_t at = out.size();
    out.resize(at + CMSG_SPACE(n), 0);
    memcpy(out.data() + at, &h, sizeof h);
    if (n) memcpy(out.data() + at + CMSG_LEN(0), data, n);
}

constexpr size_t kGuestDataMax = 20;   // the largest translated payload: in6_pktinfo

// One non-descriptor host message in guest terms: level, type, and at most kGuestDataMax bytes.
// False: the guest has no such message.
bool cmsg_to_guest(int level, int type, const uint8_t* data, size_t n, bool is64, cmsghdr_* h, uint8_t* out, size_t* outn) {
    auto emit = [&](int glevel, int gtype, const void* v, size_t size) {
        h->cmsg_level = glevel;
        h->cmsg_type = gtype;
        memcpy(out, v, size);
        *outn = size;
        return true;
    };
    auto same = [&](int glevel, int gtype, size_t size) { return n >= size && emit(glevel, gtype, data, size); };
    if (level == SOL_SOCKET && type == SCM_TIMESTAMP) {
        timeval tv;
        if (n < sizeof tv) return false;
        memcpy(&tv, data, sizeof tv);
        if (is64) {
            timeval64_ g{(int64_t)tv.tv_sec, (int32_t)tv.tv_usec, 0};
            return emit(SOL_SOCKET_, SCM_TIMESTAMP_, &g, sizeof g);
        }
        timeval32_ g{(int32_t)tv.tv_sec, (int32_t)tv.tv_usec};
        return emit(SOL_SOCKET_, SCM_TIMESTAMP_, &g, sizeof g);
    }
    if (level == IPPROTO_IP) {
        if (type == IP_ORIGDSTADDR) {
            sockaddr_in sin;
            if (n < sizeof sin) return false;
            memcpy(&sin, data, sizeof sin);
            return emit(IPPROTO_IP_, IP_RECVDSTADDR_, &sin.sin_addr, 4);
        }
        if (type == IP_PKTINFO) {
            if (!same(IPPROTO_IP_, IP_PKTINFO_, sizeof(in_pktinfo))) return false;
            map_index_at(out, ifindex_to_guest);
            return true;
        }
        if (type == IP_TTL) {   // Linux: an int. xnu: one byte, typed with the option's number.
            int ttl;
            if (n < sizeof ttl) return false;
            memcpy(&ttl, data, sizeof ttl);
            const uint8_t b = (uint8_t)ttl;
            return emit(IPPROTO_IP_, IP_RECVTTL_, &b, 1);
        }
        return false;
    }
    if (level == IPPROTO_IPV6) {
        if (type == IPV6_PKTINFO || type == IPV6_2292PKTINFO) {
            if (!same(IPPROTO_IPV6_, type == IPV6_PKTINFO ? IPV6_PKTINFO_ : IPV6_2292PKTINFO_, sizeof(in6_pktinfo))) return false;
            map_index_at(out + 16, ifindex_to_guest);
            return true;
        }
        if (type == IPV6_HOPLIMIT) return same(IPPROTO_IPV6_, IPV6_HOPLIMIT_, 4);
        if (type == IPV6_2292HOPLIMIT) return same(IPPROTO_IPV6_, IPV6_2292HOPLIMIT_, 4);
        if (type == IPV6_TCLASS) return same(IPPROTO_IPV6_, IPV6_TCLASS_, 4);
    }
    return false;
}

// One guest control message appended to `out` in host form, or dropped. 0 or errno.
int cmsg_to_host(const cmsghdr_& h, const uint8_t* data, size_t n, std::vector<uint8_t>& out, const FdMap& fd_to_host) {
    if (h.cmsg_level == SOL_SOCKET_) {
        if (h.cmsg_type == SO_TRAFFIC_CLASS_) return 0;   // a hint
        if (h.cmsg_type != SCM_RIGHTS_) return EINVAL;   // SCM_CREDS and friends: xnu refuses them on AF_UNIX
        std::vector<int> fds(n / 4);
        if (!fds.empty()) memcpy(fds.data(), data, n);
        for (int& fd : fds)
            if ((fd = fd_to_host(fd)) < 0) return EBADF;
        host_cmsg(out, SOL_SOCKET, SCM_RIGHTS, fds.data(), n);
    } else if (h.cmsg_level == IPPROTO_IP_) {
        if (h.cmsg_type != IP_PKTINFO_) return 0;   // xnu udp_output skips every other IP level message
        in_pktinfo p;
        if (n != sizeof p) return EINVAL;
        memcpy(&p, data, sizeof p);
        p.ipi_ifindex = (int)ifindex_to_host((uint32_t)p.ipi_ifindex);
        host_cmsg(out, IPPROTO_IP, IP_PKTINFO, &p, sizeof p);
    } else if (h.cmsg_level == IPPROTO_IPV6_) {
        if (h.cmsg_type == IPV6_PKTINFO_ || h.cmsg_type == IPV6_2292PKTINFO_) {
            in6_pktinfo p;
            if (n != sizeof p) return EINVAL;
            memcpy(&p, data, sizeof p);
            p.ipi6_ifindex = ifindex_to_host(p.ipi6_ifindex);
            host_cmsg(out, IPPROTO_IPV6, IPV6_PKTINFO, &p, sizeof p);
        } else if (h.cmsg_type == IPV6_HOPLIMIT_ || h.cmsg_type == IPV6_2292HOPLIMIT_ || h.cmsg_type == IPV6_TCLASS_) {
            if (n != 4) return EINVAL;
            host_cmsg(out, IPPROTO_IPV6, h.cmsg_type == IPV6_TCLASS_ ? IPV6_TCLASS : IPV6_HOPLIMIT, data, 4);
        } else {
            return ENOPROTOOPT;   // xnu ip6_setpktopt
        }
    }
    return 0;   // other levels are dropped
}

}  // namespace

// ---- families, flags, poll ----

int family_to_host(int guest) {
    switch (guest) {
    case AF_UNSPEC_: return AF_UNSPEC;
    case AF_UNIX_: return AF_UNIX;
    case AF_INET_: return AF_INET;
    case AF_INET6_: return AF_INET6;
    default: return -1;
    }
}

int family_to_guest(int host) {
    switch (host) {
    case AF_UNSPEC: return AF_UNSPEC_;
    case AF_UNIX: return AF_UNIX_;
    case AF_INET: return AF_INET_;
    case AF_INET6: return AF_INET6_;
    default: return -1;
    }
}

bool sockopt_to_host(int glevel, int gname, int* hlevel, int* hname) {
    const Opt* o = find_opt(glevel, gname, OptCtx{});
    if (!o || o->kind == Kind::Ignore || o->kind == Kind::Nread || o->kind == Kind::Nwrite) return false;
    *hlevel = o->hlevel;
    *hname = o->hname;
    return true;
}

namespace {
struct Flag { int guest, host; };
constexpr Flag kMsgFlags[] = {
    {MSG_OOB_, MSG_OOB},         {MSG_PEEK_, MSG_PEEK},         {MSG_DONTROUTE_, MSG_DONTROUTE},
    {MSG_EOR_, MSG_EOR},         {MSG_TRUNC_, MSG_TRUNC},       {MSG_CTRUNC_, MSG_CTRUNC},
    {MSG_WAITALL_, MSG_WAITALL}, {MSG_DONTWAIT_, MSG_DONTWAIT}, {MSG_NOSIGNAL_, MSG_NOSIGNAL},
};
struct PollBit { short guest, host; };
constexpr PollBit kPoll[] = {
    {POLLIN_, POLLIN},   {POLLPRI_, POLLPRI},   {POLLOUT_, POLLOUT},       {POLLERR_, POLLERR},
    {POLLHUP_, POLLHUP}, {POLLNVAL_, POLLNVAL}, {POLLRDNORM_, POLLRDNORM}, {POLLRDBAND_, POLLRDBAND},
    {POLLWRBAND_, POLLWRBAND},
};
}  // namespace

int msg_flags_to_host(int guest, int* unsupported) {
    int host = 0, left = guest;
    for (const Flag& f : kMsgFlags) {
        // MSG_TRUNC and MSG_CTRUNC are results. As an input, Linux MSG_TRUNC changes what recv returns.
        if (f.guest == MSG_TRUNC_ || f.guest == MSG_CTRUNC_) continue;
        if (guest & f.guest) { host |= f.host; left &= ~f.guest; }
    }
    if (unsupported) *unsupported = left;
    return host;
}

int msg_flags_to_guest(int host) {
    int guest = 0;
    for (const Flag& f : kMsgFlags)
        if (host & f.host) guest |= f.guest;
    return guest;
}

// Guest POLLWRNORM is POLLOUT's bit. Guest 0x100 is POLLWRBAND, which on Linux is 0x200 (0x100 there is
// POLLWRNORM). Darwin's vnode bits (POLLEXTEND ...) and Linux's POLLRDHUP have no partner and are dropped.
short poll_to_host(short guest) {
    short host = 0;
    for (const PollBit& p : kPoll)
        if (guest & p.guest) host |= p.host;
    return host;
}

short poll_to_guest(short host) {
    short guest = 0;
    for (const PollBit& p : kPoll)
        if (host & p.host) guest |= p.guest;
    if (host & POLLWRNORM) guest |= POLLOUT_;
    return guest;
}

// ---- addresses ----

bool addr_to_host(const void* guest, uint32_t glen, sockaddr_storage* out, socklen_t* outlen) {
    // xnu getsockaddr: the length argument rules, the guest's sa_len is overwritten with it.
    if (glen > (uint32_t)SOCK_MAXADDRLEN_) { errno = ENAMETOOLONG; return false; }
    if (!guest || glen < 2) { errno = EINVAL; return false; }
    const uint8_t* g = (const uint8_t*)guest;
    memset(out, 0, sizeof *out);
    switch (g[1]) {
    case AF_UNSPEC_: {   // connect(AF_UNSPEC) dissolves an association; the bytes behind stay for the caller
        const size_t n = std::min<size_t>(glen, sizeof *out);
        memcpy(out, g, n);
        out->ss_family = AF_UNSPEC;
        *outlen = (socklen_t)n;
        return true;
    }
    case AF_UNIX_: {
        sockaddr_un& u = (sockaddr_un&)*out;
        const size_t avail = glen - 2;
        const size_t n = strnlen((const char*)g + 2, avail);
        // Never let an empty name through: Linux would autobind (length 2) or use its abstract space.
        if (!avail) { errno = EINVAL; return false; }
        if (!n) { errno = ENOENT; return false; }
        if (n > sizeof u.sun_path) { errno = ENAMETOOLONG; return false; }
        u.sun_family = AF_UNIX;
        memcpy(u.sun_path, g + 2, n);
        *outlen = (socklen_t)(offsetof(sockaddr_un, sun_path) + n + (n < sizeof u.sun_path ? 1 : 0));
        return true;
    }
    case AF_INET_: {
        if (glen != sizeof(sockaddr_in_)) { errno = EINVAL; return false; }   // xnu in_pcbbind / connect
        sockaddr_in_ gs;
        memcpy(&gs, g, sizeof gs);
        sockaddr_in& h = (sockaddr_in&)*out;
        h.sin_family = AF_INET;
        h.sin_port = gs.sin_port;
        memcpy(&h.sin_addr, &gs.sin_addr, 4);
        *outlen = sizeof h;
        return true;
    }
    case AF_INET6_: {
        if (glen != sizeof(sockaddr_in6_)) { errno = EINVAL; return false; }
        sockaddr_in6_ gs;
        memcpy(&gs, g, sizeof gs);
        sockaddr_in6& h = (sockaddr_in6&)*out;
        h.sin6_family = AF_INET6;
        h.sin6_port = gs.sin6_port;
        h.sin6_flowinfo = gs.sin6_flowinfo;
        memcpy(&h.sin6_addr, gs.sin6_addr, 16);
        h.sin6_scope_id = gs.sin6_scope_id;   // a guest interface index: the caller's policy
        *outlen = sizeof h;
        return true;
    }
    default: errno = EAFNOSUPPORT; return false;
    }
}

uint32_t addr_to_guest(const sockaddr* host, socklen_t hlen, void* guest, uint32_t cap) {
    if (!host || hlen < sizeof(sa_family_t)) return 0;   // recvmsg on a stream socket: no address
    sa_family_t fam;
    memcpy(&fam, host, sizeof fam);
    uint8_t g[2 + sizeof(sockaddr_un::sun_path) + 1] = {};
    uint32_t len = 0;
    switch (fam) {
    case AF_UNIX: {
        const size_t off = offsetof(sockaddr_un, sun_path);
        const char* path = (const char*)host + off;
        const size_t avail = hlen > off ? std::min<size_t>(hlen - off, sizeof(sockaddr_un::sun_path)) : 0;
        const size_t n = strnlen(path, avail);
        if (!n) {
            len = sizeof(sockaddr_);   // unnamed: xnu returns sun_noname, 16 bytes
        } else {
            memcpy(g + 2, path, n);
            len = (uint32_t)(2 + n + (n < sizeof(sockaddr_un::sun_path) ? 1 : 0));
        }
        g[1] = AF_UNIX_;
        break;
    }
    case AF_INET: {
        sockaddr_in h{};
        memcpy(&h, host, std::min<size_t>(hlen, sizeof h));
        sockaddr_in_ gs{};
        gs.sin_family = AF_INET_;
        gs.sin_port = h.sin_port;
        memcpy(&gs.sin_addr, &h.sin_addr, 4);
        memcpy(g, &gs, len = sizeof gs);
        break;
    }
    case AF_INET6: {
        sockaddr_in6 h{};
        memcpy(&h, host, std::min<size_t>(hlen, sizeof h));
        sockaddr_in6_ gs{};
        gs.sin6_family = AF_INET6_;
        gs.sin6_port = h.sin6_port;
        gs.sin6_flowinfo = h.sin6_flowinfo;
        memcpy(gs.sin6_addr, &h.sin6_addr, 16);
        gs.sin6_scope_id = h.sin6_scope_id;
        memcpy(g, &gs, len = sizeof gs);
        break;
    }
    default: return 0;
    }
    g[0] = (uint8_t)len;
    if (guest && cap) memcpy(guest, g, std::min(cap, len));
    return len;
}

// ---- option values ----

int opt_set_to_host(int glevel, int gname, const void* gval, uint32_t glen, const OptCtx& ctx, HostOpt* out) {
    const Opt* o = find_opt(glevel, gname, ctx);
    if (!o) return ENOPROTOOPT;
    if (o->kind == Kind::Ignore) return kOptIgnore;
    if (glen && !gval) return EFAULT;
    out->level = o->hlevel;
    out->name = o->hname;
    out->len = 0;
    int v = 0;
    if (glen >= 4) memcpy(&v, gval, 4);
    switch (o->kind) {
    case Kind::Int: case Kind::SockFlag: case Kind::NodelayFlag: case Kind::NopushFlag: case Kind::BufSize:
        if (glen < 4) return EINVAL;
        put(out, v);
        return 0;
    case Kind::IfIndex:
        if (glen < 4) return EINVAL;
        put(out, ifindex_to_host((uint32_t)v));
        return 0;
    case Kind::LingerTicks: case Kind::LingerSec: {
        linger_ g;
        if (glen < sizeof g) return EINVAL;
        memcpy(&g, gval, sizeof g);
        // Round ticks up: a short linger that became 0 would turn close() into a reset.
        int sec = std::max(g.l_linger, 0);
        if (o->kind == Kind::LingerTicks) sec = sec / kLingerHz + (sec % kLingerHz != 0);
        put(out, linger{g.l_onoff != 0, sec});
        return 0;
    }
    case Kind::Timeval: {
        if (glen < (ctx.is64 ? sizeof(timeval64_) : sizeof(timeval32_))) return EINVAL;
        int64_t sec;
        int32_t usec;
        if (ctx.is64) {
            memcpy(&sec, gval, 8);
            memcpy(&usec, (const uint8_t*)gval + 8, 4);
        } else {
            timeval32_ g;
            memcpy(&g, gval, sizeof g);
            sec = g.tv_sec;
            usec = g.tv_usec;
        }
        if (sec < 0 || usec < 0 || usec >= 1000000) return EDOM;   // xnu sooptcopyin_timeval
        timeval tv{};
        tv.tv_sec = (decltype(tv.tv_sec))sec;
        tv.tv_usec = usec;
        put(out, tv);
        return 0;
    }
    case Kind::Bytes:
        if (glen > sizeof out->val) return EINVAL;
        if (glen) memcpy(out->val, gval, glen);
        out->len = glen;
        return 0;
    case Kind::CharOrInt:
        if (glen != 1 && glen < 4) return EINVAL;
        out->len = glen == 1 ? 1 : 4;
        memcpy(out->val, gval, out->len);
        return 0;
    case Kind::Mreq:
        if (glen < sizeof(ip_mreq)) return EINVAL;
        out->len = sizeof(ip_mreq);
        memcpy(out->val, gval, out->len);
        return 0;
    case Kind::Mreq6: case Kind::PktInfo6:
        static_assert(sizeof(ipv6_mreq) == 20 && sizeof(in6_pktinfo) == 20);
        if (glen < 20) return EINVAL;
        out->len = 20;
        memcpy(out->val, gval, 20);
        map_index_at(out->val + 16, ifindex_to_host);
        return 0;
    default: return ENOPROTOOPT;   // read only: SO_ERROR, SO_TYPE, SO_NREAD, peer credentials
    }
}

int opt_get_query(int glevel, int gname, const OptCtx& ctx, OptQuery* q) {
    const Opt* o = find_opt(glevel, gname, ctx);
    if (!o) return ENOPROTOOPT;
    *q = OptQuery{o->hlevel, o->hname, sizeof(int), 0};
    switch (o->kind) {
    case Kind::Ignore: return kOptIgnore;
    case Kind::Nread: q->ioctl = FIONREAD; break;    // Linux datagram sockets: the next datagram, xnu: all queued
    case Kind::Nwrite: q->ioctl = SIOCOUTQ; break;
    case Kind::LingerTicks: case Kind::LingerSec: q->len = sizeof(linger); break;
    case Kind::Timeval: q->len = sizeof(timeval); break;
    case Kind::Mreq6: case Kind::Mreq: return ENOPROTOOPT;   // set only
    case Kind::Bytes: q->len = sizeof(HostOpt::val); break;
    case Kind::PktInfo6: q->len = sizeof(in6_pktinfo); break;
    case Kind::PeerCred: case Kind::PeerPid: q->len = sizeof(ucred); break;
    default: break;
    }
    return 0;
}

int opt_value_to_guest(int glevel, int gname, const void* hval, socklen_t hlen, const OptCtx& ctx, void* gval, uint32_t cap,
                       uint32_t* glen) {
    const Opt* o = find_opt(glevel, gname, ctx);
    if (!o) return ENOPROTOOPT;
    static_assert(sizeof(xucred_) == 76 && sizeof(HostOpt::val) <= sizeof(xucred_));
    uint8_t out[sizeof(xucred_)] = {};
    uint32_t n = 0;
    int v = 0;
    if (hlen) memcpy(&v, hval, std::min<size_t>(hlen, 4));
    auto number = [&](int x) { memcpy(out, &x, n = 4); };
    switch (o->kind) {
    case Kind::Ignore: number(0); break;
    case Kind::SockFlag: number(v ? gname : 0); break;
    case Kind::NodelayFlag: number(v ? kTfNodelay : 0); break;
    case Kind::NopushFlag: number(v ? kTfNopush : 0); break;
    case Kind::BufSize: number(v / 2); break;
    case Kind::Error: number(v ? plat::darwin_errno(v) : 0); break;
    case Kind::IfIndex: number((int)ifindex_to_guest((uint32_t)v)); break;
    case Kind::CharOrInt: number(hlen == 1 ? *(const uint8_t*)hval : v); break;
    case Kind::LingerTicks: case Kind::LingerSec: {
        linger h{};
        if (hlen) memcpy(&h, hval, std::min<size_t>(hlen, sizeof h));
        const int64_t t = o->kind == Kind::LingerTicks ? (int64_t)h.l_linger * kLingerHz : h.l_linger;
        linger_ g{h.l_onoff != 0, (int32_t)std::min<int64_t>(t, INT32_MAX)};
        memcpy(out, &g, n = sizeof g);
        break;
    }
    case Kind::Timeval: {
        timeval h{};
        if (hlen) memcpy(&h, hval, std::min<size_t>(hlen, sizeof h));
        if (ctx.is64) {
            timeval64_ g{(int64_t)h.tv_sec, (int32_t)h.tv_usec, 0};
            memcpy(out, &g, n = sizeof g);
        } else {
            timeval32_ g{(int32_t)h.tv_sec, (int32_t)h.tv_usec};
            memcpy(out, &g, n = sizeof g);
        }
        break;
    }
    case Kind::Bytes:
        n = (uint32_t)std::min<size_t>(hlen, sizeof out);
        if (n) memcpy(out, hval, n);
        break;
    case Kind::PktInfo6:
        n = 20;
        if (hlen) memcpy(out, hval, std::min<size_t>(hlen, n));
        map_index_at(out + 16, ifindex_to_guest);
        break;
    case Kind::PeerCred: case Kind::PeerPid: {
        // The host answer names the emulator process. The caller overrides it with the guest task it knows.
        ucred u{};
        if (hlen < sizeof u) return EINVAL;
        memcpy(&u, hval, sizeof u);
        if (o->kind == Kind::PeerPid) { number(u.pid); break; }
        xucred_ x{};   // cr_version = XUCRED_VERSION (0)
        x.cr_uid = u.uid;
        x.cr_ngroups = 1;
        x.cr_groups[0] = u.gid;
        memcpy(out, &x, n = sizeof x);
        break;
    }
    default: number(v); break;
    }
    n = std::min(n, cap);
    if (n && gval) memcpy(gval, out, n);
    if (glen) *glen = n;
    return 0;
}

// ---- control messages ----

int control_to_host(const void* guest, size_t glen, std::vector<uint8_t>& out, const FdMap& fd_to_host) {
    out.clear();
    if (!glen) return 0;
    // xnu sendit / sockargs
    if (!guest || glen < sizeof(cmsghdr_) || glen > kGuestControlMax) return EINVAL;
    const uint8_t* g = (const uint8_t*)guest;
    int err = 0;
    for (size_t off = 0; !err && glen - off >= sizeof(cmsghdr_);) {
        cmsghdr_ h;
        memcpy(&h, g + off, sizeof h);
        if (h.cmsg_len < sizeof h || h.cmsg_len > glen - off) { err = EINVAL; break; }
        const size_t n = h.cmsg_len - sizeof h;
        // xnu unp_internalize: rights come as one message covering the whole buffer. It also lets a length
        // that is not a multiple of 4 through, and then panics on receive (copyout_control): refused here.
        if (h.cmsg_level == SOL_SOCKET_ && h.cmsg_type == SCM_RIGHTS_ && (off || h.cmsg_len != glen || (n & 3))) err = EINVAL;
        else err = cmsg_to_host(h, g + off + sizeof h, n, out, fd_to_host);
        const size_t step = align4(h.cmsg_len);
        if (step >= glen - off) break;
        off += step;
    }
    if (err) out.clear();
    return err;
}

size_t control_to_guest_abi(const msghdr& host, void* guest, size_t cap, const FdMap& fd_to_guest, bool* truncated, bool is64) {
    const uint8_t* base = (const uint8_t*)host.msg_control;
    const size_t total = base ? (size_t)host.msg_controllen : 0;
    uint8_t* g = (uint8_t*)guest;
    if (!g) cap = 0;
    size_t used = 0;
    bool lost = false;   // something did not fit: xnu writes nothing after that
    for (size_t off = 0; off < total && total - off >= CMSG_LEN(0);) {
        cmsghdr c;
        memcpy(&c, base + off, sizeof c);
        if (c.cmsg_len < CMSG_LEN(0)) break;
        const size_t len = std::min<size_t>(c.cmsg_len, total - off);
        const uint8_t* data = base + off + CMSG_LEN(0);
        const size_t dlen = len - CMSG_LEN(0);
        const size_t room = lost ? 0 : cap - used;
        if (c.cmsg_level == SOL_SOCKET && c.cmsg_type == SCM_RIGHTS) {
            const size_t nfds = dlen / 4;
            const bool header = room >= sizeof(cmsghdr_);
            const size_t fit = header ? std::min(nfds, (room - sizeof(cmsghdr_)) / 4) : 0;
            std::vector<int> fds;
            for (size_t i = 0; i < nfds; i++) {
                int fd;
                memcpy(&fd, data + 4 * i, 4);
                if (i >= fit) { close(fd); continue; }   // never reaches the guest
                const int gfd = fd_to_guest(fd);   // takes the host descriptor
                if (gfd >= 0) fds.push_back(gfd);
            }
            if (header) {
                // cmsg_len counts only what was delivered (xnu keeps the full length, and has given the
                // receiver descriptors it cannot see).
                cmsghdr_ h{(uint32_t)(sizeof(cmsghdr_) + 4 * fds.size()), SOL_SOCKET_, SCM_RIGHTS_};
                memcpy(g + used, &h, sizeof h);
                if (!fds.empty()) memcpy(g + used + sizeof h, fds.data(), 4 * fds.size());
                used += h.cmsg_len;
            }
            if (!header || fit < nfds) lost = true;
        } else {
            cmsghdr_ h{};
            uint8_t buf[sizeof(cmsghdr_) + kGuestDataMax] = {};
            size_t n = 0;
            if (cmsg_to_guest(c.cmsg_level, c.cmsg_type, data, dlen, is64, &h, buf + sizeof h, &n)) {
                h.cmsg_len = (uint32_t)(sizeof h + n);
                memcpy(buf, &h, sizeof h);
                const size_t space = align4(h.cmsg_len);
                const size_t copy = std::min(space, room);
                if (copy) memcpy(g + used, buf, copy);
                used += copy;
                if (copy < space) lost = true;
            }
        }
        if (CMSG_ALIGN(len) >= total - off) break;
        off += CMSG_ALIGN(len);
    }
    // cap 0: xnu sets no MSG_CTRUNC.
    if (truncated) *truncated = (lost && cap) || (host.msg_flags & MSG_CTRUNC);
    return used;
}

size_t control_to_guest(const msghdr& host, void* guest, size_t cap, const FdMap& fd_to_guest, bool* truncated) {
    return control_to_guest_abi(host, guest, cap, fd_to_guest, truncated, false);
}

}  // namespace plat::sock
