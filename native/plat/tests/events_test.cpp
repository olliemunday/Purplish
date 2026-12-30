// T26: the pieces of the event wiring that run without a guest. Linux only (see events_test.cmake):
//   - a kick (flag, then SIGUSR2) cannot slip past hostio::kevent_wait;
//   - closing or dup2'ing over a watched fd, or a kqueue, under a waiting thread;
//   - kqueue's errnos are host ones, and plat::darwin_errno gives the guest's;
//   - an SO_ERROR that kqueue took is still reported by getsockopt, receives and EPIPE, once;
//   - the API server's parent watch (--api, Config::parentPid).
#include <cstdio>

#ifdef __APPLE__
int main() {
    printf("events_test: skipped on Apple (Linux only)\n");
    return 0;
}
#else
#include <arpa/inet.h>
#include <netinet/in.h>
#include <signal.h>
#include <sys/wait.h>

#include <atomic>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <thread>
#include <vector>

#include "host/api.h"
#include "kern/hostio.h"
#include "plat/errno_map.h"

namespace hostio = kern::hostio;

// hostio.h times its blocking calls (host/perf.h); host/perf.cpp is not portable yet and the timing is off here.
namespace perf {
bool on = false;
uint64_t now_ns() { return 0; }
uint64_t wait_begin_slow(uint32_t) { return 0; }
void wait_end_slow(uint64_t) {}
void io_end_slow(int, uint64_t) {}
}  // namespace perf

namespace {

int g_fail = 0, g_checks = 0;
void check(bool ok, const char* what) {
    g_checks++;
    if (!ok) g_fail++;
    printf("%s %s\n", ok ? "ok  " : "FAIL", what);
}
int64_t now_ms() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
}
void sleep_ms(int ms) { std::this_thread::sleep_for(std::chrono::milliseconds(ms)); }

int change(int kq, uintptr_t ident, int filter, int flags, uint32_t fflags = 0) {
    struct kevent ev;
    EV_SET(&ev, ident, filter, flags, fflags, 0, nullptr);
    return hostio::kevent(kq, &ev, 1, nullptr, 0, nullptr);
}
// One event within `ms`, or 0.
int fetch(int kq, struct kevent& ev, int ms) {
    const timespec to{ms / 1000, (ms % 1000) * 1000000L};
    return hostio::kevent(kq, nullptr, 0, &ev, 1, &to);
}

// ---- kicks ------------------------------------------------------------------------------------------------------

// A waiter as in bsd_kqueue.cpp: a shared kqueue W with the wake event, one flag per thread.
struct Waiter {
    std::atomic<bool> kicked{false}, looked{false}, done{false};
    std::thread t;
    std::atomic<int> returns{0};
    int64_t took = 0;
};

// The exact race: the kick comes after the waiter has looked at its flag and before it blocks.
int64_t kick_between_look_and_wait(bool guarded) {
    const int w = hostio::kqueue();
    change(w, 0x10c0de, EVFILT_USER, EV_ADD | EV_CLEAR);
    Waiter x;
    std::atomic<bool> sent{false};
    x.t = std::thread([&] {
        struct kevent ev;
        const timespec to{0, 400000000};
        const int64_t t0 = now_ms();
        auto look = [&] {
            const bool k = x.kicked;
            x.looked = true;
            while (!sent) sched_yield();
            return k;
        };
        if (guarded) hostio::kevent_wait(w, &ev, 1, &to, look);
        else if (!look()) hostio::kevent(w, nullptr, 0, &ev, 1, &to);   // the unguarded form
        x.took = now_ms() - t0;
    });
    while (!x.looked) sched_yield();
    x.kicked = true;
    hostio::interrupt(x.t.native_handle());
    sleep_ms(20);   // unguarded: the handler has run before the wait begins
    sent = true;
    x.t.join();
    hostio::close(w);
    return x.took;
}

