// The parts of kqueue_test.cpp that never run on a Mac: invalid arguments, races, limits, load and
// cost. They run against plat/linux/kqueue.cpp only. "from source" = what xnu does, read in
// xnu-2050.48.11 bsd/kern (kern_event.c, uipc_socket.c), not observed on macOS.

int g_failed = 0;
void check(bool ok, const char* what) {
    printf("  %s: %s\n", ok ? "ok" : "FAIL", what);
    if (!ok) g_failed++;
}

int change1(int kq, uint64_t ident, int filter, unsigned flags, unsigned fflags = 0, int64_t data = 0, uintptr_t ud = 0) {
    struct kevent c;
    EV_SET(&c, ident, filter, flags, fflags, data, (void*)ud);
    return kevent(kq, &c, 1, nullptr, 0, nullptr) ? errno : 0;
}

int get1(int kq, struct kevent& ev, int ms) {
    struct timespec t = ts_ms(ms);
    return kevent(kq, nullptr, 0, &ev, 1, ms < 0 ? nullptr : &t);
}

void linux_invalid() {
    section("invalid arguments (from source)");
    int kq = kqueue(), p[2];
    mkpipe(p);
    check(change1(kq, p[0], -20, EV_ADD) == EINVAL, "unknown filter: EINVAL");
    check(change1(kq, 999999, EVFILT_READ, EV_ADD) == EBADF, "read on a closed fd: EBADF");
    check(change1(kq, 999999, EVFILT_READ, EV_DELETE) == EBADF, "delete on a closed fd: EBADF");
    check(change1(kq, (uint64_t)1 << 40, EVFILT_READ, EV_ADD) == EBADF, "ident over INT_MAX: EBADF");
    check(change1(kq, kq, EVFILT_WRITE, EV_ADD) == EINVAL, "write filter on a kqueue: EINVAL");
    check(change1(kq, kq, EVFILT_READ, EV_ADD) == EINVAL, "a kqueue in itself: EINVAL");
    int kq2 = kqueue();
    check(change1(kq2, kq, EVFILT_READ, EV_ADD) == 0, "kq inside kq2");
    check(change1(kq, kq2, EVFILT_READ, EV_ADD) == EINVAL, "a loop of kqueues: EINVAL");
    check(change1(kq, 1, EVFILT_TIMER, EV_ADD, NOTE_SECONDS | NOTE_USECONDS, 1) == EINVAL, "two timer units: EINVAL");
    {   // filt_timervalidate: an absolute time is unsigned, so "now + INT64_MAX ns" (iOS 10 libdispatch) is far ahead, not past
        struct timeval now;
        gettimeofday(&now, nullptr);
        const uint64_t at = (uint64_t)INT64_MAX + (uint64_t)now.tv_sec * 1000000000ull;
        const int tq = kqueue();
        struct kevent ev;
        const struct timespec wait = {0, 50000000};
        check(change1(tq, 1, EVFILT_TIMER, EV_ADD | EV_ONESHOT, NOTE_ABSOLUTE | NOTE_NSECONDS, (int64_t)at) == 0 &&
                  kevent(tq, nullptr, 0, &ev, 1, &wait) == 0, "absolute time past INT64_MAX: does not fire");
        xclose(tq);
    }
    check(change1(kq, p[0], EVFILT_VNODE, EV_ADD, NOTE_WRITE) == EINVAL, "vnode on a pipe: EINVAL");
    check(change1(kq, getpid(), EVFILT_PROC, EV_ADD, 0x80000000u) == EINVAL,
          "EVFILT_PROC: EINVAL (ours, not Darwin: kern/ keeps proc knotes itself)");
    struct kevent e;
    struct timespec bad{0, 1000000000}, zero{0, 0};
    check(kevent(kq, nullptr, 0, &e, 1, &bad) == -1 && errno == EINVAL, "tv_nsec 1e9: EINVAL");
    check(kevent(p[0], nullptr, 0, &e, 1, &zero) == -1 && errno == EBADF, "kevent on a pipe: EBADF");
    xclose(kq2);
    xclose(kq);
    check(kevent(kq, nullptr, 0, &e, 1, &zero) == -1 && errno == EBADF, "kevent after close: EBADF");
    xclose(p[0]);
    xclose(p[1]);
}

