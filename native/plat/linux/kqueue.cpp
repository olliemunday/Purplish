// kqueue() / kevent() with Darwin behaviour over epoll, eventfd, timerfd and inotify (T13).
// The contract is plat/linux/compat/sys/event.h; the behaviour is what plat/tests/kqueue_test
// prints on macOS (plat/tests/kqueue_test.macos.txt).
//
// All knote state is here. epoll only says when something may have changed:
//  - a kqueue is an epoll fd, so it can be polled and nested. We wait on and change a private dup of
//    it, so closing a kqueue under a waiter cannot hand that waiter another kqueue's events;
//  - a READ / WRITE knote is one epoll registration. A level knote is a level registration, so epoll
//    itself keeps it "active" and re-checks it: nothing to do after a delivery. EV_CLEAR is edge,
//    EV_DISPATCH / EV_ONESHOT are one-shot registrations. A second knote on the same fd goes into a
//    child epoll: in one shared registration a write wakeup also reports "readable" and would fire an
//    EV_CLEAR read knote again, which Darwin does not do;
//  - what has no epoll readiness (EVFILT_USER, vnode, regular files, what did not fit in the event
//    list) sits in `active`, and an eventfd in the epoll is readable exactly while `active` is not empty;
//  - one inotify instance serves all vnode knotes. It is not in any epoll (every kqueue would poll
//    readable for every watched file): a thread of ours drains it and activates the knotes that asked,
//    and a scan of a kqueue with watches drains it first, so a change is seen as soon as it is made.
//
// Locking: one mutex for everything, held for changes and for collecting events, never while blocked.
#include <sys/event.h>

#include <sys/epoll.h>
#include <sys/eventfd.h>
#include <sys/inotify.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/timerfd.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <fcntl.h>
#include <linux/sockios.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <climits>
#include <cstdio>
#include <cstring>
#include <deque>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <tuple>
#include <unordered_map>
#include <vector>

#include "plat/clock.h"

namespace {

// epoll data.u64: the eventfd, then child epolls, then knote serials.
constexpr uint64_t kTagEvent = 0, kTagSub = 1, kFirstSerial = 16;
constexpr size_t kMaxSubs = 8;
constexpr uint16_t kDispatch2 = EV_DISPATCH | EV_UDATA_SPECIFIC;
constexpr uint32_t kVnodeSelf = IN_MODIFY | IN_ATTRIB | IN_MOVE_SELF | IN_DELETE_SELF | IN_CREATE | IN_DELETE |
                                IN_MOVED_FROM | IN_MOVED_TO;

enum class Kind : uint8_t {
    Fd,      // READ / WRITE / SOCK on something epoll can watch
    File,    // READ / WRITE on a regular file or directory
    Kq,      // READ on a kqueue
    Vnode,
    Timer,
    User,
    Inert,   // accepted, never fires (EVFILT_FS and friends)
};
enum class Fd : uint8_t { Other, Socket, Pipe, Fifo, Tty };

struct Key {
    uint64_t ident;
    int16_t filter;
    bool uds;
    uint64_t udata;   // part of the key with EV_UDATA_SPECIFIC only
    bool operator<(const Key& o) const {
        return std::tie(ident, filter, uds, udata) < std::tie(o.ident, o.filter, o.uds, o.udata);
    }
};

struct Knote {
    Key key{};
    uint64_t serial = 0;
    Kind kind = Kind::Inert;
    Fd fdtype = Fd::Other;
    uint16_t flags = 0;   // of the change that created it; Darwin keeps them
    uint32_t sfflags = 0;
    int64_t sdata = 0;
    void* udata = nullptr;
    bool enabled = true, queued = false, deferdel = false;
    // epoll
    int ep = -1;            // the epoll it is registered in, or -1
    uint32_t events = 0;    // the registered mask
    uint32_t revents = 0;   // what epoll_wait reported in scan `epoch`
    uint64_t epoch = 0;
    // EVFILT_USER
    bool triggered = false;
    // EV_CLEAR knote on a kqueue: what the kqueue held when we looked just now, and what it held when this
    // knote last reported it
    uint64_t looked = 0, reported = 0;
    // EVFILT_VNODE, and the growth watch of a regular file
    uint32_t pending = 0;
    off_t size = 0;
    nlink_t nlink = 0;
    int wd = -1, parent_wd = -1;
    // the file under a regular-file or vnode knote, to notice a dup2 over its number
    dev_t dev = 0;
    ino_t ino = 0;
    // EV_CLEAR read knote on a pipe: what was left at the last look
    int left = 0;
    bool uncounted = false;   // a unix listener
    // EVFILT_SOCK: what the last look found, and all that was ever delivered
    uint32_t sock_now = 0, sock_told = 0;
    // EVFILT_TIMER
    int tfd = -1;
    uint64_t expired = 0;