// Several threads wait forever on one W; each round kicks one of them at a random moment.
void kick_stress(int threads, int rounds) {
    const int w = hostio::kqueue();
    change(w, 0x10c0de, EVFILT_USER, EV_ADD | EV_CLEAR);
    std::vector<std::unique_ptr<Waiter>> ws;
    std::atomic<bool> stop{false};
    std::atomic<int> woken{0};
    for (int i = 0; i < threads; i++) {
        ws.push_back(std::make_unique<Waiter>());
        Waiter* x = ws.back().get();
        x->t = std::thread([x, w, &stop, &woken] {
            while (!stop) {
                if (x->kicked.exchange(false)) { woken++; continue; }
                struct kevent ev;
                hostio::kevent_wait(w, &ev, 1, nullptr, [x, &stop] { return x->kicked.load() || stop.load(); });
            }
            x->done = true;
        });
    }
    unsigned seed = 12345;
    int lost = 0;
    int64_t worst = 0;
    for (int r = 0; r < rounds && !lost; r++) {
        Waiter& x = *ws[rand_r(&seed) % threads];
        for (int spin = rand_r(&seed) % 2000; spin > 0; spin--) sched_yield();
        if (!(r & 3)) change(w, 0x10c0de, EVFILT_USER, 0, NOTE_TRIGGER);   // another thread eats the shared wake
        const int want = woken + 1;
        const int64_t t0 = now_ms();
        x.kicked = true;
        hostio::interrupt(x.t.native_handle());
        while (woken < want && now_ms() - t0 < 2000) sched_yield();
        if (woken < want) lost++;
        if (now_ms() - t0 > worst) worst = now_ms() - t0;
    }
    stop = true;
    for (auto& x : ws) {
        while (!x->done) {
            hostio::interrupt(x->t.native_handle());
            sleep_ms(1);
        }
        x->t.join();
    }
    hostio::close(w);
    printf("     %d kicks over %d waiters on one kqueue: %d woken, worst %lld ms\n", rounds, threads, woken.load(), (long long)worst);
    check(!lost && woken == rounds, "no kick lost with several waiters on one wake kqueue");
}

// As Kernel::kick: one thread of many, each waiting on its own kqueue. Only its wait may end, with no kq_wake_all().
// Also prints what waking every kqueue on each kick (kq_wake_all) costs beside it.
void kick_targeted(int queues, int rounds, bool wake_all) {
    std::vector<int> w(queues);
    std::vector<std::unique_ptr<Waiter>> ws;
    std::atomic<bool> stop{false};
    std::atomic<int> woken{0};
    for (int i = 0; i < queues; i++) {
        w[i] = hostio::kqueue();
        change(w[i], 0x10c0de, EVFILT_USER, EV_ADD | EV_CLEAR);
        ws.push_back(std::make_unique<Waiter>());
        Waiter* x = ws.back().get();
        x->t = std::thread([x, q = w[i], &stop, &woken] {
            while (!stop) {
                if (x->kicked.exchange(false)) { woken++; continue; }
                struct kevent ev;
                hostio::kevent_wait(q, &ev, 1, nullptr, [x, &stop] { return x->kicked.load() || stop.load(); });
                x->returns++;
            }
            x->done = true;
        });
    }
    sleep_ms(200);   // all blocked
    unsigned seed = 999;
    int lost = 0;
    const auto t0 = std::chrono::steady_clock::now();
    for (int r = 0; r < rounds && !lost; r++) {
        Waiter& x = *ws[rand_r(&seed) % queues];
        const int want = woken + 1;
        const int64_t start = now_ms();
        x.kicked = true;
        hostio::interrupt(x.t.native_handle());
        if (wake_all)
            for (int q : w) change(q, 0x10c0de, EVFILT_USER, 0, NOTE_TRIGGER);
        while (woken < want && now_ms() - start < 2000) sched_yield();
        if (woken < want) lost++;
    }
    const double us = std::chrono::duration<double, std::micro>(std::chrono::steady_clock::now() - t0).count() / rounds;
    sleep_ms(100);
    auto total = [&] { int n = 0; for (auto& x : ws) n += x->returns; return n; };
    const int ended = total();
    // One more kick with everyone settled: the target's wait ends once and nobody else's.
    std::vector<int> before;
    for (auto& x : ws) before.push_back(x->returns);
    ws[7]->kicked = true;
    hostio::interrupt(ws[7]->t.native_handle());
    sleep_ms(200);
    bool only = true;
    for (int i = 0; i < queues; i++) only &= ws[i]->returns - before[i] == (i == 7);
    stop = true;
    for (auto& x : ws) {
        while (!x->done) {
            hostio::interrupt(x->t.native_handle());
            sleep_ms(1);
        }
        x->t.join();
    }
    for (int q : w) hostio::close(q);
    printf("     %d kqueues, %d kicks%s: %.1f us each, %d waits ended\n", queues, rounds, wake_all ? " + wake all" : "", us, ended);
    if (!wake_all) {
        check(!lost && ended < rounds + rounds / 20, "one kqueue per thread: no kick lost, about one wait ended per kick");
        check(only, "a kick ends the target's wait and no other");
    } else {
        check(!lost, "(the same with every kqueue woken as well, for the cost)");
    }
}

