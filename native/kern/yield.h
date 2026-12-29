// Guest yields (swtch_pri, swtch, thread_switch) as on a device with profile::ncpu() cores.
//
// xnu (osfmk/kern/syscall_subr.c): swtch_pri depresses the caller and blocks it while other threads are
// runnable; it runs again when they block or its quantum (10 ms) runs out. On a host with many cores the host's
// own swtch_pri returns at once, so a guest spin-yield loop (OSSpinLock, game loaders) burns a whole host core
// while the thread it waits for runs on another. Here a yielding thread parks while the guest has at least
// ncpu other runnable threads: live guest threads minus those blocked in a kernel wait (the perf wait hooks:
// WaitHub, host poll / kevent / blocking reads, file locks, JIT pool) minus parked yielders. A thread that blocks wakes the parked yielders
// so they re-check. Guest-visible results do not change: a yield may always block, and the device blocks here.
// IOSUSER_YIELD_PARK=0 turns it off.
#pragma once
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <memory>
#include <mutex>
#include <thread>

namespace kern::yield {

inline std::atomic<int> g_live{0};      // guest threads in run_current
inline std::atomic<int> g_blocked{0};   // of those, in a blocking kernel wait
inline std::atomic<int> g_parked{0};    // of those, parked in a yield
inline std::mutex g_mu;
inline std::condition_variable g_cv;
inline thread_local int t_guest = 0;    // 1: a guest thread (Live); 2+: also in a blocking wait (nesting)

bool enabled();   // IOSUSER_YIELD_PARK (default on); kern/mach.cpp

// Os::new_thread_first: the creator waits on FirstRun until the new thread first blocks, parks or exits.
struct FirstRun {
    std::mutex mu;
    std::condition_variable cv;
    bool done = false;
};
inline thread_local std::shared_ptr<FirstRun> t_first_run;   // set on a new thread while its creator waits
inline void first_run_done() {
    if (!t_first_run) return;
    std::shared_ptr<FirstRun> f = std::move(t_first_run);
    { std::lock_guard<std::mutex> g(f->mu); f->done = true; }
    f->cv.notify_all();
}

// Around a blocking wait.
// Host service threads are not counted (t_guest 0). Nested waits count once.
inline void block_begin() {
    first_run_done();
    if (t_guest++ != 1) return;
    g_blocked.fetch_add(1, std::memory_order_relaxed);
    if (g_parked.load(std::memory_order_relaxed)) {
        std::lock_guard<std::mutex> g(g_mu);
        g_cv.notify_all();
    }
}
inline void block_end() {
    if (--t_guest == 1) g_blocked.fetch_sub(1, std::memory_order_relaxed);
}

// A timed sleep inside a guest call.
template <class D> inline void sleep_for(D d) { block_begin(); std::this_thread::sleep_for(d); block_end(); }

struct Live {
    Live() { t_guest = 1; g_live.fetch_add(1, std::memory_order_relaxed); }
    ~Live() {
        first_run_done();
        t_guest = 0;
        g_live.fetch_sub(1, std::memory_order_relaxed);
        if (g_parked.load(std::memory_order_relaxed)) { std::lock_guard<std::mutex> g(g_mu); g_cv.notify_all(); }
    }
};

// Other runnable guest threads, as the caller (one live, unblocked, unparked thread) sees them.
inline int others() {
    return g_live.load(std::memory_order_relaxed) - g_blocked.load(std::memory_order_relaxed) -
           g_parked.load(std::memory_order_relaxed) - 1;
}

// Park while others() >= ncpu, at most `max` (the quantum, or a thread_switch depress time), or until
// `stop()` (exit / kick). Returns others() > 0 afterwards (swtch_pri's result: were others runnable).
template <class Stop>
inline bool park(int ncpu, std::chrono::microseconds max, Stop stop) {
    first_run_done();   // a yield gives the CPU up too
    if (others() < ncpu) return others() > 0;
    auto until = std::chrono::steady_clock::now() + max;
    std::unique_lock<std::mutex> lk(g_mu);
    g_parked.fetch_add(1, std::memory_order_relaxed);
    while (others() + 1 >= ncpu && !stop())   // this thread is counted in g_parked now: +1 undoes its "- 1"
        if (g_cv.wait_until(lk, until) == std::cv_status::timeout) break;
    g_parked.fetch_sub(1, std::memory_order_relaxed);
    return others() > 0;
}

}  // namespace kern::yield
