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
#include <cstring>
#include <mutex>
#include <thread>
#include <string>
#include <utility>
#include <vector>
#include <cerrno>
#include <cstdarg>
#include <fcntl.h>
#ifdef __APPLE__
#include <mach/mach.h>
#include <mach/machine.h>
#endif
#include <atomic>
#ifdef __APPLE__
#include <os/proc.h>
#else
#include "plat/jitmem.h"    // the pool's RW + RX views, and give-back
#include "plat/meminfo.h"   // the governor's footprint and available memory
#ifndef __APPLE__
#include "plat/hostinfo.h"  // RAM size, for the default pool
#endif
#endif
#include <sys/mman.h>
#include <TargetConditionals.h>
#include "plat/thread.h"
#include "plat/platform.h"
void pcprof_start();
#include <atomic>
// iOS 26+ (TXM/SPTM) RW-alias drop gate: the launch probe's alias-drop step (purplish_jit_pool_probe) sets 1 when the
// drop left code running and the alias writable, -1 when it failed or an earlier launch died in it. 0 = not run.
static std::atomic<int> g_alias_drop_probe{0};   // pcprof.cpp: guest-code sampling profiler (Documents/pcprof trigger)
#ifdef __APPLE__
extern "C" kern_return_t mach_vm_remap_new(vm_map_t, mach_vm_address_t*, mach_vm_size_t, mach_vm_offset_t, int, mach_port_t,
                                           mach_vm_address_t, boolean_t, vm_prot_t*, vm_prot_t*, vm_inherit_t);
#endif

#include <pthread.h>
#ifdef __APPLE__
#include <sys/sysctl.h>
#endif
#include <unistd.h>

// ---- Code-write modes ----
// dual (default): RX view + RW alias, always writable. Chips before A15, iOS 16 (no TXM), and iOS 26+ (the debugger prepares the RX view).
// flip (A15+ chips, TXM/SPTM, iOS 17-25; TrollStore, jailbreak and sideloaded builds): DolphiniOS's way on iOS. One plain mapping (rw == rx);
//   every page is RX except while a thread writes it. There the RX + RW-alias dual map dies at the first call into the
//   pool (iPhone 15 Pro Max, iOS 17.0, 2026-12-12): a page writable through one mapping and executable through another.
//   A code write inside oaknut::JitWriteScope (oaknut_jit_write_begin/end) faults; flip_fault makes that page RW and
//   records it; when the thread's outermost scope ends its pages go back to RX (mprotect, allowed with CS_DEBUGGED).
//   A thread that runs into a page while it is RW faults too and waits until it is RX again.
// mapjit (PURPLISH_JIT_MODE=mapjit only): one MAP_JIT region, per-thread RW/RX switch like JavaScriptCore.
// PURPLISH_JIT_MODE=dual|flip|mapjit overrides the choice (macOS: flip and mapjit are test modes for those paths).
// Off Apple there is only "dual": plat/jitmem.h gives the two views and nothing ever changes a page's protection.
#include <sched.h>
#include <signal.h>
#ifdef __APPLE__
#include <sys/ucontext.h>
#endif
namespace {
enum : int { kWxDual = 0, kWxMapJit = 1, kWxFlip = 2 };
int g_wx = kWxDual;
#ifdef __APPLE__
thread_local int t_jit_depth = 0;
#if TARGET_OS_IPHONE
// The per-thread switch libpthread uses (pthread_jit_write_with_callback_np): commpage byte 0x10c says which
// register (1 APRR, 2/3 SPRR; anything else: not supported here), 0x110 / 0x118 hold its RW / RX values.
constexpr uint64_t kCommJitKind = 0xFFFFFC10CULL, kCommJitRW = 0xFFFFFC110ULL, kCommJitRX = 0xFFFFFC118ULL;
uint8_t g_jit_kind = 0;
uint8_t comm_jit_kind() { return *reinterpret_cast<volatile uint8_t*>(kCommJitKind); }
inline void jit_thread_rw(bool rw) {
    const uint64_t v = *reinterpret_cast<volatile uint64_t*>(rw ? kCommJitRW : kCommJitRX);
    if (g_jit_kind == 1) __asm__ volatile("dmb ishst\n msr S3_4_C15_C2_7, %0\n isb" ::"r"(v) : "memory");
    else __asm__ volatile("dmb ishst\n msr S3_6_C15_C1_5, %0\n isb" ::"r"(v) : "memory");
}
#else
inline void jit_thread_rw(bool rw) { pthread_jit_write_protect_np(rw ? 0 : 1); }
#endif

// ---- flip mode state ----
constexpr size_t kFlipPg = 0x4000;
char* g_flip_base = nullptr;
size_t g_flip_size = 0;
std::atomic<uint16_t>* g_flip_writers = nullptr;   // per page: threads that made it RW and are still in their scope
std::atomic<int> g_flip_lock{0};                   // page state changes (writers count + mprotect) are one step
constexpr uint32_t kFlipList = 256;
struct FlipList { uint32_t n; uint32_t pg[kFlipList]; };
thread_local FlipList t_flip;                       // pages this thread made RW in its current scope
thread_local uint32_t t_flip_spins = 0;             // instruction faults in a row on a page nobody writes
struct sigaction g_flip_old_bus, g_flip_old_segv;
std::atomic<unsigned long long> g_flip_rw{0}, g_flip_waits{0};
void flip_lock() { while (g_flip_lock.exchange(1, std::memory_order_acquire)) {} }
void flip_unlock() { g_flip_lock.store(0, std::memory_order_release); }
// Under flip_lock: this thread's pages back to RX where it was the last writer.
void flip_release_locked() {
    for (uint32_t i = 0; i < t_flip.n; i++) {
        const uint32_t p = t_flip.pg[i];
        if (g_flip_writers[p].fetch_sub(1, std::memory_order_acq_rel) == 1)
            mprotect(g_flip_base + (size_t)p * kFlipPg, kFlipPg, PROT_READ | PROT_EXEC);
    }
    t_flip.n = 0;
}
void flip_release() {
    if (!t_flip.n) return;
    flip_lock();
    flip_release_locked();
    flip_unlock();
}
void flip_chain(int sig, siginfo_t* si, void* ctx) {
    const struct sigaction& o = sig == SIGBUS ? g_flip_old_bus : g_flip_old_segv;
    if ((o.sa_flags & SA_SIGINFO) && o.sa_sigaction) { o.sa_sigaction(sig, si, ctx); return; }
    if (o.sa_handler != SIG_DFL && o.sa_handler != SIG_IGN && o.sa_handler) { o.sa_handler(sig); return; }
    struct sigaction d = {};
    d.sa_handler = SIG_DFL;
    sigaction(sig, &d, nullptr);   // returning re-runs the faulting instruction: the default crash
}
// A fault flip mode handles (page made RW for a writer, or waited for): true. Else the caller's crash path.
bool flip_handle(siginfo_t* si, void* ctx) {
    const uint64_t far = (uint64_t)si->si_addr, base = (uint64_t)g_flip_base;
    if (g_wx == kWxFlip && far >= base && far < base + g_flip_size) {
        const uint32_t p = (uint32_t)((far - base) / kFlipPg);
        const uint32_t esr = ((ucontext_t*)ctx)->uc_mcontext->__es.__esr, ec = esr >> 26;
        const bool data = ec == 0x24 || ec == 0x25, write = data && (esr & (1u << 6)), fetch = ec == 0x20 || ec == 0x21;
        if (write && t_jit_depth > 0) {
            // A store that crosses into the next page (an 8-byte literal at a 4-byte-aligned end of page) reports the
            // first page's address every time: that page and the next one turn RW together.
            const uint32_t last = (far & (kFlipPg - 1)) >= kFlipPg - 64 && (size_t)(p + 1) * kFlipPg < g_flip_size ? p + 1 : p;
            flip_lock();
            if (t_flip.n + 2 > kFlipList) flip_release_locked();   // full: earlier pages back to RX (re-fault if written again)
            int r = 0;
            for (uint32_t q = p; q <= last; q++) {
                bool mine = false;
                for (uint32_t i = 0; i < t_flip.n && !mine; i++) mine = t_flip.pg[i] == q;
                if (!mine) {
                    t_flip.pg[t_flip.n++] = q;
                    g_flip_writers[q].fetch_add(1, std::memory_order_acq_rel);
                }
                r |= mprotect(g_flip_base + (size_t)q * kFlipPg, kFlipPg, PROT_READ | PROT_WRITE);
            }
            flip_unlock();
            g_flip_rw.fetch_add(1, std::memory_order_relaxed);
            if (r == 0) return true;
        } else if (fetch || (data && !write)) {
            // Ran into a page another thread is writing: wait until it is RX again, then run it. A page that keeps
            // faulting with no writer does not run code at all: crash (bounded spin).
            if (g_flip_writers[p].load(std::memory_order_acquire)) {
                g_flip_waits.fetch_add(1, std::memory_order_relaxed);
                while (g_flip_writers[p].load(std::memory_order_acquire)) sched_yield();
                t_flip_spins = 0;
                return true;
            }
            if (++t_flip_spins < 2000) { sched_yield(); return true; }   // lost a race with the flip back to RX
            t_flip_spins = 0;
        }
    }
    return false;
}
void flip_fault(int sig, siginfo_t* si, void* ctx) {
    if (!flip_handle(si, ctx)) flip_chain(sig, si, ctx);
}
void flip_install() {
    struct sigaction sa = {};
    sa.sa_sigaction = flip_fault;
    sa.sa_flags = SA_SIGINFO;
    sigemptyset(&sa.sa_mask);
    sigaction(SIGBUS, &sa, &g_flip_old_bus);
    sigaction(SIGSEGV, &sa, &g_flip_old_segv);
}
#endif  // __APPLE__
}  // namespace

#ifdef __APPLE__

extern "C" void oaknut_jit_write_begin(void) {
    if (g_wx == kWxDual) return;
    if (t_jit_depth++ == 0) {
        if (g_wx == kWxMapJit) jit_thread_rw(true);
        else t_flip.n = 0;   // also makes the thread's TLS exist before the fault handler touches it
    }
}
extern "C" void oaknut_jit_write_end(void) {
    if (g_wx == kWxDual || t_jit_depth <= 0 || --t_jit_depth) return;
    if (g_wx == kWxMapJit) jit_thread_rw(false);
    else flip_release();
}
extern "C" int oaknut_jit_write_depth(void) { return t_jit_depth; }
extern "C" void oaknut_jit_write_restore(int depth) {
    if (g_wx == kWxDual || t_jit_depth == depth) return;
    const bool was = t_jit_depth > 0, now = depth > 0;
    t_jit_depth = depth;
    if (was == now) return;
    if (g_wx == kWxMapJit) jit_thread_rw(now);
    else if (!now) flip_release();
}
extern "C" const char* purplish_jit_mode(void) {
    return g_wx == kWxMapJit ? "MAP_JIT (per-thread RW/RX)" : g_wx == kWxFlip ? "flip (one mapping, pages RW only while written)"
                                                                             : "dual map (RX + RW alias)";
}
#else
// The write view is always writable: dynarmic's write scopes have nothing to do.
extern "C" void oaknut_jit_write_begin(void) {}
extern "C" void oaknut_jit_write_end(void) {}
extern "C" int oaknut_jit_write_depth(void) { return 0; }
extern "C" void oaknut_jit_write_restore(int) {}
extern "C" const char* purplish_jit_mode(void) { return "dual map (memfd RX + RW views)"; }
#endif
// Why that mode (chip, OS, switch kind, mmap result): set at pool setup, which runs at image init before run.log exists.
static char g_mode_why[200] = "pool not set up";
extern "C" const char* purplish_jit_mode_reason(void) { return g_mode_why; }
// Start-up step trail: one line appended to <home>/Documents/stage.log (apprt/ios/main.mm stage()) before each risky
// JIT step, written straight to the file so a launch iOS kills outright still shows how far it got (next launch logs it).
static void jit_step(const char* fmt, ...) __attribute__((format(printf, 1, 2)));
static void jit_step(const char* fmt, ...) {
    // macOS (tests): only with PURPLISH_STAGE_LOG=<file>.
    const char* sp = getenv("PURPLISH_STAGE_LOG");
    const char* h = getenv("HOME");
#if !TARGET_OS_IPHONE
    if (!sp) return;
#endif
    if (!sp && !h) return;
    char line[256];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(line, sizeof line - 1, fmt, ap);
    va_end(ap);
    if (n < 0) return;
    if (n > (int)sizeof line - 2) n = sizeof line - 2;
    line[n++] = '\n';
    char path[1024];
    if (sp) strlcpy(path, sp, sizeof path);
    else snprintf(path, sizeof path, "%s/Documents/stage.log", h);
    int fd = open(path, O_WRONLY | O_CREAT | O_APPEND, 0644);
    if (fd >= 0) { write(fd, line, (size_t)n); close(fd); }
}

