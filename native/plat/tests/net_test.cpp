// Loopback only: peer links over socketpair and named sockets, long AF_UNIX paths, rights passing,
// half close, urgent data, SIGPIPE, SO_ERROR, kqueue with sockets. Ordinary, valid calls only.
// The guest syscalls themselves (kern/bsd_net.cpp) and the interface list (net/net.cpp) need the whole
// core: the guest nettest covers them.
#include <cstdio>

#ifdef __APPLE__
int main() {
    puts("net_test: Linux only (on Apple the guest's socket ABI is the host's)");
    return 0;
}
#else
#include <arpa/inet.h>
#include <ifaddrs.h>
#include <net/if.h>
#include <poll.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <sys/un.h>

#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

#include "kern/guest_abi.h"
#include "kern/hostio.h"
#include "plat/errno_map.h"
#include "plat/sock_abi.h"

namespace kern {
bool host_sockinfo(int hfd, uint64_t* so, uint64_t* conn);
void sock_peer_forget(int hfd);
void sock_peer_pair(int a, int b);
void sock_peer_listen(int hfd);
bool sock_peer_connecting(int hfd, const sockaddr* to, socklen_t tolen);
void sock_peer_connect_failed(int hfd);
void sock_peer_accepted(int hfd);
}
namespace io = kern::hostio;
namespace gabi = kern::gabi;
namespace ps = plat::sock;

static int fails, checks;
#define CHECK(x) do { checks++; if (!(x)) { fails++; printf("FAIL line %d: %s (errno %s)\n", __LINE__, #x, strerror(errno)); } } while (0)

static uint64_t so_of(int fd) { uint64_t v = 0; return kern::host_sockinfo(fd, &v, nullptr) ? v : 0; }
static uint64_t conn_of(int fd) { uint64_t v = 0; return kern::host_sockinfo(fd, nullptr, &v) ? v : 0; }

// A guest sockaddr_un {len, family, path} -> host.
static bool guest_un(const std::string& path, sockaddr_storage* out, socklen_t* len) {
    std::vector<uint8_t> g(2 + path.size());
    g[0] = (uint8_t)g.size();
    g[1] = gabi::AF_UNIX_;
    memcpy(g.data() + 2, path.data(), path.size());
    return ps::addr_to_host(g.data(), (uint32_t)g.size(), out, len);
}

static void pairs() {
    int sv[2];
    CHECK(!io::socketpair(AF_UNIX, SOCK_STREAM, 0, sv));
    CHECK(conn_of(sv[0]) == 0);
    kern::sock_peer_pair(sv[0], sv[1]);
    CHECK(so_of(sv[0]) && so_of(sv[0]) != so_of(sv[1]));
    CHECK(conn_of(sv[0]) == so_of(sv[1]) && conn_of(sv[1]) == so_of(sv[0]));
    const int d = dup(sv[0]);
    CHECK(so_of(d) == so_of(sv[0]) && conn_of(d) == so_of(sv[1]));
    io::close(d);
    int f = open("/dev/null", O_RDONLY);
    CHECK(!so_of(f));   // not a socket
    close(f);

    // Rights passing, through the guest's 12-byte control header both ways.
    int other[2];
    CHECK(!io::socketpair(AF_UNIX, SOCK_STREAM, 0, other));
    struct { uint32_t len; int32_t level, type, fd; } g{16, gabi::SOL_SOCKET_, gabi::SCM_RIGHTS_, 1000};
    std::vector<uint8_t> h;
    CHECK(ps::control_to_host(&g, sizeof g, h, [&](int gfd) { return gfd == 1000 ? other[0] : -1; }) == 0);
    char byte = 'r';
    iovec v{&byte, 1};
    msghdr m{};
    m.msg_iov = &v;
    m.msg_iovlen = 1;
    m.msg_control = h.data();
    m.msg_controllen = h.size();
    CHECK(io::sendmsg(sv[0], &m, MSG_NOSIGNAL) == 1);
    alignas(cmsghdr) uint8_t hc[ps::kHostControlCap];
    m.msg_control = hc;
    m.msg_controllen = sizeof hc;
    CHECK(io::recvmsg(sv[1], &m, 0) == 1);
    uint8_t gc[64];
    bool trunc = true;
    int got = -1;
    const size_t n = ps::control_to_guest_abi(m, gc, sizeof gc, [&](int fd) { got = fd; return 7; }, &trunc, false);
    CHECK(n == 16 && !trunc && got >= 0);
    int gfd = 0;
    memcpy(&gfd, gc + 12, 4);
    CHECK(gfd == 7);
    CHECK(so_of(got) == so_of(other[0]));
    CHECK((ps::recv_flags_to_guest(gabi::MSG_DONTWAIT_, m.msg_flags) & gabi::MSG_DONTWAIT_) != 0);
    for (int fd : {sv[0], sv[1], other[0], other[1], got}) io::close(fd);
}

