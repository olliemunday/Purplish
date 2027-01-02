// Internet sockets of the POSIX layer, on Winsock, and the socket calls for every family.
// The Winsock socket never blocks. One thread (the poller) watches those somebody waits for and tells their observers;
// a bit told once is left out until it is re-armed: by a receive or send, or by a look that found it not ready.
#include "plat/win/lx_int.h"

namespace lx {
namespace {
int wsa_errno(int e) {
    switch (e) {
    case WSAEWOULDBLOCK: return EAGAIN;
    case WSAEINTR: return EINTR;
    case WSAEBADF: case WSAENOTSOCK: return EBADF;
    case WSAEACCES: return EACCES;
    case WSAEFAULT: return EFAULT;
    case WSAEINVAL: return EINVAL;
    case WSAEMFILE: return EMFILE;
    case WSAEINPROGRESS: return EINPROGRESS;
    case WSAEALREADY: return EALREADY;
    case WSAEDESTADDRREQ: return EDESTADDRREQ;
    case WSAEMSGSIZE: return EMSGSIZE;
    case WSAEPROTOTYPE: return EPROTOTYPE;
    case WSAENOPROTOOPT: return ENOPROTOOPT;
    case WSAEPROTONOSUPPORT: return EPROTONOSUPPORT;
    case WSAESOCKTNOSUPPORT: return ESOCKTNOSUPPORT;
    case WSAEOPNOTSUPP: return EOPNOTSUPP;
    case WSAEAFNOSUPPORT: return EAFNOSUPPORT;
    case WSAEADDRINUSE: return EADDRINUSE;
    case WSAEADDRNOTAVAIL: return EADDRNOTAVAIL;
    case WSAENETDOWN: return ENETDOWN;
    case WSAENETUNREACH: return ENETUNREACH;
    case WSAENETRESET: return ENETRESET;
    case WSAECONNABORTED: return ECONNRESET;
    case WSAECONNRESET: return ECONNRESET;
    case WSAENOBUFS: return ENOBUFS;
    case WSAEISCONN: return EISCONN;
    case WSAENOTCONN: return ENOTCONN;
    case WSAESHUTDOWN: return EPIPE;
    case WSAETIMEDOUT: return ETIMEDOUT;
    case WSAECONNREFUSED: return ECONNREFUSED;
    case WSAEHOSTUNREACH: return EHOSTUNREACH;
    case WSAEHOSTDOWN: return EHOSTUNREACH;
    }
    return EIO;
}
int64_t werr() { return -wsa_errno(WSAGetLastError()); }

struct Poller;
struct InetSock;
Lock g_poll_mu;                                   // after g_watch
std::map<uint64_t, InetSock*>& polled() { static auto* m = new std::map<uint64_t, InetSock*>; return *m; }
std::atomic<int> g_sleeping{0};
SOCKET g_wake = INVALID_SOCKET;
LPFN_WSARECVMSG g_recvmsg;
LPFN_WSASENDMSG g_sendmsg;
void wake_poller() {
    std::atomic_thread_fence(std::memory_order_seq_cst);
    if (g_sleeping.exchange(0)) ::send(g_wake, "", 1, 0);
}
void start_winsock();

bool loopback(const sockaddr_storage& a) {
    if (a.ss_family == AF_INET) return ((const sockaddr_in&)a).sin_addr.S_un.S_un_b.s_b1 == 127;
    const uint8_t* b = ((const sockaddr_in6&)a).sin6_addr.u.Byte;
    static const uint8_t one[16] = {0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 1}, v4[12] = {0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 255, 255};
    return !memcmp(b, one, 16) || (!memcmp(b, v4, 12) && b[12] == 127);
}
bool any_addr(const sockaddr_storage& a) {
    static const uint8_t z[16] = {};
    if (a.ss_family == AF_INET) return ((const sockaddr_in&)a).sin_addr.S_un.S_addr == 0;
    return !memcmp(((const sockaddr_in6&)a).sin6_addr.u.Byte, z, 16);
}
void make_loopback(sockaddr_storage& a) {
    if (a.ss_family == AF_INET) ((sockaddr_in&)a).sin_addr.S_un.S_addr = 0x0100007f;
    else ((sockaddr_in6&)a).sin6_addr.u.Byte[15] = 1;
}

struct InetSock : Obj, SockOps {
    SOCKET s;
    const int dom, type, proto;       // Linux numbers
    enum State { Idle, Connecting, Connected, Listening };
    std::atomic<int> state{Idle};
    std::atomic<int> err{0};
    std::atomic<unsigned> fired{0};
    std::atomic<bool> shut_r{false}, shut_w{false};
    std::atomic<bool> reset{false};   // the connection broke and `err` had it: from here on end of file and EPIPE
    bool bound = false, any_bound = false, loop_only = false;
    bool want_dst = false, want_info = false, want_ttl = false, want_tc = false, want_hop = false, want_time = false, old_info = false, old_hop = false;
    Lock mu;
    std::map<std::pair<int, int>, int> said;   // options Windows has no use for, or reports differently
    sockaddr_storage peer{};
    int peer_len = 0;

    InetSock(SOCKET x, int d, int t, int p) : Obj(Kind::Inet), s(x), dom(d), type(t), proto(p) {
        flags = O_RDWR;
        stream = t == SOCK_STREAM;
        u_long on = 1;
        ioctlsocket(s, W_FIONBIO, &on);
        DWORD off = 0, got, hops = 64;   // Windows starts at 128
        if (d == AF_INET) ::setsockopt(s, IPPROTO_IP, W_IP_TTL, (char*)&hops, sizeof hops);
        else ::setsockopt(s, IPPROTO_IPV6, W_IPV6_UNICAST_HOPS, (char*)&hops, sizeof hops);
        if (!stream) WSAIoctl(s, SIO_UDP_CONNRESET, &off, sizeof off, nullptr, 0, &got, nullptr, nullptr);
    }
    ~InetSock() override {
        {
            Hold g(g_poll_mu);
            polled().erase(ino);
        }
        closesocket(s);
    }
    void watched() override {
        fired = 0;
        { Hold g(g_poll_mu); polled()[ino] = this; }
        wake_poller();
    }
    void rearm(unsigned bits) {
        if (q().n.load() && (fired.fetch_and(~bits) & bits)) wake_poller();
    }

