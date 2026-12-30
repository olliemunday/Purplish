// WaitHub: the kernel's wait/wake point under Ipc::mu, with targeted wakeups.
//
// It has the std::condition_variable interface the kernel already uses (wait, wait_until,
// wait_for, notify_all: broadcast to every waiter), plus keyed waits: a thread blocked in
// mach_msg receive, a semaphore wait or a workqueue park waits on a key (Port*, PortSet*,
// Semaphore*, Task*) and is woken by notify_key(key), by a targeted wake of its thread or task
// (notify_owner: kick, exit, exec, as XNU clear_wait), or by a notify_all. Without keys, every queued message woke every blocked guest thread of every
// task: ~130 threads at ~5000 messages/s burned 6-8 host cores in futex wakeups alone.
//
// Each waiter has its own condition variable on its stack, linked into the hub while it waits.
// Waiters hold their own lock when they register (Ipc::mu, or Task::wq_mu for workqueue parks);
// notifiers may or may not hold it, so the list has its own small lock (order: the waiter's lock,
// then list_mu_). Keyed waits wake only on a notify or their deadline, as in XNU. Debug backstop:
// IOSUSER_KEYED_RECHECK_MS=<ms> (default 0 = none) wakes them that often to re-check their condition;
// IOSUSER_KEYED_RESCUE_LOG=1 (backstop 500 ms if unset; then unkeyed waits get it too) logs each backstop wake
// that ended a wait, i.e. a state change with no notify: an emulator bug to fix at the notifier.
//
// Scheduler seam: WaitHub is the one place a guest thread blocks in the kernel ("until condition
// or timeout, woken by notify or kick"). Every blocking call site passes a WaitPoint saying which
// blocking point it is. Native: condvars as described above, the tag is ignored. A cooperative
// build (ios-web, one worker) replaces the condvar wait with "park the thread on the key and
// return would-block", and each WaitPoint's syscall restarts from its svc when woken (mach_msg
// with a send already done redoes only the receive). Blocking that does not go through WaitHub
// (host poll / kevent slices, host-blocking read/accept/connect) is behind kern/hostio.h.
#pragma once
#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <mutex>
#include <thread>
#include <unordered_map>

#include "host/perf.h"
#include "kern/yield.h"