static void named() {
    sockaddr_storage sa;
    socklen_t l;
    CHECK(guest_un("peer.sock", &sa, &l));
    const int srv = io::socket(AF_UNIX, SOCK_STREAM, 0);
    CHECK(!io::bind(srv, (sockaddr*)&sa, l));
    CHECK(!io::listen(srv, 8));
    kern::sock_peer_listen(srv);

    const int c = io::socket(AF_UNIX, SOCK_STREAM, 0);
    kern::sock_peer_forget(c);
    CHECK(kern::sock_peer_connecting(c, (sockaddr*)&sa, l));
    CHECK(!io::connect(c, (sockaddr*)&sa, l));
    CHECK(conn_of(c) == so_of(srv));   // before accept: the listener
    sockaddr_storage from;
    socklen_t fl = sizeof from;
    const int a = io::accept(srv, (sockaddr*)&from, &fl);
    CHECK(a >= 0);
    kern::sock_peer_forget(a);
    kern::sock_peer_accepted(a);
    CHECK(conn_of(a) == so_of(c) && conn_of(c) == so_of(a));
    CHECK(!kern::sock_peer_connecting(c, (sockaddr*)&sa, l));   // already connected: left alone
    CHECK(conn_of(c) == so_of(a));

    // A connect that fails leaves no link.
    const int x = io::socket(AF_UNIX, SOCK_STREAM, 0);
    sockaddr_storage no;
    socklen_t nl;
    CHECK(guest_un("nobody.sock", &no, &nl));
    CHECK(kern::sock_peer_connecting(x, (sockaddr*)&no, nl));
    CHECK(io::connect(x, (sockaddr*)&no, nl) < 0 && errno == ENOENT);
    kern::sock_peer_connect_failed(x);
    CHECK(conn_of(x) == 0);
    // Autobound by the failed try: the second one still works and is found by that name.
    CHECK(kern::sock_peer_connecting(x, (sockaddr*)&sa, l));
    CHECK(!io::connect(x, (sockaddr*)&sa, l));
    fl = sizeof from;
    const int b = io::accept(srv, (sockaddr*)&from, &fl);
    kern::sock_peer_accepted(b);
    CHECK(conn_of(b) == so_of(x) && conn_of(x) == so_of(b));

    const int dg = io::socket(AF_UNIX, SOCK_DGRAM, 0);
    CHECK(!kern::sock_peer_connecting(dg, (sockaddr*)&sa, l));   // no credentials for datagrams
    for (int fd : {srv, c, a, x, b, dg}) io::close(fd);
    unlink("peer.sock");
}

static void long_paths() {
    for (size_t n : {104, 107, 108}) {
        const std::string path(n, 'p');
        sockaddr_storage sa;
        socklen_t l;
        CHECK(guest_un(path, &sa, &l));
        const int s = io::socket(AF_UNIX, SOCK_STREAM, 0);
        CHECK(!io::bind(s, (sockaddr*)&sa, l));
        sockaddr_storage back{};
        socklen_t bl = sizeof back;
        CHECK(!io::getsockname(s, (sockaddr*)&back, &bl));
        uint8_t g[128] = {};
        const uint32_t gl = ps::addr_to_guest((sockaddr*)&back, bl, g, sizeof g);
        CHECK(gl >= 2 + n && g[1] == gabi::AF_UNIX_ && !memcmp(g + 2, path.data(), n));
        io::close(s);
        unlink(path.c_str());
    }
    sockaddr_storage sa;
    socklen_t l;
    CHECK(!guest_un(std::string(109, 'p'), &sa, &l) && errno == ENAMETOOLONG);
}