    // What poll() says now. `look`: only these Winsock events.
    unsigned ask() {
        WSAPOLLFD f{s, (SHORT)(W_POLLRDNORM | W_POLLRDBAND | W_POLLWRNORM), 0};
        if (WSAPoll(&f, 1, 0) <= 0) return 0;
        return meaning((unsigned)f.revents);
    }
    unsigned meaning(unsigned r) {
        unsigned m = 0;
        if (r & W_POLLRDNORM) m |= POLLIN | POLLRDNORM;
        if (r & W_POLLRDBAND) m |= POLLPRI;
        if (r & W_POLLWRNORM) m |= POLLOUT | POLLWRNORM;
        if (r & W_POLLERR) m |= POLLERR;
        if (r & W_POLLHUP) m |= POLLIN | POLLRDNORM | POLLRDHUP;
        int st = state;
        if (st == Connecting && m) {
            if ((r & (W_POLLERR | W_POLLHUP)) || !(r & W_POLLWRNORM)) {
                fetch_err();
                if (err) { state = Idle; return POLLIN | POLLRDNORM | POLLOUT | POLLWRNORM | POLLERR | POLLHUP | POLLRDHUP; }
            }
            state.compare_exchange_strong(st, Connected);
        }
        if (stream && st == Connected && !reset && (r & (W_POLLERR | W_POLLHUP))) {   // closed, or reset?
            char c;
            if (::recv(s, &c, 1, W_MSG_PEEK) < 0) {
                const int e = WSAGetLastError();
                if ((e == WSAECONNRESET || e == WSAECONNABORTED || e == WSAETIMEDOUT) && !reset.exchange(true)) err = wsa_errno(e);
            }
        }
        if (stream && reset) m |= POLLIN | POLLRDNORM | POLLOUT | POLLWRNORM | POLLRDHUP | POLLHUP | (err ? POLLERR : 0);
        if ((m & POLLERR) && stream) m |= POLLHUP;
        if ((m & POLLRDHUP) && shut_w) m |= POLLHUP;
        return m;
    }
    void fetch_err() {
        int e = 0, l = 4;
        if (!::getsockopt(s, W_SOL_SOCKET, W_SO_ERROR, (char*)&e, &l) && e) err = wsa_errno(e);
    }
    unsigned poll_mask(bool) override {
        unsigned m;
        if (stream && state == Idle) m = POLLOUT | POLLWRNORM | POLLHUP | (err ? POLLERR | POLLIN | POLLRDNORM : 0);
        else if (!stream && !bound && state == Idle) m = POLLOUT | POLLWRNORM;
        else {
            m = ask();
            rearm(~m);
        }
        if (shut_r) m |= POLLIN | POLLRDNORM | (stream ? POLLRDHUP : 0);
        if (shut_r && shut_w && stream) m |= POLLHUP;
        if (err) m |= POLLERR;
        return m;
    }

    int64_t address(const lx_sockaddr* a, uint32_t l, sockaddr_storage& out, int& n) {
        if (!a || l < 2) return -EINVAL;
        if (a->sa_family != dom) return -EAFNOSUPPORT;
        n = dom == AF_INET ? sizeof(sockaddr_in) : sizeof(sockaddr_in6);
        if (l < (uint32_t)(dom == AF_INET ? 16 : 24)) return -EINVAL;
        memset(&out, 0, sizeof out);
        memcpy(&out, a, std::min<size_t>(l, (size_t)n));
        out.ss_family = (ADDRESS_FAMILY)(dom == AF_INET ? AF_INET : W_AF_INET6);
        return 0;
    }
    void give(void* to, uint32_t* l, sockaddr_storage a) {
        if (!a.ss_family) a.ss_family = (ADDRESS_FAMILY)(dom == AF_INET ? AF_INET : W_AF_INET6);
        if (a.ss_family == W_AF_INET6) a.ss_family = AF_INET6;
        put_name(to, l, &a, dom == AF_INET ? sizeof(sockaddr_in) : sizeof(sockaddr_in6));
    }
    int64_t bind(const lx_sockaddr* a, uint32_t l) override {
        sockaddr_storage w;
        int n;
        const int64_t r = address(a, l, w, n);
        if (r < 0) return r;
        if (bound) return -EINVAL;
        any_bound = any_addr(w);
        if (any_bound && loop_only && dom == AF_INET) make_loopback(w);
        if (::bind(s, (sockaddr*)&w, n)) {
            const int e = WSAGetLastError();
            return e == WSAEACCES ? -EADDRINUSE : -wsa_errno(e);
        }
        bound = true;
        return 0;
    }
    int64_t connect(const lx_sockaddr* a, uint32_t l) override {
        if (a && l >= 2 && a->sa_family == AF_UNSPEC) {
            if (stream) return -EOPNOTSUPP;
            sockaddr_storage z{};
            z.ss_family = (ADDRESS_FAMILY)(dom == AF_INET ? AF_INET : W_AF_INET6);
            ::connect(s, (sockaddr*)&z, dom == AF_INET ? sizeof(sockaddr_in) : sizeof(sockaddr_in6));
            state = Idle;
            return 0;
        }
        sockaddr_storage w;
        int n;
        const int64_t r = address(a, l, w, n);
        if (r < 0) return r;
        if (stream) {
            if (state == Connecting) ask();
            if (state == Connected) return -EISCONN;
            if (state == Connecting) return -EALREADY;
            if (state == Listening) return -EINVAL;   // kqueue.cpp tells listeners by this
        }
        if (any_addr(w)) make_loopback(w);
        DWORD got;
        if (stream && loopback(w)) {   // a closed port here would take two seconds to say so
            TCP_INITIAL_RTO_PARAMETERS rto{TCP_INITIAL_RTO_UNSPECIFIED_RTT, TCP_INITIAL_RTO_NO_SYN_RETRANSMISSIONS};
            WSAIoctl(s, SIO_TCP_INITIAL_RTO, &rto, sizeof rto, nullptr, 0, &got, nullptr, nullptr);
        }
        if (!stream) {
            DWORD on = 1;
            WSAIoctl(s, SIO_UDP_CONNRESET, &on, sizeof on, nullptr, 0, &got, nullptr, nullptr);
        }
        peer = w;
        peer_len = n;
        err = 0;
        if (stream) state = Connecting;
        if (::connect(s, (sockaddr*)&w, n)) {
            const int e = WSAGetLastError();
            if (e == WSAEWOULDBLOCK) {
                bound = true;
                rearm(~0u);
                return -EINPROGRESS;
            }
            if (stream) state = Idle;
            return -wsa_errno(e);
        }
        bound = true;
        state = Connected;
        rearm(~0u);
        return 0;
    }
    int64_t listen(int n) override {
        if (!stream) return -EOPNOTSUPP;
        if (!bound) {
            sockaddr_storage z{};
            z.ss_family = (ADDRESS_FAMILY)(dom == AF_INET ? AF_INET : W_AF_INET6);
            any_bound = true;
            if (::bind(s, (sockaddr*)&z, dom == AF_INET ? sizeof(sockaddr_in) : sizeof(sockaddr_in6))) return werr();
            bound = true;
        }
        if (state == Connected || state == Connecting) return -EINVAL;
        if (::listen(s, std::max(n, 1))) return werr();
        state = Listening;
        rearm(~0u);
        return 0;
    }
    int64_t accept(Obj** out) override {
        if (state != Listening || shut_r) return -EINVAL;
        sockaddr_storage a{};
        int l = sizeof a;
        const SOCKET n = ::accept(s, (sockaddr*)&a, &l);
        const int e = WSAGetLastError();
        rearm(POLLIN | POLLRDNORM);
        if (n == INVALID_SOCKET) return e == WSAECONNRESET ? -ECONNABORTED : -wsa_errno(e);
        if (loop_only && !loopback(a)) { closesocket(n); return -EAGAIN; }
        InetSock* o = new InetSock(n, dom, type, proto);
        o->state = Connected;
        o->bound = true;
        o->peer = a;
        o->peer_len = l;
        *out = o;
        return 0;
    }
    int64_t shutdown(int how) override {
        if (how < 0 || how > 2) return -EINVAL;
        if (stream && state != Connected && state != Listening) return -ENOTCONN;
        // Winsock would reset the connection when data arrives after a receive shutdown; Linux takes and drops it.
        if (how != SHUT_WR) shut_r = true;
        if (how != SHUT_RD && state != Listening) {
            shut_w = true;
            ::shutdown(s, SD_SEND);
        }
        q().notify(POLLIN | POLLOUT | POLLRDHUP | (shut_r && shut_w ? POLLHUP : 0));
        return 0;
    }
    int64_t sockname(void* to, uint32_t* l, bool other) override {
        sockaddr_storage a{};
        if (other) {
            if (state == Connecting) ask();
            if (state != Connected) return -ENOTCONN;
            give(to, l, peer);
            return 0;
        }
        int n = sizeof a;
        if (::getsockname(s, (sockaddr*)&a, &n)) memset(&a, 0, sizeof a);
        else if (any_bound && loop_only && dom == AF_INET) ((sockaddr_in&)a).sin_addr.S_un.S_addr = 0;
        give(to, l, a);
        return 0;
    }

