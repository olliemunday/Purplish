// plat/thread.h thread_cpu_times(): another thread's CPU time against that thread's own clock.
// Build: ninja thread_test (Mac and Linux).
#include <atomic>
#include <cstdio>
#include <thread>
#include <unistd.h>

#include "plat/clock.h"
#include "plat/thread.h"

int main() {
    std::atomic<uint64_t> own_ns{0};
    std::atomic<bool> stop{false}, idle{false};
    std::thread worker([&] {
        usleep(0);   // makes it known to the Windows layer
        while (plat::thread_cpu_ns() < 300000000) {}
        for (int i = 0; i < 2000; i++) (void)getppid();   // some system time
        own_ns = plat::thread_cpu_ns();
        idle = true;
        while (!stop) usleep(1000);
    });
    while (!idle) usleep(1000);
    uint64_t u = 0, s = 0;
    const bool ok = plat::thread_cpu_times(worker.native_handle(), &u, &s);
    stop = true;
    worker.join();
    const uint64_t own = own_ns / 1000, total = u + s;
    const bool pass = ok && total + 5000 >= own && total <= own + 50000;
    printf("thread_test: user %llu us + system %llu us, the thread's own clock %llu us: %s\n", (unsigned long long)u,
           (unsigned long long)s, (unsigned long long)own, pass ? "pass" : "FAIL");
    return !pass;
}