#if TARGET_OS_IPHONE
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
#if TARGET_OS_SIMULATOR
    // iOS Simulator (UI testing): a macOS process, RX + RW-alias JIT memory needs no grant.
    return cached = true;
#endif
    uint32_t f = 0;
    if (csops(getpid(), 0 /* CS_OPS_STATUS */, &f, sizeof f) != 0 || !(f & 0x10000000u /* CS_DEBUGGED */)) return false;
    char v[32] = {}; size_t vn = sizeof v - 1;
    // Tried 2026-12-21 on iOS 27.0.1 (16 Pro, LiveContainer): flip with CS_DEBUGGED alone, no debugger: pool check
    // signal -10, code does not run. iOS 26+ needs the debugger-blessed dual map.
    if (sysctlbyname("kern.osproductversion", v, &vn, nullptr, 0) != 0 || atoi(v) >= 26) return false;
    // Pre-iOS 26, CS_DEBUGGED alone lets the pool run code: the RX + RW-alias dual map before TXM, a single-mapping pool
    // (flip / MAP_JIT) on TXM chips (Pool::setup). No MAP_JIT probe here: iOS allows one MAP_JIT region per process, the pool needs it.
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
extern "C" size_t dynarmic_jit_chunk_floor();     // smallest chunk that fits the block this thread is translating (0: none)
extern "C" void dynarmic_jit_set_chunk_cap(size_t bytes);   // largest chunk to ask for (0 = no limit)
extern "C" void dynarmic_set_shared_cap(size_t bytes);    // A32 shared-cache space cap (0 = none)
extern "C" unsigned long long dynarmic_jit_sc_overflow();  // shared-cache blocks put in task spaces past the cap
extern "C" void dynarmic_jit_site_stats(unsigned long long* fills, unsigned long long* never, unsigned long long* unlinks, unsigned long long* relinks);
extern "C" void dynarmic_jit_par_stats(unsigned long long* out, size_t n);

namespace {

#ifdef __APPLE__
constexpr uintptr_t kBlessLimit = 0x1000000000;   // 64 GB: what a 9-hex-digit bless address reaches
#endif

// One dual-mapped region (RX + RW alias) of `size` bytes.
// allow_high = false: on the TXM debugger path, fail rather than place the region above 64 GB (caller shrinks first).
bool map_region(size_t size, void** rx, void** rw, bool allow_high = true) {
#if TARGET_OS_IPHONE
    const bool traced = jit_traced();
    if (!traced && !purplish_jit_granted()) {
        // No debugger to prepare the region: refuse (callers get no JIT memory, CodeBlock throws
        // bad_alloc) instead of dying on the brk.
        static bool said = false;
        if (!said) { said = true; fprintf(stderr, "[jit] no debugger attached: cannot prepare JIT memory\n"); }
        return false;
    }
    // Only iOS 26+ (TXM) needs the debugger to prepare the region. Before that CS_DEBUGGED is enough, and the brk
    // would kill us under a debugger that does not speak the protocol (self-JIT helper, TrollStore "Open with JIT").
    static const bool txm = [] { char v[32] = {}; size_t vn = sizeof v - 1;
                                 return sysctlbyname("kern.osproductversion", v, &vn, nullptr, 0) != 0 || atoi(v) >= 26; }();
    void* x = MAP_FAILED;
    if (traced && txm) {
        // StikJIT up to a9ccad9 (built-in helper; the StikDebug app too) blesses with 9 hex address digits: a region
        // at or above 64 GB is blessed at the wrong address and never runs code (iOS 27, 1 GB pool at 0x7000000000:
        // the pool check hung; a 16-digit helper build still failed there on iOS 27.0.1, 12-16). Walk the VM map for a
        // real hole below 64 GB, from 4 GB up: iOS 27 fills 8-64 GB, the free space is just under the shared cache
        // (0x180000000), which the old 1 GB-step hints from 8 GB never tried.
        vm_address_t cur = 0x100000000;
        while (x == MAP_FAILED && cur + size <= kBlessLimit) {
            vm_address_t ra = cur; vm_size_t rs = 0;
            vm_region_basic_info_data_64_t info; mach_msg_type_number_t cnt = VM_REGION_BASIC_INFO_COUNT_64;
            mach_port_t obj = MACH_PORT_NULL;
            kern_return_t kr = vm_region_64(mach_task_self(), &ra, &rs, VM_REGION_BASIC_INFO_64,
                                            (vm_region_info_t)&info, &cnt, &obj);
            if (kr != KERN_SUCCESS) ra = kBlessLimit;            // no region above cur: hole runs to the limit
            if (ra > cur && ra - cur >= size) {
                void* p = mmap((void*)cur, size, PROT_READ | PROT_EXEC, MAP_PRIVATE | MAP_ANON, -1, 0);
                if (p == (void*)cur) { x = p; break; }
                if (p != MAP_FAILED) munmap(p, size);           // raced: something took the hole
            }
            if (kr != KERN_SUCCESS) break;
            cur = ra + rs;
        }
        if (x == MAP_FAILED) {
            fprintf(stderr, "[jit] no %zu MB hole below 64 GB%s\n", size >> 20, allow_high ? ": pool goes above, bless may miss it" : "");
            if (!allow_high) return false;
        }
    }
    if (x == MAP_FAILED) x = mmap(nullptr, size, PROT_READ | PROT_EXEC, MAP_PRIVATE | MAP_ANON, -1, 0);
    if (x == MAP_FAILED) return false;
    if (traced && txm && !purplish_jit_prepare(x, size))
        fprintf(stderr, "[jit] the debugger refused some pages of the %zu MB region at %p\n", size >> 20, x);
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
#elif defined(__APPLE__)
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
#else
    plat::JitRegion r;
    if (!plat::jit_map(size, nullptr, &r)) {
        fprintf(stderr, "[jit] cannot map %zu KB of RW + RX memory: %s\n", size >> 10, strerror(errno));
        return false;
    }
    *rx = r.rx;
    *rw = r.rw;
    return true;
#endif
}

#ifdef __APPLE__
// Crash safety for the single-mapping modes: <home>/Documents/jitmode.trying names the mode whose pool check is
// running (purplish_jit_pool_verify); a launch killed there leaves it, and the next launch moves it to jitmode.died.
// A mode listed in jitmode.died is not picked again (delete the file to retry it).
std::string jitmode_file(const char* name) {
    const char* h = getenv("HOME");
    return std::string(h ? h : ".") + "/Documents/" + name;
}
std::string read_file(const std::string& path) {
    std::string r;
    if (FILE* f = fopen(path.c_str(), "r")) { char b[256]; size_t n; while ((n = fread(b, 1, sizeof b, f))) r.append(b, n); fclose(f); }
    return r;
}
void mode_died(const char* m) {
    if (FILE* f = fopen(jitmode_file("jitmode.died").c_str(), "a")) { fprintf(f, "%s\n", m); fclose(f); }
}
const char* mode_name(int m) { return m == kWxFlip ? "flip" : m == kWxMapJit ? "mapjit" : "dual"; }

// Pick the pool's code-write mode (see "Code-write modes" above). Flip is automatic on TXM chips before iOS 26 in every
// iOS build; MAP_JIT only in builds configured with IOS_USER_MAPJIT_AUTO (the TrollStore / jailbreak core).
int pick_mode() {
    const char* e = getenv("PURPLISH_JIT_MODE");
    auto why = [](int r, const char* fmt, auto... a) { snprintf(g_mode_why, sizeof g_mode_why, fmt, a...); return r; };
    if (e && !strcmp(e, "dual")) return why(kWxDual, "PURPLISH_JIT_MODE=dual");
    const std::string trying = read_file(jitmode_file("jitmode.trying"));
    if (!trying.empty()) {
        std::string m = trying.substr(0, trying.find('\n'));
        mode_died(m.c_str());
        remove(jitmode_file("jitmode.trying").c_str());
        fprintf(stderr, "[jit] %s mode died in its pool check on an earlier launch\n", m.c_str());
    }
    const std::string died = read_file(jitmode_file("jitmode.died"));
    auto dead = [&](int m) { return died.find(std::string(mode_name(m)) + "\n") != std::string::npos; };
    char v[32] = {}; size_t vn = sizeof v - 1;
    sysctlbyname("kern.osproductversion", v, &vn, nullptr, 0);
    uint32_t fam = 0; size_t fn = sizeof fam;
    sysctlbyname("hw.cpufamily", &fam, &fn, nullptr, 0);
    if (e && !strcmp(e, "flip")) return why(kWxFlip, "PURPLISH_JIT_MODE=flip (iOS %s, cpufamily %#x)", v, fam);
    bool switch_ok = false;
#if TARGET_OS_IPHONE && !TARGET_OS_SIMULATOR
    jit_step("jit: reading the per-thread JIT switch (commpage)");
    g_jit_kind = comm_jit_kind();
    const uint64_t vrw = *reinterpret_cast<volatile uint64_t*>(kCommJitRW), vrx = *reinterpret_cast<volatile uint64_t*>(kCommJitRX);
    switch_ok = g_jit_kind >= 1 && g_jit_kind <= 3 && vrw && vrx && vrw != vrx;
#else
    switch_ok = !PURPLISH_PHONE_HOST;   // macOS: pthread_jit_write_protect_np
#endif
    if (e && !strcmp(e, "mapjit"))
        return switch_ok ? why(kWxMapJit, "PURPLISH_JIT_MODE=mapjit (iOS %s, cpufamily %#x)", v, fam)
                         : why(kWxDual, "PURPLISH_JIT_MODE=mapjit, but no known per-thread JIT switch");
#if TARGET_OS_IPHONE && !TARGET_OS_SIMULATOR
    if (atoi(v) >= 26) return why(kWxDual, "iOS %s: TXM debugger path", v);
    // TXM arrived with iOS 17: on iOS 16 an A15/A16 is a PPL chip like the A14, and the dual map runs code there.
    if (atoi(v) < 17) return why(kWxDual, "iOS %s, cpufamily %#x: before TXM (iOS 16)", v, fam);
    switch (fam) {   // chips before A15 have no TXM/SPTM: the dual map runs code there
    case CPUFAMILY_ARM_SWIFT: case CPUFAMILY_ARM_CYCLONE: case CPUFAMILY_ARM_TYPHOON: case CPUFAMILY_ARM_TWISTER:
    case CPUFAMILY_ARM_HURRICANE: case CPUFAMILY_ARM_MONSOON_MISTRAL: case CPUFAMILY_ARM_VORTEX_TEMPEST:
    case CPUFAMILY_ARM_LIGHTNING_THUNDER: case CPUFAMILY_ARM_FIRESTORM_ICESTORM:
        return why(kWxDual, "iOS %s, cpufamily %#x: chip before TXM", v, fam);
    default: break;
    }
    // TXM chip before iOS 26: flip (DolphiniOS's way; needs only CS_DEBUGGED, so sideloaded builds with StikDebug
    // too), then MAP_JIT (TrollStore / jailbreak core only: needs dynamic-codesigning), then the dual map, skipping
    // modes that died here.
    if (!dead(kWxFlip)) return why(kWxFlip, "iOS %s, cpufamily %#x: TXM chip", v, fam);
#ifndef PURPLISH_MAPJIT_AUTO
    switch_ok = false;
#endif
    if (!dead(kWxMapJit) && switch_ok) return why(kWxMapJit, "iOS %s, cpufamily %#x: TXM chip, flip died here before", v, fam);
    return why(kWxDual, "iOS %s, cpufamily %#x: TXM chip, flip and MAP_JIT died here before", v, fam);
#else
    (void)dead;
    return why(kWxDual, "default");
#endif
}

// One plain mapping for flip mode: RX, pages turn RW only while written (flip_fault).
bool map_flip_region(size_t size, void** rx, void** rw) {
#if TARGET_OS_IPHONE
    if (!jit_traced() && !purplish_jit_granted()) return false;
#endif
    void* p = mmap(nullptr, size, PROT_READ | PROT_EXEC, MAP_PRIVATE | MAP_ANON, -1, 0);
    if (p == MAP_FAILED) { fprintf(stderr, "[jit] flip pool of %zu MB: %s\n", size >> 20, strerror(errno)); return false; }
    *rx = *rw = p;
    return true;
}

// One MAP_JIT region, readable, writable and executable; each thread sees it RW or RX (jit_thread_rw).
bool map_jit_region(size_t size, void** rx, void** rw) {
#if TARGET_OS_IPHONE
    if (!jit_traced() && !purplish_jit_granted()) return false;
#endif
    void* p = mmap(nullptr, size, PROT_READ | PROT_WRITE | PROT_EXEC, MAP_PRIVATE | MAP_ANON | MAP_JIT, -1, 0);
    if (p == MAP_FAILED) { fprintf(stderr, "[jit] MAP_JIT pool of %zu MB: %s\n", size >> 20, strerror(errno)); return false; }
    *rx = *rw = p;
    return true;
}
#endif  // __APPLE__

void gov_start();   // JIT memory governor (below), started once the pool is up

// Shared pool: prepared once (iOS: before the debugger detaches), handed out in slices.
// IOSUSER_JIT_POOL_MB: pool size (iOS default 192, its app always sets one; Linux and Android by RAM; macOS default
// off = one region per chunk).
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
    // Freed code pages go back to the OS (IOSUSER_JIT_POOL_RELEASE=0: keep them). MADV_FREE_REUSABLE on
    // the RW alias, like libmalloc: Darwin drops the pages from phys_footprint at once (plain MADV_FREE
    // and MADV_DONTNEED leave it unchanged on this shared, twice-mapped object; REUSABLE on the RX view
    // fails). The RX mapping stays as it is. alloc() takes pages back with MADV_FREE_REUSE first.
    // A page goes back only after it has been free for kGiveAfter seconds (IOSUSER_JIT_POOL_RELEASE_SECS),
    // so code freed and soon reused (task exit + respawn, reclaim + refill) never takes that path; under
    // host memory pressure (purplish_jit_pool_trim) for kPressureWindow seconds, at once.
#ifdef __APPLE__
    static constexpr size_t kPg = 0x4000;   // slices are 16 KB aligned (oaknut_dual_map_alloc)
#else
    // 16 KB, or the host page if larger (64 KB kernels): give-back works on whole host pages only.
    static inline const size_t kPg = std::max<size_t>(0x4000, plat::page_size());
#endif
    static constexpr uint32_t kPressureWindow = 15;
    bool give_back = true;
    uint32_t give_after = 30;
    std::vector<uint8_t> given;              // per 16 KB page: 1 = given back, not taken again yet
    std::vector<uint32_t> freed_at;          // per page: whole seconds since t0 + 1 when freed, 0 = in use
    size_t given_bytes = 0, refaulted = 0, next_refault_log = 1;
    uint32_t last_sweep = 0, pressure_until = 0;
    std::chrono::steady_clock::time_point t0;