    int64_t wset(int lvl, int name, DWORD v) { return ::setsockopt(s, lvl, name, (char*)&v, 4) ? werr() : 0; }
    void say(int lvl, int name, int v) { Hold g(mu); said[{lvl, name}] = v; }
    int64_t setopt(int lvl, int name, const void* v, uint32_t l) override {
        int x = 0;
        if (l >= 4) memcpy(&x, v, 4);
        else if (l >= 1) x = *(const uint8_t*)v;
        if (lvl == SOL_SOCKET) {
            if (name == SO_BINDTODEVICE) {
                if (l < 2 || memcmp(v, "lo", 2)) return -ENODEV;
                loop_only = true;
                return 0;
            }
            if (name == SO_ATTACH_FILTER) return -ENOPROTOOPT;
            if (l < 4) return -EINVAL;
            switch (name) {
            case SO_REUSEADDR: case SO_REUSEPORT:
                say(lvl, name, x != 0);   // for a TCP socket Windows' flag would let others steal the port
                return stream ? 0 : wset(W_SOL_SOCKET, W_SO_REUSEADDR, x != 0);
            case SO_KEEPALIVE: return stream ? wset(W_SOL_SOCKET, W_SO_KEEPALIVE, x != 0) : (say(lvl, name, x != 0), 0);
            case SO_BROADCAST: return stream ? (say(lvl, name, x != 0), 0) : wset(W_SOL_SOCKET, W_SO_BROADCAST, x != 0);
            case SO_OOBINLINE: return stream ? wset(W_SOL_SOCKET, W_SO_OOBINLINE, x != 0) : (say(lvl, name, x != 0), 0);
            case SO_DONTROUTE: case SO_RCVLOWAT: say(lvl, name, x); return 0;
            case SO_TIMESTAMP: say(lvl, name, x != 0); want_time = x; return 0;
            case SO_SNDBUF: case SO_RCVBUF:
                x = std::min(std::max(x, 2048), 212992);
                say(lvl, name, x * 2);
                wset(W_SOL_SOCKET, name == SO_SNDBUF ? W_SO_SNDBUF : W_SO_RCVBUF, (DWORD)std::max(x * 2, 65536));
                return 0;
            case SO_LINGER: {
                if (l < sizeof(lx_linger)) return -EINVAL;
                const lx_linger* p = (const lx_linger*)v;
                if (!stream) return 0;
                ::linger w{(u_short)(p->l_onoff != 0), (u_short)std::min(std::max(p->l_linger, 0), 65535)};
                return ::setsockopt(s, W_SOL_SOCKET, W_SO_LINGER, (char*)&w, sizeof w) ? werr() : 0;
            }
            }
            return -ENOPROTOOPT;
        }
        if (lvl == IPPROTO_IP) {
            switch (name) {
            case IP_OPTIONS: return 0;
            case IP_HDRINCL: return type == SOCK_RAW ? wset(IPPROTO_IP, W_IP_HDRINCL, (DWORD)x) : -ENOPROTOOPT;
            case IP_TTL: return wset(IPPROTO_IP, W_IP_TTL, (DWORD)(x < 0 ? 64 : x));
            case IP_TOS: case IP_RECVOPTS: say(lvl, name, x); return 0;
            case IP_MULTICAST_TTL: return wset(IPPROTO_IP, W_IP_MULTICAST_TTL, (DWORD)(x < 0 ? 1 : x));
            case IP_MULTICAST_LOOP: return wset(IPPROTO_IP, W_IP_MULTICAST_LOOP, x != 0);
            case IP_MULTICAST_IF: {
                DWORD a = 0;
                if (l == 12) memcpy(&a, (const char*)v + 4, 4);
                else if (l >= 4) memcpy(&a, v, 4);
                return wset(IPPROTO_IP, W_IP_MULTICAST_IF, a);
            }
            case IP_ADD_MEMBERSHIP: case IP_DROP_MEMBERSHIP: {
                if (l < 8) return -EINVAL;
                return ::setsockopt(s, IPPROTO_IP, name == IP_ADD_MEMBERSHIP ? W_IP_ADD_MEMBERSHIP : W_IP_DROP_MEMBERSHIP, (const char*)v, 8) ? werr() : 0;
            }
            case IP_RECVTTL: say(lvl, name, x != 0); want_ttl = x; return stream ? 0 : wset(IPPROTO_IP, W_IP_RECVTTL, x != 0);
            case IP_PKTINFO: case IP_RECVORIGDSTADDR:
                say(lvl, name, x != 0);
                (name == IP_PKTINFO ? want_info : want_dst) = x;
                return stream ? 0 : wset(IPPROTO_IP, W_IP_PKTINFO, want_info || want_dst);
            }
            return -ENOPROTOOPT;
        }
        if (lvl == IPPROTO_IPV6) {
            if (dom != AF_INET6) return -ENOPROTOOPT;
            switch (name) {
            case IPV6_UNICAST_HOPS: return wset(IPPROTO_IPV6, W_IPV6_UNICAST_HOPS, (DWORD)x);
            case IPV6_MULTICAST_IF: return wset(IPPROTO_IPV6, W_IPV6_MULTICAST_IF, (DWORD)x);
            case IPV6_MULTICAST_HOPS: return wset(IPPROTO_IPV6, W_IPV6_MULTICAST_HOPS, (DWORD)x);
            case IPV6_MULTICAST_LOOP: return wset(IPPROTO_IPV6, W_IPV6_MULTICAST_LOOP, x != 0);
            case IPV6_V6ONLY: return wset(IPPROTO_IPV6, W_IPV6_V6ONLY, x != 0);
            case IPV6_ADD_MEMBERSHIP: case IPV6_DROP_MEMBERSHIP:
                if (l < 20) return -EINVAL;
                return ::setsockopt(s, IPPROTO_IPV6, name == IPV6_ADD_MEMBERSHIP ? W_IPV6_ADD_MEMBERSHIP : W_IPV6_DROP_MEMBERSHIP, (const char*)v, 20) ? werr() : 0;
            case IPV6_RECVPKTINFO: case IPV6_2292PKTINFO:
                say(lvl, name, x != 0);
                want_info = x;
                old_info = name == IPV6_2292PKTINFO;
                return stream ? 0 : wset(IPPROTO_IPV6, W_IPV6_PKTINFO, x != 0);
            case IPV6_RECVHOPLIMIT: case IPV6_2292HOPLIMIT:
                say(lvl, name, x != 0);
                want_hop = x;
                old_hop = name == IPV6_2292HOPLIMIT;
                return stream ? 0 : wset(IPPROTO_IPV6, W_IPV6_HOPLIMIT, x != 0);
            case IPV6_RECVTCLASS:
                say(lvl, name, x != 0);
                want_tc = x;
                return stream ? 0 : wset(IPPROTO_IPV6, W_IPV6_RECVTCLASS, x != 0);
            case IPV6_TCLASS: case IPV6_HOPLIMIT: say(lvl, name, x); return 0;
            case IPV6_PKTINFO: return 0;
            }
            return -ENOPROTOOPT;
        }
        if (lvl == IPPROTO_TCP && stream) {
            if (l < 4) return -EINVAL;
            switch (name) {
            case TCP_NODELAY: return wset(IPPROTO_TCP, W_TCP_NODELAY, x != 0);
            case TCP_KEEPIDLE: return x < 1 ? -EINVAL : wset(IPPROTO_TCP, W_TCP_KEEPIDLE, (DWORD)x);
            case TCP_KEEPINTVL: return x < 1 ? -EINVAL : wset(IPPROTO_TCP, W_TCP_KEEPINTVL, (DWORD)x);
            case TCP_KEEPCNT: return x < 1 ? -EINVAL : wset(IPPROTO_TCP, W_TCP_KEEPCNT, (DWORD)x);
            case TCP_MAXSEG: case TCP_CORK: case TCP_USER_TIMEOUT: case TCP_FASTOPEN: say(lvl, name, x); return 0;
            }
            return -ENOPROTOOPT;
        }
        return -ENOPROTOOPT;
    }
    int64_t info(TCP_INFO_v0& i) {
        DWORD ver = 0, got;
        return WSAIoctl(s, SIO_TCP_INFO, &ver, sizeof ver, &i, sizeof i, &got, nullptr, nullptr) ? werr() : 0;
    }
    int64_t getopt(int lvl, int name, void* v, uint32_t* l) override {
        auto num = [&](int x) { put_name(v, l, &x, std::min<size_t>(*l, 4)); return (int64_t)0; };
        auto byte_or_int = [&](int x) { put_name(v, l, &x, *l >= 4 ? 4 : std::min<size_t>(*l, 1)); return (int64_t)0; };
        auto wget = [&](int wl, int wn) -> int64_t {
            DWORD x = 0;
            int n = 4;
            if (::getsockopt(s, wl, wn, (char*)&x, &n)) return werr();
            return byte_or_int((int)x);
        };
        if (lvl == SOL_SOCKET) {
            switch (name) {
            case SO_TYPE: return num(type);
            case SO_DOMAIN: return num(dom);
            case SO_PROTOCOL: return num(proto ? proto : stream ? IPPROTO_TCP : IPPROTO_UDP);
            case SO_ACCEPTCONN: return num(state == Listening);
            case SO_ERROR:
                if (stream ? state == Connecting || state == Connected : false) ask();
                if (!err && !stream) fetch_err();
                return num(err.exchange(0));
            case SO_PEERCRED: {
                const lx_ucred c{0, ~0u, ~0u};
                put_name(v, l, &c, std::min<size_t>(*l, sizeof c));
                return 0;
            }
            case SO_LINGER: {
                ::linger w{};
                int n = sizeof w;
                if (stream) ::getsockopt(s, W_SOL_SOCKET, W_SO_LINGER, (char*)&w, &n);
                const lx_linger x{w.l_onoff, w.l_linger};
                put_name(v, l, &x, std::min<size_t>(*l, sizeof x));
                return 0;
            }
            case SO_KEEPALIVE: if (stream) return wget(W_SOL_SOCKET, W_SO_KEEPALIVE); break;
            case SO_OOBINLINE: if (stream) return wget(W_SOL_SOCKET, W_SO_OOBINLINE); break;
            case SO_BROADCAST: if (!stream) return wget(W_SOL_SOCKET, W_SO_BROADCAST); break;
            case SO_SNDBUF: case SO_RCVBUF: {
                { Hold g(mu); auto i = said.find({lvl, name}); if (i != said.end()) return num(i->second); }
                return wget(W_SOL_SOCKET, name == SO_SNDBUF ? W_SO_SNDBUF : W_SO_RCVBUF);
            }
            case SO_RCVLOWAT: { Hold g(mu); auto i = said.find({lvl, name}); return num(i != said.end() ? i->second : 1); }
            case SO_REUSEADDR: case SO_REUSEPORT: case SO_DONTROUTE: case SO_TIMESTAMP: break;
            default: return -ENOPROTOOPT;
            }
        } else if (lvl == IPPROTO_IP) {
            switch (name) {
            case IP_OPTIONS: *l = 0; return 0;
            case IP_TTL: return wget(IPPROTO_IP, W_IP_TTL);
            case IP_MULTICAST_TTL: return wget(IPPROTO_IP, W_IP_MULTICAST_TTL);
            case IP_MULTICAST_LOOP: return wget(IPPROTO_IP, W_IP_MULTICAST_LOOP);
            case IP_MULTICAST_IF: return wget(IPPROTO_IP, W_IP_MULTICAST_IF);
            }
        } else if (lvl == IPPROTO_IPV6) {
            if (dom != AF_INET6) return -ENOPROTOOPT;
            switch (name) {
            case IPV6_UNICAST_HOPS: return wget(IPPROTO_IPV6, W_IPV6_UNICAST_HOPS);
            case IPV6_MULTICAST_IF: return wget(IPPROTO_IPV6, W_IPV6_MULTICAST_IF);
            case IPV6_MULTICAST_HOPS: return wget(IPPROTO_IPV6, W_IPV6_MULTICAST_HOPS);
            case IPV6_MULTICAST_LOOP: return wget(IPPROTO_IPV6, W_IPV6_MULTICAST_LOOP);
            case IPV6_V6ONLY: return wget(IPPROTO_IPV6, W_IPV6_V6ONLY);
            }
        } else if (lvl == IPPROTO_TCP && stream) {
            switch (name) {
            case TCP_NODELAY: return wget(IPPROTO_TCP, W_TCP_NODELAY);
            case TCP_MAXSEG: { const int64_t r = wget(IPPROTO_TCP, W_TCP_MAXSEG); return r < 0 ? num(1460) : r; }
            case TCP_KEEPIDLE: return wget(IPPROTO_TCP, W_TCP_KEEPIDLE);
            case TCP_KEEPINTVL: return wget(IPPROTO_TCP, W_TCP_KEEPINTVL);
            case TCP_KEEPCNT: return wget(IPPROTO_TCP, W_TCP_KEEPCNT);
            case TCP_INFO: {
                static const uint8_t lin[] = {TCP_CLOSE, TCP_LISTEN, TCP_SYN_SENT, TCP_SYN_RECV, TCP_ESTABLISHED, TCP_FIN_WAIT1,
                                              TCP_FIN_WAIT2, TCP_CLOSE_WAIT, TCP_CLOSING, TCP_LAST_ACK, TCP_TIME_WAIT};
                lx_tcp_info x{};
                TCP_INFO_v0 i{};
                x.tcpi_state = TCP_CLOSE;
                if (!info(i)) {
                    if ((unsigned)i.State < sizeof lin) x.tcpi_state = lin[i.State];
                    x.tcpi_snd_mss = i.Mss;
                    x.tcpi_unacked = (i.BytesInFlight + std::max<uint32_t>(i.Mss, 1) - 1) / std::max<uint32_t>(i.Mss, 1);
                    x.tcpi_rtt = i.RttUs;
                    x.tcpi_snd_cwnd = i.Cwnd / std::max<uint32_t>(i.Mss, 1);
                } else if (state == Listening) {
                    x.tcpi_state = TCP_LISTEN;
                }
                put_name(v, l, &x, std::min<size_t>(*l, sizeof x));
                return 0;
            }
            }
        } else {
            return -ENOPROTOOPT;
        }
        Hold g(mu);
        auto i = said.find({lvl, name});
        return byte_or_int(i != said.end() ? i->second : 0);
    }