// A connected TCP pair over 127.0.0.1.
static void tcp_pair(int out[2]) {
    sockaddr_in a{};
    a.sin_family = AF_INET;
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    socklen_t l = sizeof a;
    const int srv = io::socket(AF_INET, SOCK_STREAM, 0);
    CHECK(!io::bind(srv, (sockaddr*)&a, l) && !io::listen(srv, 1) && !io::getsockname(srv, (sockaddr*)&a, &l));
    out[0] = io::socket(AF_INET, SOCK_STREAM, 0);
    CHECK(!io::connect(out[0], (sockaddr*)&a, l));
    out[1] = io::accept(srv, nullptr, nullptr);
    CHECK(out[1] >= 0);
    io::close(srv);
}

static void half_close_urgent_sigpipe() {
    int t[2];
    tcp_pair(t);
    const int oob = ps::msg_flags_to_host(gabi::MSG_OOB_, nullptr);
    CHECK(io::sendto(t[0], "!", 1, oob | MSG_NOSIGNAL, nullptr, 0) == 1);
    pollfd p{t[1], POLLPRI, 0};
    CHECK(io::poll(&p, 1, 2000) == 1 && (p.revents & POLLPRI));
    char c = 0;
    CHECK(io::recvfrom(t[1], &c, 1, oob, nullptr, nullptr) == 1 && c == '!');

    CHECK(!io::shutdown(t[0], SHUT_WR));
    p = {t[1], POLLIN | 0x2000 /* POLLRDHUP */, 0};
    CHECK(io::poll(&p, 1, 2000) == 1 && (p.revents & 0x2000));
    CHECK(io::recvfrom(t[1], &c, 1, 0, nullptr, nullptr) == 0);
    CHECK(io::sendto(t[1], "k", 1, MSG_NOSIGNAL, nullptr, 0) == 1);   // the other direction stays open
    CHECK(io::recvfrom(t[0], &c, 1, 0, nullptr, nullptr) == 1 && c == 'k');
    io::close(t[0]);
    io::close(t[1]);

    // SIGPIPE keeps its default action here: a send that raised it would end the test.
    int sv[2];
    CHECK(!io::socketpair(AF_UNIX, SOCK_STREAM, 0, sv));
    io::close(sv[1]);
    CHECK(io::sendto(sv[0], "x", 1, MSG_NOSIGNAL, nullptr, 0) < 0 && errno == EPIPE);
    io::close(sv[0]);
}

static int wait1(int kq, struct kevent* ev) {
    timespec ts{2, 0};
    return kevent(kq, nullptr, 0, ev, 1, &ts);
}

static void kqueue_sockets() {
    const int kq = kqueue();
    CHECK(kq >= 0);
    int sv[2];
    CHECK(!io::socketpair(AF_UNIX, SOCK_STREAM, 0, sv));
    struct kevent ch, ev;
    EV_SET(&ch, sv[0], EVFILT_READ, EV_ADD, 0, 0, nullptr);
    CHECK(!kevent(kq, &ch, 1, nullptr, 0, nullptr));
    CHECK(io::write(sv[1], "abc", 3) == 3);
    CHECK(wait1(kq, &ev) == 1 && ev.ident == (uintptr_t)sv[0] && ev.data == 3);
    char buf[8];
    CHECK(io::read(sv[0], buf, sizeof buf) == 3);
    io::close(sv[1]);
    CHECK(wait1(kq, &ev) == 1 && (ev.flags & EV_EOF));
    // dup2 over a watched descriptor drops its knote (net.cpp revive_udp).
    int s2[2];
    CHECK(!io::socketpair(AF_UNIX, SOCK_STREAM, 0, s2));
    CHECK(io::dup2(s2[0], sv[0]) == sv[0]);
    timespec zero{};
    CHECK(kevent(kq, nullptr, 0, &ev, 1, &zero) == 0);
    for (int fd : {sv[0], s2[0], s2[1]}) io::close(fd);

    // A refused non-blocking connect: the error reaches SO_ERROR once, translated once.
    sockaddr_in a{};
    a.sin_family = AF_INET;
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    socklen_t l = sizeof a;
    const int closed = io::socket(AF_INET, SOCK_STREAM, 0);
    CHECK(!io::bind(closed, (sockaddr*)&a, l) && !io::getsockname(closed, (sockaddr*)&a, &l));   // never listens
    const int c = io::socket(AF_INET, SOCK_STREAM, 0);
    CHECK(!io::fcntl(c, F_SETFL, O_NONBLOCK));
    CHECK(io::connect(c, (sockaddr*)&a, l) < 0 && errno == EINPROGRESS);
    EV_SET(&ch, c, EVFILT_WRITE, EV_ADD, 0, 0, nullptr);
    CHECK(!kevent(kq, &ch, 1, nullptr, 0, nullptr));
    CHECK(wait1(kq, &ev) == 1 && (ev.flags & EV_EOF));
    int err = 0;
    socklen_t el = sizeof err;
    CHECK(!io::getsockopt(c, SOL_SOCKET, SO_ERROR, &err, &el) && err == ECONNREFUSED);
    int g = 0;
    uint32_t gl = 0;
    CHECK(!ps::opt_value_to_guest(gabi::SOL_SOCKET_, gabi::SO_ERROR_, &err, el, ps::OptCtx{}, &g, 4, &gl));
    CHECK(gl == 4 && g == plat::darwin_errno(ECONNREFUSED) && g == 61);
    for (int fd : {c, closed, kq}) io::close(fd);
}