namespace kern::ipc {

inline void cpu_relax() {
#if defined(__aarch64__)
    __asm__ __volatile__("yield");
#endif
}

// Ipc::mu for the calls that hand work from thread to thread (messages, semaphores, psynch). Two sides of one
// exchange meet at this lock, which is held for a few hundred ns, while sleeping on it costs a wake (see WaitHub's
// spin): so try for a few us first. A Mac's wake is cheap and its mutex spins by itself.
struct BriefLock : std::unique_lock<std::mutex> {
    explicit BriefLock(std::mutex& m) : std::unique_lock<std::mutex>(m, std::try_to_lock) {
#ifndef __APPLE__
        for (int i = 0; i < 200 && !owns_lock(); i++) {
            for (int k = 0; k < 8; k++) cpu_relax();
            (void)try_lock();
        }
#endif
        if (!owns_lock()) lock();
    }
};

enum class WaitPoint : uint8_t {
    Other,
    MachMsgRecv,    // kern/ipc/ipc.cpp receive (timed / untimed)
    MachSemaphore,  // semaphore_wait / timedwait traps (kern/sync.cpp)
    SemwaitSignal,  // __semwait_signal plain sleep (kern/sync.cpp)
    PosixSem,       // sem_wait, BSD 271 (kern/bsd_extra.cpp)
    WorkqPark,      // idle workqueue thread (kern/workq.cpp)
    Wait4,          // kern/proc.cpp
    Sigsuspend,     // kern/proc.cpp
    ThreadDrain,    // exit / exec waiting for the task's other threads to stop
    HostMain,       // host main thread waiting for pid 1 (main.cpp)
};

// Debug: kernel sets this to describe the calling guest thread ("pid N tid T pc lr"). Used by WaitHub::dump.
inline void (*g_wait_describe)(char* buf, size_t n) = nullptr;
// Kernel sets this (kernel.cpp): the calling guest thread's Thread* and Task*, both null on a host thread.
// Each waiter records them so notify_owner can wake one thread's or one task's waiters.
inline void (*g_wait_owner)(const void*& thread, const void*& task) = nullptr;
// Notifier sites, counted by a diagnostic build (-DIOS_USER_WAKE_STATS: calls/nodes woken/keyed nodes woken per site,
// cumulative, printed every 10 s as [wakestat]).
enum WakeSite : uint8_t { kSiteOther, kSiteThreadExit, kSiteExitTask, kSiteTaskDied, kSiteExec, kSiteKick, kSiteKobj,
                          kSiteKey, kSiteKeyOne, kSiteCount };
// Targeted wakes instead of broadcasts, per notifier site (bit 1 << WakeSite). Default 0x52: thread exit, exec,
// kernel-object port death. Task exit and task death still broadcast: with them targeted too (0x7e), launchd
// crashed in libdispatch (_dispatch_kevent_merge on a stale udata) ~50 ms after a child's death in 3 of 8 Settings
// launch/quit runs on iOS 9 (0 of 7 with the broadcasts): an emulator bug the death broadcasts hide, not found yet
// (start at the knotes that hand a udata back after a child dies, EVFILT_PROC kq_post_proc / soft_ready). Kick
// still broadcasts only because no tested workload kicks (0 calls in boots). PERF-PLAN R6c.
// IOSUSER_TARGETED_WAKE=0: every old broadcast (A/B); =<mask>: the sites to target (0x7e: all).
inline bool targeted_wake(unsigned site) {
    static const unsigned mask = [] {
        const char* e = getenv("IOSUSER_TARGETED_WAKE");
        return e ? (unsigned)strtoul(e, nullptr, 0) : (1u << kSiteThreadExit) | (1u << kSiteExec) | (1u << kSiteKobj);
    }();
    return (mask >> site) & 1;
}
// notify_owner flags.
enum : unsigned {
    kWakeTaskAll = 1,      // every waiter of the task (any key)
    kWakeTaskUnkeyed = 2,  // the task's unkeyed waiters (drains, wait4, sigsuspend, __sigwait)
    kWakeUnkeyed = 4,      // every unkeyed waiter of every task (wait4 parents, zombie waits)
};
inline double g_wait_long_ms = 0;   // IOSUSER_WAITLONG=<ms>: log each keyed wait at least this long with its guest backtrace (kernel.cpp)

// Keyed-wait backstop (0 = none) and rescue logger, read once (header comment).
inline bool keyed_rescue_log() {
    static const bool on = [] { const char* e = getenv("IOSUSER_KEYED_RESCUE_LOG"); return e && atoi(e) != 0; }();
    return on;
}
inline std::chrono::milliseconds keyed_recheck() {
    static const std::chrono::milliseconds v = [] {
        const char* e = getenv("IOSUSER_KEYED_RECHECK_MS");
        return std::chrono::milliseconds(e ? atoi(e) : keyed_rescue_log() ? 500 : 0);
    }();
    return v;
}
// Rescue logger: a backstop wake leaves its waiter here; the next keyed wait on the same key clears it (the
// condition was still false), anything else (next svc, thread end, another key) logs it as a rescue.
struct Rescue { const void* key = nullptr; uint8_t wp = 0; std::chrono::steady_clock::time_point at; char tag[320]; };
inline thread_local Rescue t_rescue;
inline void rescue_flush(const char* where) {
    if (!t_rescue.key) return;
    double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t_rescue.at).count();
    fprintf(stderr, "[rescue] wp=%d key=%p at %s +%.1f ms %s\n", t_rescue.wp, t_rescue.key, where, ms, t_rescue.tag);
    t_rescue.key = nullptr;
}

#ifndef IOS_USER_COOPERATIVE
class WaitHub {
public:
    using Clock = std::chrono::steady_clock;