    static void bufs(const lx_iovec* v, size_t n, size_t most, std::vector<WSABUF>& out) {
        for (size_t i = 0; i < n && most; i++) {
            const size_t c = std::min(v[i].iov_len, most);
            if (!c) continue;
            out.push_back({(ULONG)c, (char*)v[i].iov_base});
            most -= c;
        }
        if (out.empty()) out.push_back({0, (char*)""});
    }
    bool settled(const std::vector<WSABUF>& b, bool write) {
        for (auto& x : b) if (!mem_settled(x.buf, x.len, write)) return false;
        return true;
    }
    int64_t sendmsg(const lx_msghdr* m, int fl) override {
        if (shut_w) return -EPIPE;
        if (err) return -err.exchange(0);
        if (stream) {
            if (state == Connecting) ask();
            if (state == Connecting) return -EAGAIN;
            if (state != Connected) return -EPIPE;
        }
        sockaddr_storage to;
        int tl = 0;
        if (!stream && m->msg_name && m->msg_namelen) {
            const int64_t r = address((const lx_sockaddr*)m->msg_name, m->msg_namelen, to, tl);
            if (r < 0) return r;
            if (any_addr(to)) make_loopback(to);
        } else if (!stream && state != Connected) {
            return -EDESTADDRREQ;
        }
        std::vector<WSABUF> b;
        bufs(m->msg_iov, m->msg_iovlen, stream ? 1u << 20 : 1u << 30, b);
        DWORD wf = 0, got = 0;
        if (fl & MSG_OOB) wf |= W_MSG_OOB;
        if (fl & MSG_DONTROUTE) wf |= W_MSG_DONTROUTE;
        alignas(8) char ctl[256];
        WSAMSG w{};
        if (!stream && m->msg_control && m->msg_controllen) {
            w.name = tl ? (sockaddr*)&to : nullptr;
            w.namelen = tl;
            w.lpBuffers = b.data();
            w.dwBufferCount = (DWORD)b.size();
            w.Control.buf = ctl;
            size_t used = 0;
            auto add = [&](int lvl, int type, const void* p, size_t n) {
                WSACMSGHDR* h = (WSACMSGHDR*)(ctl + used);
                if (used + WSA_CMSG_SPACE(n) > sizeof ctl) return;
                h->cmsg_len = WSA_CMSG_LEN(n);
                h->cmsg_level = lvl;
                h->cmsg_type = type;
                memcpy(WSA_CMSG_DATA(h), p, n);
                used += WSA_CMSG_SPACE(n);
            };
            for (lx_cmsghdr* h = CMSG_FIRSTHDR(m); h; h = CMSG_NXTHDR(m, h)) {
                if (h->cmsg_level == IPPROTO_IP && h->cmsg_type == IP_PKTINFO) {
                    lx_in_pktinfo p;
                    memcpy(&p, CMSG_DATA(h), sizeof p);
                    ::in_pktinfo x{};
                    x.ipi_addr.S_un.S_addr = p.ipi_spec_dst.s_addr;
                    x.ipi_ifindex = (ULONG)p.ipi_ifindex;
                    add(IPPROTO_IP, W_IP_PKTINFO, &x, sizeof x);
                } else if (h->cmsg_level == IPPROTO_IPV6 && h->cmsg_type == IPV6_PKTINFO) {
                    add(IPPROTO_IPV6, W_IPV6_PKTINFO, CMSG_DATA(h), sizeof(::in6_pktinfo));
                } else if (h->cmsg_level == IPPROTO_IPV6 && (h->cmsg_type == IPV6_HOPLIMIT || h->cmsg_type == IPV6_TCLASS)) {
                    add(IPPROTO_IPV6, h->cmsg_type == IPV6_HOPLIMIT ? W_IPV6_HOPLIMIT : W_IPV6_TCLASS, CMSG_DATA(h), 4);
                }
            }
            w.Control.len = (ULONG)used;
        }
        int r;
        for (int tries = 0;; tries++) {
            if (w.Control.len && g_sendmsg) r = g_sendmsg(s, &w, wf, &got, nullptr, nullptr);
            else if (tl) r = WSASendTo(s, b.data(), (DWORD)b.size(), &got, wf, (sockaddr*)&to, tl, nullptr, nullptr);
            else r = WSASend(s, b.data(), (DWORD)b.size(), &got, wf, nullptr, nullptr);
            if (r && WSAGetLastError() == WSAEFAULT && tries < 3 && settled(b, false)) continue;
            if (r && w.Control.len && WSAGetLastError() != WSAEWOULDBLOCK && WSAGetLastError() != WSAEMSGSIZE) {
                w.Control.len = 0;   // no such source or interface here: the default route
                continue;
            }
            break;
        }
        const int e = r ? WSAGetLastError() : 0;
        if (!stream) bound = true;
        rearm(POLLOUT | POLLWRNORM);
        if (!e) return got;
        if (!stream && e == WSAECONNRESET) return -ECONNREFUSED;
        if (stream && (e == WSAECONNABORTED || e == WSAENOTCONN)) return -EPIPE;
        if (stream && e == WSAECONNRESET && reset.exchange(true)) return -EPIPE;
        return -wsa_errno(e);
    }

