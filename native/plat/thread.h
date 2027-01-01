// Host thread identity. Implemented here (inline); T05 moves call sites. Calling thread only (but
// for thread_cpu_times), thread safe, failures are ignored (a name is a debugging aid).
// On Android pthread_cond_wait may return early after a signal (hostio::interrupt): every wait
// loops on its condition.
#pragma once
#include <cstdint>
#include <pthread.h>
#ifndef __APPLE__
#include <string.h>
#include <sys/prctl.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>
#else
// <mach/thread_act.h> under private names: <mach/mach.h>'s KERN_* macros clash with kern/ipc.
extern "C" int plat_thread_info(unsigned thread, unsigned flavor, int* info, unsigned* count) __asm__("_thread_info");
#endif

namespace plat {
// Linux and Android keep 15 characters; the rest is cut.
inline void set_thread_name(const char* name) {
#ifdef __APPLE__
    pthread_setname_np(name);
#else
    char b[16];
    strncpy(b, name, 15);
    b[15] = 0;
    prctl(PR_SET_NAME, b, 0, 0, 0);
#endif
}
// Process-wide unique id of the calling thread (not a pthread_t).
inline uint64_t thread_id() {
#ifdef __APPLE__
    uint64_t id = 0;
    pthread_threadid_np(nullptr, &id);
    return id;
#else
    return (uint64_t)syscall(SYS_gettid);
#endif
}
// CPU time of another live thread of this process, in microseconds. false: not available.
inline bool thread_cpu_times(pthread_t th, uint64_t* user_us, uint64_t* sys_us) {
#ifdef __APPLE__
    int bi[10] = {};   // thread_basic_info: user_time {sec, usec}, system_time {sec, usec}, ...
    unsigned n = 10;
    if (plat_thread_info(pthread_mach_thread_np(th), 3 /* THREAD_BASIC_INFO */, bi, &n) != 0) return false;
    *user_us = (uint64_t)(uint32_t)bi[0] * 1000000 + (uint32_t)bi[1];
    *sys_us = (uint64_t)(uint32_t)bi[2] * 1000000 + (uint32_t)bi[3];
#elif defined(_WIN32)
    return lx_thread_times((uintptr_t)th, user_us, sys_us) == 0;
#else
    // The thread's clock id is the kernel's: the low two bits pick user + system ticks (0), user ticks (1)
    // or the exact total (2, what pthread_getcpuclockid returns). The ticks only give the split.
    clockid_t c;
    if (pthread_getcpuclockid(th, &c)) return false;
    timespec total{}, both{}, user{};
    if (clock_gettime(c, &total) || clock_gettime(c & ~3, &both) || clock_gettime((c & ~3) | 1, &user)) return false;
    auto us = [](const timespec& t) { return (uint64_t)t.tv_sec * 1000000 + (uint64_t)t.tv_nsec / 1000; };
    const uint64_t all = us(total), u = us(user), b = us(both);
    *user_us = b ? (uint64_t)((__uint128_t)all * (u < b ? u : b) / b) : all;
    *sys_us = all - *user_us;
#endif
    return true;
}
}
