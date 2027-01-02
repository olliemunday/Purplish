// Descriptors, poll, epoll, eventfd and timerfd of the POSIX layer.
#include "plat/win/lx_int.h"

#include <stdarg.h>

namespace lx {
Lock g_watch;
namespace { std::atomic<uint64_t> g_ino{1}; }
Obj::Obj(Kind k) : kind(k), ino(g_ino.fetch_add(1)) {}

void WaitQ::add(Observer* o) {
    o->prev = nullptr;
    o->next = head;
    if (head) head->prev = o;
    head = o;
    n.fetch_add(1, std::memory_order_seq_cst);
    std::atomic_thread_fence(std::memory_order_seq_cst);
}
void WaitQ::remove(Observer* o) {
    if (o->prev) o->prev->next = o->next; else head = o->next;
    if (o->next) o->next->prev = o->prev;
    n.fetch_sub(1);
}
void WaitQ::fire(unsigned mask) {
    for (Observer *o = head, *nx; o; o = nx) { nx = o->next; o->fire(mask); }
}

size_t iov_put(const lx_iovec* v, size_t n, size_t skip, const void* b, size_t len) {
    size_t done = 0;
    for (size_t i = 0; i < n && done < len; i++) {
        if (skip >= v[i].iov_len) { skip -= v[i].iov_len; continue; }
        const size_t c = std::min<size_t>(v[i].iov_len - skip, len - done);
        memcpy((char*)v[i].iov_base + skip, (const char*)b + done, c);
        done += c;
        skip = 0;
    }
    return done;
}
size_t iov_get(const lx_iovec* v, size_t n, size_t skip, void* b, size_t len) {
    size_t done = 0;
    for (size_t i = 0; i < n && done < len; i++) {
        if (skip >= v[i].iov_len) { skip -= v[i].iov_len; continue; }
        const size_t c = std::min<size_t>(v[i].iov_len - skip, len - done);
        memcpy((char*)b + done, (const char*)v[i].iov_base + skip, c);
        done += c;
        skip = 0;
    }
    return done;
}

// ---- the table ------------------------------------------------------------------------------------------
namespace {
constexpr int kMax = 65536;
struct Slot { std::atomic<uintptr_t> v{0}; std::atomic<bool> cloexec{false}; };   // bit 0 of v: locked
constinit Slot g_fd[kMax];
constinit Lock g_alloc;
int g_low = 3;        // no free slot below it (0-2 are only reused by dup2)
uintptr_t slot_lock(Slot& s) {
    for (int spin = 0;; spin++) {
        uintptr_t v = s.v.load(std::memory_order_relaxed);
        if (!(v & 1) && s.v.compare_exchange_weak(v, v | 1, std::memory_order_acquire)) return v;
        if (spin > 64) SwitchToThread(); else YieldProcessor();
    }
}

// The process's own 0, 1, 2.
struct Std : Obj {
    HANDLE h;
    int n;
    explicit Std(int i) : Obj(Kind::Std), h(GetStdHandle(i == 0 ? STD_INPUT_HANDLE : i == 1 ? STD_OUTPUT_HANDLE : STD_ERROR_HANDLE)), n(i) {
        flags = i == 0 ? O_RDONLY : O_WRONLY;
    }
    ssize_t readv(const lx_iovec* v, int c) override {
        for (int i = 0; i < c; i++) {
            if (!v[i].iov_len) continue;
            DWORD got = 0;
            if (!ReadFile(h, v[i].iov_base, (DWORD)std::min<size_t>(v[i].iov_len, 1 << 20), &got, nullptr))
                return GetLastError() == ERROR_BROKEN_PIPE ? 0 : -EIO;
            return got;
        }
        return 0;
    }
    ssize_t writev(const lx_iovec* v, int c) override {
        ssize_t t = 0;
        for (int i = 0; i < c; i++) {
            const char* p = (const char*)v[i].iov_base;
            size_t left = v[i].iov_len;
            while (left) {
                DWORD put = 0;
                if (!WriteFile(h, p, (DWORD)std::min<size_t>(left, 1 << 20), &put, nullptr)) return t ? t : -EIO;
                p += put; left -= put; t += put;
            }
        }
        return t;
    }
    unsigned poll_mask(bool) override {
        if (n) return POLLOUT;
        const DWORD t = GetFileType(h);
        DWORD k = 0;
        if (t == FILE_TYPE_PIPE) {
            if (!PeekNamedPipe(h, nullptr, 0, nullptr, &k, nullptr)) return POLLIN | POLLHUP;
            return k ? POLLIN : 0;
        }
        return t == FILE_TYPE_CHAR && GetConsoleMode(h, &k) ? 0 : POLLIN;
    }
    int stat(struct lx_stat* st) override {
        Obj::stat(st);
        const DWORD t = GetFileType(h);
        st->st_mode = (t == FILE_TYPE_CHAR ? S_IFCHR : t == FILE_TYPE_DISK ? S_IFREG : S_IFIFO) | 0620;
        return 0;
    }
    std::string name() override { return n == 0 ? "/dev/stdin" : n == 1 ? "/dev/stdout" : "/dev/stderr"; }
};
struct InitStd { InitStd() { for (int i = 0; i < 3; i++) g_fd[i].v = (uintptr_t)new Std(i); } };
InitStd g_init_std __attribute__((init_priority(200)));
}  // namespace

Ref get(int fd) {
    if (fd < 0 || fd >= kMax) return {};
    Slot& s = g_fd[fd];
    if (!s.v.load(std::memory_order_relaxed)) return {};
    const uintptr_t v = slot_lock(s);
    if (v) ((Obj*)v)->ref();
    s.v.store(v, std::memory_order_release);
    return Ref((Obj*)v);
}
int install(Obj* o, bool cloexec, int from) {
    {
        Hold g(g_alloc);
        const bool any = from <= g_low;
        for (int i = any ? g_low : from; i < kMax; i++) {
            if (g_fd[i].v.load(std::memory_order_relaxed)) continue;
            slot_lock(g_fd[i]);
            g_fd[i].cloexec = cloexec;
            g_fd[i].v.store((uintptr_t)o, std::memory_order_release);
            if (any) g_low = i + 1;
            return i;
        }
    }
    o->unref();
    return -EMFILE;
}
int close_fd(int fd) {
    if (fd < 0 || fd >= kMax) return -EBADF;
    uintptr_t v;
    {
        Hold g(g_alloc);
        if (!g_fd[fd].v.load(std::memory_order_relaxed)) return -EBADF;
        v = slot_lock(g_fd[fd]);
        g_fd[fd].v.store(0, std::memory_order_release);
        if (fd < g_low && fd > 2) g_low = fd;
    }
    ((Obj*)v)->unref();
    return 0;
}

int Obj::stat(struct lx_stat* st) {
    memset(st, 0, sizeof *st);
    st->st_dev = 9;
    st->st_ino = ino;
    st->st_nlink = 1;
    st->st_uid = lx_getuid();
    st->st_gid = lx_getgid();
    st->st_blksize = 4096;
    st->st_mode = kind == Kind::Pipe ? S_IFIFO | 0600 : kind == Kind::Unix || kind == Kind::Inet ? S_IFSOCK | 0777 : 0600;
    return 0;
}
int64_t Obj::ioctl(unsigned long req, void* arg) {
    if (req == FIONBIO) {
        if (*(int*)arg) flags |= O_NONBLOCK; else flags &= ~O_NONBLOCK;
        return 0;
    }
    return req == FIOASYNC ? 0 : -ENOTTY;
}
std::string Obj::name() {
    const char* k = kind == Kind::Pipe ? "pipe:[" : kind == Kind::Unix || kind == Kind::Inet ? "socket:[" : nullptr;
    if (k) return k + std::to_string(ino) + "]";
    return kind == Kind::Epoll ? "anon_inode:[eventpoll]" : kind == Kind::Event ? "anon_inode:[eventfd]"
         : kind == Kind::Timer ? "anon_inode:[timerfd]" : kind == Kind::Null ? "/dev/null" : "anon_inode:inotify";
}

// ---- epoll ----------------------------------------------------------------------------------------------
namespace {
struct Epoll;
struct Item : Observer {
    Epoll* ep = nullptr;
    Obj* obj = nullptr;
    int fd = -1;
    uint32_t events = 0;
    uint64_t data = 0;
    bool ready = false, off = false;   // off: a fired EPOLLONESHOT
    Item *rnext = nullptr, *rprev = nullptr;
    void fire(unsigned mask) override;
    Obj* target() override { return obj; }
};
struct Epoll : Obj {
    std::map<std::pair<int, Obj*>, Item*> items;
    Item *rhead = nullptr, *rtail = nullptr;
    Epoll() : Obj(Kind::Epoll) { flags = O_RDWR; }
    ~Epoll() override {
        Hold g(g_watch);
        for (auto& [k, it] : items) { it->obj->q().remove(it); delete it; }
    }
    void push(Item* it) {
        it->ready = true;
        it->rnext = nullptr;
        it->rprev = rtail;
        if (rtail) rtail->rnext = it; else rhead = it;
        rtail = it;
    }
    void pull(Item* it) {
        if (!it->ready) return;
        it->ready = false;
        if (it->rprev) it->rprev->rnext = it->rnext; else rhead = it->rnext;
        if (it->rnext) it->rnext->rprev = it->rprev; else rtail = it->rprev;
    }
    void drop(Item* it) {   // g_watch held
        pull(it);
        it->obj->q().remove(it);
        items.erase({it->fd, it->obj});
        delete it;
    }
    static unsigned look(Item* it) {
        if (it->off) return 0;
        return it->obj->poll_mask(true) & (it->events | POLLERR | POLLHUP) & 0xffff;
    }
    unsigned poll_mask(bool held) override {
        if (!held) { Hold g(g_watch); return poll_mask(true); }
        for (Item *it = rhead, *nx; it; it = nx) {
            nx = it->rnext;
            if (look(it)) return POLLIN | POLLRDNORM;
            pull(it);
        }
        return 0;
    }
    int collect(lx_epoll_event* ev, int n) {
        Hold g(g_watch);
        Item* const last = rtail;
        int out = 0;
        for (Item *it = rhead, *nx; it && out < n; it = nx) {
            nx = it->rnext;
            const bool end = it == last;
            pull(it);
            if (const unsigned m = look(it)) {
                ev[out].events = m;
                ev[out].data.u64 = it->data;
                out++;
                if (it->events & EPOLLONESHOT) it->off = true;
                else if (!(it->events & EPOLLET)) push(it);
            }
            if (end) break;
        }
        return out;
    }
};
void Item::fire(unsigned mask) {
    if (off || ready || !(mask & (events | POLLERR | POLLHUP))) return;
    ep->push(this);
    ep->own_q.fire(POLLIN | POLLRDNORM);
}
}  // namespace

void Obj::unref() {
    if (refs.fetch_sub(1, std::memory_order_acq_rel) != 1) return;
    if (q().n.load()) {   // epolls still watching it forget it
        Hold g(g_watch);
        for (Observer *o = q().head, *nx; o; o = nx) {
            nx = o->next;
            if (o->target() == this) { Item* it = static_cast<Item*>(o); it->ep->drop(it); }
        }
    }
    delete this;
}

// ---- eventfd and timerfd --------------------------------------------------------------------------------
namespace {
struct Event : Obj {
    Lock mu;
    uint64_t v;
    bool sem;
    Event(unsigned x, bool s) : Obj(Kind::Event), v(x), sem(s) { flags = O_RDWR; }
    ssize_t readv(const lx_iovec* io, int n) override {
        if (iov_len(io, n) < 8) return -EINVAL;
        uint64_t r;
        {
            Hold g(mu);
            if (!v) return -EAGAIN;
            r = sem ? 1 : v;
            v -= r;
        }
        iov_put(io, n, 0, &r, 8);
        q().notify(POLLOUT | POLLWRNORM);
        return 8;
    }
    ssize_t writev(const lx_iovec* io, int n) override {
        uint64_t a = 0;
        if (iov_get(io, n, 0, &a, 8) < 8 || a == ~0ull) return -EINVAL;
        {
            Hold g(mu);
            if (~0ull - 1 - v < a) return -EAGAIN;
            v += a;
        }
        if (a) q().notify(POLLIN | POLLRDNORM);
        return 8;
    }
    unsigned poll_mask(bool) override {
        Hold g(mu);
        return (v ? POLLIN | POLLRDNORM : 0) | (v < ~0ull - 1 ? POLLOUT | POLLWRNORM : 0);
    }
};

struct Timer;
struct Timers {   // one thread fires them all
    Lock mu;
    std::set<std::pair<int64_t, Timer*>> due;   // monotonic ns
    HANDLE wake = CreateEventW(nullptr, FALSE, FALSE, nullptr), tick = nullptr;
    bool running = false;
    void run();
};
Timers& timers() { static Timers* t = new Timers; return *t; }
struct Timer : Obj {
    int clock;
    int64_t next = 0, every = 0;   // ns on `clock`; next 0 = disarmed. Under timers().mu
    int64_t queued = 0;            // key in Timers::due, 0 = not in it
    explicit Timer(int c) : Obj(Kind::Timer), clock(c) { flags = O_RDONLY; }
    ~Timer() override {
        Hold g(timers().mu);
        unqueue();
    }
    void unqueue() {
        if (queued) timers().due.erase({queued, this});
        queued = 0;
    }
    void queue(int64_t at) {   // `at` on `clock`
        unqueue();
        const int64_t mono = clock == CLOCK_MONOTONIC ? at : now_ns() + (at - now_ns(clock));
        queued = std::max<int64_t>(mono, 1);
        timers().due.insert({queued, this});
        if (timers().due.begin()->second == this) SetEvent(timers().wake);
    }
    void set(int64_t first, int64_t interval) {
        Hold g(timers().mu);
        next = first;
        every = interval;
        if (next) queue(next); else unqueue();
        if (!timers().running) {
            timers().running = true;
            CloseHandle(CreateThread(nullptr, 256 << 10, [](void*) -> DWORD { timers().run(); return 0; }, nullptr,
                                     STACK_SIZE_PARAM_IS_A_RESERVATION, nullptr));
        }
    }
    ssize_t readv(const lx_iovec* io, int n) override {
        if (iov_len(io, n) < 8) return -EINVAL;
        uint64_t c;
        {
            Hold g(timers().mu);
            const int64_t t = now_ns(clock);
            if (!next || t < next) return -EAGAIN;
            c = 1;
            if (every) {
                c += (uint64_t)((t - next) / every);
                next += (int64_t)c * every;
                queue(next);
            } else next = 0;
        }
        iov_put(io, n, 0, &c, 8);
        return 8;
    }
    unsigned poll_mask(bool) override {
        Hold g(timers().mu);
        return next && now_ns(clock) >= next ? POLLIN | POLLRDNORM : 0;
    }
};
void Timers::run() {
    SetThreadDescription(GetCurrentThread(), L"lx timers");
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_ABOVE_NORMAL);
    tick = CreateWaitableTimerExW(nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
    for (;;) {
        std::vector<Ref> fired;
        int64_t left = -1;
        {
            Hold g(mu);
            const int64_t t = now_ns();
            while (!due.empty()) {
                auto [at, tm] = *due.begin();
                if (at > t) { left = at - t; break; }
                due.erase(due.begin());
                tm->queued = 0;
                // Its poll_mask must say ready now (the realtime clock may lag a hair behind).
                if (tm->next && now_ns(tm->clock) < tm->next) {
                    tm->queued = t + 100000;
                    due.insert({tm->queued, tm});
                    continue;
                }
                if (!tm->try_ref()) continue;
                fired.emplace_back(tm);
                if (tm->every) {   // an edge per period, read or not
                    tm->queued = t + tm->every - (now_ns(tm->clock) - tm->next) % tm->every;
                    due.insert({tm->queued, tm});
                }
            }
        }
        for (Ref& r : fired) r->q().notify(POLLIN | POLLRDNORM);
        if (!fired.empty()) continue;
        HANDLE h[2] = {wake, tick};
        if (left >= 0) {
            LARGE_INTEGER d;
            d.QuadPart = -std::max<int64_t>((left + 99) / 100, 1);
            SetWaitableTimer(tick, &d, 0, nullptr, nullptr, FALSE);
            WaitForMultipleObjects(2, h, FALSE, INFINITE);
        } else WaitForSingleObject(wake, INFINITE);
    }
}
int64_t ts_ns(const timespec& t) { return (int64_t)t.tv_sec * 1000000000 + t.tv_nsec; }
timespec ns_ts(int64_t n) { timespec t; t.tv_sec = n / 1000000000; t.tv_nsec = (long)(n % 1000000000); return t; }

int64_t ep_wait(int epfd, lx_epoll_event* ev, int n, int ms) {
    Ref r = get(epfd);
    if (!r) return -EBADF;
    if (r->kind != Kind::Epoll || n <= 0) return -EINVAL;
    Epoll* e = static_cast<Epoll*>(r.get());
    const int c = e->collect(ev, n);
    if (c || ms == 0) return c;
    const int64_t w = wait_on(e, [&]() -> int64_t { const int k = e->collect(ev, n); return k ? k : -EAGAIN; },
                              ms < 0 ? -1 : (int64_t)ms * 1000000);
    return w == -EAGAIN ? 0 : w;
}
}  // namespace
}  // namespace lx