void kicks() {
    const int64_t bare = kick_between_look_and_wait(false);
    check(bare >= 350, "control: a kick between the look and a plain wait is lost");
    const int64_t held = kick_between_look_and_wait(true);
    check(held < 200, "kevent_wait: the same kick ends the wait at once");
    sigset_t cur;
    pthread_sigmask(SIG_BLOCK, nullptr, &cur);
    check(!sigismember(&cur, SIGUSR2), "SIGUSR2 is open again afterwards");
    kick_stress(4, 3000);
    kick_targeted(50, 2000, false);
    kick_targeted(50, 2000, true);
}

// ---- close and reuse under a waiter ------------------------------------------------------------------------------

void close_reuse() {
    for (int use_dup2 = 0; use_dup2 < 2; use_dup2++) {
        const int kq = hostio::kqueue();
        int a[2], b[2];
        hostio::socketpair(AF_UNIX, SOCK_STREAM, 0, a);
        change(kq, a[0], EVFILT_READ, EV_ADD);
        const int old = a[0];
        int got = -1;
        struct kevent ev;
        std::thread t([&] { got = fetch(kq, ev, 300); });
        sleep_ms(50);
        if (use_dup2) {
            hostio::socketpair(AF_UNIX, SOCK_STREAM, 0, b);
            (void)!::write(b[1], "x", 1);
            check(hostio::dup2(b[0], old) == old, "dup2 over a watched fd");
        } else {
            hostio::close(old);
            hostio::socketpair(AF_UNIX, SOCK_STREAM, 0, b);
            (void)!::write(b[1], "x", 1);
            (void)!::write(b[0], "x", 1);
            check(b[0] == old || b[1] == old, "the number was reused");
        }
        t.join();
        check(got == 0, use_dup2 ? "dup2 over it: nothing delivered to the waiter" : "close and reuse: nothing delivered to the waiter");
        for (int fd : {a[1], b[0], b[1], kq}) hostio::close(fd);
        if (use_dup2) hostio::close(old);
    }
    {   // a dup2 that fails, and one onto itself, keep the knote
        const int kq = hostio::kqueue();
        int a[2];
        hostio::socketpair(AF_UNIX, SOCK_STREAM, 0, a);
        change(kq, a[0], EVFILT_READ, EV_ADD);
        check(hostio::dup2(1000000, a[0]) < 0 && errno == EBADF, "dup2 from a bad fd fails");
        check(hostio::dup2(a[0], a[0]) == a[0], "dup2 onto itself");
        (void)!::write(a[1], "x", 1);
        struct kevent ev;
        check(fetch(kq, ev, 500) == 1 && ev.ident == (uintptr_t)a[0], "the knote is still there");
        for (int fd : {a[0], a[1], kq}) hostio::close(fd);
    }
    {   // the kqueue itself closed under its waiter
        const int kq = hostio::kqueue();
        change(kq, 1, EVFILT_USER, EV_ADD);
        int got = 0, err = 0;
        struct kevent ev;
        const int64_t t0 = now_ms();
        std::thread t([&] {
            got = hostio::kevent_wait(kq, &ev, 1, nullptr, [] { return false; });
            err = errno;
        });
        sleep_ms(50);
        hostio::close(kq);
        t.join();
        check(got == -1 && err == EINTR && now_ms() - t0 < 1000, "kqueue closed under kevent_wait: EINTR");
    }
}

// ---- errnos ------------------------------------------------------------------------------------------------------

void errnos() {
    const int kq = hostio::kqueue();
    struct kevent ch, ev;
    EV_SET(&ch, 77, EVFILT_USER, EV_DELETE, 0, 0, nullptr);
    const timespec zero{0, 0};
    check(hostio::kevent(kq, &ch, 1, &ev, 1, &zero) == 1 && (ev.flags & EV_ERROR) && ev.data == ENOENT, "EV_ERROR data is a host errno (ENOENT)");
    hostio::close(kq);
    check(plat::darwin_errno(0) == 0 && plat::darwin_errno(ENOENT) == 2 && plat::darwin_errno(EBADF) == 9, "darwin_errno: 0, ENOENT, EBADF");
    check(plat::darwin_errno(EINPROGRESS) == 36 && plat::darwin_errno(ECONNRESET) == 54 && plat::darwin_errno(ECONNREFUSED) == 61,
          "darwin_errno: EINPROGRESS 36, ECONNRESET 54, ECONNREFUSED 61");
}