    int64_t recvmsg(lx_msghdr* m, int fl) override {
        m->msg_flags = 0;
        if (stream) {
            if (err) return -err.exchange(0);
            if (state == Connecting) ask();
            if (state == Connecting) return -EAGAIN;
            if (state != Connected) return -ENOTCONN;
        } else if (!bound && state == Idle) {
            m->msg_controllen = 0;
            return shut_r ? 0 : -EAGAIN;
        }
        std::vector<WSABUF> b;
        static thread_local std::unique_ptr<char[]> whole;
        const bool bounce = !stream && (fl & MSG_TRUNC);
        if (bounce) {
            if (!whole) whole.reset(new char[65536]);
            b.push_back({65536, whole.get()});
        } else {
            bufs(m->msg_iov, m->msg_iovlen, 1u << 30, b);
            if (stream && !b[0].len) { m->msg_controllen = 0; m->msg_namelen = 0; return 0; }
        }
        const DWORD wf = (fl & MSG_PEEK ? W_MSG_PEEK : 0) | (fl & MSG_OOB ? W_MSG_OOB : 0);
        sockaddr_storage from{};
        alignas(8) char ctl[256];
        DWORD got = 0;
        WSAMSG w{};
        const bool control = !stream && g_recvmsg && (want_dst || want_info || want_ttl || want_tc || want_hop);
        int r, e;
        for (int tries = 0;; tries++) {
            DWORD f = wf;
            int fromlen = sizeof from;
            if (control) {
                w = {};
                w.name = (sockaddr*)&from;
                w.namelen = fromlen;
                w.lpBuffers = b.data();
                w.dwBufferCount = (DWORD)b.size();
                w.Control = {sizeof ctl, ctl};
                w.dwFlags = wf;
                r = g_recvmsg(s, &w, &got, nullptr, nullptr);
            } else if (stream) {
                r = WSARecv(s, b.data(), (DWORD)b.size(), &got, &f, nullptr, nullptr);
            } else {
                r = WSARecvFrom(s, b.data(), (DWORD)b.size(), &got, &f, (sockaddr*)&from, &fromlen, nullptr, nullptr);
            }
            e = r ? WSAGetLastError() : 0;
            if (e == WSAEFAULT && tries < 3 && settled(b, true)) continue;
            if ((!e || e == WSAEMSGSIZE) && !stream && loop_only && !loopback(from)) {
                if (fl & MSG_PEEK) {   // take the stranger out of the queue
                    char c;
                    ::recv(s, &c, 1, 0);
                }
                continue;
            }
            break;
        }
        rearm(POLLIN | POLLRDNORM | POLLPRI);
        if (e == WSAEMSGSIZE) {
            m->msg_flags |= MSG_TRUNC;
            size_t all = 0;
            for (auto& x : b) all += x.len;
            got = (DWORD)all;
            e = 0;
        }
        if (e) {
            if (e == WSAEWOULDBLOCK && shut_r) { m->msg_controllen = 0; m->msg_namelen = 0; return 0; }
            if (!stream && e == WSAECONNRESET) return -ECONNREFUSED;
            if (!stream && e == WSAEINVAL) return -EAGAIN;
            if (stream && e == WSAESHUTDOWN) return 0;
            if (stream && (e == WSAECONNRESET || e == WSAECONNABORTED) && reset.exchange(true)) return 0;
            return -wsa_errno(e);
        }
        if (bounce) {
            const size_t room = iov_len(m->msg_iov, m->msg_iovlen), n = std::min<size_t>(room, got);
            if (!iov_give(m->msg_iov, m->msg_iovlen, 0, whole.get(), n)) return -EFAULT;
            if (got > room) m->msg_flags |= MSG_TRUNC;
        }
        if (!stream && m->msg_name) give(m->msg_name, &m->msg_namelen, from);
        else m->msg_namelen = 0;
        size_t used = 0;
        if (!stream && want_time) {
            const int64_t t = now_ns(CLOCK_REALTIME);
            timeval tv{};
            tv.tv_sec = (long)(t / 1000000000);
            tv.tv_usec = (long)(t / 1000 % 1000000);
            put_cmsg(m, used, SOL_SOCKET, SCM_TIMESTAMP, &tv, sizeof tv);
        }
        if (control) {
            for (WSACMSGHDR* h = WSA_CMSG_FIRSTHDR(&w); h; h = WSA_CMSG_NXTHDR(&w, h)) {
                if (h->cmsg_level == IPPROTO_IP && h->cmsg_type == W_IP_PKTINFO) {
                    ::in_pktinfo p;
                    memcpy(&p, WSA_CMSG_DATA(h), sizeof p);
                    lx_in_pktinfo x{};
                    x.ipi_ifindex = (int)p.ipi_ifindex;
                    memcpy(&x.ipi_addr, &p.ipi_addr, 4);
                    memcpy(&x.ipi_spec_dst, &p.ipi_addr, 4);
                    if (want_info) put_cmsg(m, used, IPPROTO_IP, IP_PKTINFO, &x, sizeof x);
                    if (want_dst) {
                        sockaddr_storage me{};
                        int n = sizeof me;
                        ::getsockname(s, (sockaddr*)&me, &n);
                        ((sockaddr_in&)me).sin_addr = p.ipi_addr;
                        put_cmsg(m, used, IPPROTO_IP, IP_ORIGDSTADDR, &me, sizeof(sockaddr_in));
                    }
                } else if (h->cmsg_level == IPPROTO_IP && (h->cmsg_type == W_IP_TTL || h->cmsg_type == W_IP_RECVTTL)) {
                    if (want_ttl) put_cmsg(m, used, IPPROTO_IP, IP_TTL, WSA_CMSG_DATA(h), 4);
                } else if (h->cmsg_level == IPPROTO_IPV6 && h->cmsg_type == W_IPV6_PKTINFO) {
                    if (want_info) put_cmsg(m, used, IPPROTO_IPV6, old_info ? IPV6_2292PKTINFO : IPV6_PKTINFO, WSA_CMSG_DATA(h), sizeof(::in6_pktinfo));
                } else if (h->cmsg_level == IPPROTO_IPV6 && h->cmsg_type == W_IPV6_HOPLIMIT) {
                    if (want_hop) put_cmsg(m, used, IPPROTO_IPV6, old_hop ? IPV6_2292HOPLIMIT : IPV6_HOPLIMIT, WSA_CMSG_DATA(h), 4);
                } else if (h->cmsg_level == IPPROTO_IPV6 && h->cmsg_type == W_IPV6_TCLASS) {
                    if (want_tc) put_cmsg(m, used, IPPROTO_IPV6, IPV6_TCLASS, WSA_CMSG_DATA(h), 4);
                }
            }
        }
        m->msg_controllen = used;
        return got;
    }
    ssize_t readv(const lx_iovec* v, int n) override {
        lx_msghdr m{};
        m.msg_iov = const_cast<lx_iovec*>(v);
        m.msg_iovlen = (size_t)n;
        return recvmsg(&m, 0);
    }
    ssize_t writev(const lx_iovec* v, int n) override {
        lx_msghdr m{};
        m.msg_iov = const_cast<lx_iovec*>(v);
        m.msg_iovlen = (size_t)n;
        return sendmsg(&m, 0);
    }
    int64_t ioctl(unsigned long req, void* arg) override {
        if (req == FIONREAD) {
            if (state == Listening) return -EINVAL;   // kqueue.cpp tells listeners by this
            u_long n = 0;
            if (state != Idle || !stream) ioctlsocket(s, W_FIONREAD, &n);
            *(int*)arg = (int)std::min<u_long>(n, 0x7fffffff);
            return 0;
        }
        if (req == SIOCOUTQ) {
            TCP_INFO_v0 i{};
            *(int*)arg = stream && state == Connected && !info(i) ? (int)i.BytesInFlight : 0;
            return 0;
        }
        return Obj::ioctl(req, arg);
    }
};

DWORD WINAPI poller(void*) {
    SetThreadDescription(GetCurrentThread(), L"sockets");
    std::vector<WSAPOLLFD> f;
    std::vector<uint64_t> id;
    for (;;) {
        f.assign(1, {g_wake, (SHORT)W_POLLRDNORM, 0});
        id.assign(1, 0);
        bool lazy = false;
        g_sleeping = 1;
        std::atomic_thread_fence(std::memory_order_seq_cst);
        {
            Hold g(g_poll_mu);
            auto& m = polled();
            for (auto i = m.begin(); i != m.end();) {
                InetSock* o = i->second;
                if (!o->q().n.load()) { i = m.erase(i); continue; }
                ++i;
                if (o->stream ? o->state == InetSock::Idle : !o->bound && o->state == InetSock::Idle) continue;
                const unsigned had = o->fired;
                // Winsock repeats a hangup whatever is asked for, so such a socket is looked at now and then only.
                if (had & (POLLHUP | POLLERR | POLLRDHUP)) { lazy |= !(had & POLLOUT); if (had & POLLOUT) continue; }
                SHORT ev = 0;
                if (!(had & POLLIN)) ev |= (SHORT)(W_POLLRDNORM | W_POLLRDBAND);
                if (!(had & POLLOUT)) ev |= (SHORT)W_POLLWRNORM;
                if (had & (POLLHUP | POLLERR | POLLRDHUP)) {
                    WSAPOLLFD one{o->s, ev, 0};
                    if (WSAPoll(&one, 1, 0) <= 0 || !(one.revents & W_POLLWRNORM)) continue;
                }
                f.push_back({o->s, ev, 0});
                id.push_back(o->ino);
            }
        }
        const int n = WSAPoll(f.data(), (ULONG)f.size(), lazy ? 10 : -1);
        g_sleeping = 0;
        if (f[0].revents) {
            char b[64];
            while (::recv(g_wake, b, sizeof b, 0) > 0) {}
        }
        if (n <= 0) { if (n < 0) Sleep(1); continue; }
        Hold g(g_watch);
        Hold h(g_poll_mu);
        for (size_t i = 1; i < f.size(); i++) {
            if (!f[i].revents || (f[i].revents & W_POLLNVAL)) continue;
            auto it = polled().find(id[i]);
            if (it == polled().end()) continue;
            InetSock* o = it->second;
            const unsigned m = o->meaning((unsigned)f[i].revents);
            o->fired |= m & (POLLIN | POLLRDNORM | POLLOUT | POLLWRNORM | POLLPRI | POLLHUP | POLLERR | POLLRDHUP);
            if (m) o->q().fire(m);
        }
    }
}
void start_winsock() {
    static INIT_ONCE once = INIT_ONCE_STATIC_INIT;
    InitOnceExecuteOnce(&once, [](PINIT_ONCE, void*, void**) -> BOOL {
        WSADATA d;
        WSAStartup(MAKEWORD(2, 2), &d);
        g_wake = WSASocketW(AF_INET, SOCK_DGRAM, 0, nullptr, 0, WSA_FLAG_OVERLAPPED | WSA_FLAG_NO_HANDLE_INHERIT);
        sockaddr_in a{};
        a.sin_family = AF_INET;
        a.sin_addr.S_un.S_addr = 0x0100007f;
        int l = sizeof a;
        ::bind(g_wake, (sockaddr*)&a, l);
        ::getsockname(g_wake, (sockaddr*)&a, &l);
        ::connect(g_wake, (sockaddr*)&a, l);
        u_long on = 1;
        ioctlsocket(g_wake, W_FIONBIO, &on);
        DWORD got;
        GUID r = WSAID_WSARECVMSG, s = WSAID_WSASENDMSG;
        WSAIoctl(g_wake, SIO_GET_EXTENSION_FUNCTION_POINTER, &r, sizeof r, &g_recvmsg, sizeof g_recvmsg, &got, nullptr, nullptr);
        WSAIoctl(g_wake, SIO_GET_EXTENSION_FUNCTION_POINTER, &s, sizeof s, &g_sendmsg, sizeof g_sendmsg, &got, nullptr, nullptr);
        CloseHandle(CreateThread(nullptr, 64 << 10, poller, nullptr, STACK_SIZE_PARAM_IS_A_RESERVATION, nullptr));
        return TRUE;
    }, nullptr, nullptr);
}
}  // namespace

int inet_socket(int dom, int type, int proto, bool cloexec, bool nonblock) {
    start_winsock();
    const SOCKET s = WSASocketW(dom == AF_INET6 ? W_AF_INET6 : AF_INET, type, proto, nullptr, 0, WSA_FLAG_OVERLAPPED | WSA_FLAG_NO_HANDLE_INHERIT);
    if (s == INVALID_SOCKET) {
        const int e = WSAGetLastError();
        return e == WSAEACCES ? -EPERM : -wsa_errno(e);
    }
    InetSock* o = new InetSock(s, dom, type, proto);
    if (dom == AF_INET6) o->wset(IPPROTO_IPV6, W_IPV6_V6ONLY, 0);
    if (nonblock) o->flags |= O_NONBLOCK;
    return install(o, cloexec);
}
SockOps* unix_ops(Obj* o);
SockOps* sock_ops(Obj* o) { return o->kind == Kind::Inet ? static_cast<InetSock*>(o) : unix_ops(o); }

namespace {
struct Sock {
    Ref o;
    SockOps* s = nullptr;
    int64_t bad = 0;
    explicit Sock(int fd) : o(get(fd)) {
        if (!o) { bad = -EBADF; return; }
        s = sock_ops(o.get());
        if (!s) bad = -ENOTSOCK;
    }
};
int64_t send_all(int fd, const lx_msghdr* m, int fl) {
    Sock k(fd);
    if (k.bad) return k.bad;
    if (m->msg_iovlen > 1024) return -EMSGSIZE;
    const bool now = (fl & MSG_DONTWAIT) || k.o->nonblock();
    if (now) return k.s->sendmsg(m, fl);
    const size_t all = iov_len(m->msg_iov, m->msg_iovlen);
    size_t done = 0;
    lx_msghdr part = *m;
    std::vector<lx_iovec> rest;
    for (;;) {
        const int64_t r = blocking(k.o.get(), [&] { return k.s->sendmsg(&part, fl); }, k.s->sndtimeo);
        if (r < 0) return done ? (int64_t)done : r;
        done += (size_t)r;
        if (done >= all || !r || !k.s->stream) return (int64_t)done;
        rest.clear();
        size_t skip = done;
        for (size_t i = 0; i < m->msg_iovlen; i++) {
            if (skip >= m->msg_iov[i].iov_len) { skip -= m->msg_iov[i].iov_len; continue; }
            rest.push_back({(char*)m->msg_iov[i].iov_base + skip, m->msg_iov[i].iov_len - skip});
            skip = 0;
        }
        part.msg_iov = rest.data();
        part.msg_iovlen = rest.size();
        part.msg_control = nullptr;
        part.msg_controllen = 0;
    }
}
int64_t recv_some(int fd, lx_msghdr* m, int fl) {
    Sock k(fd);
    if (k.bad) return k.bad;
    if (m->msg_iovlen > 1024) return -EMSGSIZE;
    const uint32_t nl = m->msg_namelen;
    const size_t cl = m->msg_controllen;
    auto op = [&] { m->msg_namelen = nl; m->msg_controllen = cl; return k.s->recvmsg(m, fl); };
    if ((fl & MSG_DONTWAIT) || k.o->nonblock()) return op();
    int64_t r = blocking(k.o.get(), op, k.s->rcvtimeo);
    if (!(fl & MSG_WAITALL) || (fl & MSG_PEEK) || !k.s->stream || r <= 0) return r;
    const size_t all = iov_len(m->msg_iov, m->msg_iovlen);
    size_t done = (size_t)r;
    while (done < all) {
        std::vector<lx_iovec> rest;
        size_t skip = done;
        for (size_t i = 0; i < m->msg_iovlen; i++) {
            if (skip >= m->msg_iov[i].iov_len) { skip -= m->msg_iov[i].iov_len; continue; }
            rest.push_back({(char*)m->msg_iov[i].iov_base + skip, m->msg_iov[i].iov_len - skip});
            skip = 0;
        }
        lx_msghdr part{};
        part.msg_iov = rest.data();
        part.msg_iovlen = rest.size();
        r = blocking(k.o.get(), [&] { part.msg_controllen = 0; return k.s->recvmsg(&part, fl); }, k.s->rcvtimeo);
        if (r <= 0) break;
        done += (size_t)r;
    }
    return (int64_t)done;
}
}  // namespace
}  // namespace lx
using namespace lx;