using namespace lx;
extern "C" {
int lx_epoll_create1(int fl) { return ret(install(new Epoll, fl & EPOLL_CLOEXEC)); }
int lx_epoll_ctl(int ep, int op, int fd, lx_epoll_event* ev) {
    Ref e = get(ep), o = get(fd);
    if (!e || !o) return ret(-EBADF);
    if (e->kind != Kind::Epoll || e.get() == o.get()) return ret(-EINVAL);
    if (!o->pollable()) return ret(-EPERM);
    Epoll* x = static_cast<Epoll*>(e.get());
    Hold g(g_watch);
    auto at = x->items.find({fd, o.get()});
    if (op == EPOLL_CTL_DEL) {
        if (at == x->items.end()) return ret(-ENOENT);
        x->drop(at->second);
        return 0;
    }
    Item* it;
    if (op == EPOLL_CTL_ADD) {
        if (at != x->items.end()) return ret(-EEXIST);
        it = new Item;
        it->ep = x;
        it->obj = o.get();
        it->fd = fd;
        x->items[{fd, o.get()}] = it;
        o->q().add(it);
    } else if (op == EPOLL_CTL_MOD) {
        if (at == x->items.end()) return ret(-ENOENT);
        it = at->second;
        it->off = false;
    } else return ret(-EINVAL);
    it->events = ev->events;
    it->data = ev->data.u64;
    o->watched();
    if (Epoll::look(it)) {
        if (!it->ready) { x->push(it); x->own_q.fire(POLLIN | POLLRDNORM); }
    } else x->pull(it);
    return 0;
}
int lx_epoll_wait(int ep, lx_epoll_event* ev, int n, int ms) { return (int)ret(ep_wait(ep, ev, n, ms)); }
int lx_epoll_pwait(int ep, lx_epoll_event* ev, int n, int ms, const lx_sigset_t* mask) {
    if (!mask) return lx_epoll_wait(ep, ev, n, ms);
    Thr& t = me();
    // The new mask and the wait are one step, as in the kernel: a signal that was held back ends the wait.
    t.waiting++;
    const uint64_t old = t.mask.exchange(*mask);
    int64_t r;
    if (t.pending.load() & ~*mask) { t.pending &= *mask; r = -EINTR; }
    else r = ep_wait(ep, ev, n, ms);
    t.mask = old;
    // A signal that came too late to end this wait stays pending under the old mask. SIGUSR2 is the only one sent.
    if (--t.waiting == 0 && t.intr.exchange(0) && r != -EINTR) t.pending |= old & 1ull << (SIGUSR2 - 1);
    return (int)ret(r);
}
int lx_eventfd(unsigned v, int fl) {
    Obj* o = new Event(v, fl & EFD_SEMAPHORE);
    o->flags |= fl & O_NONBLOCK;
    return ret(install(o, fl & EFD_CLOEXEC));
}
int lx_timerfd_create(int clock, int fl) {
    if (clock == 7) clock = CLOCK_MONOTONIC;   // CLOCK_BOOTTIME
    if (clock != CLOCK_MONOTONIC && clock != CLOCK_REALTIME) return ret(-EINVAL);
    Obj* o = new Timer(clock);
    o->flags |= fl & O_NONBLOCK;
    return ret(install(o, fl & TFD_CLOEXEC));
}
int lx_timerfd_gettime(int fd, struct itimerspec* v) {
    Ref r = get(fd);
    if (!r) return ret(-EBADF);
    if (r->kind != Kind::Timer) return ret(-EINVAL);
    Timer* t = static_cast<Timer*>(r.get());
    Hold g(timers().mu);
    int64_t left = 0;
    if (t->next) {
        left = t->next - now_ns(t->clock);
        if (left <= 0) left = t->every ? t->every - (-left % t->every) : 0;
    }
    v->it_value = ns_ts(left);
    v->it_interval = ns_ts(t->every);
    return 0;
}
int lx_timerfd_settime(int fd, int fl, const struct itimerspec* v, struct itimerspec* old) {
    if (old && lx_timerfd_gettime(fd, old) != 0) return -1;
    Ref r = get(fd);
    if (!r) return ret(-EBADF);
    if (r->kind != Kind::Timer) return ret(-EINVAL);
    if (v->it_value.tv_nsec < 0 || v->it_value.tv_nsec >= 1000000000 || v->it_value.tv_sec < 0) return ret(-EINVAL);
    Timer* t = static_cast<Timer*>(r.get());
    int64_t first = ts_ns(v->it_value);
    if (first && !(fl & TFD_TIMER_ABSTIME)) first += now_ns(t->clock);
    t->set(first, ts_ns(v->it_interval));
    return 0;
}

int lx_poll(lx_pollfd* p, unsigned long n, int ms) {
    Ref few[4];
    std::vector<Ref> many(n > 4 ? n : 0);
    Ref* objs = n > 4 ? many.data() : few;
    for (unsigned long i = 0; i < n; i++) if (p[i].fd >= 0) objs[i] = get(p[i].fd);
    auto look = [&]() -> int64_t {
        int c = 0;
        for (unsigned long i = 0; i < n; i++) {
            p[i].revents = 0;
            if (p[i].fd < 0) continue;
            p[i].revents = !objs[i] ? POLLNVAL
                                    : (short)(objs[i]->poll_mask(false) & ((unsigned short)p[i].events | POLLERR | POLLHUP));
            c += p[i].revents != 0;
        }
        return c ? c : -EAGAIN;
    };
    int64_t r = look();
    if (r != -EAGAIN) return (int)r;
    if (ms == 0) return 0;
    Thr& t = me();
    std::vector<std::unique_ptr<Waiter>> ws;
    for (unsigned long i = 0; i < n; i++)
        if (objs[i]) {
            ws.push_back(std::make_unique<Waiter>((unsigned short)p[i].events));
            ws.back()->start(objs[i].get());
        }
    const int64_t end = ms < 0 ? 0 : now_ns() + (int64_t)ms * 1000000;
    t.waiting++;
    for (;;) {
        uint32_t s = t.seq.load();
        r = look();
        if (r != -EAGAIN) break;
        if (t.take_intr()) { r = -EINTR; break; }
        DWORD w = INFINITE;
        if (ms >= 0) {
            const int64_t left = end - now_ns();
            if (left <= 0) { r = 0; break; }
            w = (DWORD)((left + 999999) / 1000000);
        }
        WaitOnAddress(&t.seq, &s, 4, w);
    }
    if (--t.waiting == 0) t.intr = 0;
    return (int)ret(r);
}

// ---- read, write, dup, fcntl ---------------------------------------------------------------------------
int lx_close(int fd) { return ret(close_fd(fd)); }
ssize_t lx_readv(int fd, const lx_iovec* v, int n) {
    Ref o = get(fd);
    if (!o || (o->flags & (O_ACCMODE | O_PATH)) == O_WRONLY || (o->flags & O_PATH)) return ret((ssize_t)-EBADF);
    if (n < 0 || n > 1024) return ret((ssize_t)-EINVAL);
    SockOps* so = sock_ops(o.get());
    return (ssize_t)ret(blocking(o.get(), [&]() -> int64_t { return o->readv(v, n); }, so ? so->rcvtimeo : -1));
}
ssize_t lx_writev(int fd, const lx_iovec* v, int n) {
    Ref o = get(fd);
    if (!o || (o->flags & O_ACCMODE) == O_RDONLY || (o->flags & O_PATH)) return ret((ssize_t)-EBADF);
    if (n < 0 || n > 1024) return ret((ssize_t)-EINVAL);
    if (o->kind == Kind::File || o->kind == Kind::Std || o->kind == Kind::Null) return ret(o->writev(v, n));
    // A blocking stream takes everything before it returns.
    const size_t all = iov_len(v, n);
    size_t done = 0;
    std::vector<lx_iovec> rest;
    SockOps* so = sock_ops(o.get());
    for (;;) {
        const lx_iovec* cv = v;
        int cn = n;
        if (done) {
            rest.clear();
            size_t skip = done;
            for (int i = 0; i < n; i++) {
                if (skip >= v[i].iov_len) { skip -= v[i].iov_len; continue; }
                rest.push_back({(char*)v[i].iov_base + skip, v[i].iov_len - skip});
                skip = 0;
            }
            cv = rest.data();
            cn = (int)rest.size();
        }
        const int64_t r = blocking(o.get(), [&]() -> int64_t { return o->writev(cv, cn); }, so ? so->sndtimeo : -1);
        if (r < 0) return done ? (ssize_t)done : (ssize_t)ret(r);
        done += (size_t)r;
        if (done >= all || r == 0 || o->nonblock()) return (ssize_t)done;
    }
}
ssize_t lx_read(int fd, void* b, size_t n) { const lx_iovec v{b, n}; return lx_readv(fd, &v, 1); }
ssize_t lx_write(int fd, const void* b, size_t n) { const lx_iovec v{const_cast<void*>(b), n}; return lx_writev(fd, &v, 1); }
ssize_t lx_pread(int fd, void* b, size_t n, lx_off_t off) {
    Ref o = get(fd);
    if (!o || (o->flags & O_ACCMODE) == O_WRONLY || (o->flags & O_PATH)) return ret((ssize_t)-EBADF);
    if (off < 0) return ret((ssize_t)-EINVAL);
    return (ssize_t)ret(file_pread(o.get(), b, n, off));
}
ssize_t lx_pwrite(int fd, const void* b, size_t n, lx_off_t off) {
    Ref o = get(fd);
    if (!o || (o->flags & O_ACCMODE) == O_RDONLY || (o->flags & O_PATH)) return ret((ssize_t)-EBADF);
    if (off < 0) return ret((ssize_t)-EINVAL);
    return (ssize_t)ret(file_pwrite(o.get(), b, n, off));
}
ssize_t lx_preadv(int fd, const lx_iovec* v, int n, lx_off_t off) {
    ssize_t t = 0;
    for (int i = 0; i < n; i++) {
        const ssize_t r = lx_pread(fd, v[i].iov_base, v[i].iov_len, off + t);
        if (r < 0) return t ? t : r;
        t += r;
        if ((size_t)r < v[i].iov_len) break;
    }
    return t;
}
ssize_t lx_pwritev(int fd, const lx_iovec* v, int n, lx_off_t off) {
    ssize_t t = 0;
    for (int i = 0; i < n; i++) {
        const ssize_t r = lx_pwrite(fd, v[i].iov_base, v[i].iov_len, off + t);
        if (r < 0) return t ? t : r;
        t += r;
        if ((size_t)r < v[i].iov_len) break;
    }
    return t;
}
static int dup_from(int fd, int from, bool ce) {
    Ref o = get(fd);
    if (!o) return ret(-EBADF);
    if (from < 0 || from >= kMax) return ret(-EINVAL);
    return ret(install(std::exchange(o.p, nullptr), ce, from));
}
int lx_dup(int fd) { return dup_from(fd, 0, false); }
int lx_dup3(int from, int to, int fl) {
    Ref o = get(from);
    if (!o || to < 0 || to >= kMax) return ret(-EBADF);
    if (from == to) return to;
    uintptr_t old;
    {
        Hold g(g_alloc);
        old = slot_lock(g_fd[to]);
        g_fd[to].cloexec = fl & O_CLOEXEC;
        g_fd[to].v.store((uintptr_t)std::exchange(o.p, nullptr), std::memory_order_release);
    }
    if (old) ((Obj*)old)->unref();
    return to;
}
int lx_dup2(int from, int to) { return lx_dup3(from, to, 0); }
int lx_fcntl(int fd, int cmd, ...) {
    va_list ap;
    va_start(ap, cmd);
    const intptr_t arg = va_arg(ap, intptr_t);
    va_end(ap);
    Ref o = get(fd);
    if (!o) return ret(-EBADF);
    constexpr int kSet = O_NONBLOCK | O_APPEND | O_ASYNC | O_DIRECT;
    switch (cmd) {
    case F_DUPFD: return dup_from(fd, (int)arg, false);
    case F_DUPFD_CLOEXEC: return dup_from(fd, (int)arg, true);
    case F_GETFD: return g_fd[fd].cloexec ? FD_CLOEXEC : 0;
    case F_SETFD: g_fd[fd].cloexec = (int)arg & FD_CLOEXEC; return 0;
    case F_GETFL: return o->flags;
    case F_SETFL: o->flags = (o->flags & ~kSet) | ((int)arg & kSet); return 0;
    case F_GETLK: ((struct lx_flock*)arg)->l_type = F_UNLCK; return 0;
    case F_SETLK: case F_SETLKW: return 0;   // the guest's record locks live in kern/task.h
    case F_GETPIPE_SZ: case F_SETPIPE_SZ: return o->kind == Kind::Pipe ? 65536 : ret(-EBADF);
    case F_GETOWN: case F_SETOWN: return 0;
    }
    return ret(-EINVAL);
}
int lx_ioctl(int fd, unsigned long req, ...) {
    va_list ap;
    va_start(ap, req);
    void* arg = va_arg(ap, void*);
    va_end(ap);
    Ref o = get(fd);
    if (!o) return ret(-EBADF);
    if (req == FIOCLEX || req == FIONCLEX) { g_fd[fd].cloexec = req == FIOCLEX; return 0; }
    return (int)ret(o->ioctl(req, arg));
}
int lx_isatty(int fd) {
    Ref o = get(fd);
    DWORD m;
    if (!o) { errno = EBADF; return 0; }
    if (o->kind == Kind::Std && GetConsoleMode(static_cast<Std*>(o.get())->h, &m)) return 1;
    errno = ENOTTY;
    return 0;
}
}
