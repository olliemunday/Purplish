// T13: one kqueue behaviour log for macOS (the real kqueue) and Linux (plat/linux/kqueue.cpp).
//   kqueue_test            the common log: valid, ordinary calls, one scenario at a time. diff the two.
//   kqueue_test --linux    not on Apple: invalid arguments, races, limits. Expected behaviour is
//                          taken from the XNU source ("from source"), never run on a Mac.
//   kqueue_test --stress N not on Apple: N seconds of threads adding, deleting, closing, waiting.
//   kqueue_test --bench    not on Apple: cost per call.
// The log holds no pids, addresses, fd numbers or raw times.
#include <sys/types.h>
#include <sys/event.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/un.h>
#include <arpa/inet.h>
#include <netinet/in.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <termios.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <mutex>
#include <ctime>
#include <map>
#include <string>
#include <thread>
#include <vector>

#ifndef EV_UDATA_SPECIFIC
#define EV_UDATA_SPECIFIC 0x100
#endif
#ifndef EV_DISPATCH2
#define EV_DISPATCH2 (EV_DISPATCH | EV_UDATA_SPECIFIC)
#endif
#ifndef EV_VANISHED
#define EV_VANISHED 0x200
#endif
#ifndef EVFILT_SOCK
#define EVFILT_SOCK (-13)
#endif
#ifndef NOTE_CONNRESET
#define NOTE_CONNRESET 0x1
#define NOTE_READCLOSED 0x2
#define NOTE_WRITECLOSED 0x4
#endif

#ifndef __APPLE__
extern "C" int plat_kqueue_so_error(int fd);   // plat/linux/kqueue.cpp: the socket error it took for fflags
#endif