    void setup() {
        if (init) return;
        init = true;
#ifndef __APPLE__
        // No app picks a size here, so by the host's RAM, in the iPhone app's steps (auto_pool_mb, apprt/ios/main.mm).
        // 192 MB is not enough for arm64 iOS 9 and 10: the boot ran out of code memory and exited.
        const int gb = (int)((plat::ram_bytes() + (512ull << 20)) >> 30);
        size_t mb = gb >= 6 ? 512 : gb >= 3 ? 384 : gb >= 2 ? 256 : 128;
#elif PURPLISH_PHONE_HOST
        size_t mb = 192;
#else
        size_t mb = 0;
#endif
        if (const char* e = getenv("IOSUSER_JIT_POOL_MB")) mb = (size_t)atol(e);
        stats = getenv("IOSUSER_JIT_STATS") != nullptr;
        if (const char* e = getenv("IOSUSER_JIT_POOL_RELEASE")) give_back = atoi(e) != 0;
        if (const char* e = getenv("IOSUSER_JIT_POOL_RELEASE_SECS")) give_after = (uint32_t)atol(e);
        t0 = std::chrono::steady_clock::now();
        if (!mb) return;
        size = mb << 20;
        top = size;
        void *x, *w;
#ifdef __APPLE__
        // Single-mapping modes (flip, MAP_JIT): no alias. Only the first MAP_JIT mmap of the process may work: if it
        // fails, the dual map is all that is left.
        if (g_wx == kWxDual) {
            const int want = pick_mode();
            if (want != kWxDual) {
                jit_step("jit: %s; mapping a %zu MB %s pool", g_mode_why, size >> 20, mode_name(want));
                const bool ok = want == kWxFlip ? map_flip_region(size, &x, &w) : map_jit_region(size, &x, &w);
                if (!ok) {
                    const size_t n = strlen(g_mode_why);
                    snprintf(g_mode_why + n, sizeof g_mode_why - n, "; %s mmap failed (%s)", mode_name(want), strerror(errno));
                    fprintf(stderr, "[jit] %s pool failed: dual map\n", mode_name(want));
                } else {
                    if (want == kWxFlip) {
                        g_flip_base = (char*)x;
                        g_flip_size = size;
                        g_flip_writers = new std::atomic<uint16_t>[size / kFlipPg]();
                        flip_install();
                    }
                    g_wx = want;
                    give_back = false;   // REUSABLE / refault on these pages under SPTM: untested, keep the pages
                }
            }
        }
#else
        snprintf(g_mode_why, sizeof g_mode_why, "memfd");
#endif
        // The reservation must fit the address space (RX + RW alias): retry at 3/4 and 1/2.
        // Below 64 GB first (bless reach, map_region), shrinking; only then the full size anywhere.
        const size_t full = size;
        bool mapped = g_wx != kWxDual || map_region(size, &x, &w, false);
        for (int i = 0; !mapped && i < 2; i++) {
            fprintf(stderr, "[jit] pool of %zu MB failed, trying %zu MB\n", size >> 20, (size * 3 / 4) >> 20);
            size = (size * 3 / 4) & ~(kPg - 1);
            mapped = map_region(size, &x, &w, false);
        }
        if (!mapped) { size = full; mapped = map_region(size, &x, &w, true); }
        for (int i = 0; !mapped && i < 2; i++) {
            size = (size * 3 / 4) & ~(kPg - 1);
            mapped = map_region(size, &x, &w, true);
        }
        if (!mapped) { fprintf(stderr, "[jit] pool of %zu MB failed\n", mb); return; }
        mb = size >> 20;
        top = size;
        rx = (char*)x; rw = (char*)w; on = true;
        if (give_back) { given.assign(size / kPg, 0); freed_at.assign(size / kPg, 0); }
#ifndef __APPLE__
        // A memfd page holds no memory until it is first written: start every page as "given back", so that
        // resident figures are exact and the governor's red level does not count untouched pages as free.
        if (give_back) { given.assign(size / kPg, 1); given_bytes = size; }
#endif
        next_report = 8u << 20;
        fprintf(stderr, "[jit] pool %zu MB ready at RX %p RW %p, %s\n", mb, (void*)rx, (void*)rw, purplish_jit_mode());
        jit_step("jit: pool %zu MB ready at RX %p RW %p, %s (%s)", mb, (void*)rx, (void*)rw, purplish_jit_mode(), g_mode_why);
        {
            // The A32 shared-cache space is never emptied (threads of every task sit in it), so left alone it fills a
            // small pool and per-task spaces thrash (128 MB pool, 12 apps: shared 125 MB, task spaces 2.6 MB, CPU
            // +52%, apps killed). Past this share of the pool, new shared-cache code goes to task spaces, which are
            // reclaimable. IOSUSER_JIT_SC_CAP_PCT: share in percent (default 60; 0 = no cap).
            long pct = 60;
            if (const char* e = getenv("IOSUSER_JIT_SC_CAP_PCT")) pct = atol(e);
            dynarmic_set_shared_cap(pct > 0 && pct < 100 ? size / 100 * (size_t)pct : 0);
        }
        gov_start();
        static bool stats_started = false;   // setup() runs again when the verify shrinks the pool
        if (stats && !stats_started) {
            stats_started = true;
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
                    sweep(false);
                    size_t largest = 0;
                    for (auto& f : freed) largest = f.len > largest ? f.len : largest;
                    if (top > bump && top - bump > largest) largest = top - bump;
                    fprintf(stderr, "[jit] pool @%.0f s: live %.1f MB, high-water %.1f MB of %zu MB, %zu free slices (largest free %.1f MB), far links %llu, "
                                    "chunk tails %.1f MB live (%.1f MB total); SC space %.1f MB (%llu blocks to task spaces), %zu task spaces %.1f MB; "
                                    "reclaims %llu (%.1f MB), alloc failures %llu, smaller chunks %llu, CodeMemoryLow exits %llu; given back %.1f MB, refaulted %zu pages; governor level %d, refusals %llu, let through: %llu thread starts, %llu reused, %llu small chunks, %llu overdue\n",
                            secs(), live / 1048576.0, hw() / 1048576.0, size >> 20, freed.size(), largest / 1048576.0, dynarmic_jit_far_links(),
                            tails / 1048576.0, dynarmic_jit_tail_waste() / 1048576.0, sc / 1048576.0, dynarmic_jit_sc_overflow(), nt, task / 1048576.0,
                            rc, rb / 1048576.0, af, sm, bl, given_bytes / 1048576.0, refaulted, gov_level.load(), gov_refusals, gov_starts, gov_reused, gov_grows, gov_overdue);
                    unsigned long long sf = 0, sn = 0, su = 0, sr = 0;
                    dynarmic_jit_site_stats(&sf, &sn, &su, &sr);
                    if (sf | sn)
                        fprintf(stderr, "[jit] dispatch sites: %llu filled, %llu never, ptr unlinked %llu, relinked %llu\n", sf, sn, su, sr);
                    // Parallel translation (dynarmic GetOrEmit, PURPLISH_JIT_PAR_EMIT): installed, dropped as duplicates,
                    // waits for another thread's translation, retranslated under the lock (guest code changed / page
                    // hooked), locked path (too big / other), verify same / different, scratch buffers.
                    unsigned long long ps[10] = {};
                    dynarmic_jit_par_stats(ps, 10);
                    if (ps[0] | ps[4] | ps[5])
                        fprintf(stderr, "[jit] par emit: %llu installed, %llu dup, %llu waits, retranslated %llu epoch + %llu hooked, locked %llu big + %llu other, "
                                        "verify %llu same / %llu DIFFERENT, %llu scratch buffers\n",
                                ps[0], ps[1], ps[9], ps[2], ps[3], ps[4], ps[5], ps[6], ps[7], ps[8]);
                    size_t s64 = 0, t64 = 0, nt64 = 0, th64 = 0, nth64 = 0;
                    dynarmic_jit_space_stats64(&s64, &t64, &nt64, &th64, &nth64);
                    if (s64 | t64 | th64)
                        fprintf(stderr, "[jit] a64 spaces: shared %.1f MB, %zu tasks %.1f MB, %zu threads %.1f MB\n",
                                s64 / 1048576.0, nt64, t64 / 1048576.0, nth64, th64 / 1048576.0);
                }
            }).detach();
        }
    }

    uint32_t now_s() const { return (uint32_t)secs() + 1; }
    // Give back every free page that has waited long enough (all free pages when forced), one madvise per run.
    void sweep(bool force) {
        if (given.empty()) return;
        const uint32_t now = now_s();
        if (!force && now < pressure_until) force = true;
        if (!force && now - last_sweep < 5) return;
        last_sweep = now;
        const size_t n = given.size();
        auto ready = [&](size_t p) { return freed_at[p] && !given[p] && (force || now - freed_at[p] >= give_after); };
        for (size_t p = 0; p < n;) {
            if (!ready(p)) { p++; continue; }
            size_t q = p;
            while (q < n && ready(q)) q++;
#ifdef __APPLE__
            const bool gone = madvise(rw + p * kPg, (q - p) * kPg, MADV_FREE_REUSABLE) == 0;
#else
            const bool gone = plat::jit_discard(plat::JitRegion{rx, rw, size}, p * kPg, (q - p) * kPg);
#endif
            if (gone) {
                for (size_t i = p; i < q; i++) given[i] = 1;
                given_bytes += (q - p) * kPg;
            }
            p = q;
        }
    }
    // Every page not handed out (bump area and free slices): given back at once, counted as free since now.
    void give_unused() {
        if (given.empty()) return;
        const uint32_t now = now_s();
        auto mark = [&](size_t o, size_t l) { for (size_t p = o / kPg, e = (o + l) / kPg; p < e; p++) if (!freed_at[p]) freed_at[p] = now; };
        if (top > bump) mark(bump, top - bump);
        for (auto& f : freed) mark(f.off, f.len);
        sweep(true);
    }
    // RW alias page drop (dual map only). phys_footprint counts a page once per mapping that has it: on iOS a code
    // page written through the RW alias and run through the RX view counts twice (iPhone 8 Plus, iOS 16.7: the
    // 256 MB pool counted 343 MB for ~171 MB of code, which held Epic Citadel in red and got it killed). Remapping
    // the alias onto itself (mach_vm_remap_new, VM_FLAGS_FIXED | VM_FLAGS_OVERWRITE, same object, RW) drops its page
    // table entries in one step: the pages stay (the RX view holds them), a later write through the alias soft-faults
    // the page back in, a writer racing the remap just faults (no window where the alias is not RW). Measured on the
    // 8 Plus: 64 MB written + run = 129 MB footprint, after the remap 65 MB, contents intact.
    // IOSUSER_JIT_ALIAS_DROP_SECS: seconds between drops (default 15; 0 = off; iOS 26+: off unless set).
    size_t alias_drops = 0;
    double alias_drop_ms_max = 0;
    bool drop_alias() {   // under mu
#ifndef __APPLE__
        return false;   // Pss splits a page between its two views: nothing is counted twice
#else
        if (!on || g_wx != kWxDual || rw == rx) return false;
        const auto t = std::chrono::steady_clock::now();
        const double before = alias_drops < 3 ? gov_footprint_mb_pool() : 0;
        constexpr size_t kStep = 16u << 20;
        bool ok = true;
        auto drop = [&](size_t a, size_t b) {
            for (size_t o = a; o < b && ok; o += kStep) {
                const size_t n = std::min(kStep, b - o);
                mach_vm_address_t w = (mach_vm_address_t)(rw + o);
                vm_prot_t cur = VM_PROT_READ | VM_PROT_WRITE, max = VM_PROT_READ | VM_PROT_WRITE;
                const kern_return_t kr = mach_vm_remap_new(mach_task_self(), &w, n, 0, VM_FLAGS_FIXED | VM_FLAGS_OVERWRITE,
                                                           mach_task_self(), (mach_vm_address_t)(rw + o), FALSE, &cur, &max, VM_INHERIT_NONE);
                if (kr != KERN_SUCCESS || w != (mach_vm_address_t)(rw + o)) {
                    fprintf(stderr, "[jit] alias drop: remap at +%#zx failed (%d): alias drop off\n", o, kr);
                    ok = false;
                }
            }
        };
        drop(0, bump);
        drop(top, size);
        const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t).count();
        if (ms > alias_drop_ms_max) alias_drop_ms_max = ms;
        if (ok && alias_drops++ < 3)
            fprintf(stderr, "[jit] alias drop %zu: %.1f -> %.1f MB footprint, %.2f ms (%zu + %zu MB of alias)\n", alias_drops, before,
                    gov_footprint_mb_pool(), ms, bump >> 20, (size - top) >> 20);
        return ok;
