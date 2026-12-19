// Kernel workqueues for iOS 4's libSystem (xnu-1504 item-queue protocol).
//
// libSystem keeps its own per-priority work item lists and hands items to the kernel with
// workq_kernreturn(WQOPS_QUEUE_ADD, item, affinity, prio). The kernel runs each item on a
// workqueue thread, entering the registered wqthread entry (start_wqthread -> _pthread_wqthread):
//   r0 = pthread self (top of the new stack), r1 = thread port, r2 = stack base (above the guard),
//   r3 = item, r4 = reuse (0 = fresh thread, 1 = recycled), sp = self.
// When the item is done the thread calls WQOPS_THREAD_RETURN: the kernel either re-enters
// wqthread with the next item (reuse = 1, same stack) or parks the thread.
#include <cerrno>
#include <TargetConditionals.h>
#include <chrono>
#include <cstdio>
#include <memory>

#include "kern/kernel.h"
#include "kern/abi64.h"

namespace kern {
namespace {

constexpr int kQueueAdd = 1, kQueueRemove = 2, kThreadReturn = 4, kSetConc = 8;
// iOS 6 'new SPI' (xnu-2107): the kernel is asked for threads (no item); each runs libdispatch's
// worker once with flags = NEWSPI | priority index | REUSE.
constexpr int kQueueNewSpiSupp = 0x10, kQueueReqThreads = 0x20;
constexpr uint32_t kFlagReuse = 0x20000, kFlagNewSpi = 0x40000;
constexpr uint32_t kStackSize = 512 * 1024, kGuard = 0x1000;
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

// New workqueue thread for `item`. Ipc::mu held, wq_mu not; the caller counted it in t.wq_threads.
bool spawn_wq_thread(Kernel& k, Task& t, uint32_t item, int prio = 0) {
    uint32_t pth = (t.pthsize + mem::kPageMask) & ~mem::kPageMask;
    int err;
    uint32_t base = k.do_mmap(0, kGuard + kStackSize + pth, 3, 0x1002, -1, 0, err);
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
    if (!ok) { t.wq_threads--; t.wq_items.push_front({item, back_prio}); }
    return ok;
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
    std::unique_lock<std::mutex> lk(t.wq_mu);
    if ((int)a[0] == kQueueNewSpiSupp) return Ret::ok(0);
    if ((int)a[0] == kQueueReqThreads) {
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
            if (t.wq_threads < kMaxWqThreads) {
                uint32_t item; int pr;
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
        // Host thread pressure: every guest thread is a host thread, and iOS caps an app's threads (iOS 9 boots
        // ~950 at peak, ~470 of them workqueue threads parked here). Past the threshold a parked thread retires
        // after kPressureIdle instead of the 5 s window, waking in slices to see the pressure change.
        static const int pressure = [] {   // IOSUSER_WQ_PRESSURE=<host threads> (0 = off); iPhone host default 500
            const char* e = getenv("IOSUSER_WQ_PRESSURE");
#if TARGET_OS_IPHONE
            return e ? atoi(e) : 500;
#else
            return e ? atoi(e) : 0;
#endif
        }();
        constexpr auto kPressureIdle = std::chrono::milliseconds(500);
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

void register_bsd_workq(SyscallTable& t) {
    t.bsd[367] = sys_workq_open;
    t.bsd[368] = sys_workq_kernreturn;
}

}  // namespace kern