namespace {

// --- helpers -----------------------------------------------------------------------------------

std::map<uint64_t, std::string> g_names;   // ident -> label in the log
std::mutex g_names_mu;                      // the stress run closes from several threads

void xclose(int fd) {   // what kern::hostio::close does
#ifndef __APPLE__
    plat_kqueue_fd_closed(fd);
#endif
    {
        std::lock_guard<std::mutex> g(g_names_mu);
        g_names.erase((uint64_t)fd);
    }
    close(fd);
}

int name(int fd, const char* n) {
    std::lock_guard<std::mutex> g(g_names_mu);
    g_names[(uint64_t)fd] = n;
    return fd;
}

void msleep(int ms) { usleep((useconds_t)ms * 1000); }

int64_t now_ms() {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (int64_t)t.tv_sec * 1000 + t.tv_nsec / 1000000;
}

const char* err_name(int e) {
    static char buf[32];
    switch (e) {
    case 0: return "0";
    case ENOENT: return "ENOENT";
    case EBADF: return "EBADF";
    case EINVAL: return "EINVAL";
    case EINTR: return "EINTR";
    case EINPROGRESS: return "EINPROGRESS";
    case ECONNREFUSED: return "ECONNREFUSED";
    case ECONNRESET: return "ECONNRESET";
    case EPIPE: return "EPIPE";
    case EAGAIN: return "EAGAIN";
    case ENOTCONN: return "ENOTCONN";
    case EPERM: return "EPERM";
    case ESRCH: return "ESRCH";
    case ENOMEM: return "ENOMEM";
    default: snprintf(buf, sizeof buf, "errno%d", e); return buf;
    }
}

std::string filter_name(int f) {
    switch (f) {
    case EVFILT_READ: return "READ";
    case EVFILT_WRITE: return "WRITE";
    case EVFILT_VNODE: return "VNODE";
    case EVFILT_TIMER: return "TIMER";
    case EVFILT_USER: return "USER";
    case EVFILT_SOCK: return "SOCK";
    default: return "filter" + std::to_string(f);
    }
}

std::string flag_names(unsigned f) {
    static const struct { unsigned bit; const char* n; } t[] = {
        {EV_ADD, "ADD"}, {EV_DELETE, "DELETE"}, {EV_ENABLE, "ENABLE"}, {EV_DISABLE, "DISABLE"}, {EV_ONESHOT, "ONESHOT"},
        {EV_CLEAR, "CLEAR"}, {EV_RECEIPT, "RECEIPT"}, {EV_DISPATCH, "DISPATCH"}, {EV_UDATA_SPECIFIC, "UDS"},
        {EV_VANISHED, "VANISHED"}, {0x1000, "FLAG0"}, {0x2000, "FLAG1"}, {EV_ERROR, "ERROR"}, {EV_EOF, "EOF"}};
    std::string s;
    for (auto& e : t)
        if (f & e.bit) { if (!s.empty()) s += '|'; s += e.n; }
    return s.empty() ? "0" : s;
}

std::string vnode_names(unsigned f) {
    static const struct { unsigned bit; const char* n; } t[] = {
        {NOTE_DELETE, "DELETE"}, {NOTE_WRITE, "WRITE"}, {NOTE_EXTEND, "EXTEND"}, {NOTE_ATTRIB, "ATTRIB"},
        {NOTE_LINK, "LINK"}, {NOTE_RENAME, "RENAME"}, {NOTE_REVOKE, "REVOKE"}};
    std::string s;
    for (auto& e : t)
        if (f & e.bit) { if (!s.empty()) s += '|'; s += e.n; }
    return s.empty() ? "0" : s;
}

// How to print `data`: platforms differ in buffer sizes and timing.
enum Data { kExact, kPositive, kAtLeast, kNone };

std::string ev_string(const struct kevent& e, Data how, int64_t least) {
    std::string s = "{";
    if (e.filter == EVFILT_USER || e.filter == EVFILT_TIMER) s += "#" + std::to_string((uint64_t)e.ident);
    else {
        auto it = g_names.find((uint64_t)e.ident);
        s += it != g_names.end() ? it->second : "?";
    }
    s += " " + filter_name(e.filter) + " " + flag_names(e.flags);
    char b[64];
    if (e.flags & EV_ERROR) { s += std::string(" err=") + err_name((int)e.data); }
    else {
        if (e.filter == EVFILT_VNODE) s += " ff=" + vnode_names(e.fflags);
        else if ((e.filter == EVFILT_READ || e.filter == EVFILT_WRITE) && (e.flags & EV_EOF) && e.fflags)
            s += std::string(" ff=") + err_name((int)e.fflags);
        else { snprintf(b, sizeof b, " ff=0x%x", e.fflags); s += b; }
        int64_t d = (int64_t)e.data;
        if (how == kExact) s += " data=" + std::to_string(d);
        else if (how == kPositive) s += d > 0 ? " data>0" : (d == 0 ? " data=0" : " data<0");
        else if (how == kAtLeast) s += d >= least ? " data>=" + std::to_string(least) : " data=" + std::to_string(d);
    }
    snprintf(b, sizeof b, " ud=%llu}", (unsigned long long)(uintptr_t)e.udata);
    return s + b;
}

struct timespec ts_ms(int ms) { return {ms / 1000, (long)(ms % 1000) * 1000000}; }

// kevent() with no changes; prints what came back. Events are sorted: their order is not part of the log.
int W(int kq, const char* label, int ms = 40, Data how = kExact, int64_t least = 0, int max = 8) {
    struct kevent ev[32];
    struct timespec t = ts_ms(ms);
    int n = kevent(kq, nullptr, 0, ev, max, &t);
    if (n < 0) { printf("  %s: -1 %s\n", label, err_name(errno)); return n; }
    std::vector<std::string> v;
    for (int i = 0; i < n; i++) v.push_back(ev_string(ev[i], how, least));
    std::sort(v.begin(), v.end());
    printf("  %s: %d", label, n);
    for (auto& s : v) printf(" %s", s.c_str());
    printf("\n");
    return n;
}

// One change, no event list. Prints only an error.
int C(int kq, uint64_t ident, int filter, unsigned flags, unsigned fflags = 0, int64_t data = 0, uintptr_t ud = 0) {
    struct kevent c;
    EV_SET(&c, ident, filter, flags, fflags, data, (void*)ud);
    int r = kevent(kq, &c, 1, nullptr, 0, nullptr);
    if (r < 0) printf("  change %s %s: -1 %s\n", filter_name(filter).c_str(), flag_names(flags).c_str(), err_name(errno));
    return r;
}

void poll_line(const char* label, int fd) {
    pollfd p{fd, POLLIN, 0};
    int r = poll(&p, 1, 0);
    printf("  %s: %s\n", label, r == 1 && (p.revents & POLLIN) ? "readable" : "not readable");
}

int new_kq(const char* n = "kq") { return name(kqueue(), n); }
void section(const char* s) { printf("== %s\n", s); }

void nonblock(int fd) { fcntl(fd, F_SETFL, fcntl(fd, F_GETFL) | O_NONBLOCK); }

void mkpipe(int p[2], const char* r = "rd", const char* w = "wr") {
    if (pipe(p)) { perror("pipe"); exit(1); }
    name(p[0], r);
    name(p[1], w);
}

void mksock(int s[2]) {
    if (socketpair(AF_UNIX, SOCK_STREAM, 0, s)) { perror("socketpair"); exit(1); }
    name(s[0], "a");
    name(s[1], "b");
}

void put(int fd, const char* s) {
    if (write(fd, s, strlen(s)) != (ssize_t)strlen(s)) printf("  write failed: %s\n", err_name(errno));
}

void take(int fd, size_t n) {
    std::vector<char> b(n);
    if (read(fd, b.data(), n) < 0) printf("  read failed: %s\n", err_name(errno));
}

size_t fill(int fd) {   // fd nonblocking
    char b[1024];
    memset(b, 'x', sizeof b);
    size_t total = 0;
    for (;;) {
        ssize_t n = write(fd, b, sizeof b);
        if (n <= 0) break;
        total += (size_t)n;
    }
    return total;
}

void drain(int fd) {   // fd nonblocking
    char b[4096];
    while (read(fd, b, sizeof b) > 0) {}
}

// read(), as kern::hostio::read has to do it off Apple (T26): the error kevent() took comes back first.
void read_line(const char* label, int fd) {
    char b[64];
    ssize_t n = read(fd, b, sizeof b);
    int e = errno;
#ifndef __APPLE__
    if (n == 0) {
        if (int taken = plat_kqueue_so_error(fd)) n = -1, e = taken;
    }
#endif
    printf("  %s: %zd %s\n", label, n, n < 0 ? err_name(e) : "");
}

int so_error(int fd) {
#ifndef __APPLE__
    int stashed = plat_kqueue_so_error(fd);   // what hostio::getsockopt(SO_ERROR) has to do (T26)
    if (stashed > 0) return stashed;
#endif
    int e = 0;
    socklen_t l = sizeof e;
    getsockopt(fd, SOL_SOCKET, SO_ERROR, &e, &l);
    return e;
}

// --- pipes, levels, flags ----------------------------------------------------------------------

void test_pipe_read() {
    section("pipe read, level");
    int kq = new_kq(), p[2];
    mkpipe(p);
    C(kq, p[0], EVFILT_READ, EV_ADD, 0, 0, 1);
    W(kq, "empty");
    put(p[1], "hello");
    W(kq, "5 bytes");
    W(kq, "again");
    poll_line("poll kq with data", kq);
    take(p[0], 2);
    W(kq, "after reading 2");
    take(p[0], 3);
    poll_line("poll kq drained, before kevent", kq);
    W(kq, "drained");
    poll_line("poll kq drained", kq);
    xclose(p[1]);
    W(kq, "writer closed");
    W(kq, "writer closed again");
    xclose(p[0]);
    W(kq, "reader closed");
    xclose(kq);

    kq = new_kq();
    mkpipe(p);
    put(p[1], "abc");
    xclose(p[1]);
    C(kq, p[0], EVFILT_READ, EV_ADD, 0, 0, 2);
    W(kq, "data then EOF");
    take(p[0], 3);
    W(kq, "EOF only");
    xclose(p[0]);
    xclose(kq);
}

void test_pipe_write() {
    section("pipe write");
    int kq = new_kq(), p[2];
    mkpipe(p);
    nonblock(p[0]);
    nonblock(p[1]);
    C(kq, p[1], EVFILT_WRITE, EV_ADD, 0, 0, 1);
    W(kq, "empty pipe", 40, kPositive);
    fill(p[1]);
    W(kq, "full pipe", 40, kPositive);
    poll_line("poll kq, full pipe", kq);
    drain(p[0]);
    W(kq, "drained", 40, kPositive);
    xclose(p[0]);
    W(kq, "reader closed", 40, kNone);
    xclose(p[1]);
    xclose(kq);
}

void test_clear() {
    section("EV_CLEAR");
    int kq = new_kq(), p[2];
    mkpipe(p);
    C(kq, p[0], EVFILT_READ, EV_ADD | EV_CLEAR, 0, 0, 1);
    put(p[1], "abc");
    W(kq, "first");
    W(kq, "no new data");
    poll_line("poll kq", kq);
    put(p[1], "de");
    W(kq, "new data");
    take(p[0], 1);
    W(kq, "after partial read");
    C(kq, p[0], EVFILT_READ, EV_ADD | EV_CLEAR, 0, 0, 2);
    W(kq, "re-ADD with data waiting");
    W(kq, "then");
    C(kq, p[0], EVFILT_READ, EV_ENABLE, 0, 0, 3);
    W(kq, "ENABLE with data waiting");
    xclose(p[1]);
    W(kq, "writer closed");
    W(kq, "writer closed again");
    xclose(p[0]);
    xclose(kq);
}

void test_dispatch() {
    section("EV_DISPATCH");
    int kq = new_kq(), p[2];
    mkpipe(p);
    C(kq, p[0], EVFILT_READ, EV_ADD | EV_DISPATCH, 0, 0, 1);
    put(p[1], "abc");
    W(kq, "first");
    W(kq, "disabled");
    put(p[1], "d");
    W(kq, "new data while disabled");
    poll_line("poll kq while disabled", kq);
    C(kq, p[0], EVFILT_READ, EV_ENABLE | EV_DISPATCH, 0, 0, 2);
    W(kq, "enabled");
    W(kq, "disabled again");
    take(p[0], 4);
    C(kq, p[0], EVFILT_READ, EV_ENABLE | EV_DISPATCH, 0, 0, 3);
    W(kq, "enabled, no data");
    put(p[1], "xy");
    W(kq, "data after enable");
    C(kq, p[0], EVFILT_READ, EV_ADD | EV_DISPATCH, 0, 0, 4);
    W(kq, "re-ADD (no ENABLE flag)");
    xclose(p[0]);
    xclose(p[1]);
    xclose(kq);
}

void test_oneshot_disable() {
    section("EV_ONESHOT, EV_DISABLE, delete while pending");
    int kq = new_kq(), p[2];
    mkpipe(p);
    C(kq, p[0], EVFILT_READ, EV_ADD | EV_ONESHOT, 0, 0, 1);
    put(p[1], "a");
    W(kq, "oneshot");
    W(kq, "gone");
    C(kq, p[0], EVFILT_READ, EV_DELETE);
    C(kq, p[0], EVFILT_READ, EV_ADD | EV_DISABLE, 0, 0, 2);
    W(kq, "added disabled");
    poll_line("poll kq", kq);
    C(kq, p[0], EVFILT_READ, EV_ENABLE, 0, 0, 3);
    W(kq, "enabled");
    C(kq, p[0], EVFILT_READ, EV_DISABLE, 0, 0, 4);
    W(kq, "disabled");
    poll_line("poll kq", kq);
    C(kq, p[0], EVFILT_READ, EV_ADD, 0, 0, 5);
    W(kq, "ADD enables");
    C(kq, p[0], EVFILT_READ, EV_DELETE);
    W(kq, "deleted while pending");
    poll_line("poll kq", kq);
    C(kq, p[0], EVFILT_READ, EV_DELETE);
    C(kq, p[0], EVFILT_READ, EV_ENABLE);
    C(kq, p[0], EVFILT_READ, EV_ADD | EV_ENABLE | EV_CLEAR, 0, 0, 6);
    W(kq, "ADD|ENABLE|CLEAR");
    xclose(p[0]);
    xclose(p[1]);
    xclose(kq);
}

void test_receipt_errors() {
    section("receipts and change errors");
    int kq = new_kq(), p[2];
    mkpipe(p);
    put(p[1], "a");
    struct kevent ch[3], ev[8];
    struct timespec zero{0, 0};
    EV_SET(&ch[0], p[0], EVFILT_READ, EV_ADD | EV_RECEIPT, 0, 0, (void*)1);
    EV_SET(&ch[1], p[1], EVFILT_WRITE, EV_ADD | EV_RECEIPT, 0, 0, (void*)2);
    int n = kevent(kq, ch, 2, ev, 8, &zero);
    printf("  receipts: %d", n);
    for (int i = 0; i < n; i++) printf(" %s", ev_string(ev[i], kExact, 0).c_str());
    printf("\n");
    W(kq, "pending after receipts", 40, kPositive);

    EV_SET(&ch[0], 7, EVFILT_USER, EV_DELETE, 0, 0, (void*)3);
    EV_SET(&ch[1], p[0], EVFILT_READ, EV_ADD, 0, 0, (void*)4);
    n = kevent(kq, ch, 2, ev, 8, &zero);
    printf("  bad+good, room: %d", n);
    for (int i = 0; i < n; i++) printf(" %s", ev_string(ev[i], kExact, 0).c_str());
    printf("\n");

    C(kq, p[0], EVFILT_READ, EV_DELETE);
    C(kq, p[1], EVFILT_WRITE, EV_DELETE);
    EV_SET(&ch[0], 1, EVFILT_USER, EV_ADD, 0, 0, (void*)5);
    EV_SET(&ch[1], 7, EVFILT_USER, EV_DELETE, 0, 0, (void*)6);
    EV_SET(&ch[2], p[0], EVFILT_READ, EV_ADD, 0, 0, (void*)7);
    n = kevent(kq, ch, 3, nullptr, 0, nullptr);
    printf("  good,bad,good with no room: %d %s\n", n, n < 0 ? err_name(errno) : "");
    W(kq, "what was applied");
    C(kq, 1, EVFILT_USER, EV_DELETE);

    EV_SET(&ch[0], 7, EVFILT_USER, EV_DELETE, 0, 0, (void*)8);
    EV_SET(&ch[1], 8, EVFILT_USER, EV_DELETE, 0, 0, (void*)9);
    n = kevent(kq, ch, 2, ev, 1, &zero);
    printf("  two bad, room for one: %d %s\n", n, n < 0 ? err_name(errno) : ev_string(ev[0], kExact, 0).c_str());
    n = kevent(kq, nullptr, 0, nullptr, 0, nullptr);
    printf("  no changes, no room: %d\n", n);
    xclose(p[0]);
    xclose(p[1]);
    xclose(kq);
}

// --- sockets -----------------------------------------------------------------------------------

void test_socketpair() {
    section("unix stream socket");
    int kq = new_kq(), s[2];
    mksock(s);
    C(kq, s[0], EVFILT_READ, EV_ADD, 0, 0, 1);
    C(kq, s[0], EVFILT_WRITE, EV_ADD, 0, 0, 2);
    W(kq, "idle", 40, kPositive);
    put(s[1], "1234");
    W(kq, "4 bytes", 40, kPositive);
    C(kq, s[0], EVFILT_WRITE, EV_DELETE);
    W(kq, "write deleted");
    take(s[0], 4);
    shutdown(s[1], SHUT_WR);
    W(kq, "peer shutdown(WR)");
    C(kq, s[0], EVFILT_WRITE, EV_ADD, 0, 0, 3);
    W(kq, "both knotes", 40, kPositive);
    xclose(s[1]);
    msleep(10);
    W(kq, "peer closed", 40, kNone);
    xclose(s[0]);
    W(kq, "closed");
    xclose(kq);

    kq = new_kq();
    mksock(s);
    C(kq, s[0], EVFILT_READ, EV_ADD, 0, 0, 1);
    shutdown(s[0], SHUT_RD);
    W(kq, "own shutdown(RD)");
    xclose(s[0]);
    xclose(s[1]);
    xclose(kq);

    section("read and write knotes on one fd");
    kq = new_kq();
    mksock(s);
    put(s[1], "zz");
    C(kq, s[0], EVFILT_READ, EV_ADD | EV_CLEAR, 0, 0, 1);
    W(kq, "read, clear");
    C(kq, s[0], EVFILT_WRITE, EV_ADD | EV_CLEAR, 0, 0, 2);
    W(kq, "write added", 40, kPositive);
    W(kq, "nothing new", 40, kPositive);
    put(s[1], "y");
    W(kq, "new data", 40, kPositive);
    C(kq, s[0], EVFILT_READ, EV_DELETE);
    put(s[1], "y");
    W(kq, "read deleted", 40, kPositive);
    xclose(s[0]);
    xclose(s[1]);
    xclose(kq);
}

void test_lowat() {
    section("NOTE_LOWAT");
    int kq = new_kq(), s[2];
    mksock(s);
    C(kq, s[0], EVFILT_READ, EV_ADD, NOTE_LOWAT, 10, 1);
    put(s[1], "1234");
    W(kq, "4 of 10");
    poll_line("poll kq", kq);
    put(s[1], "567890");
    W(kq, "10 of 10");
    W(kq, "again");
    take(s[0], 8);
    W(kq, "below again");
    put(s[1], "12345678");
    W(kq, "10 again");
    take(s[0], 8);
    xclose(s[1]);
    W(kq, "EOF below lowat");
    xclose(s[0]);
    xclose(kq);
}

int tcp_listener(struct sockaddr_in* a) {
    int l = socket(AF_INET, SOCK_STREAM, 0);
    memset(a, 0, sizeof *a);
    a->sin_family = AF_INET;
    a->sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    socklen_t al = sizeof *a;
    if (bind(l, (struct sockaddr*)a, sizeof *a) || listen(l, 8) || getsockname(l, (struct sockaddr*)a, &al)) {
        perror("listener");
        exit(1);
    }
    return name(l, "lsn");
}

int tcp_connect(const struct sockaddr_in& a, const char* n) {
    int c = socket(AF_INET, SOCK_STREAM, 0);
    if (connect(c, (const struct sockaddr*)&a, sizeof a)) perror("connect");
    return name(c, n);
}

void test_tcp() {
    section("tcp");
    int kq = new_kq();
    struct sockaddr_in a;
    int l = tcp_listener(&a);
    C(kq, l, EVFILT_READ, EV_ADD, 0, 0, 1);
    W(kq, "no connection");
    int c1 = tcp_connect(a, "c1"), c2 = tcp_connect(a, "c2");
    msleep(20);
    W(kq, "two waiting");
    int s1 = name(accept(l, nullptr, nullptr), "s1");
    W(kq, "one waiting");
    int s2 = name(accept(l, nullptr, nullptr), "s2");
    W(kq, "none waiting");
    C(kq, l, EVFILT_READ, EV_DELETE);

    C(kq, s1, EVFILT_READ, EV_ADD, 0, 0, 2);
    C(kq, s1, EVFILT_WRITE, EV_ADD, 0, 0, 3);
    W(kq, "connected", 40, kPositive);
    C(kq, s1, EVFILT_WRITE, EV_DELETE);
    put(c1, "hi");
    msleep(20);
    W(kq, "2 bytes");
    take(s1, 2);
    struct linger lg{1, 0};
    setsockopt(c1, SOL_SOCKET, SO_LINGER, &lg, sizeof lg);
    xclose(c1);
    msleep(30);
    W(kq, "reset by peer");
    W(kq, "reset again");
    printf("  SO_ERROR after reset: %s\n", err_name(so_error(s1)));
    xclose(s1);
    {
        int l2 = tcp_listener(&a);
        int cr = tcp_connect(a, "cr");
        int sr = name(accept(l2, nullptr, nullptr), "sr");
        C(kq, sr, EVFILT_READ, EV_ADD, 0, 0, 12);
        struct linger on{1, 0};
        setsockopt(cr, SOL_SOCKET, SO_LINGER, &on, sizeof on);
        xclose(cr);
        msleep(30);
        W(kq, "reset by peer, then read");
        read_line("read after reset", sr);
        read_line("read again", sr);
        W(kq, "knote after the read");
        xclose(sr);
        xclose(l2);
    }

    C(kq, s2, EVFILT_READ, EV_ADD, 0, 0, 4);
    xclose(c2);
    msleep(30);
    W(kq, "peer FIN");
    C(kq, s2, EVFILT_WRITE, EV_ADD, 0, 0, 5);
    W(kq, "write after peer FIN", 40, kPositive);
    xclose(s2);
    xclose(l);

    // connect to a port nobody listens on
    struct sockaddr_in dead;
    int tmp = tcp_listener(&dead);
    xclose(tmp);
    int c = name(socket(AF_INET, SOCK_STREAM, 0), "c3");
    nonblock(c);
    int r = connect(c, (struct sockaddr*)&dead, sizeof dead);
    printf("  connect: %s\n", r == 0 ? "0" : err_name(errno));
    C(kq, c, EVFILT_WRITE, EV_ADD, 0, 0, 6);
    W(kq, "refused, write", 500, kNone);
    printf("  SO_ERROR: %s\n", err_name(so_error(c)));
    printf("  SO_ERROR again: %s\n", err_name(so_error(c)));
    xclose(c);

    c = name(socket(AF_INET, SOCK_STREAM, 0), "c4");
    nonblock(c);
    C(kq, c, EVFILT_READ, EV_ADD, 0, 0, 7);
    W(kq, "read knote on a socket not yet connected", 40, kNone);
    poll_line("poll kq", kq);
    l = tcp_listener(&a);
    connect(c, (struct sockaddr*)&a, sizeof a);
    int s = name(accept(l, nullptr, nullptr), "s3");
    put(s, "yo");
    msleep(20);
    W(kq, "connected later, data");
    xclose(c);
    xclose(s);
    xclose(l);

    // nonblocking connect in progress: write knote fires when it completes
    l = tcp_listener(&a);
    c = name(socket(AF_INET, SOCK_STREAM, 0), "c5");
    nonblock(c);
    connect(c, (struct sockaddr*)&a, sizeof a);
    C(kq, c, EVFILT_WRITE, EV_ADD | EV_ONESHOT, 0, 0, 8);
    W(kq, "connect completes", 500, kPositive);
    printf("  SO_ERROR: %s\n", err_name(so_error(c)));
    xclose(c);
    xclose(l);
    xclose(kq);
}

void test_dgram_unix_listen() {
    section("udp and unix listener");
    int kq = new_kq();
    int u = name(socket(AF_INET, SOCK_DGRAM, 0), "udp");
    struct sockaddr_in a;
    memset(&a, 0, sizeof a);
    a.sin_family = AF_INET;
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    socklen_t al = sizeof a;
    bind(u, (struct sockaddr*)&a, sizeof a);
    getsockname(u, (struct sockaddr*)&a, &al);
    C(kq, u, EVFILT_READ, EV_ADD, 0, 0, 1);
    W(kq, "udp idle");
    int v = socket(AF_INET, SOCK_DGRAM, 0);
    sendto(v, "12345", 5, 0, (struct sockaddr*)&a, sizeof a);
    msleep(20);
    W(kq, "udp 5 bytes", 40, kAtLeast, 5);
    char b[16];
    recv(u, b, sizeof b, 0);
    W(kq, "udp read");
    C(kq, u, EVFILT_WRITE, EV_ADD, 0, 0, 2);
    W(kq, "udp writable", 40, kPositive);
    xclose(u);
    close(v);

    struct sockaddr_un su;
    memset(&su, 0, sizeof su);
    su.sun_family = AF_UNIX;
    strcpy(su.sun_path, "lsock");
    int l = name(socket(AF_UNIX, SOCK_STREAM, 0), "ulsn");
    if (bind(l, (struct sockaddr*)&su, sizeof su) || listen(l, 4)) perror("unix listen");
    C(kq, l, EVFILT_READ, EV_ADD, 0, 0, 3);
    W(kq, "unix listener idle");
    int c = name(socket(AF_UNIX, SOCK_STREAM, 0), "uc");
    if (connect(c, (struct sockaddr*)&su, sizeof su)) perror("unix connect");
    msleep(10);
    W(kq, "one connection");
    int s = name(accept(l, nullptr, nullptr), "us");
    W(kq, "accepted");
    xclose(s);
    xclose(c);
    xclose(l);
    unlink("lsock");
    xclose(kq);
}

void test_evfilt_sock() {
    section("EVFILT_SOCK");
    int kq = new_kq();
    struct sockaddr_in a;
    int l = tcp_listener(&a);
    int c = tcp_connect(a, "c");
    int s = name(accept(l, nullptr, nullptr), "s");
    C(kq, s, EVFILT_SOCK, EV_ADD | EV_CLEAR, NOTE_CONNRESET | NOTE_READCLOSED | NOTE_WRITECLOSED, 0, 1);
    W(kq, "connected", 40, kNone);
    put(c, "data");
    msleep(20);
    W(kq, "data", 40, kNone);
    shutdown(c, SHUT_WR);
    msleep(20);
    W(kq, "peer shutdown(WR)", 40, kNone);
    W(kq, "again", 40, kNone);
    xclose(s);
    xclose(c);
    xclose(l);
    xclose(kq);
}

// What libsystem_network (iOS 7+) asks of a socket it connects: 0x1839.
const uint32_t kConnNotes = NOTE_CONNRESET | 0x8 /*TIMEOUT*/ | 0x10 /*NOSRCADDR*/ | 0x20 /*IFDENIED*/ | 0x800 /*CONNECTED*/ | 0x1000 /*DISCONNECTED*/;

void test_sock_connect() {
    section("EVFILT_SOCK of a connection");
    int kq = new_kq();
    struct sockaddr_in a;
    int l = tcp_listener(&a);
    int c = name(socket(AF_INET, SOCK_STREAM, 0), "c");
    fcntl(c, F_SETFL, O_NONBLOCK);
    C(kq, c, EVFILT_SOCK, EV_ADD | EV_CLEAR, kConnNotes, 0, 1);
    W(kq, "before connect", 40, kNone);
    if (connect(c, (struct sockaddr*)&a, sizeof a) && errno != EINPROGRESS) perror("connect");
    W(kq, "connected", 500, kNone);
    W(kq, "connected, once only", 40, kNone);
    int s = name(accept(l, nullptr, nullptr), "s");
    put(s, "data");
    W(kq, "data", 40, kNone);
    int kq2 = new_kq();
    C(kq2, c, EVFILT_SOCK, EV_ADD | EV_CLEAR, kConnNotes, 0, 2);
    W(kq2, "added when connected", 40, kNone);
    C(kq2, c, EVFILT_SOCK, EV_ADD | EV_CLEAR, kConnNotes | NOTE_READCLOSED | NOTE_WRITECLOSED, 0, 2);
    W(kq2, "asked again for more", 40, kNone);
    xclose(s);
    msleep(30);
    W(kq, "peer closed", 40, kNone);
    W(kq2, "peer closed, more flags", 40, kNone);
    shutdown(c, SHUT_WR);
    msleep(30);
    W(kq, "both ends closed", 40, kNone);
    W(kq2, "both ends closed, more flags", 40, kNone);
    xclose(c);
    xclose(l);   // nobody listens there now

    c = name(socket(AF_INET, SOCK_STREAM, 0), "c");
    fcntl(c, F_SETFL, O_NONBLOCK);
    C(kq, c, EVFILT_SOCK, EV_ADD | EV_CLEAR, kConnNotes, 0, 3);
    connect(c, (struct sockaddr*)&a, sizeof a);
    W(kq, "refused", 500, kNone);
    W(kq, "refused, once only", 40, kNone);
    xclose(c);
    xclose(kq2);
    xclose(kq);
}

// --- files, devices, fifos, ttys ---------------------------------------------------------------

void test_regular_file() {
    section("regular file");
    int kq = new_kq();
    int w = name(open("f", O_CREAT | O_TRUNC | O_WRONLY, 0644), "w");
    int r = name(open("f", O_RDONLY), "f");
    put(w, "0123456789");
    C(kq, r, EVFILT_READ, EV_ADD, 0, 0, 1);
    W(kq, "10 bytes, offset 0");
    take(r, 4);
    W(kq, "offset 4");
    poll_line("poll kq", kq);
    take(r, 6);
    W(kq, "at end");
    poll_line("poll kq", kq);
    put(w, "abc");
    W(kq, "grown by 3");
    take(r, 3);
    W(kq, "at end again");
    lseek(r, 0, SEEK_SET);
    W(kq, "after lseek to 0, no file change");
    lseek(r, 13, SEEK_SET);
    W(kq, "at end by lseek");
    if (ftruncate(w, 4)) perror("ftruncate");
    W(kq, "truncated below offset");
    C(kq, r, EVFILT_READ, EV_DELETE);

    lseek(r, 0, SEEK_SET);
    C(kq, r, EVFILT_READ, EV_ADD | EV_CLEAR, 0, 0, 2);
    W(kq, "clear, 4 bytes");
    W(kq, "clear, again");
    pwrite(w, "more", 4, 4);
    W(kq, "clear, grown");
    C(kq, r, EVFILT_READ, EV_DELETE);

    C(kq, w, EVFILT_WRITE, EV_ADD, 0, 0, 3);
    W(kq, "write filter", 40, kExact);
    C(kq, w, EVFILT_WRITE, EV_DELETE);
    xclose(w);
    xclose(r);
    unlink("f");

    int z = name(open("/dev/zero", O_RDWR), "zero"), nul = name(open("/dev/null", O_RDWR), "null");
    C(kq, z, EVFILT_READ, EV_ADD, 0, 0, 4);
    W(kq, "/dev/zero read", 40, kNone);
    C(kq, z, EVFILT_READ, EV_DELETE);
    C(kq, nul, EVFILT_READ, EV_ADD, 0, 0, 5);
    C(kq, nul, EVFILT_WRITE, EV_ADD, 0, 0, 6);
    W(kq, "/dev/null", 40, kNone);
    xclose(z);
    xclose(nul);
    xclose(kq);
}

void test_fifo() {
    section("fifo");
    int kq = new_kq();
    unlink("fifo");
    if (mkfifo("fifo", 0600)) perror("mkfifo");
    int r = name(open("fifo", O_RDONLY | O_NONBLOCK), "fr");
    C(kq, r, EVFILT_READ, EV_ADD, 0, 0, 1);
    W(kq, "no writer yet");
    int w = name(open("fifo", O_WRONLY | O_NONBLOCK), "fw");
    W(kq, "writer open");
    put(w, "abc");
    W(kq, "3 bytes");
    xclose(w);
    W(kq, "writer closed, data left");
    take(r, 3);
    W(kq, "writer closed, drained");
    w = name(open("fifo", O_WRONLY | O_NONBLOCK), "fw");
    W(kq, "writer back");
    put(w, "z");
    W(kq, "1 byte");
    C(kq, w, EVFILT_WRITE, EV_ADD, 0, 0, 2);
    W(kq, "write knote", 40, kPositive);
    xclose(r);
    W(kq, "reader closed", 40, kNone);
    xclose(w);
    xclose(kq);
    unlink("fifo");
}

void test_tty() {
    section("tty");
    int m = posix_openpt(O_RDWR | O_NOCTTY);
    if (m < 0 || grantpt(m) || unlockpt(m)) { perror("pty"); return; }
    int s = open(ptsname(m), O_RDWR | O_NOCTTY);
    name(m, "master");
    name(s, "slave");
    struct termios t;
    tcgetattr(s, &t);
    cfmakeraw(&t);
    tcsetattr(s, TCSANOW, &t);
    int kq = new_kq();
    C(kq, s, EVFILT_READ, EV_ADD, 0, 0, 1);
    W(kq, "slave idle");
    put(m, "ab");
    msleep(20);
    W(kq, "2 bytes to slave");
    take(s, 2);
    W(kq, "slave drained");
    C(kq, m, EVFILT_READ, EV_ADD, 0, 0, 2);
    put(s, "xyz");
    msleep(20);
    W(kq, "3 bytes to master");
    take(m, 3);
    C(kq, m, EVFILT_WRITE, EV_ADD, 0, 0, 3);
    W(kq, "master writable", 40, kPositive);
    C(kq, m, EVFILT_WRITE, EV_DELETE);
    xclose(s);
    msleep(20);
    W(kq, "slave closed", 40, kNone);
    xclose(m);
    xclose(kq);
}

// --- fd lifetime -------------------------------------------------------------------------------

void test_dup_close() {
    section("dup, close, reuse, two kqueues");
    int kq = new_kq(), kq2 = new_kq("kq2"), p[2];
    mkpipe(p);
    int d = name(dup(p[0]), "rddup");
    C(kq, p[0], EVFILT_READ, EV_ADD, 0, 0, 1);
    C(kq, d, EVFILT_READ, EV_ADD, 0, 0, 2);
    C(kq2, p[0], EVFILT_READ, EV_ADD, 0, 0, 3);
    put(p[1], "q");
    W(kq, "fd and dup");
    W(kq2, "second kqueue");
    xclose(p[0]);
    W(kq, "original closed");
    W(kq2, "second kqueue after close");
    poll_line("poll kq2", kq2);
    int q[2];
    int old = p[0];
    mkpipe(q, "new", "newwr");
    if (q[0] != old) {
        dup2(q[0], old);
        close(q[0]);
        q[0] = old;
    }
    name(q[0], "new");
    put(q[1], "n");
    W(kq, "number reused, only the dup");
    W(kq2, "number reused");
    C(kq2, q[0], EVFILT_READ, EV_ADD, 0, 0, 4);
    W(kq2, "new knote on the number");
    xclose(d);
    W(kq, "dup closed");
    xclose(q[0]);
    xclose(q[1]);
    xclose(p[1]);
    W(kq2, "all closed");
    xclose(kq);
    xclose(kq2);

    section("size of the event list");
    kq = new_kq();
    int a[2], b[2];
    mkpipe(a, "p1", "w1");
    mkpipe(b, "p2", "w2");
    put(a[1], "1");
    put(b[1], "2");
    C(kq, a[0], EVFILT_READ, EV_ADD, 0, 0, 1);
    C(kq, b[0], EVFILT_READ, EV_ADD, 0, 0, 2);
    struct kevent e1, e2, e3;
    struct timespec zero{0, 0};
    int n1 = kevent(kq, nullptr, 0, &e1, 1, &zero), n2 = kevent(kq, nullptr, 0, &e2, 1, &zero),
        n3 = kevent(kq, nullptr, 0, &e3, 1, &zero);
    printf("  room for one, three calls: %d %d %d, 1st/2nd differ %s, 1st/3rd same %s\n", n1, n2, n3,
           e1.ident != e2.ident ? "yes" : "no", e1.ident == e3.ident ? "yes" : "no");
    C(kq, 5, EVFILT_USER, EV_ADD, NOTE_TRIGGER, 0, 3);
    std::map<std::string, int> seen;
    for (int i = 0; i < 9; i++) {
        struct kevent e;
        if (kevent(kq, nullptr, 0, &e, 1, &zero) == 1) seen[ev_string(e, kExact, 0)]++;
    }
    printf("  three ready, room for one, nine calls:");
    for (auto& [s, n] : seen) printf(" %s x%d", s.c_str(), n);
    printf("\n");
    W(kq, "room for all");
    xclose(a[0]);
    xclose(a[1]);
    xclose(b[0]);
    xclose(b[1]);
    xclose(kq);
}

// --- EV_UDATA_SPECIFIC / EV_DISPATCH2 ----------------------------------------------------------

void test_udata_specific() {
    section("EV_UDATA_SPECIFIC and EV_DISPATCH2");
    int kq = new_kq(), p[2];
    mkpipe(p);
    C(kq, p[0], EVFILT_READ, EV_ADD | EV_UDATA_SPECIFIC, 0, 0, 1);
    C(kq, p[0], EVFILT_READ, EV_ADD | EV_UDATA_SPECIFIC, 0, 0, 2);
    put(p[1], "a");
    W(kq, "two knotes by udata");
    C(kq, p[0], EVFILT_READ, EV_DELETE | EV_UDATA_SPECIFIC, 0, 0, 1);
    W(kq, "first deleted");
    C(kq, p[0], EVFILT_READ, EV_DELETE | EV_UDATA_SPECIFIC, 0, 0, 2);
    W(kq, "both deleted");

    C(kq, p[0], EVFILT_READ, EV_ADD | EV_DISPATCH2, 0, 0, 3);
    W(kq, "dispatch2");
    C(kq, p[0], EVFILT_READ, EV_DELETE | EV_UDATA_SPECIFIC | EV_DISPATCH, 0, 0, 3);
    W(kq, "deferred delete, still disabled");
    C(kq, p[0], EVFILT_READ, EV_ENABLE | EV_DISPATCH2, 0, 0, 3);
    W(kq, "enabled");
    W(kq, "after");
    C(kq, p[0], EVFILT_READ, EV_DELETE | EV_UDATA_SPECIFIC, 0, 0, 3);

    C(kq, p[0], EVFILT_READ, EV_ADD | EV_DISPATCH2, 0, 0, 4);
    C(kq, p[0], EVFILT_READ, EV_DELETE | EV_UDATA_SPECIFIC, 0, 0, 4);
    W(kq, "delete while enabled");
    xclose(p[0]);
    xclose(p[1]);
    xclose(kq);
}

// --- vnode -------------------------------------------------------------------------------------

constexpr unsigned kAllNotes =
    NOTE_DELETE | NOTE_WRITE | NOTE_EXTEND | NOTE_ATTRIB | NOTE_LINK | NOTE_RENAME | NOTE_REVOKE;

int open_evt(const char* path, const char* n) {
#ifdef __APPLE__
    return name(open(path, O_EVTONLY), n);
#else
    return name(open(path, O_RDONLY), n);
#endif
}

void make_file(const char* path, const char* body) {
    int fd = open(path, O_CREAT | O_TRUNC | O_WRONLY, 0644);
    put(fd, body);
    close(fd);
}

void V(int kq, const char* label) { W(kq, label, 60, kExact); }

void test_vnode_file() {
    section("vnode, file");
    int kq = new_kq();
    make_file("v", "12345");
    int w = open("v", O_WRONLY);
    int fd = open_evt("v", "v");
    C(kq, fd, EVFILT_VNODE, EV_ADD | EV_CLEAR, kAllNotes, 0, 1);
    V(kq, "nothing yet");
    pwrite(w, "ab", 2, 0);
    V(kq, "overwrite");
    V(kq, "cleared");
    pwrite(w, "xyz", 3, 5);
    V(kq, "append");
    pwrite(w, "xyz", 3, 8);
    pwrite(w, "a", 1, 0);
    V(kq, "append and overwrite, one call");
    if (ftruncate(w, 2)) perror("ftruncate");
    V(kq, "truncate shorter");
    if (ftruncate(w, 20)) perror("ftruncate");
    V(kq, "truncate longer");
    fchmod(w, 0600);
    V(kq, "chmod");
    struct timeval tv[2] = {{1000000, 0}, {1000000, 0}};
    futimes(w, tv);
    V(kq, "utimes");
    if (link("v", "v2")) perror("link");
    V(kq, "hard link added");
    unlink("v2");
    V(kq, "hard link removed");
    rename("v", "v3");
    V(kq, "rename");
    rename("v3", "v");
    V(kq, "rename back");
    fchmod(w, 0644);
    fchmod(w, 0600);
    rename("v", "v3");
    msleep(20);   // ours becomes readable from a thread that drains inotify, not inside rename()
    poll_line("poll kq with a vnode change", kq);
    V(kq, "chmod and rename, one call");
    rename("v3", "v");
    V(kq, "back");
    unlink("v");
    V(kq, "unlink while open");
    pwrite(w, "q", 1, 0);
    V(kq, "write after unlink");
    close(w);
    xclose(fd);
    V(kq, "closed");
    xclose(kq);
}

void test_vnode_flags() {
    section("vnode, masks, level, disable, two kqueues");
    int kq = new_kq(), kq2 = new_kq("kq2");
    make_file("m", "12345");
    int w = open("m", O_WRONLY);
    int fd = open_evt("m", "m");
    int fd2 = open_evt("m", "m2");
    pwrite(w, "0", 1, 0);
    C(kq, fd, EVFILT_VNODE, EV_ADD, NOTE_ATTRIB, 0, 1);
    V(kq, "change before the knote");
    pwrite(w, "a", 1, 0);
    V(kq, "write, not asked for");
    fchmod(w, 0600);
    V(kq, "chmod, asked for");
    V(kq, "level, again");
    C(kq, fd, EVFILT_VNODE, EV_DELETE);
    V(kq, "deleted");

    C(kq, fd, EVFILT_VNODE, EV_ADD | EV_CLEAR, NOTE_WRITE | NOTE_ATTRIB, 0, 2);
    C(kq, fd2, EVFILT_VNODE, EV_ADD | EV_CLEAR, NOTE_ATTRIB, 0, 3);
    C(kq2, fd, EVFILT_VNODE, EV_ADD | EV_CLEAR, NOTE_WRITE, 0, 4);
    pwrite(w, "b", 1, 0);
    V(kq, "two knotes, write");
    V(kq2, "other kqueue, write");
    fchmod(w, 0644);
    V(kq, "two knotes, chmod");
    V(kq2, "other kqueue, chmod");
    C(kq, fd2, EVFILT_VNODE, EV_DELETE);
    C(kq, fd, EVFILT_VNODE, EV_DISABLE, NOTE_WRITE | NOTE_ATTRIB, 0, 2);
    pwrite(w, "c", 1, 0);
    V(kq, "disabled");
    fchmod(w, 0600);
    C(kq, fd, EVFILT_VNODE, EV_ENABLE, NOTE_WRITE | NOTE_ATTRIB, 0, 2);
    V(kq, "enabled: what happened meanwhile");
    xclose(fd);
    pwrite(w, "d", 1, 0);
    V(kq, "watched fd closed");
    V(kq2, "watched fd closed, other kqueue");
    close(w);
    xclose(fd2);
    xclose(kq);
    xclose(kq2);

    section("vnode, rename over a watched file");
    kq = new_kq();
    make_file("t", "old");
    make_file("u", "new");
    fd = open_evt("t", "t");
    C(kq, fd, EVFILT_VNODE, EV_ADD | EV_CLEAR, kAllNotes, 0, 1);
    rename("u", "t");
    V(kq, "replaced");
    xclose(fd);
    unlink("t");
    unlink("m");
    xclose(kq);
}

void test_vnode_poll() {
    section("vnode, a kqueue polls readable only for what it asked for");
    int kq = new_kq(), kq2 = new_kq("kq2");
    make_file("m1", "1");
    make_file("m2", "1");
    int a = open_evt("m1", "m1"), b = open_evt("m2", "m2");
    C(kq, a, EVFILT_VNODE, EV_ADD | EV_CLEAR, NOTE_ATTRIB, 0, 1);
    C(kq2, b, EVFILT_VNODE, EV_ADD | EV_CLEAR, kAllNotes, 0, 2);
    int w = open("m2", O_WRONLY);
    pwrite(w, "x", 1, 0);
    close(w);
    msleep(20);
    poll_line("poll kq, another kqueue's file changed", kq);
    poll_line("poll kq2", kq2);
    V(kq2, "kq2 takes it");
    w = open("m1", O_WRONLY);
    pwrite(w, "x", 1, 0);
    close(w);
    msleep(20);
    poll_line("poll kq, a change it did not ask for", kq);
    V(kq, "kq");
    chmod("m1", 0600);
    msleep(20);
    poll_line("poll kq, a change it asked for", kq);
    int outer = new_kq("outer");
    C(outer, kq, EVFILT_READ, EV_ADD, 0, 0, 3);
    W(outer, "nested");
    V(kq, "kq takes it");
    W(outer, "nested, after");
    xclose(a);
    xclose(b);
    unlink("m1");
    unlink("m2");
    xclose(outer);
    xclose(kq);
    xclose(kq2);

    section("poll right after adding a knote that has nothing to say");
    kq = new_kq();
    int c = name(socket(AF_INET, SOCK_STREAM, 0), "new");
    C(kq, c, EVFILT_READ, EV_ADD, 0, 0, 1);
    C(kq, c, EVFILT_WRITE, EV_ADD, 0, 0, 2);
    poll_line("poll kq, socket never connected", kq);
    xclose(c);
    int s[2];
    mksock(s);
    put(s[1], "12");
    C(kq, s[0], EVFILT_READ, EV_ADD, NOTE_LOWAT, 10, 3);
    poll_line("poll kq, below NOTE_LOWAT", kq);
    xclose(s[0]);
    xclose(s[1]);
    xclose(kq);
}

void test_vnode_dir() {
    section("vnode, directory");
    int kq = new_kq();
    mkdir("d", 0755);
    int fd = open_evt("d", "d");
    C(kq, fd, EVFILT_VNODE, EV_ADD | EV_CLEAR, kAllNotes, 0, 1);
    V(kq, "nothing yet");
    make_file("d/a", "1");
    V(kq, "file created");
    int w = open("d/a", O_WRONLY);
    put(w, "22");
    fchmod(w, 0600);
    close(w);
    V(kq, "file in it written and chmodded");
    rename("d/a", "d/b");
    V(kq, "file renamed inside");
    rename("d/b", "out");
    V(kq, "file moved out");
    rename("out", "d/b");
    V(kq, "file moved in");
    unlink("d/b");
    V(kq, "file removed");
    mkdir("d/sub", 0755);
    V(kq, "subdirectory made");
    rmdir("d/sub");
    V(kq, "subdirectory removed");
    chmod("d", 0700);
    V(kq, "directory chmod");
    rename("d", "d2");
    V(kq, "directory renamed");
    make_file("d2/c", "1");
    V(kq, "file created after rename");
    unlink("d2/c");
    V(kq, "file removed after rename");
    rmdir("d2");
    V(kq, "directory removed");
    xclose(fd);
    xclose(kq);
}

// --- timers ------------------------------------------------------------------------------------

void test_timers() {
    section("timers");
    int kq = new_kq();
    C(kq, 1, EVFILT_TIMER, EV_ADD, 0, 30, 1);
    W(kq, "before 30 ms", 5);
    W(kq, "first expiry", 500);
    msleep(105);
    W(kq, "after 3 more periods", 0, kAtLeast, 3);
    poll_line("poll kq just after", kq);
    msleep(40);
    poll_line("poll kq after a period", kq);
    C(kq, 1, EVFILT_TIMER, EV_DELETE);
    W(kq, "deleted");

    C(kq, 2, EVFILT_TIMER, EV_ADD | EV_ONESHOT, 0, 10, 2);
    W(kq, "oneshot", 500);
    W(kq, "gone", 30);
    C(kq, 2, EVFILT_TIMER, EV_DELETE);

    C(kq, 3, EVFILT_TIMER, EV_ADD | EV_ONESHOT, NOTE_USECONDS, 2000, 3);
    W(kq, "microseconds", 500);
    C(kq, 4, EVFILT_TIMER, EV_ADD | EV_ONESHOT, NOTE_NSECONDS, 2000000, 4);
    W(kq, "nanoseconds", 500);
    int64_t t0 = now_ms();
    C(kq, 5, EVFILT_TIMER, EV_ADD | EV_ONESHOT, NOTE_SECONDS, 1, 5);
    W(kq, "seconds", 3000);
    printf("  seconds took about 1 s: %s\n", now_ms() - t0 >= 900 && now_ms() - t0 < 2500 ? "yes" : "no");

    struct timeval now;
    gettimeofday(&now, nullptr);
    int64_t ms = (int64_t)now.tv_sec * 1000 + now.tv_usec / 1000;
    C(kq, 6, EVFILT_TIMER, EV_ADD, NOTE_ABSOLUTE, ms + 60, 6);
    W(kq, "absolute, early", 5);
    W(kq, "absolute", 500, kNone);
    W(kq, "absolute, once only", 100, kNone);
    C(kq, 6, EVFILT_TIMER, EV_DELETE);
    C(kq, 7, EVFILT_TIMER, EV_ADD, NOTE_ABSOLUTE, ms - 5000, 7);
    W(kq, "absolute in the past", 500, kNone);
    W(kq, "absolute in the past, once only", 30, kNone);
    C(kq, 7, EVFILT_TIMER, EV_DELETE);
    gettimeofday(&now, nullptr);
    C(kq, 8, EVFILT_TIMER, EV_ADD | EV_ONESHOT, NOTE_ABSOLUTE | NOTE_SECONDS, now.tv_sec, 8);
    W(kq, "absolute seconds, now", 500, kNone);

    C(kq, 9, EVFILT_TIMER, EV_ADD, 0, 10, 9);
    C(kq, 9, EVFILT_TIMER, EV_DISABLE, 0, 10, 9);
    W(kq, "disabled", 60);
    poll_line("poll kq", kq);
    C(kq, 9, EVFILT_TIMER, EV_ENABLE, 0, 10, 9);
    W(kq, "enabled", 100, kPositive);
    C(kq, 9, EVFILT_TIMER, EV_ADD, 0, 5000, 10);
    W(kq, "period made longer", 60);
    C(kq, 9, EVFILT_TIMER, EV_ADD, 0, 10, 11);
    W(kq, "period made shorter", 500, kPositive);
    C(kq, 9, EVFILT_TIMER, EV_DELETE);

    C(kq, 10, EVFILT_TIMER, EV_ADD | EV_DISPATCH, 0, 10, 12);
    W(kq, "dispatch", 500);
    W(kq, "dispatch, disabled", 40);
    C(kq, 10, EVFILT_TIMER, EV_ENABLE | EV_DISPATCH, 0, 10, 12);
    W(kq, "dispatch, enabled", 500, kPositive);
    C(kq, 10, EVFILT_TIMER, EV_DELETE);

    C(kq, 11, EVFILT_TIMER, EV_ADD | EV_ONESHOT, 0, 0, 13);
    W(kq, "zero timeout oneshot", 100, kNone);
    C(kq, 12, EVFILT_TIMER, EV_ADD, 0, 15, 14);
    msleep(40);
    C(kq, 12, EVFILT_TIMER, EV_DELETE);
    W(kq, "expired, then deleted", 30);
    xclose(kq);
}

// --- EVFILT_USER -------------------------------------------------------------------------------

void test_user() {
    section("EVFILT_USER");
    int kq = new_kq();
    C(kq, 1, EVFILT_USER, EV_ADD, 0, 0, 1);
    W(kq, "added");
    C(kq, 1, EVFILT_USER, 0, NOTE_TRIGGER, 11, 2);
    W(kq, "triggered");
    W(kq, "level, again");
    poll_line("poll kq", kq);
    C(kq, 1, EVFILT_USER, EV_DELETE);
    poll_line("poll kq", kq);
    C(kq, 1, EVFILT_USER, 0, NOTE_TRIGGER);

    C(kq, 2, EVFILT_USER, EV_ADD | EV_CLEAR, NOTE_FFCOPY | 0x5, 0, 3);
    C(kq, 2, EVFILT_USER, 0, NOTE_TRIGGER | NOTE_FFNOP | 0xf0, 7, 3);
    W(kq, "FFNOP");
    W(kq, "cleared");
    C(kq, 2, EVFILT_USER, 0, NOTE_FFCOPY | 0x123456, 0, 3);
    C(kq, 2, EVFILT_USER, 0, NOTE_FFOR | 0x1, 0, 3);
    C(kq, 2, EVFILT_USER, 0, NOTE_FFAND | 0x3, 0, 3);
    W(kq, "not triggered");
    C(kq, 2, EVFILT_USER, 0, NOTE_TRIGGER, 0, 3);
    W(kq, "COPY, OR, AND");
    C(kq, 2, EVFILT_USER, 0, NOTE_TRIGGER, 0, 3);
    W(kq, "after clear");
    C(kq, 2, EVFILT_USER, EV_DISABLE, 0, 0, 3);
    C(kq, 2, EVFILT_USER, 0, NOTE_TRIGGER | NOTE_FFCOPY | 9, 0, 3);
    W(kq, "triggered while disabled");
    poll_line("poll kq", kq);
    C(kq, 2, EVFILT_USER, EV_ENABLE, 0, 0, 3);
    W(kq, "enabled");
    C(kq, 2, EVFILT_USER, EV_DELETE);

    C(kq, 3, EVFILT_USER, EV_ADD | EV_DISPATCH, NOTE_TRIGGER, 0, 4);
    W(kq, "add with trigger, dispatch");
    C(kq, 3, EVFILT_USER, 0, NOTE_TRIGGER, 0, 4);
    W(kq, "disabled");
    C(kq, 3, EVFILT_USER, EV_ENABLE, 0, 0, 4);
    W(kq, "enabled");
    C(kq, 3, EVFILT_USER, EV_DELETE);

    C(kq, 4, EVFILT_USER, EV_ADD | EV_ONESHOT, 0, 0, 5);
    C(kq, 4, EVFILT_USER, 0, NOTE_TRIGGER, 0, 5);
    W(kq, "oneshot");
    C(kq, 4, EVFILT_USER, 0, NOTE_TRIGGER);
    C(kq, 5, EVFILT_USER, EV_ADD, 0, 0, 6);
    C(kq, 5, EVFILT_USER, 0, NOTE_TRIGGER, 0, 6);
    C(kq, 5, EVFILT_USER, EV_DELETE);
    W(kq, "deleted while pending");
    xclose(kq);
}

// --- kqueue as an fd ---------------------------------------------------------------------------

void test_nested() {
    section("nested and polled kqueues");
    int in = new_kq("inner"), out = new_kq("outer"), p[2];
    mkpipe(p);
    C(in, p[0], EVFILT_READ, EV_ADD, 0, 0, 1);
    C(in, 1, EVFILT_USER, EV_ADD | EV_CLEAR, 0, 0, 2);
    C(out, in, EVFILT_READ, EV_ADD, 0, 0, 3);
    poll_line("poll inner, idle", in);
    W(out, "idle");
    put(p[1], "a");
    poll_line("poll inner, pipe data", in);
    W(out, "pipe data");
    W(out, "again");
    C(in, 1, EVFILT_USER, 0, NOTE_TRIGGER);
    W(out, "plus user");
    W(in, "inner");
    W(out, "user taken");
    take(p[0], 1);
    W(out, "pipe drained");
    W(in, "inner, nothing");
    poll_line("poll inner", in);
    poll_line("poll outer", out);
    C(in, 1, EVFILT_USER, 0, NOTE_TRIGGER);
    poll_line("poll inner, user triggered", in);
    poll_line("poll outer", out);
    W(out, "user only");
    W(in, "inner");
    W(out, "after");

    C(out, in, EVFILT_READ, EV_DELETE);
    C(out, in, EVFILT_READ, EV_ADD | EV_CLEAR, 0, 0, 4);
    C(in, 1, EVFILT_USER, 0, NOTE_TRIGGER);
    W(out, "outer clear");
    W(out, "outer clear, again");
    W(in, "inner");
    put(p[1], "b");
    W(out, "outer clear, new pipe data");
    take(p[0], 1);
    W(in, "inner");

    C(out, in, EVFILT_READ, EV_DELETE);
    C(out, in, EVFILT_READ, EV_ADD, 0, 0, 5);
    C(in, 3, EVFILT_TIMER, EV_ADD | EV_ONESHOT, 0, 20, 6);
    W(out, "timer in the inner one", 500);
    W(in, "inner");
    W(out, "after timer");

    C(in, p[0], EVFILT_READ, EV_ADD | EV_DISPATCH, 0, 0, 7);
    put(p[1], "c");
    W(out, "dispatch in the inner one");
    W(out, "still there");
    W(in, "inner takes it");
    W(out, "after");
    poll_line("poll inner", in);

    xclose(in);
    W(out, "inner closed");
    xclose(p[0]);
    xclose(p[1]);
    xclose(out);
}

// --- waiting -----------------------------------------------------------------------------------

std::atomic<int> g_signals{0};
void on_usr2(int) { g_signals++; }

void test_waiting() {
    section("timeouts");
    int kq = new_kq(), p[2];
    mkpipe(p);
    C(kq, p[0], EVFILT_READ, EV_ADD, 0, 0, 1);
    int64_t t0 = now_ms();
    W(kq, "zero", 0);
    printf("  zero returned at once: %s\n", now_ms() - t0 < 20 ? "yes" : "no");
    t0 = now_ms();
    W(kq, "60 ms", 60);
    int64_t d = now_ms() - t0;
    printf("  waited about 60 ms: %s\n", d >= 58 && d < 300 ? "yes" : "no");
    struct kevent e;
    struct timespec sub{0, 500000};
    printf("  0.5 ms: %d\n", kevent(kq, nullptr, 0, &e, 1, &sub));
    put(p[1], "a");
    struct timespec lng{100000000, 999999999};
    t0 = now_ms();
    int n = kevent(kq, nullptr, 0, &e, 1, &lng);
    printf("  huge timeout with data: %d at once %s\n", n, now_ms() - t0 < 50 ? "yes" : "no");
    n = kevent(kq, nullptr, 0, &e, 1, nullptr);
    printf("  no timeout with data: %d\n", n);
    take(p[0], 1);

    section("changes from another thread while one waits");
    auto wait_one = [&](const char* label, auto&& other) {
        std::thread t([&] {
            msleep(60);
            other();
        });
        struct kevent ev[4];
        struct timespec to{3, 0};
        int64_t s = now_ms();
        int m = kevent(kq, nullptr, 0, ev, 4, &to);
        int64_t el = now_ms() - s;
        t.join();
        printf("  %s: %d %s woke after the change %s\n", label, m, m > 0 ? ev_string(ev[0], kExact, 0).c_str() : "",
               el >= 40 && el < 2000 ? "yes" : "no");
    };
    C(kq, 1, EVFILT_USER, EV_ADD | EV_CLEAR, 0, 0, 2);
    wait_one("trigger", [&] { C(kq, 1, EVFILT_USER, 0, NOTE_TRIGGER, 0, 2); });
    wait_one("data arrives", [&] { put(p[1], "b"); });
    C(kq, p[0], EVFILT_READ, EV_DISABLE, 0, 0, 1);
    wait_one("enable a ready knote", [&] { C(kq, p[0], EVFILT_READ, EV_ENABLE, 0, 0, 3); });
    C(kq, p[0], EVFILT_READ, EV_DELETE);
    wait_one("add a ready knote", [&] { C(kq, p[0], EVFILT_READ, EV_ADD, 0, 0, 4); });
    C(kq, p[0], EVFILT_READ, EV_DELETE);
    wait_one("add a timer", [&] { C(kq, 9, EVFILT_TIMER, EV_ADD | EV_ONESHOT, 0, 10, 5); });
    make_file("th", "1");
    int fd = open_evt("th", "th");
    C(kq, fd, EVFILT_VNODE, EV_ADD | EV_CLEAR, NOTE_ATTRIB, 0, 6);
    wait_one("file changes", [&] { chmod("th", 0600); });
    xclose(fd);
    unlink("th");

    section("signal while waiting");
    for (int restart = 0; restart < 2; restart++) {
        struct sigaction sa;
        memset(&sa, 0, sizeof sa);
        sa.sa_handler = on_usr2;
        sa.sa_flags = restart ? SA_RESTART : 0;
        sigaction(SIGUSR2, &sa, nullptr);
        pthread_t self = pthread_self();
        std::thread t([&] {
            msleep(60);
            pthread_kill(self, SIGUSR2);
        });
        struct timespec to{3, 0};
        int m = kevent(kq, nullptr, 0, &e, 1, &to);
        printf("  SA_RESTART %d: %d %s\n", restart, m, m < 0 ? err_name(errno) : "");
        t.join();
    }
    // changes are applied before the wait, even when the wait is interrupted
    {
        struct sigaction sa;
        memset(&sa, 0, sizeof sa);
        sa.sa_handler = on_usr2;
        sigaction(SIGUSR2, &sa, nullptr);
        pthread_t self = pthread_self();
        std::thread t([&] {
            msleep(60);
            pthread_kill(self, SIGUSR2);
        });
        struct kevent ch;
        EV_SET(&ch, 2, EVFILT_USER, EV_ADD, 0, 0, (void*)7);
        int m = kevent(kq, &ch, 1, &e, 1, nullptr);
        printf("  change and wait, interrupted: %d %s\n", m, m < 0 ? err_name(errno) : "");
        t.join();
        C(kq, 2, EVFILT_USER, 0, NOTE_TRIGGER, 0, 7);
        W(kq, "the change was applied");
    }
    xclose(p[0]);
    xclose(p[1]);
    xclose(kq);
}

// W() sorts; this prints the events as delivered, `max` a call, until nothing comes.
void in_order(int kq, const char* label, int max = 8) {
    struct kevent ev[8];
    struct timespec t = ts_ms(40);
    printf("  %s:", label);
    for (int calls = 0; calls < 8; calls++) {
        const int n = kevent(kq, nullptr, 0, ev, max, &t);
        if (n <= 0) break;
        for (int i = 0; i < n; i++) printf(" %llu", (unsigned long long)(uintptr_t)ev[i].udata);
        t = ts_ms(0);
    }
    printf("\n");
}

// Events come out in the order they became ready, across filters (xnu queues a knote when it is activated).
void test_order() {
    section("order");
    int kq = new_kq("kq"), a[2], b[2];
    mksock(a);
    mksock(b);
    const unsigned once = EV_ADD | EV_DISPATCH;
    C(kq, 7, EVFILT_USER, EV_ADD | EV_CLEAR, 0, 0, 3);
    C(kq, a[0], EVFILT_READ, once, 0, 0, 1);
    C(kq, b[0], EVFILT_READ, once, 0, 0, 2);
    put(a[1], "x");
    put(b[1], "y");
    C(kq, 7, EVFILT_USER, 0, NOTE_TRIGGER, 0, 3);
    in_order(kq, "socket, socket, user, one a call", 1);

    C(kq, a[0], EVFILT_READ, EV_ENABLE | EV_DISPATCH, 0, 0, 1);
    in_order(kq, "enabled again, data left");
    C(kq, a[0], EVFILT_READ, EV_DELETE);
    C(kq, b[0], EVFILT_READ, EV_DELETE);
    take(a[0], 1);
    take(b[0], 1);

    C(kq, a[0], EVFILT_READ, EV_ADD | EV_CLEAR, 0, 0, 1);
    C(kq, 7, EVFILT_USER, 0, NOTE_TRIGGER, 0, 3);
    put(a[1], "x");
    in_order(kq, "user, then socket");

    put(a[1], "x");
    C(kq, 7, EVFILT_USER, 0, NOTE_TRIGGER, 0, 3);
    take(a[0], 2);
    in_order(kq, "socket, user, socket drained");

    C(kq, 9, EVFILT_TIMER, EV_ADD | EV_ONESHOT, 0, 5, 4);
    msleep(30);
    C(kq, 7, EVFILT_USER, 0, NOTE_TRIGGER, 0, 3);
    in_order(kq, "timer expired, then user");

    C(kq, 9, EVFILT_TIMER, EV_ADD | EV_ONESHOT, 0, 30, 4);
    C(kq, 7, EVFILT_USER, 0, NOTE_TRIGGER, 0, 3);
    msleep(60);
    in_order(kq, "user, then timer");

    // data that is there when the knote is added, then a trigger, in one change list
    put(b[1], "y");
    struct kevent c[2];
    EV_SET(&c[0], b[0], EVFILT_READ, once, 0, 0, (void*)2);
    EV_SET(&c[1], 7, EVFILT_USER, 0, NOTE_TRIGGER, 0, (void*)3);
    if (kevent(kq, c, 2, nullptr, 0, nullptr)) printf("  change: -1 %s\n", err_name(errno));
    in_order(kq, "add a readable socket and trigger together");
    take(b[0], 1);

    C(kq, b[0], EVFILT_READ, EV_DELETE);
    put(a[1], "x");
    C(kq, 7, EVFILT_USER, 0, NOTE_TRIGGER, 0, 3);
    poll_line("poll kqueue after both", kq);
    in_order(kq, "socket, user");
    poll_line("poll kqueue after taking", kq);
    int f = open("order.file", O_RDWR | O_CREAT | O_TRUNC, 0644);
    C(kq, f, EVFILT_VNODE, EV_ADD | EV_CLEAR, NOTE_WRITE, 0, 5);
    put(f, "z");
    C(kq, 7, EVFILT_USER, 0, NOTE_TRIGGER, 0, 3);
    in_order(kq, "file written, then user");
    xclose(f);
    unlink("order.file");
    xclose(kq);
    xclose(a[0]);
    xclose(a[1]);
    xclose(b[0]);
    xclose(b[1]);
}

// An EV_CLEAR knote on a kqueue fires for each thing that happens inside, and not for being looked at.
void test_nested_clear() {
    section("nested clear");
    int out = new_kq("out"), in = new_kq("in"), p[2];
    mkpipe(p);
    C(in, 1, EVFILT_USER, EV_ADD | EV_CLEAR, 0, 0, 1);
    C(in, p[0], EVFILT_READ, EV_ADD, 0, 0, 2);
    C(out, in, EVFILT_READ, EV_ADD | EV_CLEAR, 0, 0, 3);
    auto look = [&](const char* label) {
        W(out, label);
        W(out, "  and again");
    };
    C(in, 1, EVFILT_USER, 0, NOTE_TRIGGER, 0, 1);
    look("user triggered");
    C(in, 1, EVFILT_USER, 0, NOTE_TRIGGER, 0, 1);
    look("triggered again, not taken");
    W(in, "inner");
    look("inner taken");
    put(p[1], "a");
    look("pipe data");
    put(p[1], "b");
    look("more pipe data, not taken");
    W(in, "inner");
    look("inner read its event");
    take(p[0], 2);
    put(p[1], "cd");
    look("drained and filled to the same length");
    xclose(out);
    xclose(in);
    xclose(p[0]);
    xclose(p[1]);
}

void common_log() {
    test_pipe_read();
    test_pipe_write();
    test_clear();
    test_dispatch();
    test_oneshot_disable();
    test_receipt_errors();
    test_socketpair();
    test_lowat();
    test_tcp();
    test_dgram_unix_listen();
    test_evfilt_sock();
    test_sock_connect();
    test_regular_file();
    test_fifo();
    test_tty();
    test_dup_close();
    test_udata_specific();
    test_vnode_file();
    test_vnode_flags();
    test_vnode_poll();
    test_vnode_dir();
    test_timers();
    test_user();
    test_nested();
    test_waiting();
    test_order();
    test_nested_clear();
}

// --- Linux only --------------------------------------------------------------------------------
#ifndef __APPLE__
#include "kqueue_test_linux.inc"
#endif

}  // namespace

