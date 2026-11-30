// timerq: host timers and timer service loops.
//
// Native: host threads, exactly as before. A cooperative build (ios-web) runs timers from its
// scheduler loop instead, so every host timer goes through here:
// - run_at: a callback timer. fn(deadline) runs at `when` (steady ns, now_ns() base) and returns
//   the next deadline, or 0 to stop. setitimer uses it. Web: a timer-queue entry.
// - service: a long-running loop that sleeps on its own condvar until work or its next deadline
//   (mk_timer TimerService, AppleCLCD vsync, IOKit async sender). Native: a host thread. Web: each
//   such loop has to be split into a step() run by run_at plus a poke where its condvar is
//   notified (listed in web/PHASE1-NOTES.md).
#pragma once
#include <chrono>
#include <cstdint>
#include <functional>
#include <thread>
#include <utility>
#ifdef __APPLE__
#include <pthread.h>
#endif

namespace kern::timerq {

inline uint64_t steady_ns() {
    return (uint64_t)std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
}

#ifndef IOS_USER_COOPERATIVE
// `now` is the clock the deadlines are in (ns).
template <class Now, class Fn> inline void run_at(uint64_t when, Now now, Fn fn) {
    std::thread([when, now, fn]() mutable {
#ifdef __APPLE__
        pthread_setname_np("timer");
#endif
        uint64_t dl = when;
        while (dl) {
            uint64_t n = now();
            if (dl > n) std::this_thread::sleep_for(std::chrono::nanoseconds(dl - n));
            dl = fn(dl);
        }
    }).detach();
}

template <class Fn> inline std::thread service(const char* name, Fn loop) {
    return std::thread([name, loop = std::move(loop)]() mutable {
#ifdef __APPLE__
        pthread_setname_np(name);   // host thread name (Instruments, perf top threads)
#endif
        loop();
    });
}
#else
// ios-web: callback timers go on the scheduler's timer heap (web/sched).
void add_timer(uint64_t when_steady_ns, std::function<uint64_t(uint64_t)> fn);
template <class Now, class Fn> inline void run_at(uint64_t when, Now now, Fn fn) {
    int64_t off = (int64_t)steady_ns() - (int64_t)now();   // caller clock -> steady clock
    add_timer((uint64_t)((int64_t)when + off), [fn, off](uint64_t dl) mutable -> uint64_t {
        uint64_t next = fn((uint64_t)((int64_t)dl - off));
        return next ? (uint64_t)((int64_t)next + off) : 0;
    });
}
// Service loops block on their own condvars and cannot run on one worker: not started yet
// (mk_timer, IOKit async sender, vsync need the step() rewrite, SCHED-SEAMS.md S9).
void service_not_started(const char* name);
template <class Fn> inline std::thread service(const char* name, Fn) { service_not_started(name); return std::thread(); }
#endif

}  // namespace kern::timerq