void linux_close_races() {
    section("close while another thread waits (from source)");
    for (int round = 0; round < 3; round++) {
        int kq = kqueue(), p[2];
        mkpipe(p);
        change1(kq, p[0], EVFILT_READ, EV_ADD);
        std::atomic<int> r{99}, err{0};
        std::thread t([&] {
            struct kevent e;
            r = get1(kq, e, 5000);
            err = errno;
        });
        msleep(50);
        int64_t t0 = now_ms();
        xclose(kq);
        // a new kqueue on the same number, with a pending event the old waiter must not take
        int nq = kqueue();
        change1(nq, 7, EVFILT_USER, EV_ADD | EV_CLEAR, NOTE_TRIGGER);
        t.join();
        check(r == -1 && err == EINTR && now_ms() - t0 < 1000, "kqueue closed under a waiter: woken with EINTR");
        struct kevent e;
        check(nq == kq && get1(nq, e, 0) == 1 && e.ident == 7, "the new kqueue on that number keeps its event");
        xclose(nq);
        xclose(p[0]);
        xclose(p[1]);
    }
    {
        int kq = kqueue(), p[2];
        mkpipe(p);
        change1(kq, p[0], EVFILT_READ, EV_ADD, 0, 0, 1);
        std::atomic<int> r{99};
        std::thread t([&] {
            struct kevent e;
            r = get1(kq, e, 300);
        });
        msleep(50);
        int old = p[0];
        xclose(p[0]);
        int q[2];
        mkpipe(q);
        put(q[1], "x");
        put(p[1], "y");   // EPIPE: the old read end is gone
        t.join();
        check(q[0] == old && r == 0, "watched fd closed under a waiter and reused: nothing delivered");
        change1(kq, q[0], EVFILT_READ, EV_ADD, 0, 0, 2);
        struct kevent e;
        check(get1(kq, e, 0) == 1 && (uintptr_t)e.udata == 2, "a new knote on the number has the new udata");
        xclose(q[0]);
        xclose(q[1]);
        xclose(p[1]);
        xclose(kq);
    }
    {
        int kq = kqueue();
        change1(kq, 1, EVFILT_USER, EV_ADD);
        std::atomic<int> r{99};
        std::thread t([&] {
            struct kevent e;
            r = get1(kq, e, 300);
        });
        msleep(50);
        change1(kq, 1, EVFILT_USER, EV_DELETE);
        t.join();
        check(r == 0, "knote deleted under a waiter: times out");
        xclose(kq);
    }
}

// How many of `n` waiters get the single event that `fire` makes.
int woken(int kq, int n, const std::function<void()>& fire) {
    std::atomic<int> got{0};
    std::vector<std::thread> v;
    for (int i = 0; i < n; i++)
        v.emplace_back([&] {
            struct kevent e;
            if (get1(kq, e, 400) == 1) got++;
        });
    msleep(80);
    fire();
    for (auto& t : v) t.join();
    return got;
}

void linux_many_waiters() {
    section("eight waiters on one kqueue (from source)");
    int kq = kqueue(), p[2];
    mkpipe(p);
    change1(kq, p[0], EVFILT_READ, EV_ADD | EV_DISPATCH);
    check(woken(kq, 8, [&] { put(p[1], "a"); }) == 1, "dispatch read: one gets it");
    change1(kq, p[0], EVFILT_READ, EV_DELETE);
    take(p[0], 1);
    change1(kq, p[0], EVFILT_READ, EV_ADD | EV_CLEAR);
    check(woken(kq, 8, [&] { put(p[1], "a"); }) == 1, "clear read: one gets it");
    change1(kq, p[0], EVFILT_READ, EV_DELETE);
    change1(kq, 1, EVFILT_USER, EV_ADD | EV_CLEAR);
    check(woken(kq, 8, [&] { change1(kq, 1, EVFILT_USER, 0, NOTE_TRIGGER); }) == 1, "user trigger: one gets it");
    change1(kq, 1, EVFILT_USER, EV_DELETE);
    check(woken(kq, 8, [&] { change1(kq, 2, EVFILT_TIMER, EV_ADD | EV_ONESHOT, 0, 10); }) == 1, "oneshot timer: one gets it");
    take(p[0], 1);
    change1(kq, p[0], EVFILT_READ, EV_ADD);
    const int n = woken(kq, 8, [&] { put(p[1], "a"); });
    check(n >= 1 && n <= 8, "level read: at least one gets it");
    xclose(p[0]);
    xclose(p[1]);
    xclose(kq);
}