    bool fd_filter() const {
        return key.filter == EVFILT_READ || key.filter == EVFILT_WRITE || key.filter == EVFILT_VNODE ||
               key.filter == EVFILT_SOCK || key.filter == EVFILT_EXCEPT;
    }
    bool clear() const { return flags & EV_CLEAR; }
    // epoll itself reports it again while it stays ready
    bool level_registered() const { return ep >= 0 && kind != Kind::Timer && !(events & (EPOLLET | EPOLLONESHOT)); }
};

struct KQ {
    int pub = -1;    // the fd kqueue() returned
    int ep = -1;     // our dup of it
    int evfd = -1;
    bool evset = false, dead = false;
    int watches = 0;   // inotify watches its knotes use
    bool orphans = false;   // the last harvest met a registration no knote owns
    size_t user_notes = 0;   // EVFILT_USER knotes among `notes`: epoll knows nothing of them
    uint64_t epoch = 1;
    // For a kqueue around this one: kevent() scans of this one so far, and at the last count_pending that
    // number mixed with which knotes were pending.
    uint64_t scans = 0, holds = 0;
    bool watched = false;   // another kqueue has an EV_CLEAR knote on this one
    std::vector<int> subs;
    std::map<Key, std::unique_ptr<Knote>> notes;
    std::unordered_map<uint64_t, Knote*> by_serial;
    std::deque<uint64_t> active;
    std::vector<uint64_t> files;   // level regular-file knotes: looked at on every scan
    std::vector<uint64_t> pipes;   // EV_CLEAR read knotes on pipes: Darwin also fires them on a partial read
    ~KQ() {
        for (int s : subs) ::close(s);
        if (evfd >= 0) ::close(evfd);
        if (ep >= 0) ::close(ep);
    }
};

struct Sub {   // one knote's use of an inotify watch
    KQ* kq;
    uint64_t serial;
    bool parent;   // the watch is on the parent of the knote's directory
};

struct Globals {
    std::mutex mu;
    std::unordered_map<int, std::shared_ptr<KQ>> kqs;
    std::unordered_map<int, std::vector<KQ*>> users;     // fd -> kqueues with knotes on it
    std::unordered_map<int, int> so_error;               // taken from the socket, owed to SO_ERROR
    std::unordered_map<int, std::vector<Sub>> watches;   // inotify wd -> users
    int inotify = -1;
    uint64_t serial = kFirstSerial;
};

Globals& G() {
    static Globals* g = new Globals;   // never destroyed: threads may still wait at exit
    return *g;
}

// fds plat_kqueue_fd_closed has to look at. Every close in the emulator asks.
constexpr int kFlagged = 1 << 16;
std::atomic<uint8_t> g_flag[kFlagged];
void flag(int fd, uint8_t v) {
    if (fd >= 0 && fd < kFlagged) g_flag[fd].store(v, std::memory_order_release);
}
bool flagged(int fd) { return fd >= 0 && (fd >= kFlagged || g_flag[fd].load(std::memory_order_acquire)); }

int64_t count_pending(KQ& kq);
bool fd_ready(Knote& kn, uint32_t re, struct kevent& ev);
bool pipe_clear_read(const Knote& kn) {
    return kn.kind == Kind::Fd && kn.fdtype == Fd::Pipe && kn.key.filter == EVFILT_READ && kn.clear();
}

// --- eventfd and active list ----------------------------------------------------------------------

void sync_event(KQ& kq) {
    const bool want = kq.dead || !kq.active.empty();
    if (want == kq.evset) return;
    uint64_t v = 1;
    if (want) { if (write(kq.evfd, &v, sizeof v) < 0) {} }
    else { if (read(kq.evfd, &v, sizeof v) < 0) {} }
    kq.evset = want;
}

// Darwin also wakes the kqueue around this one when a scan puts an event back in the queue. Before Linux 5.6
// epoll does that by itself; later ones need a write to wake it.
void wake_around(KQ& kq) {
    uint64_t v = 1;
    if (write(kq.evfd, &v, sizeof v) < 0) {}
    if (!kq.evset && read(kq.evfd, &v, sizeof v) < 0) {}
}

void activate(KQ& kq, Knote& kn) {
    if (kn.queued) return;
    kn.queued = true;
    kq.active.push_back(kn.serial);
}

void catch_up(KQ& kq);

// A change that makes a knote ready by itself (a trigger, a file, an enable). Darwin queues events in the
// order they happen, and readiness only reaches our list when epoll is asked: ask before joining the queue,
// or a user event overtakes a socket that became readable first.
void activate_by_change(KQ& kq, Knote& kn) {
    if (kn.queued) return;
    catch_up(kq);
    activate(kq, kn);
}

void unqueue(KQ& kq, Knote& kn) {
    if (!kn.queued) return;
    kn.queued = false;
    auto it = std::find(kq.active.begin(), kq.active.end(), kn.serial);
    if (it != kq.active.end()) kq.active.erase(it);
}

// --- epoll registration -----------------------------------------------------------------------------

uint32_t wanted_events(const Knote& kn) {
    uint32_t ev = 0;
    switch (kn.key.filter) {
    case EVFILT_READ: ev = EPOLLIN | (kn.kind == Kind::Fd ? (uint32_t)EPOLLRDHUP : 0u); break;
    case EVFILT_WRITE: ev = EPOLLOUT | EPOLLRDHUP; break;   // RDHUP: tells a closed peer from a socket never connected
    case EVFILT_SOCK: ev = EPOLLRDHUP | (kn.sfflags & NOTE_CONNECTED ? (uint32_t)EPOLLOUT : 0u); break;
    default: ev = EPOLLIN; break;   // timer
    }
    const bool lowat = kn.kind == Kind::Fd && (kn.sfflags & NOTE_LOWAT) && kn.key.filter != EVFILT_SOCK;
    if (kn.clear() && kn.kind != Kind::Timer) ev |= EPOLLET;
    if (lowat) ev |= EPOLLET;   // ready for epoll but not for us: never level
    else if (kn.flags & (EV_DISPATCH | EV_ONESHOT)) ev |= EPOLLONESHOT;
    return ev;
}

int ctl(int ep, int op, int fd, uint32_t events, uint64_t data) {
    epoll_event e{};
    e.events = events;
    e.data.u64 = data;
    return epoll_ctl(ep, op, fd, &e) ? errno : 0;
}

int target_fd(const Knote& kn) { return kn.kind == Kind::Timer ? kn.tfd : (int)kn.key.ident; }

// Register or re-check an enabled knote. EPOLL_CTL_MOD looks at the fd again, as a kevent() change does.
int arm(KQ& kq, Knote& kn) {
    const int fd = target_fd(kn);
    const uint32_t events = wanted_events(kn);
    if (kn.ep >= 0) {
        int e = ctl(kn.ep, EPOLL_CTL_MOD, fd, events, kn.serial);
        if (!e) kn.events = events;
        return e;
    }
    int e = ctl(kq.ep, EPOLL_CTL_ADD, fd, events, kn.serial);
    if (!e) { kn.ep = kq.ep; kn.events = events; return 0; }
    for (size_t i = 0; e == EEXIST && i < kMaxSubs; i++) {
        if (i == kq.subs.size()) {
            int s = epoll_create1(EPOLL_CLOEXEC);
            if (s < 0) return errno;
            if (int err = ctl(kq.ep, EPOLL_CTL_ADD, s, EPOLLIN, kTagSub + i)) { ::close(s); return err; }
            kq.subs.push_back(s);
        }
        e = ctl(kq.subs[i], EPOLL_CTL_ADD, fd, events, kn.serial);
        if (!e) { kn.ep = kq.subs[i]; kn.events = events; return 0; }
    }
    return e;
}

void disarm(Knote& kn) {
    if (kn.ep < 0) return;
    ctl(kn.ep, EPOLL_CTL_DEL, target_fd(kn), 0, 0);
    kn.ep = -1;
    kn.events = 0;
}

// The filter found nothing to deliver for an active knote. `fresh`: epoll said "ready" in this scan.
void not_ready(Knote& kn, bool fresh) {
    if (kn.ep < 0) return;
    if (fresh && (kn.kind == Kind::Fd || kn.kind == Kind::Kq)) {
        // epoll and the filter disagree (socket not connected yet, fifo without writer, below
        // NOTE_LOWAT ...): stop being level or one-shot, so that only a change reports it again. Once:
        // the MOD itself reports a ready fd one more time.
        if ((kn.events & (EPOLLET | EPOLLONESHOT)) == EPOLLET) return;
        const uint32_t events = (kn.events & ~(uint32_t)EPOLLONESHOT) | EPOLLET;
        if (!ctl(kn.ep, EPOLL_CTL_MOD, target_fd(kn), events, kn.serial)) kn.events = events;
    } else if (kn.events & EPOLLONESHOT) {
        ctl(kn.ep, EPOLL_CTL_MOD, target_fd(kn), kn.events, kn.serial);   // the report used it up
    }
}

// --- vnode watches ----------------------------------------------------------------------------------

std::string proc_fd(int fd) { return "/proc/self/fd/" + std::to_string(fd); }

std::string fd_path(int fd) {
    char path[PATH_MAX];
    ssize_t n = readlink(proc_fd(fd).c_str(), path, sizeof path - 1);
    return n > 0 ? std::string(path, (size_t)n) : std::string();
}

void watch_drop(KQ& kq, Knote& kn, int& wd) {
    if (wd < 0) return;
    Globals& g = G();
    auto it = g.watches.find(wd);
    if (it != g.watches.end()) {
        auto& v = it->second;
        const bool parent = &wd == &kn.parent_wd;
        for (size_t i = 0; i < v.size(); i++)
            if (v[i].kq == &kq && v[i].serial == kn.serial && v[i].parent == parent) {
                v.erase(v.begin() + i);
                kq.watches--;
                break;
            }
        if (v.empty()) {
            inotify_rm_watch(g.inotify, wd);
            g.watches.erase(it);
        }
    }
    wd = -1;
}

void drain_inotify();

// Wakes waiters and makes kqueues readable when a watched file changes while nobody is scanning.
void inotify_thread(int fd) {
    for (;;) {
        pollfd p{fd, POLLIN, 0};
        if (poll(&p, 1, -1) <= 0) continue;
        std::lock_guard<std::mutex> lk(G().mu);
        drain_inotify();
    }
}

bool start_inotify() {
    Globals& g = G();
    if (g.inotify >= 0) return true;
    const int fd = inotify_init1(IN_NONBLOCK | IN_CLOEXEC);
    if (fd < 0) return false;
    sigset_t all, old;
    sigfillset(&all);
    pthread_sigmask(SIG_BLOCK, &all, &old);   // the new thread takes none of the process's signals
    bool started = true;
    try { std::thread(inotify_thread, fd).detach(); }
    catch (const std::exception&) { started = false; }
    pthread_sigmask(SIG_SETMASK, &old, nullptr);
    if (!started) { ::close(fd); return false; }
    g.inotify = fd;
    return true;
}

// Watch `path` for a knote; the wd, or -errno (ENOMEM for the per-user inotify limits).
int watch_add(KQ& kq, Knote& kn, const char* path, bool parent) {
    Globals& g = G();
    if (!start_inotify()) return -ENOMEM;
    int wd = inotify_add_watch(g.inotify, path, kVnodeSelf);
    if (wd < 0) return errno == ENOSPC || errno == ENOMEM ? -ENOMEM : -errno;
    g.watches[wd].push_back(Sub{&kq, kn.serial, parent});
    kq.watches++;
    return wd;
}

// A removed directory that we hold open says nothing on its own watch: watch the parent too.
void watch_parent(KQ& kq, Knote& kn) {
    watch_drop(kq, kn, kn.parent_wd);
    std::string p = fd_path((int)kn.key.ident);
    const size_t slash = p.rfind('/');
    if (slash == std::string::npos) return;
    p.resize(slash ? slash : 1);
    const int wd = watch_add(kq, kn, p.c_str(), true);
    if (wd >= 0) kn.parent_wd = wd;
}

void vnode_hint(KQ& kq, Knote& kn, uint32_t hint) {
    if (kn.kind == Kind::File) {
        if (kn.enabled) activate_by_change(kq, kn);
    } else {
        kn.pending |= hint & kn.sfflags;
        if (kn.enabled && kn.pending) activate_by_change(kq, kn);
    }
    sync_event(kq);
}

void vnode_event(const inotify_event& ev) {
    Globals& g = G();
    const int wd = ev.wd;
    auto it = g.watches.find(wd);
    if (it == g.watches.end()) return;
    const std::vector<Sub> subs = it->second;   // watch_parent below changes the list
    if (ev.mask & IN_IGNORED) {
        for (const Sub& s : subs) {
            auto k = s.kq->by_serial.find(s.serial);
            if (k != s.kq->by_serial.end()) (s.parent ? k->second->parent_wd : k->second->wd) = -1;
            s.kq->watches--;
        }
        g.watches.erase(wd);
        return;
    }
    for (const Sub& s : subs) {
        auto k = s.kq->by_serial.find(s.serial);
        if (k == s.kq->by_serial.end()) continue;
        Knote& kn = *k->second;
        struct stat st;
        uint32_t hint = 0;
        if (s.parent) {
            if (!(ev.mask & (IN_DELETE | IN_MOVED_TO | IN_MOVED_FROM)) || !(ev.mask & IN_ISDIR)) continue;
            if (fstat((int)kn.key.ident, &st) || st.st_nlink != 0 || kn.nlink == 0) continue;
            kn.nlink = 0;
            hint = NOTE_DELETE | NOTE_LINK;
        } else if (ev.len) {   // about an entry of a watched directory
            if (!(ev.mask & (IN_CREATE | IN_DELETE | IN_MOVED_FROM | IN_MOVED_TO))) continue;
            hint = NOTE_WRITE | ((ev.mask & IN_ISDIR) ? NOTE_LINK : 0);
        } else {
            const bool stated = !fstat((int)kn.key.ident, &st);
            if (ev.mask & IN_MODIFY) {
                if (stated && st.st_size < kn.size) hint |= NOTE_ATTRIB;   // only truncate shrinks
                else hint |= NOTE_WRITE | (stated && st.st_size > kn.size ? NOTE_EXTEND : 0);
                if (stated) kn.size = st.st_size;
            }
            if (ev.mask & IN_ATTRIB) {   // chmod, times, xattrs, and every change of the link count
                if (stated && st.st_nlink < kn.nlink) hint |= NOTE_DELETE | NOTE_LINK;
                else if (stated && st.st_nlink > kn.nlink) hint |= NOTE_LINK;
                else hint |= NOTE_ATTRIB;
                if (stated) kn.nlink = st.st_nlink;
            }
            if (ev.mask & IN_MOVE_SELF) {
                hint |= NOTE_RENAME;
                if (kn.parent_wd >= 0) watch_parent(*s.kq, kn);
            }
            if (ev.mask & IN_DELETE_SELF) hint |= NOTE_DELETE;
            if (ev.mask & IN_UNMOUNT) hint |= NOTE_REVOKE;
        }
        if (hint) vnode_hint(*s.kq, kn, hint);
    }
}

void drain_inotify() {
    Globals& g = G();
    if (g.inotify < 0) return;
    alignas(inotify_event) char buf[4096];
    for (;;) {
        const ssize_t n = read(g.inotify, buf, sizeof buf);
        if (n <= 0) return;
        for (ssize_t off = 0; off < n;) {
            const inotify_event* ev = (const inotify_event*)(buf + off);
            off += (ssize_t)(sizeof *ev + ev->len);
            if (ev->mask & IN_Q_OVERFLOW) {   // events were lost: tell every watcher something changed
                for (auto& [fd, kq] : g.kqs)
                    for (auto& [key, kn] : kq->notes)
                        if (kn->wd >= 0) vnode_hint(*kq, *kn, NOTE_WRITE | NOTE_ATTRIB);
                continue;
            }
            vnode_event(*ev);
        }
    }
}

// --- knotes -------------------------------------------------------------------------------------------

void delete_knote(KQ& kq, Knote& kn) {
    unqueue(kq, kn);
    disarm(kn);
    if (kn.tfd >= 0) ::close(kn.tfd);
    watch_drop(kq, kn, kn.wd);
    watch_drop(kq, kn, kn.parent_wd);
    if (kn.kind == Kind::File) kq.files.erase(std::remove(kq.files.begin(), kq.files.end(), kn.serial), kq.files.end());
    if (pipe_clear_read(kn)) kq.pipes.erase(std::remove(kq.pipes.begin(), kq.pipes.end(), kn.serial), kq.pipes.end());
    kq.by_serial.erase(kn.serial);
    if (kn.kind == Kind::User) kq.user_notes--;
    const Key key = kn.key;
    kq.notes.erase(key);
}

// Close a kqueue: waiters wake and fail, knotes go. The KQ lives on while a waiter holds it.
void kill_kq(std::shared_ptr<KQ> kq) {
    Globals& g = G();
    while (!kq->notes.empty()) delete_knote(*kq, *kq->notes.begin()->second);
    for (auto& [fd, v] : g.users) v.erase(std::remove(v.begin(), v.end(), kq.get()), v.end());
    g.kqs.erase(kq->pub);
    kq->dead = true;
    kq->active.clear();
    sync_event(*kq);
}

void drop_fd(int fd) {
    Globals& g = G();
    auto k = g.kqs.find(fd);
    if (k != g.kqs.end()) kill_kq(k->second);
    auto u = g.users.find(fd);
    if (u != g.users.end()) {
        for (KQ* kq : u->second) {
            std::vector<Knote*> gone;
            for (auto it = kq->notes.lower_bound(Key{(uint64_t)fd, INT16_MIN, false, 0});
                 it != kq->notes.end() && it->first.ident == (uint64_t)fd; ++it)
                if (it->second->fd_filter()) gone.push_back(it->second.get());
            for (Knote* kn : gone) delete_knote(*kq, *kn);
            sync_event(*kq);
        }
        g.users.erase(u);
    }
    g.so_error.erase(fd);
    flag(fd, 0);
}

int set_timer(Knote& kn) {
    const uint32_t units = kn.sfflags & (NOTE_SECONDS | NOTE_USECONDS | NOTE_NSECONDS | NOTE_MACHTIME);
    uint64_t mul = 1000000;   // milliseconds
    if (units == NOTE_SECONDS) mul = 1000000000;
    else if (units == NOTE_USECONDS) mul = 1000;
    else if (units == NOTE_NSECONDS) mul = 1;
    else if (units != 0 && units != NOTE_MACHTIME) return EINVAL;
    const bool absolute = kn.sfflags & NOTE_ABSOLUTE;
    // An absolute time is unsigned (xnu filt_timervalidate). iOS 10 libdispatch asks for "now + INT64_MAX ns" for a timer
    // that never fires: read as negative it was in the past, fired at once and was armed again, for ever, in every task.
    const uint64_t data = absolute || kn.sdata > 0 ? (uint64_t)kn.sdata : 0;
    const __uint128_t wide = units == NOTE_MACHTIME ? (__uint128_t)data * plat::kTickNumer / plat::kTickDenom
                                                    : (__uint128_t)data * mul;
    const uint64_t cap = (uint64_t)INT64_MAX / 2;
    uint64_t ns = wide > cap ? cap : (uint64_t)wide;
    if (!ns) ns = 1;   // zero disarms a timerfd; Darwin fires at once
    // mach time counts CLOCK_MONOTONIC (plat/clock.h); calendar time is CLOCK_REALTIME
    const int clock = absolute && units != NOTE_MACHTIME ? CLOCK_REALTIME : CLOCK_MONOTONIC;
    disarm(kn);
    if (kn.tfd >= 0) ::close(kn.tfd);
    kn.tfd = timerfd_create(clock, TFD_NONBLOCK | TFD_CLOEXEC);
    if (kn.tfd < 0) return ENOMEM;
    itimerspec its{};
    its.it_value.tv_sec = (time_t)(ns / 1000000000);
    its.it_value.tv_nsec = (long)(ns % 1000000000);
    if (!absolute && !(kn.flags & EV_ONESHOT)) {
        const uint64_t period = data ? ns : 1000000;
        its.it_interval.tv_sec = (time_t)(period / 1000000000);
        its.it_interval.tv_nsec = (long)(period % 1000000000);
    }
    kn.expired = 0;
    return timerfd_settime(kn.tfd, absolute ? TFD_TIMER_ABSTIME : 0, &its, nullptr) ? errno : 0;
}

// What the fd is, for a new READ / WRITE / VNODE / SOCK knote.
int classify(Knote& kn, struct stat& st) {
    const int fd = (int)kn.key.ident;
    const int filter = kn.key.filter;
    if (fstat(fd, &st)) return EBADF;
    if (G().kqs.count(fd)) {
        if (filter != EVFILT_READ) return EINVAL;
        kn.kind = Kind::Kq;
        return 0;
    }
    if (S_ISFIFO(st.st_mode)) kn.fdtype = fd_path(fd).compare(0, 5, "pipe:") ? Fd::Fifo : Fd::Pipe;
    if (filter == EVFILT_VNODE) {
        if (S_ISSOCK(st.st_mode) || S_ISCHR(st.st_mode) || kn.fdtype == Fd::Pipe) return EINVAL;
        kn.kind = Kind::Vnode;
        return 0;
    }
    kn.kind = Kind::Fd;
    if (S_ISSOCK(st.st_mode)) {
        kn.fdtype = Fd::Socket;
        return 0;
    }
    if (filter == EVFILT_SOCK) return EINVAL;
    if (S_ISREG(st.st_mode) || S_ISDIR(st.st_mode)) kn.kind = Kind::File;
    else if (S_ISCHR(st.st_mode)) {
        if (!isatty(fd)) return EINVAL;   // macOS refuses /dev/null, /dev/zero and the like
        kn.fdtype = Fd::Tty;
    } else if (S_ISBLK(st.st_mode)) return EINVAL;
    return 0;
}

void user_touch(Knote& kn, const struct kevent& c) {
    const uint32_t v = c.fflags & NOTE_FFLAGSMASK;
    switch (c.fflags & NOTE_FFCTRLMASK) {
    case NOTE_FFCOPY: kn.sfflags = v; break;
    case NOTE_FFOR: kn.sfflags |= v; break;
    case NOTE_FFAND: kn.sfflags &= v; break;
    }
    kn.sdata = (int64_t)c.data;
    if (c.fflags & NOTE_TRIGGER) kn.triggered = true;
}

int create(KQ& kq, const Key& key, const struct kevent& c) {
    Globals& g = G();
    auto owned = std::make_unique<Knote>();
    Knote& kn = *owned;
    kn.key = key;
    kn.serial = g.serial++;
    kn.flags = (uint16_t)(c.flags & ~EV_SYSFLAGS);
    kn.sfflags = c.fflags;
    kn.sdata = (int64_t)c.data;
    kn.udata = c.udata;
    kn.enabled = !(c.flags & EV_DISABLE);
    struct stat st{};
    switch (c.filter) {
    case EVFILT_READ: case EVFILT_WRITE: case EVFILT_VNODE: case EVFILT_SOCK:
        if (c.ident > INT_MAX) return EBADF;
        if (int err = classify(kn, st)) return err;
        break;
    case EVFILT_TIMER: kn.kind = Kind::Timer; break;
    case EVFILT_USER:
        kn.kind = Kind::User;
        kn.triggered = c.fflags & NOTE_TRIGGER;
        break;
    default: kn.kind = Kind::Inert; break;
    }
    auto put = [&] {
        if (kn.kind == Kind::User) kq.user_notes++;
        kq.by_serial[kn.serial] = &kn;
        kq.notes[key] = std::move(owned);
        if (kn.fd_filter()) {
            auto& v = g.users[(int)kn.key.ident];
            if (std::find(v.begin(), v.end(), &kq) == v.end()) v.push_back(&kq);
            flag((int)kn.key.ident, 1);
        }
    };
    if (kn.kind == Kind::Fd || kn.kind == Kind::Kq) {
        const int err = kn.enabled ? arm(kq, kn) : 0;
        if (err == EPERM && kn.kind == Kind::Fd) kn.kind = Kind::File;   // no readiness at all
        else if (err) return err == ELOOP ? EINVAL : err;
        else {
            put();
            if (kn.kind == Kind::Kq && kn.clear()) {
                auto under = g.kqs.find((int)kn.key.ident);
                if (under != g.kqs.end()) under->second->watched = true;
            }
            if (pipe_clear_read(kn)) kq.pipes.push_back(kn.serial);
            // A socket that epoll calls ready and we do not (never connected, below NOTE_LOWAT) would
            // leave the kqueue readable until the next kevent(): look once now.
            if (kn.enabled && kn.fdtype == Fd::Socket) {
                pollfd p{(int)kn.key.ident, 0, 0};
                p.events = (short)(kn.key.filter == EVFILT_WRITE ? POLLOUT | POLLRDHUP : kn.key.filter == EVFILT_SOCK ? wanted_events(kn) & (POLLOUT | POLLRDHUP) : POLLIN | POLLRDHUP);
                struct kevent ev{};
                if (poll(&p, 1, 0) == 1 && !fd_ready(kn, (uint16_t)p.revents, ev)) {
                    count_pending(kq);
                    count_pending(kq);   // turning it into an edge registration reported it once more
                }
            }
            return 0;
        }
    }
    kn.dev = st.st_dev;
    kn.ino = st.st_ino;
    switch (kn.kind) {
    case Kind::File:
        put();
        if (!kn.clear()) kq.files.push_back(kn.serial);
        if (kn.key.filter == EVFILT_READ) {   // wakes a waiter when a file at its end grows; optional
            const int wd = watch_add(kq, kn, proc_fd((int)kn.key.ident).c_str(), false);
            if (wd >= 0) kn.wd = wd;
        }
        if (kn.enabled) activate_by_change(kq, kn);
        return 0;
    case Kind::Vnode: {
        drain_inotify();   // what happened before this knote is not for it
        const int wd = watch_add(kq, kn, proc_fd((int)kn.key.ident).c_str(), false);
        if (wd < 0) return -wd;
        kn.wd = wd;
        kn.size = st.st_size;
        kn.nlink = st.st_nlink;
        put();
        if (S_ISDIR(st.st_mode) && (kn.sfflags & NOTE_DELETE)) watch_parent(kq, kn);
        return 0;
    }
    case Kind::Timer: {
        kn.flags |= EV_CLEAR;
        if (kn.sfflags & NOTE_ABSOLUTE) kn.flags |= EV_ONESHOT;
        int err = set_timer(kn);
        if (!err && kn.enabled) err = arm(kq, kn);
        if (err) {
            disarm(kn);
            if (kn.tfd >= 0) ::close(kn.tfd);
            return err;
        }
        put();
        return 0;
    }
    case Kind::User:
        put();
        if (kn.enabled && kn.triggered) activate_by_change(kq, kn);
        return 0;
    default:
        put();
        return 0;
    }
}

int apply(KQ& kq, const struct kevent& c) {
    switch (c.filter) {
    case EVFILT_READ: case EVFILT_WRITE: case EVFILT_VNODE: case EVFILT_TIMER: case EVFILT_USER:
    case EVFILT_SOCK: case EVFILT_EXCEPT: case EVFILT_FS: case EVFILT_VM: case EVFILT_MEMORYSTATUS:
        break;
    default: return EINVAL;   // PROC, SIGNAL, AIO, MACHPORT: kern/ keeps those itself
    }
    const bool uds = c.flags & EV_UDATA_SPECIFIC;
    const Key key{(uint64_t)c.ident, c.filter, uds, uds ? (uint64_t)(uintptr_t)c.udata : 0};
    auto it = kq.notes.find(key);
    if (it == kq.notes.end()) {
        if (c.flags & EV_ADD) return create(kq, key, c);
        const bool on_fd = c.filter == EVFILT_READ || c.filter == EVFILT_WRITE || c.filter == EVFILT_VNODE;
        return on_fd && (c.ident > INT_MAX || fcntl((int)c.ident, F_GETFD) < 0) ? EBADF : ENOENT;
    }
    Knote& kn = *it->second;
    // dup2 closes the old file without the hook (kq_host_fd_replaced then adds the knote again). epoll
    // notices by itself (ENOENT below); these two kinds have to look.
    if (!(c.flags & EV_DELETE) && (kn.kind == Kind::File || kn.kind == Kind::Vnode)) {
        struct stat st;
        if (!fstat((int)kn.key.ident, &st) && (st.st_dev != kn.dev || st.st_ino != kn.ino)) {
            delete_knote(kq, kn);
            return (c.flags & EV_ADD) ? create(kq, key, c) : ENOENT;
        }
    }
    if (c.flags & EV_DELETE) {
        // xnu-3789: a disabled dispatch knote is deleted later, when it is enabled again
        if ((kn.flags & kDispatch2) == kDispatch2 && !kn.enabled && !(c.flags & EV_ENABLE)) {
            kn.deferdel = true;
            return EINPROGRESS;
        }
        delete_knote(kq, kn);
        return 0;
    }
    if (kn.deferdel) {
        if (c.flags & EV_ENABLE) {
            kn.enabled = true;
            disarm(kn);
            activate_by_change(kq, kn);
        }
        return 0;
    }
    if (!uds) kn.udata = c.udata;
    if (c.flags & EV_DISABLE) kn.enabled = false;
    else if (c.flags & EV_ENABLE) kn.enabled = true;
    switch (kn.kind) {
    case Kind::Fd:
    case Kind::Kq: {
        kn.reported = 0;
        kn.sfflags = c.fflags;
        kn.sdata = (int64_t)c.data;
        if (!kn.enabled) {
            disarm(kn);
            unqueue(kq, kn);
            return 0;
        }
        const int err = arm(kq, kn);
        if (err == ENOENT) {   // another file has this number now: a close that skipped the hook
            kn.ep = -1;
            delete_knote(kq, kn);
            return (c.flags & EV_ADD) ? create(kq, key, c) : ENOENT;
        }
        return err;
    }
    case Kind::File:
        kn.sfflags = c.fflags;
        if (kn.enabled) activate_by_change(kq, kn);
        else unqueue(kq, kn);
        return 0;
    case Kind::Vnode:
        kn.sfflags = c.fflags;
        if ((kn.sfflags & NOTE_DELETE) && kn.parent_wd < 0) {
            struct stat st;
            if (!fstat((int)kn.key.ident, &st) && S_ISDIR(st.st_mode)) watch_parent(kq, kn);
        }
        if (kn.enabled && (kn.pending & kn.sfflags)) activate_by_change(kq, kn);
        else unqueue(kq, kn);
        return 0;
    case Kind::Timer: {   // any change starts the timer again
        kn.sfflags = c.fflags;
        kn.sdata = (int64_t)c.data;
        unqueue(kq, kn);
        int err = set_timer(kn);
        if (!err && kn.enabled) err = arm(kq, kn);
        return err;
    }
    case Kind::User:
        // a file change that happened before this trigger is queued before it
        if (kq.watches && (c.fflags & NOTE_TRIGGER)) drain_inotify();
        user_touch(kn, c);
        if (kn.enabled && kn.triggered) activate_by_change(kq, kn);
        else unqueue(kq, kn);
        return 0;
    case Kind::Inert:
        return 0;
    }
    return 0;
}

// --- filters ----------------------------------------------------------------------------------------------

int socket_error(int fd, uint32_t revents) {
    Globals& g = G();
    if (revents & EPOLLERR) {
        int e = 0;
        socklen_t l = sizeof e;
        // Reading it clears it; Darwin's filter does not. Keep it for plat_kqueue_so_error.
        if (!getsockopt(fd, SOL_SOCKET, SO_ERROR, &e, &l) && e) g.so_error[fd] = e;
    }
    auto it = g.so_error.find(fd);
    return it == g.so_error.end() ? 0 : it->second;
}

int sock_opt(int fd, int name) {
    int v = 0;
    socklen_t l = sizeof v;
    return getsockopt(fd, SOL_SOCKET, name, &v, &l) ? 0 : v;
}

// Readiness of a READ / WRITE / SOCK knote on an fd. Fills fflags, data and EV_EOF.
bool fd_ready(Knote& kn, uint32_t re, struct kevent& ev) {
    const int fd = (int)kn.key.ident;
    const bool sock = kn.fdtype == Fd::Socket;
    const bool hup = re & EPOLLHUP, rdhup = re & EPOLLRDHUP, error = re & EPOLLERR;
    // a socket that was never connected reads as hung up and writable
    if (sock && hup && !rdhup && !error && !G().so_error.count(fd)) return false;
    const int64_t low = (kn.sfflags & NOTE_LOWAT) ? std::max<int64_t>(kn.sdata, 1) : 0;

    if (kn.key.filter == EVFILT_SOCK) {
        // The answers are macOS's (tests/kqueue_test.cpp). libsystem_network (iOS 7+) learns from CONNECTED that its
        // connect() is done: without it no NSURLConnection of iOS 9 got past that.
        uint32_t hint = 0;
        const int e = socket_error(fd, re);
        if (e == ECONNRESET || e == ECONNREFUSED) hint |= NOTE_CONNRESET;
        if (e == ETIMEDOUT) hint |= NOTE_TIMEOUT;
        if (e == EADDRNOTAVAIL) hint |= NOTE_NOSRCADDR;
        if (rdhup) hint |= NOTE_READCLOSED;
        if (hup) hint |= NOTE_WRITECLOSED | NOTE_DISCONNECTED;
        else if (kn.sfflags & NOTE_CONNECTED) {
            tcp_info ti{};
            socklen_t l = sizeof ti;
            sockaddr_storage peer;
            socklen_t pl = sizeof peer;
            if (!getsockopt(fd, IPPROTO_TCP, TCP_INFO, &ti, &l)
                    ? ti.tcpi_state != TCP_CLOSE && ti.tcpi_state != TCP_SYN_SENT && ti.tcpi_state != TCP_LISTEN
                    : !getpeername(fd, (sockaddr*)&peer, &pl))
                hint |= NOTE_CONNECTED;
        }
        kn.sock_now = hint & kn.sfflags;
        if (kn.clear() && !(kn.sock_now & ~kn.sock_told)) return false;   // EV_CLEAR: only news, then the whole state
        ev.fflags = (kn.sock_now | (kn.clear() ? kn.sock_told : 0)) & kn.sfflags;
        ev.data = 1;
        if (e) ev.flags |= EV_EOF;
        return ev.fflags != 0;
    }

    if (kn.key.filter == EVFILT_READ) {
        int n = 0;
        const bool counted = ioctl(fd, FIONREAD, &n) == 0;
        ev.data = n;
        if (sock) {
            const int e = socket_error(fd, re);
            if (!counted) {   // listening: data is the number of connections waiting
                if (!(re & EPOLLIN)) return false;
                tcp_info ti{};
                socklen_t l = sizeof ti;
                const bool tcp = !getsockopt(fd, IPPROTO_TCP, TCP_INFO, &ti, &l);
                ev.data = tcp && ti.tcpi_unacked ? ti.tcpi_unacked : 1;
                kn.uncounted = !tcp;
                return true;
            }
            if (rdhup) {
                ev.flags |= EV_EOF;
                ev.fflags = (uint32_t)e;
                return true;
            }
            if (error) return true;
            if (!(re & EPOLLIN)) return false;
            if (n <= 0) return !low && sock_opt(fd, SO_TYPE) != SOCK_STREAM;   // an empty datagram
            return !low || n >= std::min<int64_t>(low, sock_opt(fd, SO_RCVBUF));
        }
        if (kn.fdtype == Fd::Fifo) return n > 0 && n >= low;   // Darwin reports no EOF on a fifo
        if (kn.fdtype == Fd::Pipe || kn.fdtype == Fd::Tty) {
            if (hup || error) {
                ev.flags |= EV_EOF;
                return true;
            }
            return (re & EPOLLIN) && n > 0 && n >= low;
        }
        if (!(re & EPOLLIN)) return false;
        if (!counted) ev.data = 1;
        return true;
    }

    // EVFILT_WRITE
    if (sock) {
        const int e = socket_error(fd, re);
        int queued = 0;
        const int64_t size = sock_opt(fd, SO_SNDBUF);
        ioctl(fd, SIOCOUTQ, &queued);
        const int64_t space = std::max<int64_t>(size - queued, 0);
        ev.data = space;
        if ((hup || (error && e)) && sock_opt(fd, SO_TYPE) == SOCK_STREAM) {
            ev.flags |= EV_EOF;
            ev.fflags = (uint32_t)e;
            return true;
        }
        if (error) return true;
        if (!(re & EPOLLOUT)) return false;
        if (low) return space >= std::min(low, size);
        ev.data = std::max<int64_t>(space, 1);
        return true;
    }
    if (kn.fdtype == Fd::Pipe || kn.fdtype == Fd::Fifo) {
        int used = 0;
        ioctl(fd, FIONREAD, &used);
        const int64_t space = std::max<int64_t>(fcntl(fd, F_GETPIPE_SZ) - used, 0);
        ev.data = space;
        if (error) {   // no reader left
            if (kn.fdtype == Fd::Pipe) ev.flags |= EV_EOF;
            return true;
        }
        return (re & EPOLLOUT) && space >= std::max<int64_t>(low, 1);
    }
    if (kn.fdtype == Fd::Tty) {
        ev.data = 0;
        if (hup) ev.flags |= EV_EOF;
        return re & (EPOLLOUT | EPOLLHUP);
    }
    ev.data = 1;
    return re & EPOLLOUT;
}

// Is the knote's condition true now, and what would its event say?
bool evaluate(KQ& kq, Knote& kn, struct kevent& ev) {
    ev = {};
    ev.ident = (uintptr_t)kn.key.ident;
    ev.filter = kn.key.filter;
    ev.flags = kn.flags;
    ev.udata = kn.udata;
    if (kn.deferdel) {
        ev.flags = EV_DELETE | kDispatch2 | EV_ONESHOT;
        return true;
    }
    switch (kn.kind) {
    case Kind::Fd: {
        uint32_t re = kn.revents;
        if (kn.epoch != kq.epoch) {   // not from this scan: ask again
            const uint32_t w = wanted_events(kn);
            pollfd p{(int)kn.key.ident, 0, 0};
            if (w & EPOLLIN) p.events |= POLLIN;
            if (w & EPOLLOUT) p.events |= POLLOUT;
            if (w & EPOLLRDHUP) p.events |= POLLRDHUP;
            if (poll(&p, 1, 0) < 0 || (p.revents & POLLNVAL)) return false;
            re = (uint16_t)p.revents;   // POLL* and EPOLL* have the same values
        }
        return fd_ready(kn, re, ev);
    }
    case Kind::File: {
        if (kn.key.filter == EVFILT_WRITE) {
            ev.data = 1;
            return true;
        }
        struct stat st;
        if (fstat((int)kn.key.ident, &st)) return false;
        const off_t at = lseek((int)kn.key.ident, 0, SEEK_CUR);
        ev.data = (intptr_t)(st.st_size - (at < 0 ? 0 : at));
        return ev.data != 0;
    }
    case Kind::Kq: {
        auto it = G().kqs.find((int)kn.key.ident);
        if (it == G().kqs.end()) return false;
        const int64_t count = count_pending(*it->second);
        ev.data = (intptr_t)count;
        kn.looked = it->second->holds;
        if (!count) kn.reported = 0;
        return count > 0;
    }
    case Kind::Vnode:
        ev.fflags = kn.pending & kn.sfflags;
        return ev.fflags != 0;
    case Kind::Timer: {
        uint64_t n = 0;
        if (read(kn.tfd, &n, sizeof n) == (ssize_t)sizeof n) kn.expired += n;
        ev.data = (intptr_t)kn.expired;
        return kn.expired != 0;
    }
    case Kind::User:
        ev.fflags = kn.sfflags;
        ev.data = (intptr_t)kn.sdata;
        return kn.triggered;
    case Kind::Inert:
        return false;
    }
    return false;
}

// --- scan ---------------------------------------------------------------------------------------------------

// Turn what epoll_wait said into active knotes.
void harvest(KQ& kq, const epoll_event* evs, int n) {
    for (int i = 0; i < n; i++) {
        const uint64_t tag = evs[i].data.u64;
        if (tag == kTagEvent) continue;
        if (tag < kFirstSerial) {
            if (tag - kTagSub >= kq.subs.size()) continue;
            epoll_event sub[32];
            const int m = epoll_wait(kq.subs[tag - kTagSub], sub, 32, 0);
            harvest(kq, sub, m);
        } else {
            auto it = kq.by_serial.find(tag);
            if (it == kq.by_serial.end()) { kq.orphans = true; continue; }
            if (!it->second->enabled) continue;
            Knote& kn = *it->second;
            kn.revents = evs[i].events;
            kn.epoch = kq.epoch;
            activate(kq, kn);
        }
    }
}

// Queue what epoll has ready now, behind what is queued already. Nothing to ask when only user knotes exist.
void catch_up(KQ& kq) {
    if (kq.notes.size() == kq.user_notes) return;
    epoll_event evs[64];
    const int m = epoll_wait(kq.ep, evs, 64, 0);
    harvest(kq, evs, m);
}

void activate_read_pipes(KQ& kq) {
    for (uint64_t s : kq.pipes) {
        auto it = kq.by_serial.find(s);
        if (it == kq.by_serial.end()) continue;
        Knote& kn = *it->second;
        int n = 0;
        if (!kn.enabled || !kn.left || ioctl((int)kn.key.ident, FIONREAD, &n)) continue;
        if (n > 0 && n < kn.left) activate(kq, kn);
        kn.left = n;
    }
}

void activate_files(KQ& kq) {
    for (uint64_t s : kq.files) {
        auto it = kq.by_serial.find(s);
        if (it != kq.by_serial.end() && it->second->enabled) activate(kq, *it->second);
    }
}

// Go through the active list once. With `out`, hand out up to `max` events and apply EV_CLEAR,
// EV_DISPATCH and EV_ONESHOT; without, only count what a kevent() would get.
int scan(KQ& kq, struct kevent* out, int max) {
    if (kq.watches) drain_inotify();
    activate_files(kq);
    activate_read_pipes(kq);
    int n = 0;
    for (size_t left = kq.active.size(); left && !kq.active.empty() && (!out || n < max); left--) {
        const uint64_t serial = kq.active.front();
        kq.active.pop_front();
        auto it = kq.by_serial.find(serial);
        if (it == kq.by_serial.end()) continue;
        Knote& kn = *it->second;
        kn.queued = false;
        if (!kn.enabled) continue;
        struct kevent ev;
        if (!evaluate(kq, kn, ev)) {
            not_ready(kn, kn.epoch == kq.epoch);
            continue;
        }
        // Darwin wakes this knote when an event joins the queue under it, also when it joins again after a scan
        // took it. With the same events pending and no scan since it was reported there is nothing to say: the
        // wake was more data for one of them, or our own look (before Linux 5.6, as on Android 11, asking a
        // nested epoll for events wakes the epoll around it again).
        if (kn.kind == Kind::Kq && kn.clear()) {
            if (kn.looked == kn.reported) continue;
            if (out) kn.reported = kn.looked;
        }
        if (!out) {
            kq.holds += kn.serial * 0x9e3779b97f4a7c15ull;
            n++;
            if (!kn.level_registered()) activate(kq, kn);   // keep it: nothing was taken
            continue;
        }
        out[n++] = ev;
        kn.sock_told |= kn.sock_now;
        if (pipe_clear_read(kn)) kn.left = (int)ev.data;
        // Linux does not say how many connections wait on a unix listener, so `data` is 1 there. A
        // caller that accepts `data` times must be told again while more wait: level from now on.
        if (kn.uncounted && kn.clear() && (kn.events & EPOLLET)) {
            const uint32_t events = kn.events & ~(uint32_t)EPOLLET;
            if (!ctl(kn.ep, EPOLL_CTL_MOD, (int)kn.key.ident, events, kn.serial)) kn.events = events;
        }
        if (kn.deferdel) {
            delete_knote(kq, kn);
            continue;
        }
        if (kn.clear()) {
            kn.pending = 0;
            kn.expired = 0;
            kn.triggered = false;
        }
        if (kn.flags & EV_ONESHOT) {
            if ((kn.flags & kDispatch2) == kDispatch2) {
                kn.enabled = false;
                kn.deferdel = true;
            } else
                delete_knote(kq, kn);
        } else if (kn.flags & EV_DISPATCH) {
            kn.enabled = false;
            if (!(kn.events & EPOLLONESHOT)) disarm(kn);   // nothing may make the kqueue readable now
        } else if (!kn.clear() && !kn.level_registered()) {
            activate(kq, kn);   // level, and epoll will not report it again
        }
    }
    if (out) kq.scans++;
    return n;
}

// How many events a nested kqueue holds, without taking them.
int64_t count_pending(KQ& kq) {
    epoll_event evs[64];
    const int m = epoll_wait(kq.ep, evs, 64, 0);
    kq.epoch++;
    harvest(kq, evs, m);
    kq.holds = (kq.scans + 1) * 0x9ddfea08eb382d69ull;
    const int n = scan(kq, nullptr, 0);
    sync_event(kq);
    return n;
}

}  // namespace