    // Cooperative builds: the last wait parked the thread instead of blocking; the call site
    // returns its restart sentinel (SCHED-SEAMS.md). Never true here: native waits block.
    bool parked() const { return false; }

    // --- condition_variable-compatible broadcast interface ---
    void notify_all(uint8_t site = 0) {
        std::lock_guard<std::mutex> g(list_mu_);
        stat_call(site);
        for (Node* n = head_.next; n != &head_; n = n->next) { n->diag_woken = true; n->signal(); stat_node(site, n); }
    }
    void wait(std::unique_lock<std::mutex>& lk, WaitPoint wp = WaitPoint::Other) { wait_key(lk, nullptr, wp); }
    template <class Pred> void wait(std::unique_lock<std::mutex>& lk, Pred pred, WaitPoint wp = WaitPoint::Other) {
        while (!pred()) wait(lk, wp);
    }
    template <class C, class D> std::cv_status wait_until(std::unique_lock<std::mutex>& lk, const std::chrono::time_point<C, D>& tp, WaitPoint wp = WaitPoint::Other) {
        return wait_key_until(lk, nullptr, tp, wp);
    }
    template <class C, class D, class Pred> bool wait_until(std::unique_lock<std::mutex>& lk, const std::chrono::time_point<C, D>& tp, Pred pred, WaitPoint wp = WaitPoint::Other) {
        while (!pred())
            if (wait_until(lk, tp, wp) == std::cv_status::timeout) return pred();
        return true;
    }
    template <class R, class P> std::cv_status wait_for(std::unique_lock<std::mutex>& lk, const std::chrono::duration<R, P>& d, WaitPoint wp = WaitPoint::Other) {
        return wait_until(lk, Clock::now() + d, wp);
    }
    template <class R, class P, class Pred> bool wait_for(std::unique_lock<std::mutex>& lk, const std::chrono::duration<R, P>& d, Pred pred, WaitPoint wp = WaitPoint::Other) {
        return wait_until(lk, Clock::now() + d, std::move(pred), wp);
    }

    // Wakes every waiter with no key (arbitrary-condition waits: thread drains, wait4, sigsuspend); keyed
    // waiters have their own notify_key.
    void notify_unkeyed(uint8_t site = 0) {
        std::lock_guard<std::mutex> g(list_mu_);
        stat_call(site);
        for (Node* n = head_.next; n != &head_; n = n->next) if (!n->key) { n->diag_woken = true; n->signal(); stat_node(site, n); }
    }

    // Targeted wake, as XNU clear_wait_internal on one thread (thread_abort) or on each thread of a task
    // (task_terminate, exec): wakes every waiter of guest thread `thread` (any key), the waiters of `task` that
    // `how` selects (kWakeTaskAll / kWakeTaskUnkeyed), every unkeyed waiter if kWakeUnkeyed, and every waiter that
    // is no guest thread's (host threads, rare: their conditions are unknown here). Does not set `woken` (as
    // notify_all): notify_key_one's pool choice must not skip a thread a kick woke.
    void notify_owner(const void* thread, const void* task, unsigned how, uint8_t site = 0) {
        std::lock_guard<std::mutex> g(list_mu_);
        stat_call(site);
        for (Node* n = head_.next; n != &head_; n = n->next) {
            const bool w = !n->owner_thread || (thread && n->owner_thread == thread)
                || (task && n->owner_task == task && ((how & kWakeTaskAll) || ((how & kWakeTaskUnkeyed) && !n->key)))
                || ((how & kWakeUnkeyed) && !n->key);
            if (w) { n->diag_woken = true; n->signal(); stat_node(site, n); }
        }
    }