void linux_skipped_hook() {
    section("fd closed without the hook (the 14 raw ::close calls)");
    int kq = kqueue(), p[2];
    mkpipe(p);
    int keep = dup(p[0]);   // keeps the file, and so the epoll registration, alive
    change1(kq, p[0], EVFILT_READ, EV_ADD, 0, 0, 1);
    close(p[0]);
    int q[2];
    mkpipe(q);
    check(q[0] == p[0], "number reused");
    check(change1(kq, q[0], EVFILT_READ, EV_ADD, 0, 0, 2) == 0, "ADD on the reused number works");
    put(q[1], "x");
    struct kevent e;
    check(get1(kq, e, 100) == 1 && (uintptr_t)e.udata == 2, "it reports the new knote only");
    take(q[0], 1);
    put(p[1], "stale");
    struct timespec c0, c1;
    clock_gettime(CLOCK_THREAD_CPUTIME_ID, &c0);
    check(get1(kq, e, 300) == 0, "data on the old file delivers nothing");
    clock_gettime(CLOCK_THREAD_CPUTIME_ID, &c1);
    const long cpu_ms = (c1.tv_sec - c0.tv_sec) * 1000 + (c1.tv_nsec - c0.tv_nsec) / 1000000;
    check(cpu_ms < 30, "and the 300 ms wait does not spin");
    close(keep);
    xclose(q[0]);
    xclose(q[1]);
    xclose(p[1]);
    xclose(kq);
}

// dup2 closes the old file without the hook. A later change on the number has to meet the new file.
void linux_dup2_over_file() {
    section("dup2 over a watched file (kq_host_fd_replaced)");
    int kq = kqueue(), p[2];
    make_file("r1", "12345");
    make_file("r2", "1");
    int fd = open("r1", O_RDONLY);
    change1(kq, fd, EVFILT_READ, EV_ADD, 0, 0, 1);
    mkpipe(p);
    dup2(p[0], fd);
    check(change1(kq, fd, EVFILT_READ, EV_ADD, 0, 0, 2) == 0, "file replaced by a pipe: ADD");
    struct kevent e;
    check(get1(kq, e, 30) == 0, "the empty pipe says nothing");
    put(p[1], "xy");
    check(get1(kq, e, 500) == 1 && e.data == 2 && (uintptr_t)e.udata == 2, "data on the pipe arrives");
    change1(kq, fd, EVFILT_READ, EV_DELETE);
    xclose(fd);
    fd = open("r1", O_RDONLY);
    change1(kq, fd, EVFILT_VNODE, EV_ADD | EV_CLEAR, NOTE_ATTRIB, 0, 3);
    int other = open("r2", O_RDONLY);
    dup2(other, fd);
    check(change1(kq, fd, EVFILT_VNODE, EV_ADD | EV_CLEAR, NOTE_ATTRIB, 0, 4) == 0, "vnode replaced: ADD");
    chmod("r1", 0600);
    check(get1(kq, e, 30) == 0, "the old file says nothing");
    chmod("r2", 0600);
    check(get1(kq, e, 500) == 1 && (uintptr_t)e.udata == 4, "the new file does");
    xclose(fd);
    xclose(other);
    xclose(p[0]);
    xclose(p[1]);
    unlink("r1");
    unlink("r2");
    xclose(kq);
}

void linux_unix_backlog() {
    section("unix listener, EV_CLEAR, two waiting (Linux cannot count them)");
    int kq = kqueue();
    struct sockaddr_un su;
    memset(&su, 0, sizeof su);
    su.sun_family = AF_UNIX;
    strcpy(su.sun_path, "bsock");
    int l = socket(AF_UNIX, SOCK_STREAM, 0);
    if (bind(l, (struct sockaddr*)&su, sizeof su) || listen(l, 4)) perror("unix listen");
    change1(kq, l, EVFILT_READ, EV_ADD | EV_CLEAR);
    int c[2];
    for (int& fd : c) {
        fd = socket(AF_UNIX, SOCK_STREAM, 0);
        if (connect(fd, (struct sockaddr*)&su, sizeof su)) perror("unix connect");
    }
    struct kevent e;
    int accepted = 0;
    while (accepted < 3 && get1(kq, e, 50) == 1) {   // one accept per event
        int s = accept(l, nullptr, nullptr);
        if (s < 0) break;
        close(s);
        accepted++;
    }
    check(accepted == 2, "one accept per event still gets both");
    xclose(c[0]);
    xclose(c[1]);
    xclose(l);
    unlink("bsock");
    xclose(kq);
}

