// Dual-mapped (RX + RW alias) code memory for dynarmic, selected with IOS_USER_DUAL_MAP.
// iOS 26+/TXM: no MAP_JIT. The RX region must be "prepared" by an attached debugger
// (brk #0xf00d handshake, see tools/ios-jit-probe/jit26.py) BEFORE it is detached.
// macOS: test mode, MAP_JIT region + vm_remap RW alias, so the split-pointer path is exercised here.
#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <mutex>
#include <thread>
#include <vector>
#include <mach/mach.h>
#include <sys/mman.h>
#include <TargetConditionals.h>

#if TARGET_OS_IPHONE
#include <sys/sysctl.h>
#include <unistd.h>
extern "C" __attribute__((noinline, naked)) void* purplish_jit_prepare(void* addr, size_t len) {
    __asm__ volatile("mov x16, #1\n brk #0xf00d\n ret\n");
}
// A debugger is attached (P_TRACED). Without one, brk #0xf00d would kill the process with SIGTRAP.
static bool jit_traced() {
    int mib[4] = {CTL_KERN, KERN_PROC, KERN_PROC_PID, getpid()};
    struct kinfo_proc kp;
    size_t n = sizeof kp;
    return sysctl(mib, 4, &kp, &n, nullptr, 0) == 0 && (kp.kp_proc.p_flag & P_TRACED);
}
extern "C" int csops(pid_t pid, unsigned int ops, void* useraddr, size_t usersize);
// JIT already granted with no debugger attached now (e.g. LiveContainer launched with JIT, or StikDebug
// enabled it and detached): CS_DEBUGGED is set, the OS is pre-TXM-JIT (< 26), and a MAP_JIT RWX mapping
// works. Then plain RX + RW alias regions need no brk prepare. iOS 26+ (TXM) always needs the debugger.
// The probe only maps and unmaps; it never executes, so it cannot crash.
extern "C" bool purplish_jit_granted(void) {
    // Only a grant is cached: CS_DEBUGGED can appear later (self-JIT helper, TrollStore "Open with JIT").
    static bool cached = false;
    if (cached) return true;
    uint32_t f = 0;
    if (csops(getpid(), 0 /* CS_OPS_STATUS */, &f, sizeof f) != 0 || !(f & 0x10000000u /* CS_DEBUGGED */)) return false;
    char v[32] = {}; size_t vn = sizeof v - 1;
    if (sysctlbyname("kern.osproductversion", v, &vn, nullptr, 0) != 0 || atoi(v) >= 26) return false;
    void* p = mmap(nullptr, 0x4000, PROT_READ | PROT_WRITE | PROT_EXEC, MAP_PRIVATE | MAP_ANON | MAP_JIT, -1, 0);
    if (p == MAP_FAILED) return false;
    munmap(p, 0x4000);
    cached = true;
    fprintf(stderr, "[jit] JIT already granted (CS_DEBUGGED, iOS %s): no debugger needed\n", v);
    return true;
}
#endif

// Block links left to the dispatcher because the target was out of branch range (dynarmic, address_space.cpp).
extern "C" unsigned long long dynarmic_jit_far_links();
extern "C" unsigned long long dynarmic_jit_tail_waste();   // bytes left unused at chunk ends (cumulative)
// Live use by kind and pool-pressure events (dynarmic address_space.cpp).
extern "C" void dynarmic_jit_space_stats(size_t* sc_bytes, size_t* task_bytes, size_t* task_spaces, size_t* tails);
extern "C" void dynarmic_jit_space_stats64(size_t* sc, size_t* task, size_t* ntask, size_t* thr, size_t* nthr);
extern "C" void dynarmic_jit_pressure_stats(unsigned long long* reclaims, unsigned long long* reclaimed_bytes,
                                            unsigned long long* alloc_failures, unsigned long long* small_chunks,
                                            unsigned long long* bails);

