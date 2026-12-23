// Host thread identity. Implemented here (inline); T05 moves call sites. Calling thread only,
// thread safe, failures are ignored (a name is a debugging aid).
// On Android pthread_cond_wait may return early after a signal (hostio::interrupt): every wait
// loops on its condition.
#pragma once
#include <cstdint>
#include <pthread.h>
#ifndef __APPLE__
#include <string.h>
#include <sys/prctl.h>
#include <sys/syscall.h>
#include <unistd.h>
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
}