void linux_vnode_limits() {
    section("inotify queue overflow and watch limit");
    int kq = kqueue();
    make_file("o1", "1");
    make_file("o2", "1");
    int a = open("o1", O_RDONLY), b = open("o2", O_RDONLY);
    change1(kq, a, EVFILT_VNODE, EV_ADD | EV_CLEAR, kAllNotes);
    change1(kq, b, EVFILT_VNODE, EV_ADD | EV_CLEAR, kAllNotes);
    long queue = 16384;
    if (FILE* f = fopen("/proc/sys/fs/inotify/max_queued_events", "r")) {
        if (fscanf(f, "%ld", &queue) != 1) queue = 16384;
        fclose(f);
    }
    for (long i = 0; i < queue + 1000; i++) chmod(i & 1 ? "o2" : "o1", 0600);
    struct kevent ev[4];
    struct timespec zero{0, 0};
    int n = kevent(kq, nullptr, 0, ev, 4, &zero);
    check(n == 2 && (ev[0].fflags & NOTE_ATTRIB) && (ev[1].fflags & NOTE_ATTRIB),
          "a flood of changes: both watchers hear (the drain thread normally keeps the queue from overflowing)");
    xclose(a);
    xclose(b);
    unlink("o1");
    unlink("o2");
    // How far inotify goes: ENOMEM for the change that needs one watch too many. A low limit for a test:
    //   unshare -Ur sh -c 'echo 4 > /proc/sys/user/max_inotify_watches; kqueue_test --linux'
    int made = 0, err = 0;
    std::vector<int> fds;
    for (; made < 16 && !err; made++) {
        std::string f = "w" + std::to_string(made);
        make_file(f.c_str(), "1");
        fds.push_back(open(f.c_str(), O_RDONLY));
        err = change1(kq, fds.back(), EVFILT_VNODE, EV_ADD, kAllNotes);
    }
    if (err) {
        check(err == ENOMEM, "over the watch limit: ENOMEM");
        printf("  (%d watches were given)\n", made - 1);
        xclose(fds.front());
        fds.erase(fds.begin());
        check(change1(kq, fds.back(), EVFILT_VNODE, EV_ADD, kAllNotes) == 0, "a freed watch can be used again");
    } else
        printf("  watch limit not reached (not limited for this run)\n");
    for (int fd : fds) xclose(fd);
    for (int i = 0; i < made; i++) unlink(("w" + std::to_string(i)).c_str());
    xclose(kq);
}

int linux_only() {
    linux_invalid();
    linux_close_races();
    linux_many_waiters();
    linux_skipped_hook();
    linux_dup2_over_file();
    linux_unix_backlog();
    linux_vnode_limits();
    printf("linux-only checks failed: %d\n", g_failed);
    return g_failed ? 1 : 0;
}

// --- stress -----------------------------------------------------------------------------------------------------