namespace {

// One dual-mapped region (RX + RW alias) of `size` bytes.
bool map_region(size_t size, void** rx, void** rw) {
#if TARGET_OS_IPHONE
    const bool traced = jit_traced();
    if (!traced && !purplish_jit_granted()) {
        // No debugger to prepare the region: refuse (callers get no JIT memory, CodeBlock throws
        // bad_alloc) instead of dying on the brk.
        static bool said = false;
        if (!said) { said = true; fprintf(stderr, "[jit] no debugger attached: cannot prepare JIT memory\n"); }
        return false;
    }
    void* x = mmap(nullptr, size, PROT_READ | PROT_EXEC, MAP_PRIVATE | MAP_ANON, -1, 0);
    if (x == MAP_FAILED) return false;
    if (traced) purplish_jit_prepare(x, size);   // granted JIT (no debugger): no prepare needed
    vm_address_t w = 0;
    vm_prot_t cur, max;
    kern_return_t kr = vm_remap(mach_task_self(), &w, size, 0, VM_FLAGS_ANYWHERE, mach_task_self(),
                                (vm_address_t)x, FALSE, &cur, &max, VM_INHERIT_NONE);
    if (kr != KERN_SUCCESS) { fprintf(stderr, "[jit] vm_remap failed %d\n", kr); munmap(x, size); return false; }
    if (mprotect((void*)w, size, PROT_READ | PROT_WRITE) != 0) {
        perror("[jit] mprotect rw alias"); munmap((void*)w, size); munmap(x, size); return false;
    }
    *rx = x;
    *rw = (void*)w;
    return true;
#else
    // macOS test mode: one memory entry mapped twice (RW and RX).
    memory_object_size_t s = size;
    mach_port_t port = MACH_PORT_NULL;
    kern_return_t kr = mach_make_memory_entry_64(mach_task_self(), &s, 0,
        VM_PROT_READ | VM_PROT_WRITE | VM_PROT_EXECUTE | MAP_MEM_NAMED_CREATE, &port, MACH_PORT_NULL);
    if (kr != KERN_SUCCESS) { fprintf(stderr, "[jit] memory entry failed %d\n", kr); return false; }
    vm_address_t w = 0, x = 0;
    kr = vm_map(mach_task_self(), &w, size, 0, VM_FLAGS_ANYWHERE, port, 0, FALSE,
                VM_PROT_READ | VM_PROT_WRITE, VM_PROT_READ | VM_PROT_WRITE, VM_INHERIT_NONE);
    if (kr == KERN_SUCCESS)
        kr = vm_map(mach_task_self(), &x, size, 0, VM_FLAGS_ANYWHERE, port, 0, FALSE,
                    VM_PROT_READ | VM_PROT_EXECUTE, VM_PROT_READ | VM_PROT_EXECUTE, VM_INHERIT_NONE);
    mach_port_deallocate(mach_task_self(), port);
    if (kr != KERN_SUCCESS) { fprintf(stderr, "[jit] vm_map failed %d\n", kr); if (w) munmap((void*)w, size); return false; }
    *rx = (void*)x;
    *rw = (void*)w;
    return true;
#endif
}

// Shared pool: prepared once (iOS: before the debugger detaches), handed out in slices.
// IOSUSER_JIT_POOL_MB: pool size (iOS default 192; macOS default off = one region per chunk).
// Any size works: every JIT chunk has helpers within B/BL range and far block links fall back to
// the dispatcher, so a space's chunks need not be within B/BL range. Placement still keeps most
// links direct: a new chunk goes to the free slice nearest the space's current chunk, and big
// chunks (>= 2 MB: the shared-cache space's 4 MB chunks) come from the top of the pool, small ones
// (per-task 64 KB chunks) from the bottom, so the shared-cache space stays contiguous.
struct Pool {
    std::mutex mu;
    bool init = false, on = false, stats = false;
    char *rx = nullptr, *rw = nullptr;
    size_t size = 0, bump = 0, top = 0, nalloc = 0, nfree = 0, live = 0, peak = 0, next_report = 0;
    struct Slice { size_t off, len; };
    std::vector<Slice> freed;   // sorted by offset, coalesced, never touching `bump` or `top`
    std::chrono::steady_clock::time_point t0;