// A listener on every address that only this machine reaches: 127.0.0.1 and ::1 get in, this machine's own network
// address (as a stranger's would) does not.
static void local_only() {
    for (int fam : {AF_INET, AF_INET6}) {
        const int srv = io::socket(fam, SOCK_STREAM, 0);
        sockaddr_in6 a6{};
        sockaddr_in a4{};
        a6.sin6_family = AF_INET6;
        a4.sin_family = AF_INET;
        sockaddr* a = fam == AF_INET ? (sockaddr*)&a4 : (sockaddr*)&a6;
        socklen_t l = fam == AF_INET ? sizeof a4 : sizeof a6;
        CHECK(!io::bind(srv, a, l) && plat::sock::local_only(srv) && !io::listen(srv, 8) && !io::getsockname(srv, a, &l));
        const in_port_t port = fam == AF_INET ? a4.sin_port : a6.sin6_port;
        auto reaches = [](const sockaddr* to, socklen_t tl) {
            const int c = io::socket(to->sa_family, SOCK_STREAM | SOCK_NONBLOCK, 0);
            pollfd p{c, POLLOUT, 0};
            int err = 0;
            socklen_t el = sizeof err;
            const bool ok = (!io::connect(c, to, tl) || errno == EINPROGRESS) && poll(&p, 1, 400) == 1 &&
                            !getsockopt(c, SOL_SOCKET, SO_ERROR, &err, &el) && !err;
            io::close(c);
            return ok;
        };
        sockaddr_in v4{};
        v4.sin_family = AF_INET;
        v4.sin_port = port;
        v4.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        CHECK(reaches((sockaddr*)&v4, sizeof v4));   // over an IPv6 listener too
        if (fam == AF_INET6) {
            sockaddr_in6 v6{};
            v6.sin6_family = AF_INET6;
            v6.sin6_port = port;
            v6.sin6_addr = in6addr_loopback;
            CHECK(reaches((sockaddr*)&v6, sizeof v6));
        }
        // Without filters it is the loopback device alone, and this machine's own address comes in over that too.
        char dev[IFNAMSIZ] = "";
        socklen_t dl = sizeof dev;
        if (!getsockopt(srv, SOL_SOCKET, SO_BINDTODEVICE, dev, &dl) && !strcmp(dev, "lo")) {
            puts("local_only: no socket filters here, the loopback device instead");
            io::close(srv);
            continue;
        }
        ifaddrs* ifs = nullptr;
        int others = 0;
        getifaddrs(&ifs);
        for (ifaddrs* i = ifs; i; i = i->ifa_next)
            if (i->ifa_addr && i->ifa_addr->sa_family == AF_INET && !(i->ifa_flags & IFF_LOOPBACK) && (i->ifa_flags & IFF_UP)) {
                v4.sin_addr = ((sockaddr_in*)i->ifa_addr)->sin_addr;
                CHECK(!reaches((sockaddr*)&v4, sizeof v4));
                others++;
            }
        if (ifs) freeifaddrs(ifs);
        if (!others) puts("local_only: no network address here, only loopback tried");
        io::close(srv);
    }
}

int main() {
    const char* t = getenv("TMPDIR");
    std::string tmpl = std::string(t ? t : "/tmp") + "/net_test.XXXXXX";
    if (!mkdtemp(tmpl.data()) || chdir(tmpl.c_str())) { perror("net_test: scratch folder"); return 1; }
    pairs();
    named();
    long_paths();
    half_close_urgent_sigpipe();
    kqueue_sockets();
    local_only();
    if (!chdir("..")) rmdir(tmpl.c_str());
    printf("net_test: %d checks, %d failed\n", checks, fails);
    return fails != 0;
}
#endif