namespace stress_ns {

constexpr int kSlots = 24, kQueues = 4, kGens = 1 << 16;
struct Slot {
    std::mutex mu;   // changes against close: an ADD on an fd being closed is the caller's race, not ours
    int rd = -1, wr = -1;
    uint64_t gen = 0;
};
Slot slots[kSlots];
std::atomic<int> queues[kQueues];
std::atomic<uint64_t> epoch{1}, next_gen{1}, closed_at[kGens];
std::atomic<long> events{0}, violations{0}, changes{0}, closes{0}, kqcloses{0}, waits{0}, errors{0};
std::atomic<bool> stop{false};
// A kqueue used as an ident against its close: the stress run's own race, not one under test.
std::mutex nest_mu;

void open_slot(Slot& s) {
    int p[2];
    if (rand() & 1) { if (pipe(p)) return; }
    else if (socketpair(AF_UNIX, SOCK_STREAM, 0, p)) return;
    nonblock(p[0]);
    nonblock(p[1]);
    s.rd = p[0];
    s.wr = p[1];
    s.gen = next_gen++;
}

void adder(unsigned seed) {
    while (!stop) {
        const int q = queues[rand_r(&seed) % kQueues];
        const unsigned what = rand_r(&seed) % 10;
        static const unsigned add[] = {0, EV_CLEAR, EV_DISPATCH, EV_ONESHOT, EV_DISABLE};
        const unsigned mode = add[rand_r(&seed) % 5];
        int err = 0;
        if (what < 6) {
            Slot& s = slots[rand_r(&seed) % kSlots];
            std::lock_guard<std::mutex> g(s.mu);
            if (s.rd < 0) continue;
            const bool wr = rand_r(&seed) & 1;
            const int fd = wr && (rand_r(&seed) & 1) ? s.wr : s.rd;
            const unsigned op = rand_r(&seed) % 6;
            const unsigned flags = op == 0 ? EV_DELETE : op == 1 ? EV_ENABLE : op == 2 ? EV_DISABLE : EV_ADD | mode;
            err = change1(q, fd, wr ? EVFILT_WRITE : EVFILT_READ, flags, (rand_r(&seed) % 8) ? 0 : NOTE_LOWAT, 4, s.gen);
        } else if (what == 6) {
            err = change1(q, rand_r(&seed) % 4, EVFILT_USER, (rand_r(&seed) & 1) ? EV_ADD | mode : (rand_r(&seed) & 1) ? 0 : EV_DELETE,
                          NOTE_TRIGGER);
        } else if (what == 7) {
            err = change1(q, rand_r(&seed) % 4, EVFILT_TIMER, (rand_r(&seed) % 3) ? EV_ADD | mode : EV_DELETE, 0, rand_r(&seed) % 5);
        } else if (what == 8) {
            std::lock_guard<std::mutex> g(nest_mu);
            err = change1(q, queues[rand_r(&seed) % kQueues], EVFILT_READ, (rand_r(&seed) % 3) ? EV_ADD | mode : EV_DELETE);
        } else {
            std::string f = "s" + std::to_string(rand_r(&seed) % 4);
            int fd = open(f.c_str(), O_RDWR | O_CREAT, 0644);
            if (fd < 0) continue;
            err = change1(q, fd, EVFILT_VNODE, EV_ADD | mode, kAllNotes);
            if (!err && (rand_r(&seed) & 1)) err = change1(q, fd, EVFILT_READ, EV_ADD | mode);
            if (write(fd, "v", 1) < 0) {}
            if (rand_r(&seed) & 1) unlink(f.c_str());
            xclose(fd);
        }
        changes++;
        if (err && err != ENOENT && err != EBADF && err != EINVAL && err != EINPROGRESS) {
            errors++;
            fprintf(stderr, "stress: change error %s\n", err_name(err));
        }
        if (!(rand_r(&seed) % 4)) usleep(50);
    }
}

void io(unsigned seed) {
    char b[64];
    while (!stop) {
        Slot& s = slots[rand_r(&seed) % kSlots];
        {
            std::lock_guard<std::mutex> g(s.mu);
            if (s.rd >= 0) {
                if (rand_r(&seed) & 1) { if (write(s.wr, "data", 1 + rand_r(&seed) % 4) < 0) {} }
                else if (read(s.rd, b, sizeof b) < 0) {}
            }
        }
        usleep(rand_r(&seed) % 100);
    }
}

void closer(unsigned seed) {
    while (!stop) {
        if (rand_r(&seed) % 16) {
            Slot& s = slots[rand_r(&seed) % kSlots];
            std::lock_guard<std::mutex> g(s.mu);
            const uint64_t gen = s.gen;
            const bool writer_first = rand_r(&seed) & 1;
            if (s.rd >= 0) {
                xclose(writer_first ? s.wr : s.rd);
                xclose(writer_first ? s.rd : s.wr);
                closed_at[gen % kGens] = ++epoch;
                s.rd = s.wr = -1;
                closes++;
            }
            open_slot(s);
            closed_at[s.gen % kGens] = 0;
        } else {
            std::atomic<int>& q = queues[rand_r(&seed) % kQueues];
            std::lock_guard<std::mutex> g(nest_mu);
            xclose(q.load());
            q = kqueue();
            kqcloses++;
        }
        usleep(rand_r(&seed) % 300);
    }
}

void waiter(unsigned seed) {
    while (!stop) {
        const int q = queues[rand_r(&seed) % kQueues];
        struct kevent ev[8];
        struct timespec t = ts_ms(rand_r(&seed) % 4);
        const uint64_t start = epoch;
        const int n = kevent(q, nullptr, 0, ev, 1 + rand_r(&seed) % 8, &t);
        waits++;
        if (n < 0) {
            if (errno != EBADF && errno != EINTR) {
                errors++;
                fprintf(stderr, "stress: wait error %s\n", err_name(errno));
            }
            continue;
        }
        for (int i = 0; i < n; i++) {
            events++;
            const uint64_t gen = (uintptr_t)ev[i].udata;
            // a knote of an fd that was closed before this call began
            if (gen && (ev[i].filter == EVFILT_READ || ev[i].filter == EVFILT_WRITE)) {
                const uint64_t c = closed_at[gen % kGens];
                if (c && c <= start) violations++;
            }
        }
    }
}

}  // namespace stress_ns