int main(int argc, char** argv) {
    setvbuf(stdout, nullptr, _IOLBF, 0);
    signal(SIGPIPE, SIG_IGN);
    std::string mode;
    int secs = 20;
    for (int i = 1; i < argc; i++) {
        std::string a = argv[i];
        if (a == "--linux" || a == "--bench") mode = a;
        else if (a == "--stress") {
            mode = a;
            if (i + 1 < argc) secs = atoi(argv[++i]);
        } else {
            fprintf(stderr, "usage: kqueue_test [--linux | --stress SECONDS | --bench]\n");
            return 2;
        }
    }
#ifdef __APPLE__
    if (!mode.empty()) {
        // Invalid arguments, races and load stay off the host kernel: they run against ours only.
        fprintf(stderr, "kqueue_test: %s is for the Linux implementation; refused on Apple\n", mode.c_str());
        return 2;
    }
#endif
    const char* tmp = getenv("TMPDIR");
    std::string dir = std::string(tmp && *tmp ? tmp : "/tmp") + "/kqtestXXXXXX";
    if (!mkdtemp(dir.data()) || chdir(dir.c_str())) { perror("tmpdir"); return 1; }
    int rc = 0;
    if (mode.empty()) common_log();
#ifndef __APPLE__
    else if (mode == "--linux") rc = linux_only();
    else if (mode == "--stress") rc = stress(secs);
    else rc = bench();
#endif
    (void)secs;
    if (chdir("/") == 0) rmdir(dir.c_str());
    return rc;
}