// ---- SO_ERROR ------------------------------------------------------------------------------------------------------

sockaddr_in loopback(int port = 0) {
    sockaddr_in a{};
    a.sin_family = AF_INET;
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    a.sin_port = htons((uint16_t)port);
    return a;
}
// A TCP connection that the peer has reset, after kqueue has reported it: the fd (its kqueue in `kq`).
int reset_connection(int& kq, uint32_t& fflags) {
    const int l = hostio::socket(AF_INET, SOCK_STREAM, 0);
    sockaddr_in a = loopback();
    socklen_t al = sizeof a;
    hostio::bind(l, (sockaddr*)&a, sizeof a);
    hostio::listen(l, 1);
    hostio::getsockname(l, (sockaddr*)&a, &al);
    const int c = hostio::socket(AF_INET, SOCK_STREAM, 0);
    hostio::connect(c, (sockaddr*)&a, sizeof a);
    const int s = hostio::accept(l, nullptr, nullptr);
    fcntl(c, F_SETFL, O_NONBLOCK);
    kq = hostio::kqueue();
    change(kq, c, EVFILT_READ, EV_ADD);
    const linger lg{1, 0};
    hostio::setsockopt(s, SOL_SOCKET, SO_LINGER, &lg, sizeof lg);
    hostio::close(s);
    hostio::close(l);
    struct kevent ev{};
    const int n = fetch(kq, ev, 1000);
    fflags = n == 1 && (ev.flags & EV_EOF) ? ev.fflags : ~0u;
    return c;
}
int so_error(int fd) {
    int e = -1;
    socklen_t l = sizeof e;
    return hostio::getsockopt(fd, SOL_SOCKET, SO_ERROR, &e, &l) ? -2 : e;
}

void socket_errors() {
    int kq;
    uint32_t ff;
    char b[16];
    int c = reset_connection(kq, ff);
    check(ff == ECONNRESET, "reset: EV_EOF with the host's ECONNRESET in fflags");
    check(so_error(c) == ECONNRESET, "getsockopt(SO_ERROR) still reports it");
    check(so_error(c) == 0, "... once");
    check(hostio::read(c, b, sizeof b) == 0, "then a read is end of file");
    hostio::close(c);
    hostio::close(kq);

    c = reset_connection(kq, ff);
    check(hostio::read(c, b, 0) == 0, "an empty read does not take it");
    check(hostio::read(c, b, sizeof b) == -1 && errno == ECONNRESET, "read reports it first");
    check(hostio::read(c, b, sizeof b) == 0 && so_error(c) == 0, "... once");
    hostio::close(c);
    hostio::close(kq);

    c = reset_connection(kq, ff);
    check(hostio::recvfrom(c, b, sizeof b, 0, nullptr, nullptr) == -1 && errno == ECONNRESET, "recvfrom reports it");
    hostio::close(c);
    hostio::close(kq);

    c = reset_connection(kq, ff);
    iovec v{b, sizeof b};
    msghdr m{};
    m.msg_iov = &v;
    m.msg_iovlen = 1;
    check(hostio::recvmsg(c, &m, 0) == -1 && errno == ECONNRESET, "recvmsg reports it");
    hostio::close(c);
    hostio::close(kq);

    c = reset_connection(kq, ff);
    check(hostio::sendto(c, "x", 1, MSG_NOSIGNAL, nullptr, 0) == -1 && errno == ECONNRESET, "a send that says EPIPE reports it instead");
    check(hostio::sendto(c, "x", 1, MSG_NOSIGNAL, nullptr, 0) == -1 && errno == EPIPE, "... once, then EPIPE");
    hostio::close(c);
    hostio::close(kq);

    // A connected UDP socket whose port is closed: the receive would block, Darwin reports the error.
    const int u = hostio::socket(AF_INET, SOCK_DGRAM, 0);
    sockaddr_in a = loopback();
    socklen_t al = sizeof a;
    const int gone = hostio::socket(AF_INET, SOCK_DGRAM, 0);
    hostio::bind(gone, (sockaddr*)&a, sizeof a);
    hostio::getsockname(gone, (sockaddr*)&a, &al);
    hostio::close(gone);
    hostio::connect(u, (sockaddr*)&a, sizeof a);
    fcntl(u, F_SETFL, O_NONBLOCK);
    kq = hostio::kqueue();
    change(kq, u, EVFILT_READ, EV_ADD);
    (void)!hostio::write(u, "x", 1);
    struct kevent ev;
    fetch(kq, ev, 1000);
    check(hostio::read(u, b, sizeof b) == -1 && errno == ECONNREFUSED, "UDP: EAGAIN becomes the error kqueue took");
    check(hostio::read(u, b, sizeof b) == -1 && errno == EAGAIN, "... once");
    hostio::close(u);
    hostio::close(kq);
}