#endif
    }
#ifdef __APPLE__
    static double gov_footprint_mb_pool() {
        task_vm_info_data_t i; mach_msg_type_number_t n = TASK_VM_INFO_COUNT;
        if (task_info(mach_task_self(), TASK_VM_INFO, (task_info_t)&i, &n) != KERN_SUCCESS) return 0;
        return i.phys_footprint / 1048576.0;
    }
#endif

    void pressure() {
        pressure_until = now_s() + kPressureWindow;
        sweep(true);
    }
    // [off, off+len) freed / handed out again (taken back with MADV_FREE_REUSE where given).
    void give(size_t off, size_t len) {
        if (given.empty()) return;
        const uint32_t now = now_s();
        for (size_t p = off / kPg, e = (off + len) / kPg; p < e; p++) freed_at[p] = now;
        sweep(false);
    }
    void take(size_t off, size_t len) {
        if (given.empty()) return;
        size_t p = off / kPg;
        const size_t e = (off + len) / kPg;
        while (p < e) {
            freed_at[p] = 0;
            if (!given[p]) { p++; continue; }
            size_t q = p;
            while (q < e && given[q]) {
#ifdef __APPLE__
                // Not resident: iOS took the page, the next write gets a new physical page (the TXM question).
                char v = 0;
                if (mincore(rw + q * kPg, 1, &v) == 0 && !(v & MINCORE_INCORE)) refaulted++;
#endif
                freed_at[q] = 0; given[q++] = 0; given_bytes -= kPg;
            }
#ifdef __APPLE__
            madvise(rw + p * kPg, (q - p) * kPg, MADV_FREE_REUSE);
            if (refaulted >= next_refault_log) {
                fprintf(stderr, "[jit] pool: %zu given-back pages were taken by iOS and are now reused for code\n", refaulted);
                next_refault_log = refaulted * 2;
            }
#endif   // elsewhere a discarded page reads zero and comes back on the next write
            p = q;
        }
        sweep(false);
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

    // How short memory is (gov_loop, pool_level): 0 green, 1 yellow, 2 red, 3 critical. In red and above, live code may not
    // grow past what it was when red began (red_live): code freed since then (reclaim, a task's end) can be used again,
    // so new code costs no more footprint than at that moment. Resident free pages (not given back) are always fine;
    // below kBootFloor of live code the pool is never refused (iOS itself needs ~140 MB at Home).
    std::atomic<int> gov_level{0};
    // Set when red would end the run (no app left to close, purplish_jit_pool_relax): new code may take given-back
    // pages again until the governor leaves red. A little more footprint beats stopping iOS.
    std::atomic<bool> tight_off{false};
    static constexpr size_t kBootFloor = 160u << 20;
    // A new thread's (16-64 KB) or task's (256 KB) first chunk may take given-back pages in red when no resident hole
    // fits: refused, the kernel kills the task after 10 s, launchd and SpringBoard too. Code growth stays held back.
    static constexpr size_t kStartMax = 256u << 10;
    static inline thread_local bool t_starting = false;   // purplish_jit_pool_starting
    // Past red_live, growth goes one smallest chunk at a time: 64 KB, or what the block being translated needs
    // (dynarmic AddChunk; a big block needs up to ~200 KB, and refused, the app froze for 30 s and was then closed).
    // Free for the running app in red, for SpringBoard and backboardd in critical too (t_grow_level), and for a thread
    // stuck for 1 s one chunk at any level (t_overdue). Everybody else shares kRedRoom per red spell: 64-bit guests'
    // code spaces are never reclaimed, so without it each daemon waited that long for every 64 KB.
    static constexpr size_t kGrowMax = 64u << 10;
    static constexpr size_t kRedRoom = 8u << 20;
    static constexpr size_t kRedChunk = 512u << 10;       // largest chunk asked for in red (governor -> dynarmic)
    static inline thread_local int t_grow_level = 0;      // highest level allowed (purplish_jit_pool_growing)
    static inline thread_local bool t_overdue = false;
    size_t red_live = 0;
    unsigned long long gov_refusals = 0, gov_starts = 0, gov_grows = 0, gov_reused = 0, gov_overdue = 0;
    // Governor level change (mu held).
    void set_level(int l) {
        const int was = gov_level.load(std::memory_order_relaxed);
        if (l >= 2 && was < 2) red_live = live;
        if ((l >= 2) != (was >= 2)) dynarmic_jit_set_chunk_cap(l >= 2 ? kRedChunk : 0);
        if (l < 2) tight_off.store(false, std::memory_order_relaxed);
        gov_level.store(l, std::memory_order_relaxed);
    }
    // No resident hole fits `len` in red or critical: may the chunk take given-back pages?
    bool may_grow(size_t len) {
        const int l = gov_level.load(std::memory_order_relaxed);
        if (t_starting && len <= kStartMax) { gov_starts++; return true; }
        if (len <= kRedChunk && live + len <= red_live) { gov_reused++; return true; }
        if (len > std::max(kGrowMax, dynarmic_jit_chunk_floor())) return false;
        if (l <= t_grow_level || (l == 2 && live + len <= red_live + kRedRoom)) { gov_grows++; return true; }
        if (t_overdue) { t_overdue = false; gov_overdue++; return true; }
        return false;
    }
    bool resident_range(size_t off, size_t len) const {
        if (given.empty()) return true;
        for (size_t p = off / kPg, e = (off + len) / kPg; p < e; p++) if (given[p]) return false;
        return true;
    }

    bool has_hole(size_t len) const {
        if (bump + len <= top) return true;
        for (auto& f : freed) if (f.len >= len) return true;
        return false;
    }

    // Placement. Candidates: a place in each free slice (the end nearest `hint`) and the bump ends. Among those
    // within branch reach of the hint (kReach: links stay direct), the smallest slice that fits (best fit keeps
    // big holes whole), then the nearest; with none in reach, the nearest. Without a hint (a new space's first
    // chunk): best fit anywhere. Bump ends: big chunks (>= 2 MB) take the top, small ones the bottom, and a chunk
    // whose hint lies in the top region (a shared-cache space whose chunk was halved below 2 MB) may take the
    // top too, so shared-cache code stays together and away from per-task code.
    static constexpr size_t kReach = 120u << 20;
    bool alloc(size_t len, size_t hint, size_t* out, bool any_page = false) {
        size_t best_i = SIZE_MAX, best_off = 0, best_d = SIZE_MAX, best_len = SIZE_MAX;
        bool best_in = false;
        const bool tight = !any_page && gov_level.load(std::memory_order_relaxed) >= 2 && live >= kBootFloor &&
                           !tight_off.load(std::memory_order_relaxed);
        auto consider = [&](size_t i, size_t off, size_t slice_len) {
            if (tight && !resident_range(off, len)) return;   // would need new resident pages
            const size_t d = hint == SIZE_MAX ? 0 : (off > hint ? off - hint : hint - off);
            const bool in = d <= kReach;
            bool better;
            if (in != best_in) better = in;
            else if (in) better = slice_len < best_len || (slice_len == best_len && d < best_d);
            else better = d < best_d;
            if (best_i == SIZE_MAX || better) { best_i = i; best_off = off; best_d = d; best_len = slice_len; best_in = in; }
        };
        for (size_t i = 0; i < freed.size(); i++) {
            const Slice& f = freed[i];
            if (f.len < len) continue;
            // Within the slice, take the end that is closest to the hint.
            if (hint != SIZE_MAX && hint > f.off) {
                size_t off = hint >= f.off + f.len - len ? f.off + f.len - len : hint;
                consider(i, off, f.len);
            } else {
                consider(i, f.off, f.len);
            }
        }
        const bool big = len >= (2u << 20);
        const bool top_class = big || (hint != SIZE_MAX && hint >= top);
        if (bump + len <= top) {
            const size_t open = top - bump;   // the bump area counts as one big slice: holes go first
            if (top_class) consider(SIZE_MAX - 2, top - len, open);
            if (!big) consider(SIZE_MAX - 1, bump, open);
        }
        if (best_i == SIZE_MAX) {
            if (!tight) return false;
            if (has_hole(len) && may_grow(len)) return alloc(len, hint, out, true);
            gov_refusals++;
            return false;
        }
        if (best_i == SIZE_MAX - 2) {
            top -= len;
            nalloc++;
        } else if (best_i == SIZE_MAX - 1) {
            bump += len;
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
        take(best_off, len);
        live += len;
        report_growth();
        return true;
    }

    void release(size_t off, size_t len) {
        nfree++;
        live -= len;
        give(off, len);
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

// ---- JIT memory governor ----
// One thread polls the memory iOS still lets this app use (os_proc_available_memory: covers JIT code, guest
// memory, GL and everything else) every 250 ms and acts in stages before jetsam would:
//   yellow (< 1000 MB): free JIT pages go back at once (Pool::pressure); below 800 MB also the host pressure path
//                      (relieve_memory_pressure: suspended guest apps are killed, the rest get the pressure note);
//   red    (< 600 MB, left only above 800 MB): suspended apps are closed;
//   critical (< 300 MB; all thresholds scale down with app budgets under ~6 GB, see gov_loop): close a guest app now,
//                      suspended first, then one in the background; the one on screen only below t_front (120 MB).
//                      Live code stays near its size at that moment (Pool::may_grow), the normal reclaim / wait / kill
//                      path in dynarmic handles the rest:
//                      one guest app is cheaper than jetsam of the whole emulator. Polled every 50 ms.
// Off Apple the same thresholds work on plat/meminfo.h's ram_available (MemAvailable, the cgroup limit, or the
// front end's budget).
// 0 from os_proc_available_memory before any other value means unknown: no limit. macOS (no jetsam): IOSUSER_JIT_BUDGET_MB=<n> fakes a
// limit of n MB of phys_footprint, for tests. IOSUSER_JIT_GOVERNOR=0: off.
extern "C" void ios_user_mem_line(char* buf, size_t n);   // host/memstat.cpp
int (*g_gov_pressure)(const char*) = nullptr;   // host pressure path (native/main.cpp)
// Kill hook (native/main.cpp), mode: 0 = JIT pool full, a suspended app (Kernel::kill_for_code_pool); memory
// (Kernel::kill_for_memory): 1 = a suspended app, 2 = or one running in the background, 3 = any app (a young one gets
// 3 s of critical from max(its start, crit_since_ns)), 4 = any app, young or not. crit_since_ns: steady-clock start of
// this critical spell. Returns the MB the app held (at least 1), 0: nothing closed.
int (*g_gov_kill)(int mode, uint64_t crit_since_ns) = nullptr;

double gov_footprint_mb() {
#ifdef __APPLE__
    task_vm_info_data_t i; mach_msg_type_number_t n = TASK_VM_INFO_COUNT;
    if (task_info(mach_task_self(), TASK_VM_INFO, (task_info_t)&i, &n) != KERN_SUCCESS) return 0;
    return i.phys_footprint / 1048576.0;
#else
    plat::MemInfo m;
    return plat::mem_info(&m) ? m.footprint / 1048576.0 : 0;
#endif
}

long gov_avail_mb() {
    static const char* fake = getenv("IOSUSER_JIT_BUDGET_MB");
#ifdef __APPLE__
    if (fake) {
        const long a = atol(fake) - (long)gov_footprint_mb();
        static bool over = false;
        if (a <= 0 && !over)
            fprintf(stderr, "[jitgov] OVER the test budget of %s MB by %ld MB: iOS would have killed the app here\n", fake, -a);
        over = a <= 0;
        return std::max(a, 1L);   // 0 would mean unknown: no limit
    }
#if TARGET_OS_IPHONE
    return (long)(os_proc_available_memory() >> 20);
#else
    return 0;
#endif
#else
    // 0 means "unknown, no limit" to gov_loop: a known value is at least 1, or it would go green when memory runs out.
    if (fake) return std::max(1L, atol(fake) - (long)gov_footprint_mb());
    plat::MemInfo m;
    if (!plat::mem_info(&m) || m.ram_available < 0) return 0;
    return std::max(1L, (long)(m.ram_available >> 20));
#endif
}

void gov_loop() {
    using clk = std::chrono::steady_clock;
    const char* names[] = {"green", "yellow", "red", "critical"};
    long prev = 0, max_drop = 0, prev_crit = 0;
    long lowest = 1L << 40, low_said = 1L << 40;
    int level = 0, pool_level = 0;   // pool_level: what the pool is told (Pool::gov_level)
    clk::time_point last_trim{}, next_pressure{}, next_kill{}, next_susp{};
    uint64_t crit_since = 0;   // steady-clock ns when this critical spell began (0: not critical)
    uint64_t front_since = 0;  // same, for available below t_front
    bool said_nothing = false;
    // Thresholds for an app budget of ~6 GB (8 GB phones). Smaller budgets (iPhone 8 Plus: ~2.1 GB) scale them
    // down by the same share, so a game using ~1.5 GB there is not held in red with a quarter of the budget free.
    long t_yellow = 1000, t_press = 800, t_red = 600, t_crit = 300;
    // The app on screen goes only below this. Critical itself (background apps go, code memory is held back) starts
    // well above: an app launch dips into it for a second or two and comes back (Cydia on a 2.1 GB budget: down to
    // ~110 MB for a moment, then ~280), and closing the app being opened is no better than running out.
    long t_front = 120;
    bool scaled = false;
    // RW alias drop (Pool::drop_alias): every drop_secs, and at once on entering yellow or worse.
#ifdef __APPLE__
    long drop_secs = 15;
#else
    long drop_secs = 0;
#endif
    bool txm_gate = false;   // iOS 26+: drop only once the launch probe passed its alias-drop step
#if TARGET_OS_IPHONE
    {
        char v[32] = {}; size_t vn = sizeof v - 1;
        if (sysctlbyname("kern.osproductversion", v, &vn, nullptr, 0) != 0 || atoi(v) >= 26) txm_gate = true;   // probe decides
    }
#endif
#ifdef __APPLE__
    if (const char* e = getenv("IOSUSER_JIT_ALIAS_DROP_SECS")) { drop_secs = atol(e); txm_gate = false; }   // forced
#endif
    clk::time_point last_drop = clk::now();
    bool drop_on = drop_secs > 0;
    if (drop_on) fprintf(stderr, "[jitgov] RW alias drop every %ld s%s\n", drop_secs, txm_gate ? " once the launch probe passes it (iOS 26+)" : "");
    // Pool full with a suspended app: close it (what jetsam does to background apps). A suspended app's code can't be
    // reclaimed (its threads sit in syscalls made from it), so dynarmic's reclaim empties idle daemon and helper
    // spaces instead, which then translate again: iPhone 8 Plus, Epic Citadel suspended + Fruit Ninja, pool at
    // 252/256 MB, 0-60 fps swings. Here (not in dynarmic, which holds space locks) at most once per 3 s.
    unsigned long long seen_fail = 0;
    clk::time_point last_pool_kill{};
    for (;;) {
        // Red and critical are watched closely, so that t_front can be low: at 250 ms a tick the footprint can fall past
        // it unseen.
        const int tick_ms = level >= 2 ? 50 : 250;
        std::this_thread::sleep_for(std::chrono::milliseconds(tick_ms));
        if (g_gov_kill) {
            unsigned long long rc, rb, af, sm, bl;
            dynarmic_jit_pressure_stats(&rc, &rb, &af, &sm, &bl);
            const auto t = clk::now();
            // Rationed, code memory is refused with room left: those failures do not mean a full pool, and the pressure
            // path below closes suspended apps then.
            if (pool_level >= 2) seen_fail = af;
            if (af > seen_fail && t - last_pool_kill > std::chrono::seconds(3)) {
                seen_fail = af;
                if (g_gov_kill(0, 0)) {
                    last_pool_kill = t;
                    fprintf(stderr, "[jitgov] JIT pool full: closed a suspended app (%llu failed allocations so far)\n", af);
                }
            }
        }
        long a = gov_avail_mb();
        // 0 = no limit known (macOS), or, once a limit was seen, nothing left of it: that is critical, not green.
        if (a <= 0 && !scaled) continue;
        a = std::max(a, 1L);
        // Largest drop in one tick: the margins below must stay well above it (game loads, GL allocations).
        if (prev && prev - a > max_drop) {
            max_drop = prev - a;
            if (max_drop >= 32) fprintf(stderr, "[jitgov] largest drop so far: %ld MB in %d ms (available %ld MB)\n", max_drop, tick_ms, a);
        }
        prev = a;
        if (!scaled) {
            scaled = true;
            const double budget = a + gov_footprint_mb();
            if (budget > 0 && budget < 6000) {
                const double f = budget / 6000;
                t_yellow = (long)(1000 * f); t_press = (long)(800 * f); t_red = (long)(600 * f); t_crit = (long)(300 * f);
                // Floors: a 250 ms footprint jump of ~300 MB has been seen (below), so on 2-4 GB budgets the scaled
                // critical line (~100 MB) sat under a single tick's drop: iOS could jetsam the whole app before the
                // governor acted. Red's floor stays low: red holds code memory back, which costs speed.
                t_crit = std::max(t_crit, 200L); t_red = std::max(t_red, 260L);
                t_press = std::max(t_press, 360L); t_yellow = std::max(t_yellow, 420L);
                t_front = std::max((long)(t_crit * 0.4), 80L);
                fprintf(stderr, "[jitgov] app budget %.0f MB: yellow < %ld, red < %ld (leave above %ld), critical < %ld, app on screen < %ld MB\n",
                        budget, t_yellow, t_red, t_press, t_crit, t_front);
            }
        }
        // Margins: the largest 250 ms drop seen on an iPhone 16 Pro (iOS 6 boot, Epic Citadel) was ~300 MB, so red
        // starts at twice that.
        int l = a < t_crit ? 3 : a < t_red ? 2 : a < t_yellow ? 1 : 0;
        if (level >= 2 && l < 2 && a < t_press) l = 2;   // hysteresis: leave red only above t_press
        const int was = level;
        if (l != level) {
            size_t live, given;
            { std::lock_guard<std::mutex> g(g_pool.mu); live = g_pool.live; given = g_pool.given_bytes; }
            fprintf(stderr, "[jitgov] %s -> %s: available %ld MB, footprint %.0f MB, JIT live %.1f MB, given back %.1f MB\n",
                    names[level], names[l], a, gov_footprint_mb(), live / 1048576.0, given / 1048576.0);
            char mem[512];
            ios_user_mem_line(mem, sizeof mem);
            fprintf(stderr, "[jitgov] %s\n", mem);
            level = l;
        }
        // Code memory is rationed only while memory is short now: as in red below t_crit, as in critical once the app on
        // screen itself is at risk (t_front). Not by `l`: red lasts until t_press, and a 2 GB phone sits between the two
        // for good (325 MB free). There every daemon waited 5 s for each 64 KB: no keyboard (kbd), and an app that
        // waited for a tool it had started was closed by SpringBoard's 20 s launch watchdog. All that for a few MB.
        if (const int pl = a < t_front ? 3 : a < t_crit || (pool_level >= 2 && a < t_crit + 40) ? 2 : std::min(l, 1); pl != pool_level) {
            std::lock_guard<std::mutex> g(g_pool.mu);
            g_pool.set_level(pool_level = pl);
        }
        // The lowest point, for the log: on every way out of critical, and each 10 MB further down below t_front.
        lowest = std::min(lowest, a);
        if (lowest < low_said && ((was >= 3 && l < 3) || (a < t_front && lowest <= low_said - 10))) {
            low_said = lowest;
            char mem[512];
            ios_user_mem_line(mem, sizeof mem);   // what holds it at the low point (the lines above are from before or after)
            fprintf(stderr, "[jitgov] lowest available so far: %ld MB; %s\n", lowest, mem);
        }
        const auto now = clk::now();
        if (drop_on && (!txm_gate || g_alias_drop_probe.load(std::memory_order_relaxed) == 1) && (now - last_drop > std::chrono::seconds(drop_secs) || (l >= 1 && now - last_drop > std::chrono::seconds(2)))) {
            last_drop = now;
            std::lock_guard<std::mutex> g(g_pool.mu);
            drop_on = g_pool.drop_alias();
        }
        if (l >= 1 && now - last_trim > std::chrono::seconds(10)) {
            last_trim = now;
            std::lock_guard<std::mutex> g(g_pool.mu);
            g_pool.pressure();
        }
        // Pressure: warn the running apps and close one suspended app (the largest), then look again in 2 s once the
        // footprint had time to fall; nothing closed: every 10 s (the warnings are rate-limited per app too).
        if (a < t_press && g_gov_pressure && now >= next_pressure) {
            const int killed = g_gov_pressure("JIT memory governor");
            next_pressure = now + std::chrono::seconds(killed > 0 ? 2 : 10);
        }
        // Really short (not just held in red): a suspended app goes each second, before the one on screen has to. The
        // pressure path above looks only every 10 s when it found none.
        if (l == 2 && a < t_red && g_gov_kill && now >= next_susp) {
            next_susp = now + std::chrono::seconds(1);
            if (g_gov_kill(1, 0)) fprintf(stderr, "[jitgov] red (available %ld MB): closed a suspended app\n", a);
        }
        const uint64_t now_ns = (uint64_t)std::chrono::duration_cast<std::chrono::nanoseconds>(now.time_since_epoch()).count();
        if (l != 3) crit_since = 0;
        else if (!crit_since) crit_since = now_ns;
        const long crit_ms = crit_since ? (long)((now_ns - crit_since) / 1000000) : 0;
        if (l != 3 || a >= t_front) front_since = 0;
        else if (!front_since) front_since = now_ns;
        if (l == 3 && g_gov_kill && now >= next_kill) {
            // One victim per decision, then 1 s for its memory to come back (a small helper's is no use: look again). Suspended apps first; after 250 ms of
            // critical one that runs in the background. The app on screen (or one that may be) only below t_front for
            // two ticks; one launched under 20 s ago gets 3 s of critical of its own first (Kernel::kill_for_memory),
            // unless even half of t_front is gone. Not while available clearly rises (a kill or a purge in flight).
            const bool rising = prev_crit && a > prev_crit + 4;
            const bool front = front_since && now_ns - front_since >= 50000000ull;
            const int mode = rising ? 1 : front ? (a < t_front / 2 ? 4 : 3) : crit_ms >= 250 ? 2 : 1;
            if (const int mb = g_gov_kill(mode, crit_since)) {
                next_kill = now + std::chrono::milliseconds(mb >= 20 || a >= t_front ? 1000 : 150);
                fprintf(stderr, "[jitgov] critical (available %ld MB, for %ld ms): killed a guest app\n", a, crit_ms);
                said_nothing = false;
            } else if (crit_ms >= 3000 && !said_nothing) {   // said once per spell
                fprintf(stderr, "[jitgov] critical (available %ld MB): no guest app to kill now\n", a);
                said_nothing = true;
            }
        }
        prev_crit = l == 3 ? a : 0;
        if (l < 3) said_nothing = false;
    }
}

void gov_start() {
    static bool started = false;
    if (started) return;
    started = true;
    pcprof_start();   // pcprof.cpp: idle until Documents/pcprof appears
    if (const char* e = getenv("IOSUSER_JIT_GOVERNOR"); e && atoi(e) == 0) return;
    std::thread([] { plat::set_thread_name("jit governor"); gov_loop(); }).detach();
}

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
    size = (size + Pool::kPg - 1) & ~(Pool::kPg - 1);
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
    size = (size + Pool::kPg - 1) & ~(Pool::kPg - 1);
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
extern "C" bool purplish_jit_pool_range(uintptr_t* rx, size_t* size) {   // pcprof.cpp
    *rx = (uintptr_t)g_pool.rx;
    *size = g_pool.on ? g_pool.size : 0;
    return g_pool.on;
}
extern "C" bool purplish_jit_pool_usage(size_t* live, size_t* high_water, size_t* size) {
    std::lock_guard<std::mutex> g(g_pool.mu);
    if (!g_pool.on) return false;
    *live = g_pool.live; *high_water = g_pool.hw(); *size = g_pool.size;
    return true;
}

// Host memory breakdown (host/memstat.cpp): live code, resident pool bytes (pages not given back), pool size.
extern "C" bool purplish_jit_pool_mem(size_t* live, size_t* resident, size_t* size) {
    std::lock_guard<std::mutex> g(g_pool.mu);
    if (!g_pool.on) return false;
    *live = g_pool.live; *size = g_pool.size;
    // iPhone: the launch prepare dirtied every page, so all but the given-back ones are resident. macOS: pages past
    // the high-water mark were never touched.
#if TARGET_OS_IPHONE
    const size_t touched = g_pool.size;
#elif !defined(__APPLE__)
    const size_t touched = g_pool.given.empty() ? g_pool.hw() : g_pool.size;   // given[] covers untouched pages
#else
    const size_t touched = g_pool.hw();
#endif
    *resident = g_pool.given_bytes < touched ? touched - g_pool.given_bytes : 0;
    return true;
}

// The calling thread is making a new guest thread's Jit (Pool::t_starting). Returns the old value, to restore.
extern "C" bool purplish_jit_pool_starting(bool on) { return std::exchange(Pool::t_starting, on); }
// The highest governor level in which the calling thread may take small chunks: its task's (GuestMem::grow_level).
// overdue: it has waited 1 s for code memory and may take one at any level.
extern "C" void purplish_jit_pool_growing(int level, bool overdue) { Pool::t_grow_level = level; Pool::t_overdue = overdue; }
extern "C" int purplish_jit_pool_level(void) { return g_pool.gov_level.load(std::memory_order_relaxed); }

// Last step before the run ends out of JIT cache (no app left to close): if the governor's red limit is what
// refuses code memory (only resident pages), lift it until the governor leaves red. Returns true when lifted
// now (the caller waits again), false when it was not in effect or already lifted (the pool is really full).
extern "C" bool purplish_jit_pool_relax(void) {
    std::lock_guard<std::mutex> g(g_pool.mu);
    if (!g_pool.on || g_pool.gov_level.load() < 2 || g_pool.live < g_pool.kBootFloor || g_pool.tight_off.load()) return false;
    g_pool.tight_off.store(true);
    size_t given = g_pool.given_bytes;
    fprintf(stderr, "[jit] JIT cache full in red and no app to close: new code may use given-back pages again "
                    "(%.1f MB) rather than stop iOS\n", given / 1048576.0);
    return true;
}

// Host memory pressure (app backgrounded / memory warning): give free JIT pages back now, and pages freed in
// the next few seconds (the guest apps the pressure kills) as soon as they are freed.
extern "C" void purplish_jit_pool_trim(void) {
    std::lock_guard<std::mutex> g(g_pool.mu);
    if (g_pool.on) g_pool.pressure();
}

#ifdef __APPLE__
// ---- JIT pool probe (device test for give-back under iOS 26 TXM) ----
// Runs once at launch after the debugger detached, before the guest boots (apprt/ios/main.mm). Answers:
//  - does MADV_FREE_REUSABLE on the RW alias lower phys_footprint on this device?
//  - does code written into a page iOS replaced (new physical page after MADV_PAGEOUT / MADV_ZERO / reclaim) still
//    run through the RX view? (IOSUSER_JIT_PROBE_FRESH=1 only: MADV_ZERO panics iOS 27, see below)
//  - address-space headroom (largest free hole, PROT_NONE reservations that still fit).
// Then (IOSUSER_JIT_POOL_GIVE_INITIAL, default 1) gives every never-used pool page back: prepare dirtied them all.
// Crash safety: <docs>/jitprobe.marker is written before each risky step and removed after; a marker left by a
// crash turns the probe and all give-back off for the next launches (delete the file to try again).
#include <csetjmp>
#include <csignal>
#include <string>
#include <libkern/OSCacheControl.h>
namespace {
double probe_fp() {
    task_vm_info_data_t i; mach_msg_type_number_t n = TASK_VM_INFO_COUNT;
    if (task_info(mach_task_self(), TASK_VM_INFO, (task_info_t)&i, &n) != KERN_SUCCESS) return -1;
    return i.phys_footprint / 1048576.0;
}
sigjmp_buf g_probe_jb;
volatile sig_atomic_t g_probe_sig = 0;
void probe_handler(int s, siginfo_t* si, void* ctx) {
    if ((s == SIGBUS || s == SIGSEGV) && flip_handle(si, ctx)) return;   // flip mode: a write fault is normal
    g_probe_sig = s;
    siglongjmp(g_probe_jb, 1);
}
bool resident(const void* p) {
    char v = 0;
    return mincore(p, 1, &v) == 0 && (v & MINCORE_INCORE);
}
// Write `mov w0, #k; ret` at page p through RW, call it through RX. Returns k, or -signal.
// Single-mapping modes: the write runs under the handler too (flip: write faults go to flip_handle).
int probe_call(char* rw, char* rx, int k, bool write = true) {
    uint32_t code[2] = {0x52800000u | ((uint32_t)k << 5), 0xd65f03c0u};
    struct sigaction sa = {}, o1, o2, o3, o4;
    sa.sa_sigaction = probe_handler;
    sa.sa_flags = SA_SIGINFO;
    sigemptyset(&sa.sa_mask);
    sigaction(SIGBUS, &sa, &o1); sigaction(SIGSEGV, &sa, &o2); sigaction(SIGILL, &sa, &o3); sigaction(SIGTRAP, &sa, &o4);
    int r;
    g_probe_sig = 0;
    const int depth = oaknut_jit_write_depth();
    if (sigsetjmp(g_probe_jb, 1) == 0) {
        if (write) {   // false: call what is already there (alias-drop probe: contents must survive the drop)
            jit_step("jit check: switch to write, write stub at %p", (void*)rw);
            oaknut_jit_write_begin();
            memcpy(rw, code, sizeof code);
            jit_step("jit check: stub written, switch to run");
            oaknut_jit_write_end();
            sys_icache_invalidate(rx, sizeof code);
        }
        jit_step("jit check: calling stub at %p", (void*)rx);
        r = reinterpret_cast<int (*)()>(rx)();
    } else {
        r = -(int)g_probe_sig;
        oaknut_jit_write_restore(depth);
    }
    jit_step("jit check: stub returned %d (%d expected; negative = signal)", r, k);
    sigaction(SIGBUS, &o1, nullptr); sigaction(SIGSEGV, &o2, nullptr); sigaction(SIGILL, &o3, nullptr); sigaction(SIGTRAP, &o4, nullptr);
    return r;
}
void probe_va() {
    task_vm_info_data_t i; mach_msg_type_number_t n = TASK_VM_INFO_COUNT;
    task_info(mach_task_self(), TASK_VM_INFO, (task_info_t)&i, &n);
    vm_address_t a = (vm_address_t)i.min_address, prev_end = (vm_address_t)i.min_address;
    uint64_t free_total = 0, largest = 0;
    for (;;) {
        vm_size_t sz = 0; natural_t depth = 0;
        vm_region_submap_info_data_64_t info; mach_msg_type_number_t cnt = VM_REGION_SUBMAP_INFO_COUNT_64;
        if (vm_region_recurse_64(mach_task_self(), &a, &sz, &depth, (vm_region_recurse_info_64_t)&info, &cnt) != KERN_SUCCESS) break;
        if (a > prev_end) { uint64_t h = a - prev_end; free_total += h; if (h > largest) largest = h; }
        prev_end = a + sz;
        a += sz;
    }
    if (i.max_address > prev_end) { uint64_t h = i.max_address - prev_end; free_total += h; if (h > largest) largest = h; }
    char fits[320] = {}; size_t fl = 0;
    for (size_t mb : {4096, 3072, 2048, 1536, 1024, 768}) {
        void* p = mmap(nullptr, mb << 20, PROT_NONE, MAP_PRIVATE | MAP_ANON, -1, 0);
        const bool ok = p != MAP_FAILED;
        if (ok) munmap(p, mb << 20);
        fl += snprintf(fits + fl, sizeof fits - fl, " %zu:%s", mb, ok ? "ok" : "no");
    }
    for (size_t mb : {4096, 2048, 1536}) {   // does a heap VM tag get a different (bigger) range? (iOS 16 test)
        void* p = mmap(nullptr, mb << 20, PROT_NONE, MAP_PRIVATE | MAP_ANON, VM_MAKE_TAG(VM_MEMORY_MALLOC_LARGE), 0);
        const bool ok = p != MAP_FAILED;
        if (ok) munmap(p, mb << 20);
        fl += snprintf(fits + fl, sizeof fits - fl, " tagged%zu:%s%s", mb, ok ? "ok" : "no", ok ? "" : "");
        if (ok) { fl += snprintf(fits + fl, sizeof fits - fl, "@%p", p); }
    }
    fprintf(stderr, "[jitprobe] VA: range %.1f GB, used (virtual_size) %.1f GB, free %.1f GB, largest hole %.1f GB; PROT_NONE MB fits%s\n",
            (i.max_address - i.min_address) / 1073741824.0, i.virtual_size / 1073741824.0, free_total / 1073741824.0,
            largest / 1073741824.0, fits);
}
}  // namespace

// Does the pool run code? Calls a two-instruction stub in its first and last page. A prepare the debugger did not
// complete leaves the RX view unexecutable: the first JIT block then dies with KERN_CODESIGN_ERROR (16 Pro crash
// 2026-12-11: footprint stayed 16 MB after prepare, probe control call SIGBUS, guest launchd died at pool+0xb60).
// reprepare (iOS 26+, a debugger that speaks brk #0xf00d still attached): ask it to prepare the pool again, twice.
// Call before the emulator allocates code memory: the stubs are written at the pool's two ends.
extern "C" bool purplish_jit_pool_verify(bool reprepare) {
    std::lock_guard<std::mutex> g(g_pool.mu);
    if (!g_pool.on) return false;
    auto runs = [] {
        const size_t last = g_pool.size - Pool::kPg;
        const int a = probe_call(g_pool.rw, g_pool.rx, 7);
        const int b = probe_call(g_pool.rw + last, g_pool.rx + last, 9);
        if (a == 7 && b == 9) {
            oaknut_jit_write_begin();
            memset(g_pool.rw, 0, 8);
            memset(g_pool.rw + last, 0, 8);
            oaknut_jit_write_end();
        }
        if (a != 7 || b != 9) fprintf(stderr, "[jit] pool check: first page %d, last page %d (negative = signal)\n", a, b);
        return a == 7 && b == 9;
    };
    while (g_wx != kWxDual) {
        // A launch killed here (not a signal) leaves jitmode.trying: the next launch skips this mode (pick_mode).
        const char* m = mode_name(g_wx);
        if (FILE* f = fopen(jitmode_file("jitmode.trying").c_str(), "w")) { fputs(m, f); fclose(f); }
        const bool ok = runs() && !getenv("IOSUSER_JIT_MODE_FAIL");   // _FAIL: test the fallback
        remove(jitmode_file("jitmode.trying").c_str());
        if (ok) return true;
        // Nothing is in the pool yet (verify runs before the emulator allocates code memory): map it again in the
        // next mode pick_mode allows (a forced mode falls back to the dual map).
        fprintf(stderr, "[jit] %s pool does not run code: trying the next mode\n", m);
        jit_step("jit: %s pool does not run code: next mode", m);
        mode_died(m);
        munmap(g_pool.rx, g_pool.size);
        g_wx = kWxDual;
        g_pool.init = false; g_pool.on = false; g_pool.rx = g_pool.rw = nullptr;
        g_pool.given.clear(); g_pool.freed_at.clear(); g_pool.freed.clear();
        g_pool.bump = g_pool.live = g_pool.nalloc = g_pool.nfree = 0;
        if (getenv("PURPLISH_JIT_MODE")) setenv("PURPLISH_JIT_MODE", "dual", 1);
        g_pool.setup();
        if (!g_pool.on) return false;
    }
    // reprepare = iOS 26+ with the debugger still attached. A page the debugger blessed was written by it, so it is
    // resident; an unblessed one never was. Calling into an unblessed page under the debugger does not signal us: the
    // fault stops at the debugger and the check hangs (iOS 27 2026-12-13: StikJIT blessed a pool at 0x7000000000 at
    // the wrong address). So look first; this runs no code. mincore failing = unknown: call as before.
    //
    // Written, not resident: a 1 GB bless dirties the whole pool and iOS may compress the oldest pages before this
    // runs (12-16, iOS 27: "first 0, last 1" on every try, then a launch where the same pool passed). A compressed page
    // reads as MINCORE_PAGED_OUT and still runs code once faulted back (jitprobe: code runs from re-faulted pages). So a
    // page counts as blessed if it is resident, paged out, or holds the bless byte (0x69, read through the RW alias:
    // reading through RX could stop at the debugger).
    constexpr char kBlessByte = 0x69;
    auto written = [&](size_t off, char* flags) {
        char v = 0;
        if (mincore(g_pool.rx + off, 1, &v) != 0) v = -1;
        if (flags) *flags = v;
        if (v != -1 && (v & (MINCORE_INCORE | MINCORE_PAGED_OUT))) return true;
        return g_pool.rw[off] == kBlessByte;
    };
    // One line on the whole pool: how many pages are resident, paged out (compressed) or neither (never written).
    auto diag = [&](const char* when) {
        if (!reprepare) return;
        const size_t n = g_pool.size / (size_t)getpagesize();
        std::vector<char> v(n);
        if (mincore(g_pool.rx, g_pool.size, v.data()) != 0) { jit_step("jit pool scan (%s): mincore failed %d", when, errno); return; }
        size_t in = 0, out = 0, none = 0, first_none = SIZE_MAX, run = 0, longest = 0;
        for (size_t i = 0; i < n; i++) {
            if (v[i] & MINCORE_INCORE) in++;
            else if (v[i] & MINCORE_PAGED_OUT) out++;
            else { none++; if (first_none == SIZE_MAX) first_none = i; if (++run > longest) longest = run; continue; }
            run = 0;
        }
        const size_t last = g_pool.size - Pool::kPg;
        char line[256];
        snprintf(line, sizeof line, "jit pool scan (%s): %zu pages: %zu resident, %zu paged out, %zu neither (first %zd, longest run %zu); "
                 "flags first 0x%02x last 0x%02x; bless byte first 0x%02x last 0x%02x",
                 when, n, in, out, none, first_none == SIZE_MAX ? (ssize_t)-1 : (ssize_t)first_none, longest,
                 (unsigned char)v[0], (unsigned char)v[n - 1], (unsigned char)g_pool.rw[0], (unsigned char)g_pool.rw[last]);
        fprintf(stderr, "[jit] %s\n", line);
        jit_step("%s", line);
    };
    auto blessed = [&] {
        if (!reprepare) return true;
        char a = 0, b = 0;
        const size_t last = g_pool.size - Pool::kPg;
        const bool ok = written(0, &a) && written(last, &b);
        jit_step("jit check: pool pages %s by the debugger (first 0x%02x, last 0x%02x)", ok ? "blessed" : "NOT blessed",
                 (unsigned char)a, (unsigned char)b);
        return ok;
    };
    diag("before check");
    if (blessed() && runs()) return true;
#if TARGET_OS_IPHONE
    // purplish_jit_prepare returns 0 when the helper reports refused pages (StikJIT universal.js, Purplish patch);
    // other debuggers hand back the address either way.
    for (int i = 1; reprepare && i <= 2 && jit_traced(); i++) {
        fprintf(stderr, "[jit] pool does not run code: asking the debugger to prepare it again (try %d)\n", i);
        if (!purplish_jit_prepare(g_pool.rx, g_pool.size)) fprintf(stderr, "[jit] prepare try %d: the debugger refused some pages\n", i);
        diag("after prepare");
        if (blessed() && runs()) { fprintf(stderr, "[jit] pool runs code after prepare try %d\n", i); return true; }
    }
    // Still no code: map a smaller pool while the debugger is attached to bless it (1024 -> 512 -> 256 MB). Nothing is
    // in the pool yet (the emulator has not allocated code), so it can go and come back smaller, as in the mode
    // fallback above. One region still: dynarmic and the governor see a pool of the new size.
    while (reprepare && jit_traced() && g_wx == kWxDual && g_pool.size > (256u << 20)) {
        const size_t half = (g_pool.size >> 20) / 2;
        fprintf(stderr, "[jit] %zu MB pool does not run code: trying %zu MB while the debugger is attached\n", g_pool.size >> 20, half);
        jit_step("jit: %zu MB pool does not run code: shrinking to %zu MB", g_pool.size >> 20, half);
        munmap(g_pool.rx, g_pool.size);
        munmap(g_pool.rw, g_pool.size);
        g_pool.init = false; g_pool.on = false; g_pool.rx = g_pool.rw = nullptr;
        g_pool.given.clear(); g_pool.freed_at.clear(); g_pool.freed.clear();
        g_pool.bump = g_pool.live = g_pool.nalloc = g_pool.nfree = g_pool.peak = 0;
        g_pool.given_bytes = 0;
        char mb[16];
        snprintf(mb, sizeof mb, "%zu", half);
        setenv("IOSUSER_JIT_POOL_MB", mb, 1);
        g_pool.setup();   // maps below 64 GB and asks the debugger to prepare it (map_region)
        if (!g_pool.on) break;
        diag("after shrink");
        if (blessed() && runs()) { fprintf(stderr, "[jit] pool runs code at %zu MB\n", g_pool.size >> 20); return true; }
    }
#endif
    fprintf(stderr, "[jit] pool cannot run code: no JIT\n");
    return false;
}

// The RW-alias drop (Pool::drop_alias) tried on the probe slice first: on iOS 26+ (TXM/SPTM) the governor drops only
// after this passed (g_alias_drop_probe). The kernel only unmaps the alias's page-table entries here (it never writes
// a frame, unlike the MADV_ZERO that panicked iOS 27), but a panic would lose ordinary file writes, so the state file
// is flushed to the disk (F_FULLFSYNC) before the step: a launch that finds it still "running" knows the last one died
// in the step and keeps the drop off for good (delete Documents/jitprobe.aliasdrop to try again).
static void durable_write(const std::string& path, const char* text) {
    const int fd = open(path.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd < 0) return;
    (void)!write(fd, text, strlen(text));
    fcntl(fd, F_FULLFSYNC);
    close(fd);
    const std::string dir = path.substr(0, path.rfind('/'));
    if (const int d = open(dir.c_str(), O_RDONLY); d >= 0) { fcntl(d, F_FULLFSYNC); close(d); }
}

static void alias_drop_probe(const char* docs, char* rw, char* rx, size_t len) {
    if (g_wx != kWxDual || rw == rx) return;
    const std::string st = std::string(docs ? docs : ".") + "/jitprobe.aliasdrop";
    if (FILE* f = fopen(st.c_str(), "r")) {
        char s[32] = {}; fgets(s, sizeof s, f); fclose(f);
        if (strncmp(s, "ok", 2) != 0) {
            if (!strncmp(s, "running", 7)) durable_write(st, "died");
            fprintf(stderr, "[jitprobe] alias drop: %s earlier: RW alias drop OFF (delete %s to retry)\n",
                    !strncmp(s, "running", 7) || !strncmp(s, "died", 4) ? "a launch died in the step" : "the step failed", st.c_str());
            g_alias_drop_probe = -1;
            return;
        }
    }
    const size_t P = Pool::kPg;
    const int a0 = probe_call(rw + 64 * P, rx + 64 * P, 5);   // code written before the drop
    if (a0 != 5) { g_alias_drop_probe = -1; return; }
    durable_write(st, "running");
    const double f0 = Pool::gov_footprint_mb_pool();
    const auto t = std::chrono::steady_clock::now();
    bool ok = true;
    for (size_t o = 0; o < len && ok; o += 16u << 20) {
        mach_vm_address_t w = (mach_vm_address_t)(rw + o);
        vm_prot_t cur = VM_PROT_READ | VM_PROT_WRITE, max = VM_PROT_READ | VM_PROT_WRITE;
        const kern_return_t kr = mach_vm_remap_new(mach_task_self(), &w, std::min<size_t>(16u << 20, len - o), 0,
                                                   VM_FLAGS_FIXED | VM_FLAGS_OVERWRITE, mach_task_self(), (mach_vm_address_t)(rw + o),
                                                   FALSE, &cur, &max, VM_INHERIT_NONE);
        if (kr != KERN_SUCCESS || w != (mach_vm_address_t)(rw + o)) { fprintf(stderr, "[jitprobe] alias drop: remap +%#zx kr %d\n", o, kr); ok = false; }
    }
    const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t).count();
    const double f1 = Pool::gov_footprint_mb_pool();
    const int a1 = ok ? probe_call(rw + 64 * P, rx + 64 * P, 5, false) : 0;   // old code still runs (pages kept)
    const int a2 = ok ? probe_call(rw + 80 * P, rx + 80 * P, 6) : 0;          // the alias still writes, RX sees it
    const int a3 = ok ? probe_call(rw + 64 * P, rx + 64 * P, 7) : 0;          // rewrite a page the drop unmapped
    ok = ok && a1 == 5 && a2 == 6 && a3 == 7;
    durable_write(st, ok ? "ok" : "failed");
    g_alias_drop_probe = ok ? 1 : -1;
    fprintf(stderr, "[jitprobe] alias drop on the 64 MB slice: footprint %.1f -> %.1f MB in %.2f ms; calls %d %d %d: %s\n", f0, f1, ms,
            a1, a2, a3, ok ? "RW alias drop ON" : "FAILED: RW alias drop OFF");
}

extern "C" void purplish_jit_pool_probe(const char* docs) {
    if (const char* e = getenv("IOSUSER_JIT_POOL_PROBE"); e && atoi(e) == 0) return;   // A/B: no probe
    if (g_wx != kWxDual) {   // the probe writes the pool without the write scopes; it is a dual-map test
        fprintf(stderr, "[jitprobe] off: %s pool\n", mode_name(g_wx));
        return;
    }
    const std::string marker = std::string(docs ? docs : ".") + "/jitprobe.marker";
    auto mark = [&](const char* step) { if (FILE* f = fopen(marker.c_str(), "w")) { fputs(step, f); fclose(f); } };
    if (FILE* f = fopen(marker.c_str(), "r")) {
        char step[64] = {}; fgets(step, sizeof step, f); fclose(f);
        fprintf(stderr, "[jitprobe] a previous launch died in step '%s': probe and pool give-back OFF (delete %s to retry)\n", step, marker.c_str());
        std::lock_guard<std::mutex> g(g_pool.mu);
        g_pool.give_back = false; g_pool.given.clear(); g_pool.freed_at.clear();
        return;
    }
    probe_va();
    size_t off = 0;
    const size_t len = 64u << 20;
    {
        std::lock_guard<std::mutex> g(g_pool.mu);
        g_pool.setup();
        if (!g_pool.on || !g_pool.alloc(len, SIZE_MAX, &off)) { fprintf(stderr, "[jitprobe] no pool slice\n"); return; }
    }
    char* const rw = g_pool.rw + off;
    char* const rx = g_pool.rx + off;
    const size_t P = Pool::kPg;
    mark("control");
    const int c0 = probe_call(rw, rx, 1);   // a page prepared by the debugger
    const double fu = probe_fp();
    for (size_t i = P; i < len; i += P) rw[i] = 1;   // make the slice resident (already is on iOS 26: prepare wrote it)
    const double f0 = probe_fp();
    fprintf(stderr, "[jitprobe] touching the 64 MB slice raised footprint %.1f -> %.1f MB (~0 = prepare already dirtied it)\n", fu, f0);
    int rr = madvise(rw, len, MADV_FREE_REUSABLE);
    const double f1 = probe_fp();
    const bool res_after = resident(rw + 8 * P);
    madvise(rw, len, MADV_FREE_REUSE);
    const double f2 = probe_fp();
    fprintf(stderr, "[jitprobe] control call %d; REUSABLE 64 MB ret %d: footprint %.1f -> %.1f MB (-%.1f), REUSE -> %.1f MB; page still resident %d\n",
            c0, rr, f0, f1, f0 - f1, f2, (int)res_after);
    // Fresh physical pages (MADV_PAGEOUT / MADV_ZERO / REUSABLE+PAGEOUT): only with IOSUSER_JIT_PROBE_FRESH=1.
    // MADV_ZERO on the RW alias of a blessed page panics the iOS 27.0.1 kernel (16 Pro, 24A446, 2026-12-14: twice,
    // "Unexpected fault in kernel physical aperture" zeroing 0x4000 bytes at pool+0x3c080000, the ZERO page below):
    // the kernel zeroes the frame in place while SPTM still types it as executable. The whole phone reboots, and the
    // marker below never reaches disk, so a crash-safety marker cannot protect it: these steps never run by default.
    int po = 0, z = 0, po2 = 0, c1 = 2, c2 = 3, c3 = 4;
    bool po_res = false, r_res = false;
    const char* fresh_env = getenv("IOSUSER_JIT_PROBE_FRESH");
    if (fresh_env && atoi(fresh_env) == 1) {
    char* const pg_out = rw + 16 * P;
    char* const pg_out_x = rx + 16 * P;
    po = madvise(pg_out, P, MADV_PAGEOUT);
    po_res = resident(pg_out);
    mark("pageout");
    c1 = probe_call(pg_out, pg_out_x, 2);
    char* const pg_z = rw + 32 * P;
    z = madvise(pg_z, P, MADV_ZERO);
    mark("zero");
    c2 = probe_call(pg_z, rx + 32 * P, 3);
    // REUSABLE, then memory pressure has not taken the page: emulate the reclaim path the best we can by
    // REUSABLE + PAGEOUT on one page (non-resident REUSABLE page refaults as a fresh zero page).
    char* const pg_r = rw + 48 * P;
    madvise(pg_r, P, MADV_FREE_REUSABLE);
    po2 = madvise(pg_r, P, MADV_PAGEOUT);
    r_res = resident(pg_r);
    madvise(pg_r, P, MADV_FREE_REUSE);
    mark("reusable-pageout");
    c3 = probe_call(pg_r, rx + 48 * P, 4);
    fprintf(stderr, "[jitprobe] fresh pages: PAGEOUT ret %d (resident after %d) call %d; ZERO ret %d call %d; REUSABLE+PAGEOUT ret %d (resident after %d) call %d\n",
            po, (int)po_res, c1, z, c2, po2, (int)r_res, c3);
    }
    remove(marker.c_str());
    alias_drop_probe(docs, rw, rx, len);
    const bool all_ok = c0 == 1 && c1 == 2 && c2 == 3 && c3 == 4;
    fprintf(stderr, "[jitprobe] RESULT: %s\n", all_ok ? "code runs from re-faulted pages" : "FAILED: some call did not return");
    std::lock_guard<std::mutex> g(g_pool.mu);
    g_pool.release(off, len);   // goes back through give(): freed, given back after the delay
    if (!all_ok) { g_pool.give_back = false; g_pool.given.clear(); g_pool.freed_at.clear(); return; }
    const char* gi = getenv("IOSUSER_JIT_POOL_GIVE_INITIAL");
    if (gi && atoi(gi) == 0) return;
    // Never-used pages: prepare dirtied them, nothing will free them. Give them back now.
    const double g0 = probe_fp();
    const size_t before = g_pool.given_bytes;
    g_pool.give_unused();
    fprintf(stderr, "[jitprobe] initial give-back %.1f MB: footprint %.1f -> %.1f MB\n",
            (g_pool.given_bytes - before) / 1048576.0, g0, probe_fp());
}

#else
// The pool probe is an iOS device test.
extern "C" void purplish_jit_pool_probe(const char*) {}

// Does the pool run code? A two-instruction stub, written through RW and called through RX. A system that
// refuses executable memory has already failed at map time (plat::jit_map), so no signal handler is used.
extern "C" bool purplish_jit_pool_verify(bool) {
    std::lock_guard<std::mutex> g(g_pool.mu);
    size_t off = 0;
    if (!g_pool.on || !g_pool.alloc(Pool::kPg, SIZE_MAX, &off)) return false;
    const uint32_t code[2] = {0x52800000u | (7u << 5), 0xd65f03c0u};   // mov w0, #7; ret
    memcpy(g_pool.rw + off, code, sizeof code);
    plat::jit_flush(g_pool.rx + off, sizeof code);
    const int r = reinterpret_cast<int (*)()>(g_pool.rx + off)();
    memset(g_pool.rw + off, 0, sizeof code);
    g_pool.release(off, Pool::kPg);
    if (r != 7) fprintf(stderr, "[jit] pool check returned %d: no JIT\n", r);
    return r == 7;
}
#endif

// The governor's hooks into the guest kernel (native/main.cpp, once the kernel is up).
extern "C" void purplish_jit_governor_hooks(int (*pressure)(const char*), int (*kill)(int mode, uint64_t crit_since_ns)) {
    g_gov_pressure = pressure;
    g_gov_kill = kill;
}