int stress(int secs) {
    using namespace stress_ns;
    for (auto& s : slots) open_slot(s);
    for (auto& q : queues) q = kqueue();
    std::vector<std::thread> v;
    for (int i = 0; i < 3; i++) v.emplace_back(adder, 100 + i);
    for (int i = 0; i < 2; i++) v.emplace_back(io, 200 + i);
    v.emplace_back(closer, 300);
    for (int i = 0; i < 6; i++) v.emplace_back(waiter, 400 + i);
    for (int i = 0; i < secs * 10; i++) msleep(100);
    stop = true;
    for (auto& t : v) t.join();
    for (auto& s : slots) {
        if (s.rd >= 0) { xclose(s.rd); xclose(s.wr); }
    }
    for (auto& q : queues) xclose(q.load());
    for (int i = 0; i < 4; i++) unlink(("s" + std::to_string(i)).c_str());
    printf("stress %d s: %ld changes, %ld waits, %ld events, %ld fd closes, %ld kqueue closes, %ld stale events, %ld errors\n",
           secs, changes.load(), waits.load(), events.load(), closes.load(), kqcloses.load(), violations.load(), errors.load());
    int left = 0;
    for (int fd = 3; fd < 4096; fd++)
        if (fcntl(fd, F_GETFD) >= 0) left++;
    printf("fds still open: %d (the inotify instance is kept)\n", left);
    return violations || errors || left > 1 ? 1 : 0;
}

// --- cost -------------------------------------------------------------------------------------------------------

template <class F> void timed(const char* what, int n, F&& f) {
    struct timespec a, b;
    clock_gettime(CLOCK_MONOTONIC, &a);
    for (int i = 0; i < n; i++) f();
    clock_gettime(CLOCK_MONOTONIC, &b);
    const double ns = (double)(b.tv_sec - a.tv_sec) * 1e9 + (double)(b.tv_nsec - a.tv_nsec);
    printf("  %-58s %7.0f ns\n", what, ns / n);
}