// ---- the parent watch ----------------------------------------------------------------------------------------------

struct NoDisplay final : host::Display {   // the server wants a display that keeps a frame copy
    void present(const uint32_t*, int) override {}
    bool savePNG(const std::string&) override { return false; }
    void run() override {}
    void quit() override {}
    uint64_t framesPresented() const override { return 0; }
    uint64_t framesShown() const override { return 0; }
    bool latestFrame(std::vector<uint32_t>&) override { return true; }
};

// In a fresh process: the API server told to watch `parent`; a byte on `out` when its quit hook runs.
[[noreturn]] void emulator(int parent, int out) {
    host::api::Config cfg;
    cfg.parentPid = parent;
    cfg.token = "t";
    host::api::Hooks h;
    h.quit = [out] { (void)!::write(out, "q", 1); };
    freopen("/dev/null", "w", stderr);
    static std::unique_ptr<host::Display> display = host::api::wrap(std::make_unique<NoDisplay>(), 4, 4);
    if (!host::api::start(cfg, h)) _exit(1);
    (void)!::write(out, "s", 1);   // watching
    sleep(20);
    _exit(0);
}
// The next byte within `ms`, or 0.
char next(int fd, int ms) {
    pollfd p{fd, POLLIN, 0};
    char c = 0;
    return ::poll(&p, 1, ms) == 1 && ::read(fd, &c, 1) == 1 ? c : 0;
}

void parent_watch() {
    {   // the parent is our own: it exits
        int up[2], go[2];
        (void)!::pipe(up);
        (void)!::pipe(go);
        const pid_t parent = fork();
        if (!parent) {
            const int me = getpid();
            if (!fork()) emulator(me, up[1]);
            next(go[0], 10000);
            _exit(0);
        }
        const bool started = next(up[0], 10000) == 's';
        check(started && next(up[0], 600) == 0, "parent alive: no quit");
        (void)!::write(go[1], "g", 1);
        const int64_t t0 = now_ms();
        check(next(up[0], 3000) == 'q', "parent exits: quit");
        printf("     %lld ms\n", (long long)(now_ms() - t0));
        waitpid(parent, nullptr, 0);
        for (int fd : {up[0], up[1], go[0], go[1]}) ::close(fd);
    }
    {   // the pid given is not our parent; killed and left unreaped
        int up[2];
        (void)!::pipe(up);
        const pid_t other = fork();
        if (!other) {
            sleep(20);
            _exit(0);
        }
        const pid_t emu = fork();
        if (!emu) emulator(other, up[1]);
        check(next(up[0], 10000) == 's' && next(up[0], 600) == 0, "another process alive: no quit");
        kill(other, SIGKILL);
#ifdef __ANDROID__
        // No pidfd there (host/api.cpp): kill(pid, 0) succeeds on a zombie, so it counts once it has been reaped.
        waitpid(other, nullptr, 0);
        check(next(up[0], 3000) == 'q', "it dies: quit");
#else
        check(next(up[0], 3000) == 'q', "it dies (a zombie): quit");
#endif
        waitpid(other, nullptr, 0);
        kill(emu, SIGKILL);
        waitpid(emu, nullptr, 0);
        // and one that was gone before we looked
        const pid_t emu2 = fork();
        if (!emu2) emulator(other, up[1]);
        const char x = next(up[0], 10000), y = next(up[0], 3000);
        check((x == 's' && y == 'q') || (x == 'q' && y == 's'), "already gone: quit");
        kill(emu2, SIGKILL);
        waitpid(emu2, nullptr, 0);
        ::close(up[0]);
        ::close(up[1]);
    }
}

}  // namespace

int main() {
    setvbuf(stdout, nullptr, _IOLBF, 0);
    struct sigaction sa{};
    sa.sa_handler = [](int) {};   // as kern::Kernel installs it: no SA_RESTART
    sigaction(SIGUSR2, &sa, nullptr);
    signal(SIGPIPE, SIG_IGN);
    parent_watch();   // first: it forks, so before any thread of ours
    errnos();
    kicks();
    close_reuse();
    socket_errors();
    printf("events_test: %d checks, %d failed\n", g_checks, g_fail);
    return g_fail ? 1 : 0;
}
#endif