extern "C" {
int lx_socket(int dom, int type, int proto) {
    const int t = type & 0xf;
    const bool ce = type & SOCK_CLOEXEC, nb = type & SOCK_NONBLOCK;
    if (dom == AF_UNIX) return ret(unix_socket(t, ce, nb));
    if (dom == AF_INET || dom == AF_INET6) return ret(inet_socket(dom, t, proto, ce, nb));
    return ret(-EAFNOSUPPORT);
}
int lx_bind(int fd, const lx_sockaddr* a, uint32_t l) { Sock k(fd); return (int)ret(k.bad ? k.bad : k.s->bind(a, l)); }
int lx_connect(int fd, const lx_sockaddr* a, uint32_t l) {
    Sock k(fd);
    if (k.bad) return (int)ret(k.bad);
    int64_t r = k.s->connect(a, l);
    if (k.o->nonblock()) return (int)ret(r);
    if (r == -EAGAIN) r = wait_on(k.o.get(), [&] { return k.s->connect(a, l); }, k.s->sndtimeo);
    if (r == -EINPROGRESS) {
        r = wait_on(k.o.get(), [&]() -> int64_t { return k.o->poll_mask(false) & POLLOUT ? 0 : -EAGAIN; }, k.s->sndtimeo);
        if (r == -EAGAIN) r = -EINPROGRESS;
        if (!r) {
            int e = 0;
            uint32_t n = 4;
            k.s->getopt(SOL_SOCKET, SO_ERROR, &e, &n);
            r = -e;
        }
    }
    return (int)ret(r);
}
int lx_listen(int fd, int n) { Sock k(fd); return (int)ret(k.bad ? k.bad : k.s->listen(n)); }
int lx_accept4(int fd, lx_sockaddr* a, uint32_t* l, int fl) {
    Sock k(fd);
    if (k.bad) return (int)ret(k.bad);
    Obj* n = nullptr;
    const int64_t r = blocking(k.o.get(), [&] { return k.s->accept(&n); }, k.s->rcvtimeo);
    if (r < 0) return (int)ret(r);
    if (a && l && sock_ops(n)->sockname(a, l, true) < 0) *l = 0;
    if (fl & SOCK_NONBLOCK) n->flags |= O_NONBLOCK;
    return ret(install(n, fl & SOCK_CLOEXEC));
}
int lx_accept(int fd, lx_sockaddr* a, uint32_t* l) { return lx_accept4(fd, a, l, 0); }
int lx_shutdown(int fd, int how) { Sock k(fd); return (int)ret(k.bad ? k.bad : k.s->shutdown(how)); }
int lx_setsockopt(int fd, int lvl, int name, const void* v, uint32_t l) {
    Sock k(fd);
    if (k.bad) return (int)ret(k.bad);
    if (!v && l) return ret(-EFAULT);
    if (lvl == SOL_SOCKET && (name == SO_RCVTIMEO || name == SO_SNDTIMEO)) {
        if (l < sizeof(timeval)) return ret(-EINVAL);
        timeval t;
        memcpy(&t, v, sizeof t);
        if (t.tv_usec < 0 || t.tv_usec >= 1000000) return ret(-EDOM);
        const int64_t ns = (int64_t)t.tv_sec * 1000000000 + (int64_t)t.tv_usec * 1000;
        (name == SO_RCVTIMEO ? k.s->rcvtimeo : k.s->sndtimeo) = ns > 0 ? ns : -1;
        return 0;
    }
    return (int)ret(k.s->setopt(lvl, name, v, l));
}
int lx_getsockopt(int fd, int lvl, int name, void* v, uint32_t* l) {
    Sock k(fd);
    if (k.bad) return (int)ret(k.bad);
    if (!v || !l) return ret(-EFAULT);
    if (lvl == SOL_SOCKET && (name == SO_RCVTIMEO || name == SO_SNDTIMEO)) {
        const int64_t ns = std::max<int64_t>(name == SO_RCVTIMEO ? k.s->rcvtimeo : k.s->sndtimeo, 0);
        timeval t{};
        t.tv_sec = (long)(ns / 1000000000);
        t.tv_usec = (long)(ns / 1000 % 1000000);
        put_name(v, l, &t, std::min<size_t>(*l, sizeof t));
        return 0;
    }
    return (int)ret(k.s->getopt(lvl, name, v, l));
}
int lx_getpeername(int fd, lx_sockaddr* a, uint32_t* l) { Sock k(fd); return (int)ret(k.bad ? k.bad : k.s->sockname(a, l, true)); }
int lx_getsockname(int fd, lx_sockaddr* a, uint32_t* l) { Sock k(fd); return (int)ret(k.bad ? k.bad : k.s->sockname(a, l, false)); }
ssize_t lx_sendmsg(int fd, const lx_msghdr* m, int fl) { return (ssize_t)ret(send_all(fd, m, fl)); }
ssize_t lx_recvmsg(int fd, lx_msghdr* m, int fl) { return (ssize_t)ret(recv_some(fd, m, fl)); }
ssize_t lx_sendto(int fd, const void* b, size_t n, int fl, const lx_sockaddr* a, uint32_t l) {
    lx_iovec v{const_cast<void*>(b), n};
    lx_msghdr m{};
    m.msg_iov = &v;
    m.msg_iovlen = 1;
    m.msg_name = const_cast<lx_sockaddr*>(a);
    m.msg_namelen = a ? l : 0;
    return (ssize_t)ret(send_all(fd, &m, fl));
}
ssize_t lx_recvfrom(int fd, void* b, size_t n, int fl, lx_sockaddr* a, uint32_t* l) {
    lx_iovec v{b, n};
    lx_msghdr m{};
    m.msg_iov = &v;
    m.msg_iovlen = 1;
    m.msg_name = l ? a : nullptr;
    m.msg_namelen = a && l ? *l : 0;
    const int64_t r = recv_some(fd, &m, fl);
    if (r >= 0 && a && l) *l = m.msg_namelen;
    return (ssize_t)ret(r);
}
ssize_t lx_send(int fd, const void* b, size_t n, int fl) { return lx_sendto(fd, b, n, fl, nullptr, 0); }
ssize_t lx_recv(int fd, void* b, size_t n, int fl) { return lx_recvfrom(fd, b, n, fl, nullptr, nullptr); }

uint16_t lx_htons(uint16_t v) { return __builtin_bswap16(v); }
uint16_t lx_ntohs(uint16_t v) { return __builtin_bswap16(v); }
uint32_t lx_htonl(uint32_t v) { return __builtin_bswap32(v); }
uint32_t lx_ntohl(uint32_t v) { return __builtin_bswap32(v); }
int lx_inet_pton(int af, const char* s, void* out) {
    if (af != AF_INET && af != AF_INET6) return ret(-EAFNOSUPPORT);
    start_winsock();
    return ::inet_pton(af == AF_INET6 ? W_AF_INET6 : AF_INET, s, out) == 1;
}
const char* lx_inet_ntop(int af, const void* a, char* out, uint32_t n) {
    if (af != AF_INET && af != AF_INET6) { errno = EAFNOSUPPORT; return nullptr; }
    start_winsock();
    char b[INET6_ADDRSTRLEN];
    if (!::inet_ntop(af == AF_INET6 ? W_AF_INET6 : AF_INET, const_cast<void*>(a), b, sizeof b) || strlen(b) >= n) { errno = ENOSPC; return nullptr; }
    return strcpy(out, b);
}
uint32_t lx_inet_addr(const char* s) { start_winsock(); return ::inet_addr(s); }
unsigned lx_if_nametoindex(const char* name) {
    if (!strcmp(name, "lo")) return 1;
    errno = ENODEV;
    return 0;
}
char* lx_if_indextoname(unsigned ix, char* name) {
    if (ix == 1) return strcpy(name, "lo");
    errno = ENXIO;
    return nullptr;
}
}