    // --- keyed waits ---
    // Wakes waiters on `key` only (and no unkeyed waiter). key == nullptr does nothing.
    void notify_key(const void* key) {
        if (!key) return;
        // Default on. IOSUSER_BROADCAST_WAKE=1 goes back to waking every waiter (debug aid). The
        // syslogd malloc aborts once seen only in keyed mode were the uniprocessor spin-unlock in
        // libSystem (no barrier), fixed in Kernel::patch_swp; broadcast just serialised enough to hide it.
        static const bool keyed = getenv("IOSUSER_BROADCAST_WAKE") == nullptr;
        if (!keyed) { notify_all(); return; }
        std::lock_guard<std::mutex> g(list_mu_);
        auto it = by_key_.find(key);
        if (it == by_key_.end()) return;
        stat_call(kSiteKeyStat);
        for (Node* n = it->second; n; n = n->knext) { n->woken = n->diag_woken = true; n->signal(); stat_node(kSiteKeyStat, n); }
    }
    // Wakes one waiter on `key` that no earlier notify has woken yet (a waiter stays linked until it gets
    // Ipc::mu back, so a second call before then must pick another). For pools of equivalent waiters (idle
    // workqueue threads): one item, one thread, not the whole pool fighting for Ipc::mu. False if none.
    bool notify_key_one(const void* key) {
        if (!key) return false;
        static const bool keyed = getenv("IOSUSER_BROADCAST_WAKE") == nullptr;
        if (!keyed) { notify_all(); return true; }
        std::lock_guard<std::mutex> g(list_mu_);
        auto it = by_key_.find(key);
        if (it == by_key_.end()) return false;
        for (Node* n = it->second; n; n = n->knext)
            if (!n->woken) { n->woken = n->diag_woken = true; n->signal(); stat_call(kSiteKeyOneStat); stat_node(kSiteKeyOneStat, n); return true; }
        return false;
    }
    // Callers loop on their own condition: wakeups may be spurious.
    // perf (host/perf.h): each wait is blocked time for the calling thread, charged to its syscall.
    void wait_key(std::unique_lock<std::mutex>& lk, const void* key, WaitPoint wp = WaitPoint::Other) {
        if (keyed_rescue_log()) rescue_enter(key);
        Node n(key, wp);
        link(n);
        auto t0 = std::chrono::steady_clock::now();
        uint64_t pt = perf::wait_begin((uint32_t)wp);
        yield::block_begin();
        const auto rc = keyed_recheck();
        if (spin_first(n, lk, t0, Clock::time_point::max())) {}
        else if (rc.count() > 0 && (key || keyed_rescue_log())) { if (n.cv.wait_for(lk, rc) == std::cv_status::timeout) rescue_note(n); }
        else n.cv.wait(lk);
        spin_learn(n, t0);
        yield::block_end();
        perf::wait_end(pt);
        log_long(n, t0);
        unlink(n);
    }
    template <class C, class D> std::cv_status wait_key_until(std::unique_lock<std::mutex>& lk, const void* key, const std::chrono::time_point<C, D>& tp, WaitPoint wp = WaitPoint::Other) {
        if (keyed_rescue_log()) rescue_enter(key);
        Node n(key, wp);
        link(n);
        auto t0 = std::chrono::steady_clock::now();
        uint64_t pt = perf::wait_begin((uint32_t)wp);
        yield::block_begin();
        std::cv_status st;
        const auto rc = keyed_recheck();
        const std::chrono::duration<double> left = tp - C::now();
        const auto by = Clock::now() + std::chrono::duration_cast<Clock::duration>(std::min<std::chrono::duration<double>>(left, std::chrono::seconds(1)));
        if (spin_first(n, lk, t0, by)) {
            st = std::cv_status::no_timeout;
        } else if (rc.count() > 0 && (key || keyed_rescue_log()) && tp - C::now() > rc) {
            if (n.cv.wait_for(lk, rc) == std::cv_status::timeout && C::now() + std::chrono::milliseconds(5) < tp) rescue_note(n);   // not at the deadline
            st = std::cv_status::no_timeout;   // backstop wakeup: the caller re-checks
        } else {
            st = n.cv.wait_until(lk, tp);
        }
        spin_learn(n, t0);
        yield::block_end();
        perf::wait_end(pt);
        log_long(n, t0);
        unlink(n);
        return st;
    }

public:
    // Debug: one line per blocked waiter.
    void dump(FILE* f) {
        std::lock_guard<std::mutex> g(list_mu_);
        for (Node* n = head_.next; n != &head_; n = n->next)
            fprintf(f, "[waitdump] wp=%d key=%p %s\n", (int)n->wp, n->key, n->tag);
    }
private:
    struct Node;
    // --- spin before sleep (Linux and Android hosts) ---
    // Waking a sleeping thread on another CPU costs a few us on a Mac, but tens of us where the idle CPU has to be
    // woken first (40 in the Android emulator), and iOS answers most messages, semaphores and condition variables
    // within less. So a thread whose last waits at this wait point were short looks at its node for spin_us() before
    // it sleeps. One whose waits are longer sleeps at once, and at most half the CPUs spin at a time.
    // PURPLISH_WAIT_SPIN_US: the time, 0 = never.
    static int spin_us() {
#ifdef __APPLE__
        static const int us = [] { const char* e = getenv("PURPLISH_WAIT_SPIN_US"); return e ? atoi(e) : 0; }();
#else
        static const int us = [] { const char* e = getenv("PURPLISH_WAIT_SPIN_US"); return e ? atoi(e) : 50; }();
#endif
        return us;
    }
    static inline thread_local int t_short[(int)WaitPoint::HostMain + 1] = {};   // above 0: spin
    static inline std::atomic<int> spinners_{0};
    // True: a notify came (the caller re-checks its condition). `lk` is let go meanwhile, as in the sleep. A change
    // of state made before it is taken back is either already in `sig`, or its notify comes later and ends the sleep.
    static bool spin_first(Node& n, std::unique_lock<std::mutex>& lk, Clock::time_point t0, Clock::time_point deadline) {
        const int us = spin_us();
        if (us <= 0 || !n.key || t_short[(int)n.wp] <= 0) return false;
        static const int most = std::max(1, (int)std::thread::hardware_concurrency() / 2);
        if (spinners_.fetch_add(1, std::memory_order_relaxed) >= most) { spinners_.fetch_sub(1, std::memory_order_relaxed); return false; }
        const auto end = std::min(deadline, t0 + std::chrono::microseconds(us));
        lk.unlock();
        bool got = false;
        do {
            for (int i = 0; i < 16 && !(got = n.sig.load(std::memory_order_acquire)); i++) cpu_relax();
        } while (!got && Clock::now() < end);
        // The notifier usually still holds the lock: sleeping on that would cost the wake just saved.
        for (int i = 0; got && i < 2000 && !lk.try_lock(); i++) cpu_relax();
        spinners_.fetch_sub(1, std::memory_order_relaxed);
        if (!lk.owns_lock()) lk.lock();
        return n.sig.load(std::memory_order_acquire);
    }
    static void spin_learn(const Node& n, Clock::time_point t0) {
        const int us = spin_us();
        if (us <= 0 || !n.key) return;
        int& s = t_short[(int)n.wp];
        // The time of a wait that slept includes the wake itself.
        const bool brief = Clock::now() - t0 < std::chrono::microseconds(2 * us);
        s = brief ? std::min(s + 1, 4) : std::max(s - 2, -4);
    }
    // Rescue logger: unkeyed waits (backstopped only with IOSUSER_KEYED_RESCUE_LOG) are tracked under a sentinel key.
    static const void* rescue_key(const void* key) { return key ? key : (const void*)&t_rescue; }
    static void rescue_enter(const void* key) {
        if (t_rescue.key == rescue_key(key)) t_rescue.key = nullptr;   // waiting again: the backstop found nothing
        else rescue_flush("wait");
    }
    void rescue_note(const Node& n) {
        if (!keyed_rescue_log()) return;
        std::lock_guard<std::mutex> g(list_mu_);
        if (n.woken || n.diag_woken) return;
        // Another waiter on the key already notified (a pool: it beat that one to the item): a race, not a rescue.
        if (n.key)
            if (auto it = by_key_.find(n.key); it != by_key_.end())
                for (Node* o = it->second; o; o = o->knext) if (o->woken) return;
        t_rescue.key = rescue_key(n.key);
        t_rescue.wp = (uint8_t)n.wp;
        t_rescue.at = std::chrono::steady_clock::now();
        snprintf(t_rescue.tag, sizeof t_rescue.tag, "%s", n.tag);
    }
    static void log_long(const Node& n, std::chrono::steady_clock::time_point t0) {
        if (g_wait_long_ms <= 0 || !n.tag[0]) return;
        double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
        if (ms >= g_wait_long_ms) fprintf(stderr, "[waitlong] %.1f ms wp=%d key=%p %s\n", ms, (int)n.wp, n.key, n.tag);
    }
    struct Node {
        explicit Node(const void* k = nullptr, WaitPoint w = WaitPoint::Other) : key(k), wp(w) {
            tag[0] = 0;
            if (g_wait_describe) g_wait_describe(tag, sizeof tag);   // set only with IOSUSER_WAITDUMP (kernel.cpp)
            if (g_wait_owner) g_wait_owner(owner_thread, owner_task);
        }
        std::condition_variable cv;
        std::atomic<bool> sig{false};          // any notify reached it: ends the spin before the sleep
        void signal() { sig.store(true, std::memory_order_release); cv.notify_one(); }
        const void* key;
        WaitPoint wp;
        bool woken = false;        // a notify_key / notify_key_one reached it (under list_mu_)
        bool diag_woken = false;   // any notify reached it (rescue logger only)
        const void* owner_thread = nullptr;   // guest Thread* / Task* that waits (null: a host thread)
        const void* owner_task = nullptr;
        char tag[320];
        Node *prev = this, *next = this;
        Node *kprev = nullptr, *knext = nullptr;   // waiters on the same key (by_key_)
    };
    void link(Node& n) {
        std::lock_guard<std::mutex> g(list_mu_);
        n.next = &head_;
        n.prev = head_.prev;
        head_.prev->next = &n;
        head_.prev = &n;
        if (n.key) {
            Node*& h = by_key_[n.key];
            n.knext = h;
            if (h) h->kprev = &n;
            h = &n;
        }
    }
    void unlink(Node& n) {
        std::lock_guard<std::mutex> g(list_mu_);
        n.prev->next = n.next;
        n.next->prev = n.prev;
        if (n.key) {
            if (n.knext) n.knext->kprev = n.kprev;
            if (n.kprev) n.kprev->knext = n.knext;
            else if (n.knext) by_key_[n.key] = n.knext;
            else by_key_.erase(n.key);
        }
    }
#ifdef IOS_USER_WAKE_STATS
    static constexpr uint8_t kSiteKeyStat = kSiteKey, kSiteKeyOneStat = kSiteKeyOne;
    uint64_t st_calls_[kSiteCount] = {}, st_nodes_[kSiteCount] = {}, st_keyed_[kSiteCount] = {};
    Clock::time_point st_next_ = Clock::now() + std::chrono::seconds(10);
    void stat_call(uint8_t site) {
        st_calls_[site]++;
        if (Clock::now() < st_next_) return;
        st_next_ += std::chrono::seconds(10);
        static const char* nm[kSiteCount] = {"other", "threxit", "exittask", "taskdied", "exec", "kick", "kobj", "key", "keyone"};
        char b[1024]; int o = snprintf(b, sizeof b, "[wakestat] t=%.0f", perf::t_s());
        for (int i = 0; i < kSiteCount && o < (int)sizeof b; i++)
            o += snprintf(b + o, sizeof b - o, " %s=%llu/%llu/%llu", nm[i], (unsigned long long)st_calls_[i], (unsigned long long)st_nodes_[i], (unsigned long long)st_keyed_[i]);
        fprintf(stderr, "%s\n", b);
    }
    void stat_node(uint8_t site, const Node* n) { st_nodes_[site]++; st_keyed_[site] += n->key != nullptr; }
#else
    static constexpr uint8_t kSiteKeyStat = 0, kSiteKeyOneStat = 0;
    static void stat_call(uint8_t) {}
    static void stat_node(uint8_t, const Node*) {}
#endif
    std::mutex list_mu_;
    Node head_;
    std::unordered_map<const void*, Node*> by_key_;   // first waiter per key
};
#else
// ios-web (one worker, web/sched): the same interface on the cooperative scheduler.
// Nothing blocks: a wait that cannot be satisfied parks the current guest thread (keyed like
// native) and sets parked(); the call site then returns its restart sentinel and the syscall
// dispatcher rewinds the thread to its svc (Kernel::coop_after_svc). The deadline is recomputed
// by the call site on each restart (spurious wakes can extend a timeout; restart.deadline_once
// is the follow-up).
}  // namespace kern::ipc
#include "kern/coop.h"
namespace kern::ipc {
class WaitHub {
public:
    using Clock = std::chrono::steady_clock;
    void notify_all(uint8_t = 0) { coop::notify_all(); }
    void notify_unkeyed(uint8_t = 0) { coop::notify_all(); }
    void notify_owner(const void*, const void*, unsigned, uint8_t = 0) { coop::notify_all(); }
    void notify_key(const void* key) { if (key) coop::notify_key(key); }
    bool notify_key_one(const void* key) { if (key) coop::notify_key(key); return key != nullptr; }
    bool parked() const { return parked_; }
    bool take_parked() { bool p = parked_; parked_ = false; return p; }