    void setup() {
        if (init) return;
        init = true;
#if TARGET_OS_IPHONE
        size_t mb = 192;
#else
        size_t mb = 0;
#endif
        if (const char* e = getenv("IOSUSER_JIT_POOL_MB")) mb = (size_t)atol(e);
        stats = getenv("IOSUSER_JIT_STATS") != nullptr;
        t0 = std::chrono::steady_clock::now();
        if (!mb) return;
        size = mb << 20;
        top = size;
        void *x, *w;
        if (!map_region(size, &x, &w)) { fprintf(stderr, "[jit] pool of %zu MB failed\n", mb); return; }
        rx = (char*)x; rw = (char*)w; on = true;
        next_report = 8u << 20;
        fprintf(stderr, "[jit] pool %zu MB ready\n", mb);
        if (stats) {
            // IOSUSER_JIT_STATS_SECS: report interval (default 10 s).
            double every = 10;
            if (const char* e = getenv("IOSUSER_JIT_STATS_SECS")) every = atof(e) > 0 ? atof(e) : 10;
            std::thread([this, every] {
                for (;;) {
                    std::this_thread::sleep_for(std::chrono::duration<double>(every));
                    size_t sc = 0, task = 0, nt = 0, tails = 0;
                    dynarmic_jit_space_stats(&sc, &task, &nt, &tails);
                    unsigned long long rc = 0, rb = 0, af = 0, sm = 0, bl = 0;
                    dynarmic_jit_pressure_stats(&rc, &rb, &af, &sm, &bl);
                    std::lock_guard<std::mutex> g(mu);
                    size_t largest = 0;
                    for (auto& f : freed) largest = f.len > largest ? f.len : largest;
                    if (top > bump && top - bump > largest) largest = top - bump;
                    fprintf(stderr, "[jit] pool @%.0f s: live %.1f MB, high-water %.1f MB of %zu MB, %zu free slices (largest free %.1f MB), far links %llu, "
                                    "chunk tails %.1f MB live (%.1f MB total); SC space %.1f MB, %zu task spaces %.1f MB; "
                                    "reclaims %llu (%.1f MB), alloc failures %llu, smaller chunks %llu, CodeMemoryLow exits %llu\n",
                            secs(), live / 1048576.0, hw() / 1048576.0, size >> 20, freed.size(), largest / 1048576.0, dynarmic_jit_far_links(),
                            tails / 1048576.0, dynarmic_jit_tail_waste() / 1048576.0, sc / 1048576.0, nt, task / 1048576.0,
                            rc, rb / 1048576.0, af, sm, bl);
                    size_t s64 = 0, t64 = 0, nt64 = 0, th64 = 0, nth64 = 0;
                    dynarmic_jit_space_stats64(&s64, &t64, &nt64, &th64, &nth64);
                    if (s64 | t64 | th64)
                        fprintf(stderr, "[jit] a64 spaces: shared %.1f MB, %zu tasks %.1f MB, %zu threads %.1f MB\n",
                                s64 / 1048576.0, nt64, t64 / 1048576.0, nth64, th64 / 1048576.0);
                }
            }).detach();
        }
    }

    size_t hw() const { return bump + (size - top); }   // bytes ever handed out from the two bump ends

    double secs() const {
        return std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
    }

    void report_growth() {
        if (live > peak) peak = live;
        if (!stats || live < next_report) return;
        while (next_report <= live) next_report += 8u << 20;
        fprintf(stderr, "[jit] pool live %zu MB of %zu MB at %.1f s (high-water %zu MB, %zu free slices)\n",
                live >> 20, size >> 20, secs(), hw() >> 20, freed.size());
    }

    // Pick the free slice (or the bump end for this size class) whose placement is nearest to `hint`
    // (offset or SIZE_MAX).
    bool alloc(size_t len, size_t hint, size_t* out) {
        size_t best_i = SIZE_MAX, best_off = 0, best_d = SIZE_MAX;
        auto consider = [&](size_t i, size_t off) {
            size_t d = hint == SIZE_MAX ? off : (off > hint ? off - hint : hint - off);
            if (d < best_d) { best_d = d; best_i = i; best_off = off; }
        };
        for (size_t i = 0; i < freed.size(); i++) {
            const Slice& f = freed[i];
            if (f.len < len) continue;
            // Within the slice, take the end that is closest to the hint.
            if (hint != SIZE_MAX && hint > f.off) {
                size_t off = hint >= f.off + f.len - len ? f.off + f.len - len : hint;
                consider(i, off);
            } else {
                consider(i, f.off);
            }
        }
        const bool big = len >= (2u << 20);
        if (bump + len <= top) consider(SIZE_MAX - 1, big ? top - len : bump);
        if (best_i == SIZE_MAX) return false;
        if (best_i == SIZE_MAX - 1) {
            if (big) top -= len; else bump += len;
            nalloc++;
        } else {
            Slice f = freed[best_i];
            freed.erase(freed.begin() + best_i);
            const size_t head = best_off - f.off, tail = f.off + f.len - (best_off + len);
            size_t at = best_i;
            if (head) freed.insert(freed.begin() + at++, Slice{f.off, head});
            if (tail) freed.insert(freed.begin() + at, Slice{best_off + len, tail});
        }
        *out = best_off;
        live += len;
        report_growth();
        return true;
    }