int bench() {
    static constexpr int N = 200000;
    const char* only = getenv("KQ_BENCH");   // run one case, for strace -c
    auto on = [&](const char* k) { return !only || !strcmp(only, k); };
    struct timespec zero{0, 0};
    struct kevent e, c;
    int kq = kqueue(), s[2];
    mksock(s);
    if (on("empty")) {
        change1(kq, s[0], EVFILT_READ, EV_ADD);
        timed("poll, nothing ready", N, [&] { kevent(kq, nullptr, 0, &e, 1, &zero); });
        change1(kq, s[0], EVFILT_READ, EV_DELETE);
    }
    if (on("level")) {
        put(s[1], "x");
        change1(kq, s[0], EVFILT_READ, EV_ADD);
        timed("level read event, data left in the socket", N, [&] { kevent(kq, nullptr, 0, &e, 1, &zero); });
        change1(kq, s[0], EVFILT_READ, EV_DELETE);
        take(s[0], 1);
    }
    if (on("dispatch")) {
        char b;
        change1(kq, s[0], EVFILT_READ, EV_ADD | EV_DISPATCH);
        EV_SET(&c, s[0], EVFILT_READ, EV_ENABLE | EV_DISPATCH, 0, 0, nullptr);
        timed("dispatch source: write, event, read, re-enable", N, [&] {
            if (write(s[1], "x", 1) != 1 || kevent(kq, nullptr, 0, &e, 1, &zero) != 1 || read(s[0], &b, 1) != 1) abort();
            kevent(kq, &c, 1, nullptr, 0, nullptr);
        });
        change1(kq, s[0], EVFILT_READ, EV_DELETE);
    }
    if (on("user")) {
        change1(kq, 1, EVFILT_USER, EV_ADD | EV_CLEAR);
        EV_SET(&c, 1, EVFILT_USER, 0, NOTE_TRIGGER, 0, nullptr);
        timed("user trigger, then take it", N, [&] {
            kevent(kq, &c, 1, nullptr, 0, nullptr);
            if (kevent(kq, nullptr, 0, &e, 1, &zero) != 1) abort();
        });
        change1(kq, 1, EVFILT_USER, EV_DELETE);
    }
    if (on("userfd")) {   // the same beside an armed fd knote, which a trigger has to look at first
        change1(kq, s[0], EVFILT_READ, EV_ADD);
        change1(kq, 1, EVFILT_USER, EV_ADD | EV_CLEAR);
        EV_SET(&c, 1, EVFILT_USER, 0, NOTE_TRIGGER, 0, nullptr);
        timed("user trigger beside an idle read knote, then take it", N, [&] {
            kevent(kq, &c, 1, nullptr, 0, nullptr);
            if (kevent(kq, nullptr, 0, &e, 1, &zero) != 1) abort();
        });
        change1(kq, 1, EVFILT_USER, EV_DELETE);
        change1(kq, s[0], EVFILT_READ, EV_DELETE);
    }
    if (on("nested")) {   // as kern/bsd_kqueue.cpp keeps a guest kqueue: a level knote on it in another one
        int outer = kqueue();
        change1(outer, kq, EVFILT_READ, EV_ADD);
        char b;
        change1(kq, s[0], EVFILT_READ, EV_ADD);
        timed("write, event through an outer kqueue, take, read", N, [&] {
            if (write(s[1], "x", 1) != 1 || kevent(outer, nullptr, 0, &e, 1, &zero) != 1 ||
                kevent(kq, nullptr, 0, &e, 1, &zero) != 1 || read(s[0], &b, 1) != 1) abort();
        });
        change1(kq, s[0], EVFILT_READ, EV_DELETE);
        xclose(outer);
    }
    if (on("adddel"))
        timed("add a read knote and delete it", N / 2, [&] {
            change1(kq, s[0], EVFILT_READ, EV_ADD);
            change1(kq, s[0], EVFILT_READ, EV_DELETE);
        });
    if (on("close")) timed("close hook, fd with no knotes", N * 10, [&] { plat_kqueue_fd_closed(900); });
    xclose(kq);
    xclose(s[0]);
    xclose(s[1]);
    for (int threads : {1, 8}) {
        if (!on("threads")) break;
        std::vector<std::thread> v;
        struct timespec a, b;
        clock_gettime(CLOCK_MONOTONIC, &a);
        for (int t = 0; t < threads; t++)
            v.emplace_back([] {
                int q = kqueue(), sp[2];
                if (socketpair(AF_UNIX, SOCK_STREAM, 0, sp) || write(sp[1], "x", 1) != 1) abort();
                change1(q, sp[0], EVFILT_READ, EV_ADD);
                struct timespec z{0, 0};
                struct kevent ev;
                for (int i = 0; i < N; i++) kevent(q, nullptr, 0, &ev, 1, &z);
                xclose(q);
                xclose(sp[0]);
                xclose(sp[1]);
            });
        for (auto& t : v) t.join();
        clock_gettime(CLOCK_MONOTONIC, &b);
        const double ns = (double)(b.tv_sec - a.tv_sec) * 1e9 + (double)(b.tv_nsec - a.tv_nsec);
        printf("  level read event, %d thread(s), own kqueue each: %.0f ns per call, %.1f M calls/s in all\n",
               threads, ns / N, threads * (double)N / ns * 1000);
    }
    return 0;
}
