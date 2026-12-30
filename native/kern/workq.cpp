// Kernel workqueues for iOS 4's libSystem (xnu-1504 item-queue protocol).
//
// libSystem keeps its own per-priority work item lists and hands items to the kernel with
// workq_kernreturn(WQOPS_QUEUE_ADD, item, affinity, prio). The kernel runs each item on a
// workqueue thread, entering the registered wqthread entry (start_wqthread -> _pthread_wqthread):
//   r0 = pthread self (top of the new stack), r1 = thread port, r2 = stack base (above the guard),
//   r3 = item, r4 = reuse (0 = fresh thread, 1 = recycled), sp = self.
// When the item is done the thread calls WQOPS_THREAD_RETURN: the kernel either re-enters
// wqthread with the next item (reuse = 1, same stack) or parks the thread.
#include <algorithm>
#include <atomic>
#include <cerrno>
#include <TargetConditionals.h>
#include "plat/platform.h"
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <condition_variable>
#include <memory>
#include <mutex>
#include <map>
#include <set>
#include <thread>
#include <vector>

#include "kern/kernel.h"
#include "kern/abi64.h"
#include "kern/timerq.h"
#include "profile/profile.h"

namespace kern {
namespace {

constexpr int kQueueAdd = 1, kQueueRemove = 2, kThreadReturn = 4, kSetConc = 8;
// iOS 6 'new SPI' (xnu-2107): the kernel is asked for threads (no item); each runs libdispatch's
// worker once with flags = NEWSPI | priority index | REUSE.
constexpr int kQueueNewSpiSupp = 0x10, kQueueReqThreads = 0x20;
constexpr uint32_t kFlagReuse = 0x20000, kFlagNewSpi = 0x40000;
// iOS 10 kevent workqueue (xnu-3789 / libpthread-218): events come to workqueue threads through two hidden kqueues
// (bsd_kqueue.cpp). A kernel-run thread enters wqthread (r3 = event list, r4 = flags, r5 = event count), runs
// libdispatch's kevent function and calls WQOPS_THREAD_KEVENT_RETURN with its changes; the call applies them and
// parks the thread in its kqueue until the next events (or a poke) re-enter it.
constexpr int kReqThreads2 = 0x30, kThreadKeventReturn = 0x40, kSetEventMgrPrio = 0x80;
constexpr uint32_t kFlagKevent = 0x80000, kFlagEventMgr = 0x100000;
constexpr uint32_t kQosEventMgr = 0x02000000;   // _PTHREAD_PRIORITY_EVENT_MANAGER_FLAG
constexpr uint32_t kEvBufOff = 0x100, kEvMax = 16, kDataOff = 0x2000, kDataSize = 0x20000;   // event list, then the data area (Mach messages)   // event list at the low end of the thread's stack
static const int kMaxKevThreads = getenv("IOSUSER_KEVCAP") ? atoi(getenv("IOSUSER_KEVCAP")) : 64;   // a handler that blocks on a reply needing another kevent thread must not starve the queue (xnu spawns on demand)
constexpr uint32_t kStackSize = 512 * 1024;
// The guard is one guest page: libpthread's exit frees from vm_page_size below the stack, 16K on arm64 (with a 4K
// guard it unmapped 12K of whatever lay below).
static uint32_t guard_size(const Task& t) { return t.mem->is64 ? 0x4000 : 0x1000; }
constexpr int kMaxWqThreads = 512;   // WORKQUEUE_MAXTHREADS
constexpr int kWqNumPrios = 4;       // WORKQUEUE_NUMPRIOS
constexpr uint32_t kWqOvercommit = 0x10000;   // WORKQUEUE_OVERCOMMIT
// iOS 8 (libpthread-105 kext, t.wq_fineprio): a request's priority is a pthread_priority_t. Queued as
// (bucket index << 8) | qos_class_t value | WORKQUEUE_OVERCOMMIT: the index orders pop_item (0 = user-interactive
// first), the rest is what _setup_wqthread passes in the flags (QoS class in the low bits, WQ_FLAG_THREAD_OVERCOMMIT).
constexpr uint32_t kFineIdxMask = 0xff00;
constexpr int kWqNumBuckets = 6;     // WORKQUEUE_NUM_BUCKETS
// _pthread_priority_get_qos_newest + pthread_priority_get_class_index (kern_policy.c): the QoS class bit -> (qos, index).
inline int fine_prio(uint32_t pp) {
    static const struct { uint32_t cbit; int qos, idx; } m[] = {
        {0x20, 0x21, 0}, {0x10, 0x19, 1}, {0x08, 0x15, 2}, {0x04, 0x11, 3}, {0x02, 0x09, 4}, {0x01, 0x05, 5}};
    uint32_t cbit = (pp >> 8) & 0xffff;
    for (auto& e : m) if (cbit == e.cbit) return e.idx << 8 | e.qos;
    return 2 << 8;   // unknown: the default band, QOS_CLASS_UNSPECIFIED
}
constexpr int kReducePoolSecs = 5;   // WQ_REDUCE_POOL_WINDOW_USECS
// Host thread pressure: every guest thread is a host thread, and iOS caps an app's threads (iOS 9 boots
// ~950 at peak, ~470 of them workqueue threads parked). Past the threshold a parked thread retires
// after kPressureIdle instead of the 5 s window.
int wq_pressure() {   // IOSUSER_WQ_PRESSURE=<host threads> (0 = off); phone-like host default 500
    static const int p = [] {
        const char* e = getenv("IOSUSER_WQ_PRESSURE");
#if PURPLISH_PHONE_HOST
        return e ? atoi(e) : 500;
#else
        return e ? atoi(e) : 0;
#endif
    }();
    return p;
}
constexpr auto kPressureIdle = std::chrono::milliseconds(500);
// uu_sigmask of a workqueue thread: everything blocked except the per-thread signals
// (xnu workq_threadmask = threadmask | sigcantmask); the thread kept at this on every return.
constexpr uint32_t kWqSigMask = ~0x11ff8u;

// Workqueue state (Task::wq_*) has its own lock, Task::wq_mu, not Ipc::mu: libdispatch parks and requests a
// worker around nearly every item, and with the global lock that was the busiest Ipc::mu site after mach_msg.
// Idle threads still park on Ipc::cv (WaitHub works with any mutex: each waiter links its node under its own
// lock, and notifiers only take the hub's list lock), so exit's notify_all and the keyed wakeups reach them.
// Only spawning a thread needs Ipc::mu (port right, thread creation): it is taken with wq_mu released.

// Highest priority (lowest number) first, FIFO within a priority. Task::wq_mu held.
bool pop_item(Task& t, uint32_t& item, int* prio = nullptr) {
    if (t.wq_items.empty()) return false;
    auto best = t.wq_items.begin();
    for (auto it = t.wq_items.begin(); it != t.wq_items.end(); ++it)
        if ((it->second & 0xffff) < (best->second & 0xffff)) best = it;
    item = best->first;
    if (prio) *prio = best->second;
    t.wq_items.erase(best);
    return true;
}

void enter_item(cpu::Cpu& c, const Thread& th, uint32_t entry, uint32_t item, uint32_t reuse, int prio = 0) {
    if (c.is64()) {   // A64 _pthread_wqthread(self, kport, stackaddr, item, flags) (kern/abi64.h)
        c.set_xreg(0, abi64::va(th.wq_self));
        c.set_xreg(1, th.wq_kport);
        c.set_xreg(2, abi64::va_or_null(th.wq_stack));
        c.set_xreg(3, abi64::va_or_null(item));
        c.set_xreg(4, item == 0 ? (kFlagNewSpi | ((uint32_t)prio & ~kFineIdxMask) | (reuse ? kFlagReuse : 0)) : reuse);
        c.set_xreg(31, abi64::va(th.wq_self));
        c.set_xreg(30, 0);
        c.set_xreg(32, abi64::va(entry));
        return;
    }
    c.set_reg(0, th.wq_self);
    c.set_reg(1, th.wq_kport);
    c.set_reg(2, th.wq_stack);
    c.set_reg(3, item);
    c.set_reg(4, item == 0 ? (kFlagNewSpi | ((uint32_t)prio & ~kFineIdxMask) | (reuse ? kFlagReuse : 0)) : reuse);
    c.set_reg(13, th.wq_self);
    c.set_reg(14, 0);
    c.set_reg(15, entry & ~1u);
    c.set_cpsr(0x10 | ((entry & 1) ? 0x20 : 0));
}

bool spawn_wq_thread(Kernel& k, Task& t, uint32_t item, int prio);

// Owed workqueue threads. A thread the host refused (pthread_create EAGAIN: iOS caps an app near 1024 threads, and
// every guest thread of every guest process is one of them) was lost: the request (a workq knote that activated with
// no kevent thread parked, a queued item with no idle worker) waited for a later request of the same process that
// might never come. In xnu a thread request stays pending until a thread is free. A lock press on the iPhone app
// ran into the cap (lock work in powerd, assertiond, launchd, logd, backboardd at once): those daemons' requests
// were dropped and the guest never woke again (Mac repro: IOSUSER_MAX_HOST_THREADS=600 _AFTER=40, lock, wake).
// Now each refused spawn is noted and retried every 50 ms until it goes through (threads retire meanwhile).
// kind 0/1 = kevent thread for hidden kqueue 0/1, 2 = queued items.
struct SpawnRetry {
    std::mutex mu;
    std::condition_variable cv;
    std::set<std::pair<int, int>> owed;   // (pid, kind)
    Kernel* k = nullptr;
    bool started = false;
    int fail_at = 0;   // host threads when the last spawn was refused: retry once some have gone (or after 1 s)
    uint64_t refusals = 0;   // spawns refused so far (a retry pass stops at its first refusal)
    std::mutex pass_mu;      // held for a retry pass; workq_forget takes it so a pass never outlives its Kernel
};
SpawnRetry& spawn_retry() { static SpawnRetry* r = new SpawnRetry; return *r; }   // never destroyed
void spawn_retry_loop();
void note_spawn_failed(Kernel& k, Task& t, int kind) {
#ifndef IOS_USER_COOPERATIVE
    static const bool on = [] { const char* e = getenv("IOSUSER_WQ_RETRY"); return !e || atoi(e) != 0; }();   // =0: old (A/B)
    if (!on) return;
    SpawnRetry& r = spawn_retry();
    std::lock_guard<std::mutex> g(r.mu);
    r.k = &k;
    r.refusals++;
    r.fail_at = Kernel::host_threads();
    if (r.owed.insert({t.pid, kind}).second && k.trace) fprintf(stderr, "[wq] %d: thread refused by the host (kind %d), retrying\n", t.pid, kind);
    // The service thread is normally started early (ensure_spawn_retry_thread, first workqueue spawn): creating it here,
    // at the host's thread cap, can itself fail, and the throw from std::thread aborted the app (phone, 986 threads).
    if (!r.started) {
        try { timerq::service("wq retry", [] { spawn_retry_loop(); }).detach(); r.started = true; }
        catch (const std::exception&) { /* no thread for the service either: the next refusal tries again */ }
    }
    r.cv.notify_one();
#else
    (void)k; (void)t; (void)kind;
#endif
}

// Starts the owed-thread retry service while host threads are still plentiful (first workqueue spawn).
void ensure_spawn_retry_thread(Kernel& k) {
#ifndef IOS_USER_COOPERATIVE
    static std::once_flag once;
    std::call_once(once, [&] {
        SpawnRetry& r = spawn_retry();
        std::lock_guard<std::mutex> g(r.mu);
        if (r.started) return;
        r.k = &k;
        try { timerq::service("wq retry", [] { spawn_retry_loop(); }).detach(); r.started = true; } catch (const std::exception&) {}
    });
#else
    (void)k;
#endif
}

// Thread admission (iOS 10). xnu-3789 / libpthread-218 never make a workqueue thread in the request path: a request
// that finds no idle thread arms the workqueue timer (WQ_STALLED_WINDOW 200 us, backing off while stalled), and the
// timer adds threads only for requests still pending, after running threads returning to the kernel had their chance
// to take them; constrained (non-overcommit) ones also wait while ncpu threads of their QoS run. A knote activation
// is a thread request like any other. Here every request and every Mach message for a kevent queue with no parked
// thread got a new host thread at once: a first boot made ~2,200 overcommit and ~2,700 kevent threads in 60 s, most
// idle a moment later, and bursts stacked them (iPhone app: 986 host threads, EAGAIN, abort). Guest code runs ~100x
// slower than on a device, so a worker that would be back within microseconds there takes milliseconds here. Now a
// request that finds a worker of its kind still running (any for overcommit and kevent queues, `conc` for
// constrained) waits kAdmitDelay for it; if none came back the "wq admit" service starts up to `conc` threads for
// what is still pending, then looks again a delay later (blocked workers can never starve a queue). A process with
// no running worker is served at once as before. IOSUSER_WQ_CONC=<n> (0 = off; default max(2, ncpu)).
std::atomic<uint64_t> g_wqstat[6];   // spawns: overcommit at once, constrained at once, deferred, admit-service, kev; kev deferred
struct WqAdmit {
    std::mutex mu;
    std::condition_variable cv;
    struct Due { std::chrono::steady_clock::time_point when; unsigned what; };   // what: 1 items, 2/4 kevent queue 0/1
    std::map<int, Due> due;   // pid -> when to look again
    Kernel* k = nullptr;
    bool started = false;
};
WqAdmit& wq_admit() { static WqAdmit* a = new WqAdmit; return *a; }   // never destroyed
constexpr auto kAdmitDelay = std::chrono::milliseconds(5);
int admit_conc() {
    static const int c = [] {
        const char* e = getenv("IOSUSER_WQ_CONC");
        if (e) return atoi(e);
        return profile::ios10plus() ? (int)std::max<uint32_t>(2, profile::ncpu()) : 0;
    }();
    return c;
}
void wq_admit_loop();
bool admit_note(Kernel& k, int pid, unsigned what) {
#ifndef IOS_USER_COOPERATIVE
    WqAdmit& a = wq_admit();
    std::lock_guard<std::mutex> g(a.mu);
    if (!a.started) {   // first request of the boot, long before any host thread cap
        try { timerq::service("wq admit", [] { wq_admit_loop(); }).detach(); a.started = true; } catch (const std::exception&) { return false; }
    }
    a.k = &k;
    auto [it, fresh] = a.due.emplace(pid, WqAdmit::Due{std::chrono::steady_clock::now() + kAdmitDelay, what});
    if (fresh) a.cv.notify_one(); else it->second.what |= what;
    return true;
#else
    (void)k; (void)pid; (void)what;
    return false;
#endif
}
// The request just queued in t (wq_mu held) waits for a returning worker instead of a new thread. False: start one.
bool admit_defer(Kernel& k, Task& t, bool overcommit) {
    const int conc = admit_conc();
    if (conc <= 0 || t.wq_threads - t.wq_idle < (overcommit ? 1 : conc)) return false;
    return admit_note(k, t.pid, 1);
}

// New workqueue thread for `item`. Ipc::mu held, wq_mu not; the caller counted it in t.wq_threads.
bool spawn_wq_thread(Kernel& k, Task& t, uint32_t item, int prio = 0) {
    ensure_spawn_retry_thread(k);
    uint32_t pth = (t.pthsize + mem::kPageMask) & ~mem::kPageMask;
    int err;
    const uint32_t kGuard = guard_size(t);
    uint32_t base = k.do_mmap(t, 0, kGuard + kStackSize + pth, 3, 0x1002, -1, 0, err);
    if (err) return false;
    t.mem->protect(base, kGuard, 0);
    uint32_t self = base + kGuard + kStackSize, stack = base + kGuard, entry = t.wqthread;
    auto box = std::make_shared<Thread*>(nullptr);
    Thread* nt = k.create_thread(t, true, [box, entry, item, prio](cpu::Cpu& c) { enter_item(c, **box, entry, item, 0, prio); });
    if (!nt) { t.mem->unmap(base, kGuard + kStackSize + pth); return false; }   // no host thread: the item waits
    *box = nt;
    nt->wq = true;
    nt->sigmask = kWqSigMask;
    nt->wq_self = self;
    nt->wq_stack = stack;
    nt->stk_lo = base; nt->stk_hi = self + pth;
    nt->port->srights++;
    nt->wq_kport = k.ipc.insert(t, ipc::Right{nt->port, ipc::PORT_SEND});
    if (k.trace) fprintf(stderr, "[wq] %d new workqueue thread tid %llu for item 0x%x (self 0x%x)\n", t.pid, (unsigned long long)nt->tid, item, self);
    return true;
}

// One more worker for `item`: counted under wq_mu (held via lk), created under Ipc::mu with wq_mu
// released (lock order), then lk is held again. On failure the item goes back to the front.
bool spawn_unlocked(Kernel& k, Task& t, std::unique_lock<std::mutex>& lk, uint32_t item, int prio, int back_prio) {
    t.wq_threads++;
    lk.unlock();
    bool ok;
    {
        std::lock_guard<std::mutex> g(k.ipc.mu);
        ok = spawn_wq_thread(k, t, item, prio);
    }
    lk.lock();
    if (!ok) {
        t.wq_threads--;
        t.wq_items.push_front({item, back_prio});
        lk.unlock();
        note_spawn_failed(k, t, 2);
        lk.lock();
    }
    return ok;
}

// Enter wqthread as a kevent thread: `n` events at `list` (up to kEvMax).
void enter_kev(cpu::Cpu& c, const Thread& th, uint32_t entry, int which, bool reuse, uint32_t list, uint32_t n) {
    const uint32_t flags = kFlagNewSpi | kFlagKevent | (which ? kFlagEventMgr : 0) | (reuse ? kFlagReuse : 0) | 0x15;
    if (c.is64()) {
        c.set_xreg(0, abi64::va(th.wq_self));
        c.set_xreg(1, th.wq_kport);
        c.set_xreg(2, abi64::va_or_null(th.wq_stack));
        c.set_xreg(3, abi64::va_or_null(list));
        c.set_xreg(4, flags);
        c.set_xreg(5, n);
        c.set_xreg(31, abi64::va(th.wq_self));
        c.set_xreg(30, 0);
        c.set_xreg(32, abi64::va(entry));
        return;
    }
    c.set_reg(0, th.wq_self);
    c.set_reg(1, th.wq_kport);
    c.set_reg(2, th.wq_stack);
    c.set_reg(3, list);
    c.set_reg(4, flags);
    c.set_reg(5, n);
    c.set_reg(13, th.wq_self);
    c.set_reg(14, 0);
    c.set_reg(15, entry & ~1u);
    c.set_cpsr(0x10 | ((entry & 1) ? 0x20 : 0));
}

// New kevent thread for hidden kqueue `which`. Ipc::mu held, wq_mu not; the caller counted it in wq_kev_threads.
bool spawn_kev_thread(Kernel& k, Task& t, int which) {
    ensure_spawn_retry_thread(k);
    g_wqstat[4]++;
    uint32_t pth = (t.pthsize + mem::kPageMask) & ~mem::kPageMask;
    int err;
    const uint32_t kGuard = guard_size(t);
    uint32_t base = k.do_mmap(t, 0, kGuard + kStackSize + pth, 3, 0x1002, -1, 0, err);
    if (err) return false;
    t.mem->protect(base, kGuard, 0);
    uint32_t self = base + kGuard + kStackSize, stack = base + kGuard, entry = t.wqthread;
    auto box = std::make_shared<Thread*>(nullptr);
    Thread* nt = k.create_thread(t, true, [box, entry, which](cpu::Cpu& c) {
        Thread& th = **box;
        enter_kev(c, th, entry, which, false, th.wq_stack + kEvBufOff, 0);
    });
    if (!nt) { t.mem->unmap(base, kGuard + kStackSize + pth); return false; }
    *box = nt;
    nt->wq = true;
    nt->wq_kev = which;
    nt->sigmask = kWqSigMask;
    nt->wq_self = self;
    nt->wq_stack = stack;
    nt->stk_lo = base; nt->stk_hi = self + pth;
    nt->port->srights++;
    nt->wq_kport = k.ipc.insert(t, ipc::Right{nt->port, ipc::PORT_SEND});
    if (k.trace) fprintf(stderr, "[wq] %d new kevent thread tid %llu for kqueue %d (self 0x%x)\n", t.pid, (unsigned long long)nt->tid, which, self);
    return true;
}

// Count one more kevent thread for `which` (wq_mu taken here) and create it (Ipc::mu taken here).
bool kev_spawn(Kernel& k, Task& t, int which) {
    { std::lock_guard<std::mutex> g(t.wq_mu); t.wq_kev_threads[which]++; }
    bool ok;
    { std::lock_guard<std::mutex> g(k.ipc.mu); ok = spawn_kev_thread(k, t, which); }
    if (!ok) { { std::lock_guard<std::mutex> g(t.wq_mu); t.wq_kev_threads[which]--; } note_spawn_failed(k, t, which); }
    return ok;
}

// WQOPS_THREAD_KEVENT_RETURN(list, nevents, 0, 0): apply the thread's changes (errors come back in place, count
// returned: libpthread hands them to libdispatch and calls again), then park in the thread's kqueue until it has events.
Ret kev_return(Kernel& k, const uint32_t* a) {
    Task& t = k.task();
    Thread& me = k.thread();
    const int which = me.wq_kev;
    if (!me.wq || which < 0) return Ret::fail(EINVAL);
    if (a[1] && a[2]) {
        int64_t n = kq_workq_changes(k, a[1], a[2], a[1], a[2], 0, nullptr);
        if (n < 0) return Ret::fail((int)-n);
        if (n > 0) return Ret::ok(n);
    }
    { std::lock_guard<std::mutex> g(t.wq_mu); t.wq_kev_parked[which]++; }
    const uint32_t buf = me.wq_stack + kEvBufOff;
    // Idle kevent threads of the default queue retire like other workqueue threads (xnu-3789: a kevent thread goes
    // back to the workqueue's idle list and is reaped after WQ_REDUCE_POOL_WINDOW): one more waits for every handler
    // that ran while none was parked, so without this each daemon kept its peak (iOS 10 first boot: ~500 parked of
    // ~830 guest threads, every one a host thread; the phone ran out of host threads and VA). One stays parked for
    // the next events. The manager queue keeps its single thread.
    static const bool retire = [] { const char* e = getenv("IOSUSER_KEV_RETIRE"); return !e || atoi(e) != 0; }();   // =0: old behaviour (A/B)
    // The last parked thread of each queue (the manager's single one too) retires as well once its queue is watched
    // (kq_workq_watch, bsd_kqueue.cpp): xnu-3789 keeps no thread for an idle workqueue. Every iOS 10 process kept 2
    // parked host threads before (~280 of ~550 at the end of a first boot). IOSUSER_KEV_RETIRE_ALL=0: keep them (A/B).
    static const bool retire_all = [] { const char* e = getenv("IOSUSER_KEV_RETIRE_ALL"); return !e || atoi(e) != 0; }();
    const bool may_retire = retire && (which == 0 || retire_all);
    const auto parked_at = std::chrono::steady_clock::now();
    int64_t n;
    for (;;) {
        int64_t wait_ns = -1;
        if (may_retire) {
            const int pr = wq_pressure();
            const auto win = pr > 0 && Kernel::host_threads() > pr ? kPressureIdle : std::chrono::milliseconds(kReducePoolSecs * 1000);
            wait_ns = std::max<int64_t>(0, std::chrono::duration_cast<std::chrono::nanoseconds>(parked_at + win - std::chrono::steady_clock::now()).count());
        }
        n = kq_workq_wait(k, which, buf, kEvMax, me.wq_stack + kDataOff, kDataSize, wait_ns);
        if (n != 0 || !may_retire || t.exiting || me.kicked) break;
        // Nothing within the window: retire. Like xnu, the call returns 0: libpthread-218 _pthread_wqthread then runs
        // _pthread_exit (TSD destructors, off the thread list) and bsdthread_terminate frees the stack and the thread
        // port (a thread ended in here would leave both behind).
        std::unique_lock<std::mutex> g(t.wq_mu);
        const bool last = t.wq_kev_parked[which] <= 1;
        if (!last || retire_all) {
            t.wq_kev_parked[which]--;
            t.wq_kev_threads[which]--;
            g.unlock();
            // The last one: hand the queue to the watch only now that it no longer counts as parked. An event that came
            // while it still did (on_enqueue saw a parked thread and spawned none) left G readable, and the one-shot
            // EVFILT_READ fires at once; a later Mach message spawns directly (workq_kev_wakeup sees none parked).
            if (last && !kq_workq_watch(k, t, which)) {
                g.lock();   // no watch: stay, as before
                t.wq_kev_parked[which]++;
                t.wq_kev_threads[which]++;
                g.unlock();
                n = kq_workq_wait(k, which, buf, kEvMax, me.wq_stack + kDataOff, kDataSize);
                break;
            }
            me.wq_kev = -1;   // no longer a kevent thread: a stray KEVENT_RETURN now fails
            if (k.trace) fprintf(stderr, "[wq] %d tid %llu kevent thread (kqueue %d) retires%s\n", t.pid, (unsigned long long)me.tid, which, last ? ", queue watched" : "");
            return Ret::ok(0);
        }
        g.unlock();
        // The last parked one waits on for the next events (a thread parked after it times out and retires instead).
        n = kq_workq_wait(k, which, buf, kEvMax, me.wq_stack + kDataOff, kDataSize);
        break;
    }
    int parked;
    { std::lock_guard<std::mutex> g(t.wq_mu); parked = --t.wq_kev_parked[which]; }
    if (t.exiting) {
        { std::lock_guard<std::mutex> g(t.wq_mu); t.wq_kev_threads[which]--; }
        me.terminate = true;
        k.cpu().halt();
        return Ret::none();
    }
    if (n < 0) n = 0;   // interrupted or failed: a spurious entry with no events
    // Keep a thread parked for the next events while this one runs these (the default queue only: one manager).
    if (which == 0 && n > 0 && parked == 0) {
        bool more;
        { std::lock_guard<std::mutex> g(t.wq_mu); more = t.wq_kev_threads[0] < kMaxKevThreads; }
        if (more) kev_spawn(k, t, 0);
    }
    if (k.trace) fprintf(stderr, "[wq] %d tid %llu kevent thread (kqueue %d) enters with %d events\n", t.pid, (unsigned long long)me.tid, which, (int)n);
    enter_kev(k.cpu(), me, t.wqthread, which, true, buf, (uint32_t)n);
    return Ret::none();
}

Ret sys_workq_open(Kernel& k, const uint32_t*) {
    Task& t = k.task();
    std::lock_guard<std::mutex> g(t.wq_mu);
    if (!t.wqthread) return Ret::fail(EINVAL);
    t.wq_open = true;
    if (k.trace) fprintf(stderr, "[wq] %d workq_open\n", t.pid);
    return Ret::ok(0);
}

// workq_kernreturn(options, item, affinity, prio)
Ret sys_workq_kernreturn(Kernel& k, const uint32_t* a) {
    Task& t = k.task();
    Thread& me = k.thread();
    if ((int)a[0] == kThreadReturn && me.wq && me.sigmask != kWqSigMask) {
        // Back to the default workqueue thread mask. Thread masks are under Ipc::mu (kill / sigprocmask
        // read them from other threads); taken here, before wq_mu (lock order), and only when it changed.
        std::lock_guard<std::mutex> g(k.ipc.mu);
        me.sigmask = kWqSigMask;
    }
    if ((int)a[0] == kThreadKeventReturn) {
        if (me.sigmask != kWqSigMask) { std::lock_guard<std::mutex> g(k.ipc.mu); me.sigmask = kWqSigMask; }
        return kev_return(k, a);
    }
    if ((int)a[0] == kSetEventMgrPrio) return Ret::ok(0);
    if (((int)a[0] == kQueueReqThreads || (int)a[0] == kReqThreads2) && profile::ios10plus() && (a[3] & kQosEventMgr)) {
        // A thread for the event manager: it is the one parked in the manager kqueue; wake it with no events.
        if (!t.wqthread) return Ret::fail(EINVAL);
        workq_kev_ensure(k, 2);
        // Like xnu: a manager that is running keeps running (the request is dropped); a parked one is woken.
        bool parked;
        { std::lock_guard<std::mutex> g(t.wq_mu); parked = t.wq_kev_parked[1] > 0; }
        if (parked) kq_workq_poke(k, 1);
        return Ret::ok(0);
    }
    std::unique_lock<std::mutex> lk(t.wq_mu);
    if ((int)a[0] == kQueueNewSpiSupp) return Ret::ok(0);
    if ((int)a[0] == kQueueReqThreads || (int)a[0] == kReqThreads2) {
        if (!t.wqthread) return Ret::fail(EINVAL);
        // affinity = thread count, prio = priority [| WORKQUEUE_OVERCOMMIT] (xnu workq_kernreturn);
        // iOS 8: prio = pthread_priority_t, overcommit = _PTHREAD_PRIORITY_OVERCOMMIT_FLAG (bit 31).
        int reqcount = (int)a[2], pr_in = (int)(a[3] & ~kWqOvercommit);
        int rec = (int)(a[3] & (kWqOvercommit | 0xffff));
        if (t.wq_fineprio) {
            rec = fine_prio(a[3]) | ((a[3] & 0x80000000u) ? (int)kWqOvercommit : 0);
            pr_in = (rec >> 8) & 0xff;
            if (reqcount <= 0 || pr_in >= kWqNumBuckets) return Ret::fail(EINVAL);
        } else if (reqcount <= 0 || pr_in < 0 || pr_in >= kWqNumPrios) return Ret::fail(EINVAL);
        for (int i = 0; i < reqcount; i++) {
            t.wq_items.push_back({0u, rec});
            if ((int)t.wq_items.size() <= t.wq_idle) { k.ipc.cv.notify_key_one(&t.wq_items); continue; }
            if (admit_defer(k, t, rec & kWqOvercommit)) { g_wqstat[2]++; continue; }   // a returning worker takes it (wq admit)
            if (t.wq_threads < kMaxWqThreads) {
                uint32_t item; int pr;
                g_wqstat[(rec & kWqOvercommit) ? 0 : 1]++;
                pop_item(t, item, &pr);
                if (!spawn_unlocked(k, t, lk, item, pr, pr)) return Ret::fail(ENOMEM);
            } else if (!(a[3] & kWqOvercommit)) {
                // at the thread limit: the request waits for a returning thread
            }
        }
        if (k.trace) fprintf(stderr, "[wq] %d reqthreads n=%u prio %u (idle %d, threads %d)\n", t.pid, a[2], a[3], t.wq_idle, t.wq_threads);
        return Ret::ok(0);
    }
    if (!t.wq_open) return Ret::fail(EINVAL);
    switch ((int)a[0]) {
    case kQueueAdd: {
        t.wq_items.push_back({a[1], (int)a[3]});
        if (k.trace) fprintf(stderr, "[wq] %d queue_add item 0x%x affinity %d prio %d (idle %d, threads %d)\n", t.pid, a[1], (int)a[2], (int)a[3], t.wq_idle, t.wq_threads);
        // Hand it to an idle thread only if one is left for it: idle threads that were already
        // woken for earlier items have not popped them yet. Otherwise a second item could wait
        // behind a first one that blocks on it (libdispatch: CFMachPort teardown waits on a
        // worker for the low queue for a cancel handler that needs a worker for the default
        // queue; lockdownd and CommCenter deadlocked there).
        if ((int)t.wq_items.size() <= t.wq_idle) { k.ipc.cv.notify_key_one(&t.wq_items); return Ret::ok(0); }
        if (t.wq_threads < kMaxWqThreads) {
            uint32_t item;
            pop_item(t, item);
            if (!spawn_unlocked(k, t, lk, item, 0, (int)a[3])) return Ret::fail(ENOMEM);
        }
        return Ret::ok(0);
    }
    case kQueueRemove: {
        for (auto it = t.wq_items.begin(); it != t.wq_items.end(); ++it)
            if (it->first == a[1]) { t.wq_items.erase(it); return Ret::ok(0); }
        return Ret::fail(ESRCH);
    }
    case kThreadReturn: {
        if (!me.wq) return Ret::fail(EINVAL);   // (mask reset to kWqSigMask above, under Ipc::mu)
        uint32_t item; int prio = 0;
#ifdef IOS_USER_COOPERATIVE
        // A parked idle thread stays counted (QUEUE_ADD must see it as idle, or every add while a
        // thread sleeps in the park spawns a new one); a restart does not count it again; the thread
        // dying or leaving for another call undoes it (RestartState).
        if (!me.restart.has(sched::RestartState::kCounted)) { t.wq_idle++; me.restart.count([](void* o) { ((Task*)o)->wq_idle--; }, &t); }
#else
        t.wq_idle++;
#endif
        const auto parked_at = std::chrono::steady_clock::now();
        auto idle_until = parked_at + std::chrono::seconds(kReducePoolSecs);
#ifdef IOS_USER_COOPERATIVE
        idle_until = coop::deadline_once(me, idle_until);
#endif
        // Host thread pressure (wq_pressure): waking in kPressureIdle slices to see the pressure change.
        const int pressure = wq_pressure();
        bool got = false;
        for (;;) {
            if (pop_item(t, item, &prio)) { got = true; break; }
            if (t.exiting) break;
            auto now = std::chrono::steady_clock::now();
            if (pressure > 0 && Kernel::host_threads() > pressure && now >= parked_at + kPressureIdle) break;
            auto until = pressure > 0 ? std::min(idle_until, now + kPressureIdle) : idle_until;
            if (k.ipc.cv.wait_key_until(lk, &t.wq_items, until, ipc::WaitPoint::WorkqPark) == std::cv_status::timeout && t.wq_items.empty()
                && until == idle_until) break;
#ifdef IOS_USER_COOPERATIVE
            if (k.ipc.cv.parked()) return Ret::fail(EINTR);   // cooperative: restart, still counted
#endif
        }
#ifdef IOS_USER_COOPERATIVE
        me.restart.undo = nullptr;   // uncounted here, not again by finish()
#endif
        t.wq_idle--;
        if (!got) {
            // Idle too long (or exiting): the thread goes away.
            t.wq_threads--;
            if (k.trace) fprintf(stderr, "[wq] %d tid %llu retires\n", t.pid, (unsigned long long)me.tid);
            lk.unlock();
            me.terminate = true;
            k.cpu().halt();
            return Ret::none();
        }
        lk.unlock();
        if (k.trace) fprintf(stderr, "[wq] %d tid %llu reused for item 0x%x\n", t.pid, (unsigned long long)me.tid, item);
        enter_item(k.cpu(), me, t.wqthread, item, 1, prio);
        return Ret::none();
    }
    case kSetConc:
        return Ret::ok(0);
    default:
        fprintf(stderr, "[wq] %d workq_kernreturn: unknown op %u\n", t.pid, a[0]);
        return Ret::fail(EINVAL);
    }
}

}  // namespace

void workq_kev_ensure(Kernel& k, unsigned mask, bool watch) {
    Task& t = k.task();
    if (!t.wqthread) return;
    // watch (a kevent change): with no thread on the queue, the watch wakes one once the queue has events (a thread
    // made here would only park and retire 5 s later). IOSUSER_KEV_RETIRE_ALL=0: spawn as before.
    static const bool watch_on = [] { const char* e = getenv("IOSUSER_KEV_RETIRE_ALL"); return !e || atoi(e) != 0; }();
    for (int w = 0; w < 2; w++) {
        if (!(mask & (1u << w))) continue;
        { std::lock_guard<std::mutex> g(t.wq_mu); if (t.wq_kev_threads[w] > 0) continue; }
        if (watch && watch_on && kq_workq_watch(k, t, w)) continue;
        kev_spawn(k, t, w);
    }
}

// A message arrived for a Mach knote of task t's hidden kqueue `which` (Ipc::mu held, g_mu held): when no kevent thread
// is parked to take it (all are inside handlers that may be waiting for this very event), start another, as xnu
// requests a workqueue thread whenever a workq knote activates.
// now = false (a message just came): while a kevent thread of that queue is still running its handler, give it
// kAdmitDelay to come back and take the event (thread admission above); the "wq admit" service calls again with now.
void workq_kev_wakeup(Kernel& k, Task& t, int which, bool now) {
    if (!t.wqthread || t.exiting || t.zombie) return;
    {
        std::lock_guard<std::mutex> g(t.wq_mu);
        if (t.wq_kev_parked[which] > 0) return;
        if (t.wq_kev_threads[which] >= (which == 0 ? kMaxKevThreads : 1)) return;
        if (!now && t.wq_kev_threads[which] > 0 && admit_conc() > 0 && admit_note(k, t.pid, 2u << which)) { g_wqstat[5]++; return; }
        t.wq_kev_threads[which]++;
    }
    if (!spawn_kev_thread(k, t, which)) { { std::lock_guard<std::mutex> g(t.wq_mu); t.wq_kev_threads[which]--; } note_spawn_failed(k, t, which); }
}

namespace {
// The owed-thread retry service (note_spawn_failed): every 50 ms while anything is owed, under Ipc::mu, give each
// owing process the thread it asked for if it still has no taker (a parked kevent thread, an idle worker).
void spawn_retry_loop() {
    SpawnRetry& r = spawn_retry();
    for (;;) {
        std::set<std::pair<int, int>> owed;
        Kernel* kp;
        {
            std::unique_lock<std::mutex> g(r.mu);
            r.cv.wait(g, [&] { return !r.owed.empty(); });
            // A refused pthread_create is expensive (kernel.cpp retries it under Ipc::mu): try again only once host
            // threads have gone below the count at the refusal, checked every 50 ms, or after 1 s.
            const auto t0 = std::chrono::steady_clock::now();
            do {
                g.unlock();
                std::this_thread::sleep_for(std::chrono::milliseconds(50));
                g.lock();
            } while (Kernel::host_threads() >= r.fail_at && std::chrono::steady_clock::now() - t0 < std::chrono::seconds(1));
            owed.swap(r.owed);
            kp = r.k;
        }
        std::lock_guard<std::mutex> pass(r.pass_mu);
        { std::lock_guard<std::mutex> g(r.mu); if (r.k != kp || !kp) continue; }   // the kernel went away (workq_forget)
        Kernel& k = *kp;
        std::lock_guard<std::mutex> g(k.ipc.mu);
        // One refused pthread_create costs ~150 ms under Ipc::mu (kernel.cpp EAGAIN retries): stop the pass at the
        // first refusal and owe the rest again, so a burst of owed entries cannot hold the kernel lock for seconds.
        auto refused = [&] { std::lock_guard<std::mutex> rg(r.mu); return r.refusals; };
        const uint64_t ref0 = refused();
        for (auto it = owed.begin(); it != owed.end(); ++it) {
            if (refused() != ref0) {
                std::lock_guard<std::mutex> rg(r.mu);
                r.owed.insert(it, owed.end());
                break;
            }
            auto [pid, kind] = *it;
            Task* t = nullptr;
            for (auto& tp : k.tasks)
                if (tp->pid == pid && !tp->zombie && !tp->exiting) { t = tp.get(); break; }
            if (!t || !t->wqthread) continue;
            if (kind < 2) { workq_kev_wakeup(k, *t, kind, true); continue; }   // spawns only when none is parked
            uint32_t item; int pr;
            {
                std::lock_guard<std::mutex> w(t->wq_mu);
                if ((int)t->wq_items.size() <= t->wq_idle || t->wq_threads >= kMaxWqThreads) continue;
                pop_item(*t, item, &pr);
                t->wq_threads++;
            }
            if (!spawn_wq_thread(k, *t, item, pr)) {
                { std::lock_guard<std::mutex> w(t->wq_mu); t->wq_threads--; t->wq_items.push_front({item, pr}); }
                note_spawn_failed(k, *t, 2);
            }
        }
    }
}
// The admission service (admit_note): each process whose queued requests waited kAdmitDelay without a returning worker
// gets up to `conc` new threads, and is looked at again after another delay while any are left; a kevent queue that
// still has no parked thread gets one.
void wq_admit_loop() {
    WqAdmit& a = wq_admit();
    for (;;) {
        std::vector<std::pair<int, unsigned>> pids;
        Kernel* kp;
        {
            std::unique_lock<std::mutex> g(a.mu);
            a.cv.wait(g, [&] { return !a.due.empty(); });
            auto first = a.due.begin()->second.when;
            for (auto& [p, d] : a.due) first = std::min(first, d.when);
            if (std::chrono::steady_clock::now() < first) { a.cv.wait_until(g, first); continue; }
            const auto now = std::chrono::steady_clock::now();
            for (auto it = a.due.begin(); it != a.due.end();)
                if (it->second.when <= now) { pids.push_back({it->first, it->second.what}); it = a.due.erase(it); } else ++it;
            kp = a.k;
        }
        if (pids.empty() || !kp) continue;
        SpawnRetry& r = spawn_retry();
        std::lock_guard<std::mutex> pass(r.pass_mu);   // workq_forget takes it: never outlive the Kernel
        { std::lock_guard<std::mutex> g(a.mu); if (a.k != kp) continue; }
        Kernel& k = *kp;
        const int conc = admit_conc();
        std::vector<int> again;
        {
            std::lock_guard<std::mutex> g(k.ipc.mu);
            for (auto [pid, what] : pids) {
                Task* t = nullptr;
                for (auto& tp : k.tasks)
                    if (tp && tp->pid == pid && !tp->zombie && !tp->exiting) { t = tp.get(); break; }
                if (!t || !t->wqthread) continue;
                for (int w = 0; w < 2; w++)
                    if (what & (2u << w)) workq_kev_wakeup(k, *t, w, true);   // spawns only if still none is parked
                if (!(what & 1)) continue;
                bool left = false;
                for (int n = 0;; n++) {
                    uint32_t item; int pr;
                    {
                        std::lock_guard<std::mutex> w(t->wq_mu);
                        if ((int)t->wq_items.size() <= t->wq_idle || t->wq_threads >= kMaxWqThreads) break;
                        if (n >= conc) { left = true; break; }
                        pop_item(*t, item, &pr);
                        t->wq_threads++;
                    }
                    g_wqstat[3]++;
                    if (!spawn_wq_thread(k, *t, item, pr)) {
                        { std::lock_guard<std::mutex> w(t->wq_mu); t->wq_threads--; t->wq_items.push_front({item, pr}); }
                        note_spawn_failed(k, *t, 2);   // the retry service owns it now
                        break;
                    }
                }
                if (left) again.push_back(pid);
            }
        }
        if (!again.empty()) {
            std::lock_guard<std::mutex> g(a.mu);
            const auto when = std::chrono::steady_clock::now() + kAdmitDelay;
            for (int pid : again) {
                auto [it, fresh] = a.due.emplace(pid, WqAdmit::Due{when, 1u});
                if (!fresh) it->second.what |= 1u;
            }
        }
    }
}
}  // namespace

void workq_stats_line(const char* label) {
    fprintf(stderr, "[wqstat] %s spawned: overcommit %llu constrained %llu admit %llu kev %llu; deferred: requests %llu kev %llu\n", label,
            (unsigned long long)g_wqstat[0].load(), (unsigned long long)g_wqstat[1].load(), (unsigned long long)g_wqstat[3].load(),
            (unsigned long long)g_wqstat[4].load(), (unsigned long long)g_wqstat[2].load(), (unsigned long long)g_wqstat[5].load());
}

void workq_forget(Kernel& k) {
#ifndef IOS_USER_COOPERATIVE
    SpawnRetry& r = spawn_retry();
    std::lock_guard<std::mutex> pass(r.pass_mu);
    {
        WqAdmit& a = wq_admit();
        std::lock_guard<std::mutex> g(a.mu);
        if (a.k == &k) { a.k = nullptr; a.due.clear(); }
    }
    std::lock_guard<std::mutex> g(r.mu);
    if (r.k == &k) { r.k = nullptr; r.owed.clear(); }
#else
    (void)k;
#endif
}

void register_bsd_workq(SyscallTable& t) {
    t.bsd[367] = sys_workq_open;
    t.bsd[368] = sys_workq_kernreturn;
}

}  // namespace kern
