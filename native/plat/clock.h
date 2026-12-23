// Host clocks. Implemented here (inline); T05 moves call sites. Thread safe, cannot fail.
// ticks() is mach_absolute_time on Apple and CLOCK_MONOTONIC in the same units elsewhere: 24 MHz
// (125/3 ns per tick), which cpu/dynarmic_a64.cpp assumes for the guest counter. It does not advance
// while the machine sleeps. plat/linux/clock.cpp also defines mach_absolute_time for old call sites.
#pragma once
#include <cstdint>
#include <time.h>
#ifdef __APPLE__
extern "C" uint64_t mach_absolute_time(void);   // as <mach/mach_time.h>, without its macros
#endif

namespace plat {
#if defined(__APPLE__) && defined(__x86_64__)
constexpr uint32_t kTickNumer = 1, kTickDenom = 1;
#else
constexpr uint32_t kTickNumer = 125, kTickDenom = 3;
#endif
inline uint64_t clock_ns(clockid_t id) {
    timespec t{};
    clock_gettime(id, &t);
    return (uint64_t)t.tv_sec * 1000000000ull + (uint64_t)t.tv_nsec;
}
#ifdef __APPLE__
inline uint64_t ticks() { return mach_absolute_time(); }
#else
inline uint64_t ticks() { return clock_ns(CLOCK_MONOTONIC) * kTickDenom / kTickNumer; }
#endif
inline uint64_t ticks_to_ns(uint64_t t) { return (uint64_t)((__uint128_t)t * kTickNumer / kTickDenom); }
inline uint64_t ns_to_ticks(uint64_t ns) { return (uint64_t)((__uint128_t)ns * kTickDenom / kTickNumer); }
inline uint64_t monotonic_ns() { return ticks_to_ns(ticks()); }
inline uint64_t thread_cpu_ns() { return clock_ns(CLOCK_THREAD_CPUTIME_ID); }   // calling thread
inline uint64_t realtime_ns() { return clock_ns(CLOCK_REALTIME); }              // since 1970 UTC
}