// --- interface ---------------------------------------------------------------------------------------------------

extern "C" int kqueue(void) {
    const int fd = epoll_create1(EPOLL_CLOEXEC);
    if (fd < 0) return -1;
    auto kq = std::make_shared<KQ>();
    kq->pub = fd;
    kq->ep = fcntl(fd, F_DUPFD_CLOEXEC, 0);
    kq->evfd = kq->ep < 0 ? -1 : eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
    if (kq->evfd < 0 || ctl(kq->ep, EPOLL_CTL_ADD, kq->evfd, EPOLLIN, kTagEvent)) {
        const int e = errno;
        ::close(fd);
        errno = e;
        return -1;
    }
    Globals& g = G();
    std::lock_guard<std::mutex> lk(g.mu);
    drop_fd(fd);   // left over from a close() that skipped the hook
    g.kqs[fd] = std::move(kq);
    flag(fd, 1);
    return fd;
}

extern "C" void plat_kqueue_fd_closed(int fd) {
    if (!flagged(fd)) return;
    std::lock_guard<std::mutex> lk(G().mu);
    drop_fd(fd);
}

// The socket error kevent() took from the socket to report it, or 0; taking it clears it.
extern "C" int plat_kqueue_so_error(int fd) {
    if (!flagged(fd)) return 0;
    Globals& g = G();
    std::lock_guard<std::mutex> lk(g.mu);
    auto it = g.so_error.find(fd);
    if (it == g.so_error.end()) return 0;
    const int e = it->second;
    g.so_error.erase(it);
    return e;
}

