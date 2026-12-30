// Tells the OS how long a guest thread worked for each frame it presents (Android's performance hints, API 33).
// An emulated frame is short bursts on one CPU thread and the GPU, each waiting for the other, which the kernel's
// governors take for light work: clocks stay low and the game slow. Frames that need more than the target raise
// them; a game that is done in time leaves them down. Nothing on other systems.
// PURPLISH_PERF_HINT=0 turns it off, any other number is the target in milliseconds.
#pragma once
#ifdef __ANDROID__
#include <cstdint>
#include <cstdlib>
#include <dlfcn.h>
#include <time.h>
#include <unistd.h>

namespace plat {
class FrameHint {
    struct Api {
        void* manager = nullptr;
        void* (*create)(void*, const int32_t*, size_t, int64_t) = nullptr;
        int (*report)(void*, int64_t) = nullptr;
        void (*close)(void*) = nullptr;
        int64_t target = 16'666'667;
        Api() {
            if (const char* e = getenv("PURPLISH_PERF_HINT")) target = (int64_t)(atof(e) * 1e6);
            void* lib = target > 0 ? dlopen("libandroid.so", RTLD_NOW) : nullptr;   // stays loaded
            if (!lib) return;
            auto get = (void* (*)())dlsym(lib, "APerformanceHint_getManager");
            create = (decltype(create))dlsym(lib, "APerformanceHint_createSession");
            report = (decltype(report))dlsym(lib, "APerformanceHint_reportActualWorkDuration");
            close = (decltype(close))dlsym(lib, "APerformanceHint_closeSession");
            if (get && create && report && close) manager = get();
        }
    };
    static const Api& api() {
        static const Api a;
        return a;
    }
    static int64_t now(clockid_t c) {
        timespec t{};
        clock_gettime(c, &t);
        return (int64_t)t.tv_sec * 1'000'000'000 + t.tv_nsec;
    }
    // One per presenting thread. The session starts with its eighth frame, so a splash screen makes none.
    struct Thread {
        void* session = nullptr;
        int64_t cpu = 0;
        unsigned frames = 0;
        ~Thread() { if (session) api().close(session); }
    };
    static Thread& self() {
        static thread_local Thread t;
        return t;
    }
    int64_t wall0_, cpu0_;

public:
    // Around the present, on the thread that draws.
    FrameHint() : wall0_(api().manager ? now(CLOCK_MONOTONIC) : 0), cpu0_(wall0_ ? now(CLOCK_THREAD_CPUTIME_ID) : 0) {}
    void done() {
        if (!wall0_) return;
        Thread& t = self();
        const int64_t cpu = now(CLOCK_THREAD_CPUTIME_ID);
        // the thread's own work since the last frame, and its wait for the GPU in this present
        const int64_t wait = now(CLOCK_MONOTONIC) - wall0_ - (cpu - cpu0_), work = cpu - t.cpu + (wait > 0 ? wait : 0);
        t.cpu = cpu;
        if (++t.frames < 8) return;
        if (t.frames == 8) {
            const int32_t tid = gettid();
            t.session = api().create(api().manager, &tid, 1, api().target);
        }
        if (t.session && work > 0) api().report(t.session, work);
    }
};
}  // namespace plat
#endif