    void release(size_t off, size_t len) {
        nfree++;
        live -= len;
        auto it = std::lower_bound(freed.begin(), freed.end(), off, [](const Slice& s, size_t o) { return s.off < o; });
        it = freed.insert(it, Slice{off, len});
        // Merge with the next, then the previous neighbour.
        if (it + 1 != freed.end() && it->off + it->len == (it + 1)->off) {
            it->len += (it + 1)->len;
            freed.erase(it + 1);
        }
        if (it != freed.begin() && (it - 1)->off + (it - 1)->len == it->off) {
            (it - 1)->len += it->len;
            it = freed.erase(it) - 1;
        }
        // A free slice touching either bump end goes back to the bump area.
        if (it->off + it->len == bump) {
            bump = it->off;
            freed.erase(it);
        } else if (it->off == top) {
            top += it->len;
            freed.erase(it);
        }
    }
};
Pool g_pool;

#if TARGET_OS_IPHONE
// Prepare the pool during image init, while the launch debugger is attached (apprt detaches it before
// the emulator starts). This used to be a side effect of dynarmic's spin lock static initializer, which
// now builds its code lazily. Without a debugger the pool stays off (purplish_jit_pool_usage is false).
struct PoolEarlySetup {
    PoolEarlySetup() { std::lock_guard<std::mutex> g(g_pool.mu); g_pool.setup(); }
} g_pool_early;
#endif

}  // namespace

extern "C" bool oaknut_dual_map_alloc(size_t size, const void* near_hint, void** rx, void** rw) {
    std::lock_guard<std::mutex> g(g_pool.mu);
    g_pool.setup();
    if (!g_pool.on) return map_region(size, rx, rw);
    size = (size + 0x3fff) & ~(size_t)0x3fff;
    size_t hint = SIZE_MAX;
    if (near_hint && (const char*)near_hint >= g_pool.rx && (const char*)near_hint <= g_pool.rx + g_pool.size)
        hint = (size_t)((const char*)near_hint - g_pool.rx);
    size_t off;
    if (!g_pool.alloc(size, hint, &off)) {
        // The caller (dynarmic AddChunk) reclaims idle task spaces and retries smaller: log the 1st, 2nd,
        // 4th, ... failure only.
        static unsigned long long fails = 0;
        const unsigned long long k = ++fails;
        if ((k & (k - 1)) != 0) return false;
        size_t largest = 0;
        for (auto& f : g_pool.freed) largest = f.len > largest ? f.len : largest;
        fprintf(stderr, "[jit] pool exhausted (%zu of %zu MB live, asked %zu KB; high-water %zu MB, fresh %zu freed-total %zu, "
                "%zu free slices, largest %zu KB)\n",
                g_pool.live >> 20, g_pool.size >> 20, size >> 10, g_pool.hw() >> 20, g_pool.nalloc, g_pool.nfree,
                g_pool.freed.size(), largest >> 10);
        return false;
    }
    *rx = g_pool.rx + off; *rw = g_pool.rw + off;
    return true;
}

extern "C" void oaknut_dual_map_free(void* rx, void* rw, size_t size) {
    std::lock_guard<std::mutex> g(g_pool.mu);
    if (!g_pool.on) {
        if (rw) munmap(rw, size);
        if (rx) munmap(rx, size);
        return;
    }
    size = (size + 0x3fff) & ~(size_t)0x3fff;
    g_pool.release((size_t)((char*)rx - g_pool.rx), size);
}

// Late attach (StikDebug attaches after the app has launched): set the pool up now if the image-init
// attempt found no debugger. Call only while a debugger that handles brk #0xf00d is attached.
extern "C" bool purplish_jit_pool_setup_late(void) {
    std::lock_guard<std::mutex> g(g_pool.mu);
    if (!g_pool.on) { g_pool.init = false; g_pool.setup(); }
    return g_pool.on;
}

// Pool use for diagnostics (IOSUSER_JIT_STATS); returns false when no pool is in use.
extern "C" bool purplish_jit_pool_usage(size_t* live, size_t* high_water, size_t* size) {
    std::lock_guard<std::mutex> g(g_pool.mu);
    if (!g_pool.on) return false;
    *live = g_pool.live; *high_water = g_pool.hw(); *size = g_pool.size;
    return true;
}