extern "C" int kevent(int fd, const struct kevent* changes, int nchanges, struct kevent* events, int nevents,
                      const struct timespec* timeout) {
    if (timeout && (timeout->tv_sec < 0 || timeout->tv_nsec < 0 || timeout->tv_nsec >= 1000000000)) {
        errno = EINVAL;
        return -1;
    }
    Globals& g = G();
    std::unique_lock<std::mutex> lk(g.mu);
    std::shared_ptr<KQ> kq;   // declared after `lk`: the last reference goes away under the lock
    {
        auto it = g.kqs.find(fd);
        if (it == g.kqs.end()) {
            errno = EBADF;
            return -1;
        }
        kq = it->second;
    }
    int n = 0, spins = 0;
    for (int i = 0; i < nchanges; i++) {
        const struct kevent c = changes[i];   // `events` may be the same array
        const int err = apply(*kq, c);
        if (!err && !(c.flags & EV_RECEIPT)) continue;
        if (n < nevents) {
            events[n] = c;
            events[n].flags |= EV_ERROR;
            events[n].data = err;
            n++;
        } else if (err) {
            sync_event(*kq);
            errno = err;
            return -1;
        }
    }
    if (nchanges) sync_event(*kq);
    if (n || nevents <= 0) return n;

    uint64_t wait_ns = 0, deadline = 0;
    if (timeout) {
        const uint64_t sec = std::min<uint64_t>((uint64_t)timeout->tv_sec, 1u << 30);
        wait_ns = sec * 1000000000ull + (uint64_t)timeout->tv_nsec;
        if (wait_ns) deadline = plat::clock_ns(CLOCK_MONOTONIC) + wait_ns;
    }
    // A caller that holds SIGUSR2 (kern::hostio::kevent_wait, the guest thread kick) gets it open exactly while
    // blocked, so a kick sent before the wait ends it at once instead of being lost.
    sigset_t mask;
    const sigset_t* wait_mask = nullptr;
    if (!timeout || wait_ns) {
        pthread_sigmask(SIG_BLOCK, nullptr, &mask);
        sigdelset(&mask, SIGUSR2);
        wait_mask = &mask;
    }
    for (;;) {
        int ms = -1;
        if (timeout) ms = (int)std::min<uint64_t>((wait_ns + 999999) / 1000000, INT_MAX);
        epoll_event evs[64];
        const int ep = kq->ep;
        lk.unlock();
        const int r = epoll_pwait(ep, evs, 64, ms, wait_mask);
        const int err = errno;
        lk.lock();
        if (kq->dead) {   // closed under us: xnu wakes the waiter as if interrupted
            errno = r < 0 ? err : EINTR;
            return -1;
        }
        if (r < 0) {
            errno = err;
            return -1;
        }
        kq->epoch++;
        kq->orphans = false;
        harvest(*kq, evs, r);
        n = scan(*kq, events, nevents);
        sync_event(*kq);
        if (n && kq->watched) wake_around(*kq);
        if (n) return n;
        // An fd closed without plat_kqueue_fd_closed while a dup keeps its file open leaves a
        // registration that cannot be removed, and a level one is reported for ever: do not spin.
        if (kq->orphans && ++spins > 4) {
            lk.unlock();
            usleep(2000);
            lk.lock();
        }
        if (timeout) {
            if (!wait_ns) return 0;
            const uint64_t now = plat::clock_ns(CLOCK_MONOTONIC);
            if (now >= deadline) return 0;
            wait_ns = deadline - now;
        }
    }
}