    template <class L> void wait(L& lk, WaitPoint wp = WaitPoint::Other) { wait_key(lk, nullptr, wp); }
    template <class L, class Pred> void wait(L& lk, Pred pred, WaitPoint wp = WaitPoint::Other) { if (!pred()) wait(lk, wp); }
    template <class L, class C, class D> std::cv_status wait_until(L& lk, const std::chrono::time_point<C, D>& tp, WaitPoint wp = WaitPoint::Other) {
        return wait_key_until(lk, nullptr, tp, wp);
    }
    template <class L, class C, class D, class Pred> bool wait_until(L& lk, const std::chrono::time_point<C, D>& tp, Pred pred, WaitPoint wp = WaitPoint::Other) {
        if (pred()) return true;
        if (wait_until(lk, tp, wp) == std::cv_status::timeout) return pred();
        return false;
    }
    template <class L, class R, class P> std::cv_status wait_for(L& lk, const std::chrono::duration<R, P>& d, WaitPoint wp = WaitPoint::Other) {
        return wait_until(lk, Clock::now() + d, wp);
    }
    template <class L, class R, class P, class Pred> bool wait_for(L& lk, const std::chrono::duration<R, P>& d, Pred pred, WaitPoint wp = WaitPoint::Other) {
        return wait_until(lk, Clock::now() + d, std::move(pred), wp);
    }
    template <class L> void wait_key(L&, const void* key, WaitPoint wp = WaitPoint::Other) {
        coop::park(key, ~0ull, (uint8_t)wp);
        parked_ = true;
    }
    template <class L, class C, class D> std::cv_status wait_key_until(L&, const void* key, const std::chrono::time_point<C, D>& tp, WaitPoint wp = WaitPoint::Other) {
        auto rel = std::chrono::duration_cast<std::chrono::nanoseconds>(tp - C::now()).count();
        if (rel <= 0) return std::cv_status::timeout;
        coop::park(key, coop::now_ns() + (uint64_t)rel, (uint8_t)wp);
        parked_ = true;
        return std::cv_status::no_timeout;
    }

    // hostio said "would block" (kParkErrno): park on its key, keep its description alive.
    void park_hostio(const void* key, uint64_t deadline_ns, std::shared_ptr<void> hold) {
        coop::park(key, deadline_ns, 0);
        coop::hold_park(std::move(hold));
        parked_ = true;
    }

private:
    bool parked_ = false;
};
#endif

}  // namespace kern::ipc
