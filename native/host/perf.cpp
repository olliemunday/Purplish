// perf: frame-time and jank logger. See perf.h for what it logs and how to turn it on.
//
// Frame path: relaxed atomics and fixed rings only (each ring slot carries a sequence number written last,
// so the writer never reads a half-written slot). The writer thread wakes every 20 ms (samples of the
// process-wide JIT / fault counters and of the tracked threads' records, for the jank windows), and once
// a second drains the rings, formats and writes; every 30 s the histogram.
//
// Per-thread split cost with the logger on: a syscall/trap adds two steady_clock reads, two TLS lookups
// and one probe of a 64-slot table (~50-100 ns); a wait adds two clock reads; a block compile two clock
// reads plus a few shared atomics (compiles are ~10-30 us). Off: `perf::on` branch per hook, and one
// null-pointer test per compile / invalidation in dynarmic.
#include "perf.h"

#ifndef IOS_USER_COOPERATIVE
#include <algorithm>
#include <cmath>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include <unordered_map>

#include <sys/stat.h>

#ifdef __APPLE__
#include <mach/mach.h>
#include <os/log.h>
#include <os/signpost.h>
#include <pthread.h>
#include <pthread/qos.h>
#include <sys/sysctl.h>
#else
#include <time.h>
#include <unistd.h>

#include "plat/meminfo.h"
#endif

// GL host time (native/gles/src/host.cpp defines the strong one when the GL host is linked in; this weak
// copy keeps builds without it linking). Called once per GL trap when set: ns spent, present = the call was
// a present (readback into guest memory), slot = the call's first word (GL id or GLES_OP_*).
extern "C" {
__attribute__((weak)) void (*gles_perf_hook)(uint64_t ns, int present, uint32_t slot) = nullptr;
__attribute__((weak)) void (*gles_pace_hook)(uint32_t base, uint32_t w, uint32_t h) = nullptr;
// Guest GL frames presented (gles/src/host.cpp holds the strong one): 0 without the GL host.
__attribute__((weak)) uint64_t gles_present_frames = 0;
// GL slot name (gles-host.c defines the strong one; this weak default keeps builds without the GL host linking).
__attribute__((weak)) const char* gles_perf_slot_name(unsigned, char*) { return nullptr; }
// dynarmic (external-sources/dynarmic .../arm64/address_space.cpp, local patch): JIT work, see kinds there.
extern void (*dynarmic_perf_hook)(int kind, unsigned long long ns, unsigned long long a, unsigned long long b);
// dynarmic pool-pressure counters (same file): reclaims = idle task spaces emptied (code evicted).
void dynarmic_jit_pressure_stats(unsigned long long* reclaims, unsigned long long* reclaimed_bytes,
                                 unsigned long long* alloc_failures, unsigned long long* small_chunks,
                                 unsigned long long* bails);
}
extern "C" void dynarmic_jit_space_stats(size_t* sc_bytes, size_t* task_bytes, size_t* task_spaces, size_t* tails);

#ifdef OAKNUT_DUAL_MAP
extern "C" bool purplish_jit_pool_usage(size_t* live, size_t* high_water, size_t* size);   // cpu/dual_map.cpp
#endif
extern "C" size_t purplish_jit_sc_blocks(void);   // cpu/dynarmic_a32.cpp: blocks in the shared-cache JIT space

namespace perf {

bool on = false;

namespace {

constexpr uint64_t kMs = 1000000;
constexpr uint64_t kJankNs = 25 * kMs;
constexpr uint64_t kAnimWindowNs = 250 * kMs;
constexpr int kAnimSwaps = 10;

uint64_t g_t0 = 0;
std::string g_path;
void (*g_extra)(char*, size_t) = nullptr;

// (time, value) ring, multi-producer, single consumer (the writer).
template <size_t N> struct Ring {
    struct Slot { std::atomic<uint64_t> seq{0}, t{0}; std::atomic<uint32_t> v{0}; };
    std::atomic<uint64_t> idx{0};
    Slot s[N];
    uint64_t rd = 0;   // writer only
    void push(uint64_t t, uint32_t v) {
        uint64_t i = idx.fetch_add(1, std::memory_order_relaxed);
        Slot& x = s[i % N];
        x.t.store(t, std::memory_order_relaxed);
        x.v.store(v, std::memory_order_relaxed);
        x.seq.store(i + 1, std::memory_order_release);
    }
    // Writer: every complete slot since the last drain, in order; stops at one still being written.
    template <class F> void drain(F f) {
        uint64_t end = idx.load(std::memory_order_acquire);
        if (end - rd > N) rd = end - N;
        for (; rd < end; rd++) {
            Slot& x = s[rd % N];
            if (x.seq.load(std::memory_order_acquire) != rd + 1) break;
            f(x.t.load(std::memory_order_relaxed), x.v.load(std::memory_order_relaxed));
        }
    }
};

uint32_t to_us(uint64_t ns) { uint64_t u = ns / 1000; return u > 0x7fffffffu ? 0x7fffffffu : (uint32_t)u; }

// Swap interval samples: v = interval us | 0x80000000 when the guest was animating before it.
Ring<1024> r_swap, r_compose, r_present, r_copy, r_mainq, r_vsync;

std::atomic<uint64_t> c_swaps{0}, c_presented{0}, c_shown{0}, c_ticks{0}, c_missed{0};
std::atomic<uint64_t> c_gl_ns{0}, c_gl_calls{0}, c_rb_ns{0}, c_rb_n{0};
std::atomic<uint64_t> last_swap_t{0}, last_swap_gl{0};
std::atomic<uint32_t> last_mainq_us{0};
std::atomic<uint64_t> swap_ts[64];   // swap start times by swap number (animating test)

// Jank events: written by the swapping thread at swap_composed, read by the writer (seq-validated).
struct Jank { std::atomic<uint64_t> seq{0}; uint64_t t = 0, dt = 0, gl = 0; uint32_t compose_us = 0, mainq_us = 0; };
Jank janks[64];
std::atomic<uint64_t> jank_idx{0};
uint64_t jank_rd = 0;

thread_local uint64_t tl_begin = 0, tl_composed = 0;
thread_local bool tl_jank = false;
thread_local uint64_t tl_jank_dt = 0, tl_jank_gl = 0;

std::mutex notes_mu;
std::vector<std::string> notes;

#ifdef __APPLE__
os_log_t g_log;
const char* qos_name(qos_class_t q) {
    switch (q) {
        case QOS_CLASS_USER_INTERACTIVE: return "user-interactive";
        case QOS_CLASS_USER_INITIATED: return "user-initiated";
        case QOS_CLASS_DEFAULT: return "default";
        case QOS_CLASS_UTILITY: return "utility";
        case QOS_CLASS_BACKGROUND: return "background";
        case QOS_CLASS_UNSPECIFIED: return "unspecified";
        default: return "?";
    }
}
#endif

void note_qos(const char* who) {
#ifdef __APPLE__
    char b[160], nm[64] = "";
    pthread_getname_np(pthread_self(), nm, sizeof nm);
    snprintf(b, sizeof b, "[perf-qos] %s thread '%s': %s", who, nm, qos_name(qos_class_self()));
    note(b);
#endif
}

// ---- JIT, faults, slow calls: process-wide counters (JIT events are 10-1000 us each, so a shared
// cache line costs nothing next to them; syscalls never touch these) ----
std::atomic<uint64_t> c_jit_blocks{0}, c_jit_sc_blocks{0}, c_jit_ns{0}, c_jit_lock_ns{0}, c_jit_lock_n{0};
std::atomic<uint64_t> c_inval_req{0}, c_inval_bytes{0}, c_inval_n{0}, c_inval_blocks{0}, c_inval_ns{0};
std::atomic<uint64_t> c_clear_n{0}, c_clear_ns{0}, c_fastmem{0}, c_fault_n{0}, c_fault_ns{0};
std::atomic<uint64_t> c_slow{0}, c_slow_drop{0};
std::atomic<uint64_t> c_lookup_n{0}, c_lookup_hits{0};   // dispatcher lookups / lookup cache hits (hook kind 6, batched)
// Lock waits by what the holder was doing (dynarmic hook x >> 1: 0 lookup, 1 compile, 2 invalidate/clear,
// 3 other: reclaim), and the shared-cache space's share; invalidation requests by source (Kernel::Inval).
constexpr int kLockCauses = 4;
const char* const kLockCauseName[kLockCauses] = {"lookup", "compile", "inval", "other"};
std::atomic<uint64_t> c_lock_ns[kLockCauses], c_lock_n[kLockCauses], c_lock_sc_ns{0}, c_lock_sc_n{0};
constexpr int kInvalSrcs = 11;
const char* const kInvalSrcName[kInvalSrcs] = {"mmap", "munmap", "mprotect", "vm_alloc", "vm_dealloc", "vm_write", "vm_map", "ool_dealloc", "cacheflush", "exec", "other"};
std::atomic<uint64_t> c_inval_src[kInvalSrcs], c_inval_src_q[kInvalSrcs], c_inval_queued{0};

const char* (*g_namer)(uint32_t, char*, size_t) = nullptr;

// ---- per-thread records ----
// One per host thread that ever hit a hook. The owner thread is the only writer of everything below
// except gen/live/mport (registry, under reg_mu); it updates counters with plain relaxed load+store (no
// RMW: single writer). The perf writer reads with relaxed loads, so it can see a counter a few ns stale
// or a state from one moment with a start time from another: a diagnostic, so these races are accepted
// and partial (in-progress) times are clamped to [0, elapsed].
constexpr int kSlots = 64;   // distinct call keys per thread; slot kSlots = everything else ("other")
constexpr int kCpus = 32;    // [cores]: host CPU numbers tracked (A18 Pro 6, M4 Pro 12)
enum : uint32_t { kGuest = 0, kHost = 1, kWait = 2 };

struct Acct {
    std::atomic<uint32_t> gen{0};
    std::atomic<bool> live{false};
    std::atomic<uint32_t> mport{0};   // mach thread port, or Linux thread id: CPU time and name for the writer
    std::atomic<uint64_t> jit_ns{0}, jit_blocks{0}, jit_lock_ns{0}, presents{0}, swaps{0}, last_present{0}, last_swap{0};
    std::atomic<uint64_t> lock_by[kLockCauses] = {}, inval_req{0};   // jit_lock_ns by holder cause; Kernel::invalidate calls
    std::atomic<uint64_t> lookups{0}, lookup_hits{0};                 // dispatcher lookups, lookup cache hits
    std::atomic<uint64_t> cpu_h[kCpus] = {};                          // [cores]: CPU number seen at GL traps / SwapEnd
    // In-progress state, so a wait or call that spans a whole jank window still shows inside it.
    std::atomic<uint32_t> st{kGuest}, key{0}, wkey{0};
    std::atomic<uint64_t> t_call{0}, blk_done{0}, t_wait{0};
    std::atomic<uint32_t> keys[kSlots + 1];
    std::atomic<uint64_t> h[kSlots + 1], b[kSlots + 1], n[kSlots + 1];   // handler ns, blocked ns, calls
    // owner only
    uint32_t labels[4] = {};
    int nlabels = 0;
    bool wait_in_call = false;
    void reset() {
        for (int i = 0; i <= kSlots; i++) {
            keys[i].store(i == kSlots ? kKeyOther : 0, std::memory_order_relaxed);
            h[i].store(0, std::memory_order_relaxed); b[i].store(0, std::memory_order_relaxed); n[i].store(0, std::memory_order_relaxed);
        }
        for (auto* a : {&jit_ns, &jit_blocks, &jit_lock_ns, &presents, &swaps, &last_present, &last_swap, &t_call, &blk_done, &t_wait, &inval_req, &lookups, &lookup_hits})
            a->store(0, std::memory_order_relaxed);
        for (auto& l : lock_by) l.store(0, std::memory_order_relaxed);
        for (auto& c : cpu_h) c.store(0, std::memory_order_relaxed);
        st.store(kGuest, std::memory_order_relaxed);
        nlabels = 0;
        wait_in_call = false;
    }
};

inline void add(std::atomic<uint64_t>& a, uint64_t v) { a.store(a.load(std::memory_order_relaxed) + v, std::memory_order_relaxed); }

// [cores] (R5b): which host CPU this thread is on right now, counted per thread. E-cores = CPU numbers below
// hw.perflevel1.logicalcpu (perflevel1 = efficiency when there are 2 levels). Verified on the M4 Pro Mac (8P+4E):
// with every core busy, CPUs 0-3 run a dependent multiply chain ~20% slower than 4-11. Unverified on the A18
// Pro: the [cores] line also prints the raw CPU numbers (cpus=) so the rule can be checked from the log.
inline void core_sample(Acct* a) {
#ifdef __APPLE__
    size_t c = 0;
    if (pthread_cpu_number_np(&c) == 0 && c < (size_t)kCpus) add(a->cpu_h[c], 1);
#else
    (void)a;
#endif
}
int g_ncpu_e = -1, g_ncpu_p = -1;   // from sysctl at init (-1 = unknown: everything counts as P)
void core_map_init() {
#ifdef __APPLE__
    int lv = 0, e = 0, p = 0;
    size_t n = sizeof lv;
    if (sysctlbyname("hw.nperflevels", &lv, &n, nullptr, 0) != 0) lv = 1;
    n = sizeof p;
    if (sysctlbyname("hw.perflevel0.logicalcpu", &p, &n, nullptr, 0) != 0) p = -1;
    n = sizeof e;
    if (lv < 2 || sysctlbyname("hw.perflevel1.logicalcpu", &e, &n, nullptr, 0) != 0) e = 0;
    g_ncpu_p = p; g_ncpu_e = e;
#endif
}

constexpr int kMaxAccts = 1024;
std::mutex reg_mu;
Acct* accts[kMaxAccts];
std::atomic<int> n_accts{0};
Acct g_spill;   // threads past kMaxAccts share this one (never reported)

struct TlAcct {
    Acct* a = nullptr;
    ~TlAcct() { if (a) a->live.store(false, std::memory_order_release); }
};
thread_local TlAcct tl_acct;

Acct* reg_acct() {
    std::lock_guard<std::mutex> g(reg_mu);
    Acct* a = nullptr;
    int n = n_accts.load(std::memory_order_relaxed);
    for (int i = 0; i < n && !a; i++)
        if (!accts[i]->live.load(std::memory_order_acquire)) a = accts[i];
    if (!a && n < kMaxAccts) { a = new Acct; accts[n] = a; }
    if (!a) a = &g_spill;
    a->reset();
#ifdef __APPLE__
    a->mport.store(pthread_mach_thread_np(pthread_self()), std::memory_order_relaxed);
#else
    a->mport.store((uint32_t)gettid(), std::memory_order_relaxed);
#endif
    a->gen.fetch_add(1, std::memory_order_release);
    a->live.store(true, std::memory_order_release);
    if (a != &g_spill && a == accts[n]) n_accts.store(n + 1, std::memory_order_release);   // published after reset
    tl_acct.a = a;
    return a;
}

inline Acct* me() {
    Acct* a = tl_acct.a;
    return __builtin_expect(a != nullptr, 1) ? a : reg_acct();
}

// Owner only: the slot for `key` (inserted on first use; the writer reads keys with acquire).
int slot_of(Acct* a, uint32_t key) {
    uint32_t i = (key * 2654435761u) >> 26;
    for (int p = 0; p < kSlots; p++, i = (i + 1) & (kSlots - 1)) {
        uint32_t k = a->keys[i].load(std::memory_order_relaxed);
        if (k == key) return (int)i;
        if (k == 0) { a->keys[i].store(key, std::memory_order_release); return (int)i; }
    }
    return kSlots;
}

// ---- names ----
std::mutex intern_mu;
std::vector<std::string> interned{""};   // id 0 = unknown

const char* label_name(uint32_t l) {
    switch (l) {
        case kLabelSuspended: return "suspended";
        case kLabelJitPool: return "jit_pool_wait";
        case kLabelHostPoll: return "host_poll";
        case kLabelHostKevent: return "host_kevent";
        case 100: return "jit_compile";          // [slowcall] only: one block (task space)
        case 101: return "jit_compile_sc";       // one block (shared-cache space)
        case 102: return "jit_lock";             // waited for a space's lock (another thread compiling)
        case 103: return "jit_lock_sc";
        case 104: return "mem_write_fault";      // softmem copy-on-write break
    }
    return "label?";
}

// Caller's buffer; never returns null. Commas/spaces would break the line format: replaced.
const char* key_name(uint32_t key, char* buf, size_t n) {
    uint32_t kind = key >> 24, v = key & 0xffffff;
    const char* s = nullptr;
    if (key == kKeyOther) s = "other";
    else if (kind == (kKeyGl >> 24)) {
        char b16[16];
        s = gles_perf_slot_name(v, b16);
        if (s) { snprintf(buf, n, "%s", s); s = buf; }
        else { snprintf(buf, n, "gl#%u", v); s = buf; }
    } else if (kind == (kKeyIokit >> 24)) {
        std::string svc;
        { std::lock_guard<std::mutex> g(intern_mu); if ((v >> 8) < interned.size()) svc = interned[v >> 8]; }
        snprintf(buf, n, "io.%s.%u", svc.empty() ? "?" : svc.c_str(), v & 0xff);
        s = buf;
    } else if (kind == (kKeyLabel >> 24)) s = label_name(v);
    else if (g_namer) s = g_namer(key, buf, n);
    if (!s) { snprintf(buf, n, "k%u.%u", kind, v); s = buf; }
    if (s != buf) { snprintf(buf, n, "%s", s); s = buf; }
    for (char* p = buf; *p; p++) if (*p == ' ' || *p == ',' || *p == ':' || *p == '/') *p = '_';
    return buf;
}

// ---- slow calls ----
uint64_t slow_ns() {
    static const uint64_t v = [] {   // read on first use (a guest thread: after the app's purplish.env)
        const char* e = getenv("PURPLISH_SLOWCALL_MS");
        double ms = e && *e ? atof(e) : 5.0;
        return (uint64_t)((ms > 0 ? ms : 5.0) * 1e6);
    }();
    return v;
}

std::mutex raw_mu;
std::vector<std::string> raw_lines;   // preformatted lines (own t=), printed before the next [perf] line
constexpr int kSlowPerSec = 20;

void slow_log(uint32_t key, uint64_t ns, uint64_t blocked_ns, uint64_t t_end) {
    c_slow.fetch_add(1, std::memory_order_relaxed);
    static std::atomic<uint64_t> win{0}, win_n{0};
    uint64_t sec = (t_end - g_t0) / 1000000000ull;
    if (win.exchange(sec, std::memory_order_relaxed) != sec) win_n.store(0, std::memory_order_relaxed);
    if (win_n.fetch_add(1, std::memory_order_relaxed) >= kSlowPerSec) { c_slow_drop.fetch_add(1, std::memory_order_relaxed); return; }
    char thr[64] = "?", nm[64], line[256];
#ifdef __APPLE__
    pthread_getname_np(pthread_self(), thr, sizeof thr);
#endif
    snprintf(line, sizeof line, "[slowcall] t=%.3f %s %s %.2f ms blocked_ms=%.2f", (double)(t_end - ns - blocked_ns - g_t0) / 1e9,
             thr[0] ? thr : "?", key_name(key, nm, sizeof nm), ns / 1e6, blocked_ns / 1e6);
    std::lock_guard<std::mutex> g(raw_mu);
    if (raw_lines.size() < 1024) raw_lines.emplace_back(line);
}

// ---- vsync timestamps per client ([vsync] lines) ----
// Deltas between consecutive timestamps one client was sent (what its CoreAnimation sees as frame time),
// and send-minus-tick lateness. Gaps over 50 ms (vsync disarmed, stall) are counted, not in the spread.
struct VsyncClient {
    std::string who;
    uint64_t last = 0, n = 0, gaps = 0;
    double dmin = 0, dmax = 0, s = 0, s2 = 0;
    std::vector<uint32_t> late_us;
};
std::mutex vst_mu;
std::unordered_map<const void*, VsyncClient> vst;

void gl_hook(uint64_t ns, int present, uint32_t slot) {
    c_gl_ns.fetch_add(ns, std::memory_order_relaxed);
    c_gl_calls.fetch_add(1, std::memory_order_relaxed);
    if (present) {
        c_rb_ns.fetch_add(ns, std::memory_order_relaxed);
        c_rb_n.fetch_add(1, std::memory_order_relaxed);
    }
    Acct* a = me();
    core_sample(a);
    int s = slot_of(a, kKeyGl | (slot & 0xffffff));
    add(a->h[s], ns);
    add(a->n[s], 1);
    if (slot == 0x1001 || slot == 0x1000) {   // GLES_OP_PRESENT_SURFACE / GLES_OP_PRESENT
        add(a->presents, 1);
        a->last_present.store(now_ns(), std::memory_order_relaxed);
    }
    if (ns >= slow_ns()) slow_log(kKeyGl | (slot & 0xffffff), ns, 0, now_ns());
}

// A wait for a code space's lock: x bit 0 = shared-cache space, x >> 1 = what the holder was doing.
void lock_wait(Acct* a, uint64_t ns, unsigned long long x) {
    const int cause = (int)((x >> 1) & (kLockCauses - 1));
    c_jit_lock_ns.fetch_add(ns, std::memory_order_relaxed);
    c_jit_lock_n.fetch_add(1, std::memory_order_relaxed);
    c_lock_ns[cause].fetch_add(ns, std::memory_order_relaxed);
    c_lock_n[cause].fetch_add(1, std::memory_order_relaxed);
    if (x & 1) {
        c_lock_sc_ns.fetch_add(ns, std::memory_order_relaxed);
        c_lock_sc_n.fetch_add(1, std::memory_order_relaxed);
    }
    add(a->jit_lock_ns, ns);
    add(a->lock_by[cause], ns);
}

void jit_hook(int kind, unsigned long long ns, unsigned long long x, unsigned long long y) {
    if (kind == 4) { c_fastmem.fetch_add(1, std::memory_order_relaxed); return; }   // maybe an exception handler: count only
    Acct* a = me();
    switch (kind) {
        case 0:   // block compiled (ns 0 when nested in another compile), x = space|cause (lock_wait), y = lock wait
            c_jit_blocks.fetch_add(1, std::memory_order_relaxed);
            if (x & 1) c_jit_sc_blocks.fetch_add(1, std::memory_order_relaxed);
            c_jit_ns.fetch_add(ns, std::memory_order_relaxed);
            add(a->jit_blocks, 1);
            add(a->jit_ns, ns);
            if (y) lock_wait(a, y, x);
            if (ns + y >= slow_ns()) slow_log(kKeyLabel | ((x & 1) ? 101 : 100), ns + y, 0, now_ns());
            break;
        case 1:   // waited for space_mutex in a lookup, block was there by then
        case 5:   // waited for space_mutex to invalidate / clear
            lock_wait(a, ns, x);
            if (ns >= slow_ns()) slow_log(kKeyLabel | ((x & 1) ? 103 : 102), ns, 0, now_ns());
            break;
        case 2:
            c_inval_n.fetch_add(1, std::memory_order_relaxed);
            c_inval_blocks.fetch_add(x, std::memory_order_relaxed);
            c_inval_ns.fetch_add(ns, std::memory_order_relaxed);
            add(a->jit_ns, ns);
            break;
        case 3:
            c_clear_n.fetch_add(1, std::memory_order_relaxed);
            c_clear_ns.fetch_add(ns, std::memory_order_relaxed);
            add(a->jit_ns, ns);
            break;
        case 6:   // x dispatcher lookups, y of them lookup cache hits (batched by dynarmic)
            c_lookup_n.fetch_add(x, std::memory_order_relaxed);
            c_lookup_hits.fetch_add(y, std::memory_order_relaxed);
            add(a->lookups, x);
            add(a->lookup_hits, y);
            break;
    }
}

// ---- writer ----

struct Stat {
    std::vector<uint32_t> v;
    void add(uint32_t x) { v.push_back(x); }
    double pct(double p) {
        if (v.empty()) return 0;
        size_t k = (size_t)(p * (v.size() - 1) + 0.5);
        std::nth_element(v.begin(), v.begin() + k, v.end());
        return v[k] / 1000.0;
    }
    double max() const { return v.empty() ? 0 : *std::max_element(v.begin(), v.end()) / 1000.0; }
    void clear() { v.clear(); }
};

// Process-wide counters sampled on every writer tick (jank windows).
struct Sample {
    uint64_t t, blocks;   // blocks: shared-cache space only (the old jit_blocks)
    uint64_t all, jit_ns, lock_ns, inval_n, inval_ns, clear_n, clear_ns, fault_n, fault_ns, slow, reclaims;
    uint64_t lookups, lookup_hits;
};

// One per-thread snapshot (writer only): cumulative totals plus the in-progress call / wait at that moment.
struct TSnap {
    uint64_t t = 0, cpu_ns = 0, jit_ns = 0, jit_blocks = 0, jit_lock_ns = 0, presents = 0, swaps = 0;
    uint64_t h[kSlots + 1] = {}, b[kSlots + 1] = {}, n[kSlots + 1] = {};
    uint32_t ph_key = 0, pb_key = 0;   // in-progress handler / blocked time, not yet in the slots
    uint64_t ph = 0, pb = 0;
};

// [pace] (P1): one serial per game frame, carried game present -> backboardd latch (accel transfer) -> SwapEnd
// -> host shown (iPhone main queue), timed against the vsync tick. Hooks write rings and two small tables;
// the writer does all the matching. Serial 0 = no game frame known.
Ring<1024> r_pace_pres, r_pace_tick, r_pace_latch, r_pace_lstart, r_pace_note, r_pace_swap, r_pace_shown, r_pace_htick;
std::atomic<uint32_t> pace_serial{0}, pace_cur{0};
std::atomic<uint64_t> pace_last_due{0}, pace_scans{0}, pace_waits{0}, pace_timeouts{0}, pace_wait_ns{0};
struct PaceBase { std::atomic<uint32_t> va{0}, wh{0}, serial{0}; };
PaceBase pace_base[8];                 // surfaces the game presented into (guest VA in the game's task)
std::atomic<uint32_t> pace_base_rr{0};
struct PaceTag { std::atomic<uint32_t> id{0}, serial{0}; };
PaceTag pace_tags[16];                 // surface id -> newest game serial copied into it (accel transfer)

struct PaceWriter {
    static constexpr int kN = 4096;
    uint64_t pres_t[kN] = {};          // by serial % kN
    std::vector<uint64_t> ticks;       // last tick of the previous second first
    std::vector<uint64_t> pend;        // present times not yet inside a closed tick interval
    std::vector<uint64_t> hticks;
    uint32_t last_swap = 0, last_shown = 0, last_latch = 0;
    uint64_t p_sc_ = 0, p_w_ = 0, p_to_ = 0, p_wn_ = 0;
    double seq_at_ = [] {
        const char* e = getenv("PURPLISH_PACE_SEQ");
        if (!e) e = getenv("IOSUSER_PACE_SEQ");
        return e ? atof(e) : 0.0;
    }();
    static double p(std::vector<double>& v, double q) {
        if (v.empty()) return 0;
        size_t k = (size_t)(q * (v.size() - 1) + 0.5);
        std::nth_element(v.begin(), v.begin() + k, v.end());
        return v[k];
    }
    static uint64_t tick_before(const std::vector<uint64_t>& T, uint64_t t) {   // 0 = none
        auto it = std::upper_bound(T.begin(), T.end(), t);
        return it == T.begin() ? 0 : *(it - 1);
    }
    void line(FILE* f, double tsec) {
        const double per = 1e9 / 60;
        // Events first, ticks after: every event then has the tick before it in hand.
        std::vector<std::pair<uint64_t, uint32_t>> ev_pres, ev_latch, ev_swap, ev_shown, ev_lstart, ev_note;
        r_pace_note.drain([&](uint64_t t, uint32_t s) { ev_note.push_back({t, s}); });
        r_pace_lstart.drain([&](uint64_t t, uint32_t s) { ev_lstart.push_back({t, s}); });
        r_pace_pres.drain([&](uint64_t t, uint32_t s) { ev_pres.push_back({t, s}); });
        r_pace_latch.drain([&](uint64_t t, uint32_t s) { ev_latch.push_back({t, s}); });
        r_pace_swap.drain([&](uint64_t t, uint32_t s) { ev_swap.push_back({t, s}); });
        r_pace_shown.drain([&](uint64_t t, uint32_t s) { ev_shown.push_back({t, s}); });
        if (ticks.size() > 1) ticks.erase(ticks.begin(), ticks.end() - 1);
        r_pace_tick.drain([&](uint64_t t, uint32_t) { if (ticks.empty() || t > ticks.back()) ticks.push_back(t); });
        if (hticks.size() > 1) hticks.erase(hticks.begin(), hticks.end() - 1);
        r_pace_htick.drain([&](uint64_t t, uint32_t) { hticks.push_back(t); });
        uint64_t npres = 0;
        std::vector<double> phase;
        int bins[4] = {};
        for (auto [t, s] : ev_pres) {
            pres_t[s % kN] = t;
            npres++;
            pend.push_back(t);
            uint64_t tk = tick_before(ticks, t);
            if (tk && t - tk < 2 * per) {
                double ph = (t - tk) / 1e6;
                phase.push_back(ph);
                bins[std::min(3, (int)(ph / (per / 4e6)))]++;
            }
        }
        // Closed tick intervals [T_i, T_i+1): how many game frames finished in each.
        uint64_t iv = 0, i0 = 0, i2 = 0, ilong = 0;
        std::sort(pend.begin(), pend.end());
        size_t k = 0;
        for (size_t i = 0; i + 1 < ticks.size(); i++) {
            while (k < pend.size() && pend[k] < ticks[i]) k++;
            size_t c = 0;
            while (k < pend.size() && pend[k] < ticks[i + 1]) { k++; c++; }
            if (ticks[i + 1] - ticks[i] > per * 3 / 2) { ilong++; continue; }
            iv++;
            if (c == 0) i0++;
            else if (c >= 2) i2++;
        }
        if (!ticks.empty()) pend.erase(pend.begin(), std::lower_bound(pend.begin(), pend.end(), ticks.back()));
        std::vector<double> latch;
        uint64_t nlatch = 0, ldup = 0, ldrop = 0, lback = 0;
        for (auto [t, s] : ev_latch) {
            nlatch++;
            if (last_latch) {
                if (s == last_latch) ldup++;
                else if (s > last_latch + 1) ldrop += s - last_latch - 1;
                else if (s < last_latch) lback++;
            }
            last_latch = s;
            uint64_t pt = s ? pres_t[s % kN] : 0;
            if (pt) latch.push_back(((double)(int64_t)(t - pt)) / 1e6);
        }
        std::vector<double> lat, sph;
        uint64_t nsw = 0, dup = 0, drop = 0, back = 0;
        for (auto [t, s] : ev_swap) {
            nsw++;
            uint64_t tk = tick_before(ticks, t);
            if (tk && t - tk < 2 * per) sph.push_back((t - tk) / 1e6);
            if (!s) continue;
            if (last_swap) {
                if (s == last_swap) dup++;
                else if (s > last_swap + 1) drop += s - last_swap - 1;
                else if (s < last_swap) back++;
            }
            last_swap = s;
            uint64_t pt = pres_t[s % kN];
            if (pt && t > pt) lat.push_back((t - pt) / 1e6);
        }
        std::vector<double> slat, shph;
        uint64_t nsh = 0, sdup = 0, sdrop = 0;
        for (auto [t, s] : ev_shown) {
            nsh++;
            uint64_t tk = tick_before(hticks, t);
            if (tk && t - tk < 2 * per) shph.push_back((t - tk) / 1e6);
            if (!s) continue;
            if (last_shown) {
                if (s == last_shown) sdup++;
                else if (s > last_shown + 1) sdrop += s - last_shown - 1;
            }
            last_shown = s;
            uint64_t pt = pres_t[s % kN];
            if (pt && t > pt) slat.push_back((t - pt) / 1e6);
        }
        if (seq_at_ > 0 && tsec >= seq_at_ && tsec < seq_at_ + 2) {   // PURPLISH_PACE_SEQ=<s>: raw events for 2 s
            uint64_t base = ticks.empty() ? 0 : ticks.front();
            auto dump = [&](const char* n, const std::vector<std::pair<uint64_t, uint32_t>>& v) {
                fprintf(f, "[pace-seq] t=%.1f %s", tsec, n);
                for (auto [t, s] : v) fprintf(f, " %u@%.2f", s, ((double)(int64_t)(t - base)) / 1e6);
                fputc('\n', f);
            };
            std::vector<std::pair<uint64_t, uint32_t>> tk;
            for (auto t : ticks) tk.push_back({t, 0});
            dump("tick", tk); dump("pres", ev_pres); dump("lstart", ev_lstart); dump("note", ev_note); dump("latch", ev_latch); dump("swap", ev_swap);
        }
        if (!npres && !nlatch) return;
        double pmin = phase.empty() ? 0 : *std::min_element(phase.begin(), phase.end());
        double pmax = phase.empty() ? 0 : *std::max_element(phase.begin(), phase.end());
        double lmin = latch.empty() ? 0 : *std::min_element(latch.begin(), latch.end());
        double tmin = lat.empty() ? 0 : *std::min_element(lat.begin(), lat.end());
        double tmax = lat.empty() ? 0 : *std::max_element(lat.begin(), lat.end());
        fprintf(f, "[pace] t=%.1f presents=%llu phase_ms=%.2f/%.2f/%.2f phase_q=%d,%d,%d,%d ticks=%llu t0=%llu t2=%llu tlong=%llu "
                   "latches=%llu latch_ms=%.2f/%.2f/%.2f swaps=%llu dup=%llu drop=%llu lat_ms=%.2f/%.2f/%.2f swap_phase_ms=%.2f/%.2f",
                tsec, (unsigned long long)npres, pmin, p(phase, 0.5), pmax, bins[0], bins[1], bins[2], bins[3], (unsigned long long)iv,
                (unsigned long long)i0, (unsigned long long)i2, (unsigned long long)ilong, (unsigned long long)nlatch, lmin, p(latch, 0.5),
                p(latch, 1.0), (unsigned long long)nsw, (unsigned long long)dup, (unsigned long long)drop, tmin, p(lat, 0.5), tmax,
                p(sph, 0.5), p(sph, 1.0));
        {
            uint64_t sc = pace_scans.load(std::memory_order_relaxed), w = pace_waits.load(std::memory_order_relaxed),
                     to = pace_timeouts.load(std::memory_order_relaxed), wn = pace_wait_ns.load(std::memory_order_relaxed);
            if (sc) fprintf(f, " scans=%llu scan_wait=%llu scan_timeout=%llu scan_wait_ms=%.2f", (unsigned long long)(sc - p_sc_),
                            (unsigned long long)(w - p_w_), (unsigned long long)(to - p_to_), (wn - p_wn_) / 1e6);
            p_sc_ = sc; p_w_ = w; p_to_ = to; p_wn_ = wn;
        }
        fprintf(f, " back=%llu ldup=%llu ldrop=%llu lback=%llu ser=%u/%u/%u", (unsigned long long)back, (unsigned long long)ldup,
                (unsigned long long)ldrop, (unsigned long long)lback,
                ev_pres.empty() ? 0u : ev_pres.back().second, last_latch, last_swap);
        if (nsh || !hticks.empty())
            fprintf(f, " shown=%llu sdup=%llu sdrop=%llu slat_ms=%.2f/%.2f shown_phase_ms=%.2f/%.2f/%.2f htick=%zu", (unsigned long long)nsh,
                    (unsigned long long)sdup, (unsigned long long)sdrop, p(slat, 0.5), p(slat, 1.0), p(shph, 0.0), p(shph, 0.5), p(shph, 1.0),
                    hticks.size());
        fputc('\n', f);
    }
};
PaceWriter g_pace;

class Writer {
public:
    void run() {
#ifdef __APPLE__
        pthread_setname_np("perf writer");
#endif
        f_ = g_path.empty() ? stderr : fopen(g_path.c_str(), "w");
        if (!f_) { fprintf(stderr, "[perf] cannot open %s; logging to stderr\n", g_path.c_str()); f_ = stderr; }
        fprintf(f_, "[perf-start] log=%s jank>%llums anim>=%d swaps/%llums tick=%llums slowcall>=%.1fms\n", g_path.empty() ? "stderr" : g_path.c_str(),
                (unsigned long long)(kJankNs / kMs), kAnimSwaps, (unsigned long long)(kAnimWindowNs / kMs), (unsigned long long)(kTickNs / kMs),
                slow_ns() / 1e6);
        core_map_init();
        fprintf(f_, "[cores-map] perflevel0(P)=%d perflevel1(E)=%d rule: cpu<%d is E\n", g_ncpu_p, g_ncpu_e, g_ncpu_e < 0 ? 0 : g_ncpu_e);
        fflush(f_);
        uint64_t next_line = g_t0 + 1000 * kMs, next_hist = g_t0 + 30000 * kMs;
        for (;;) {
            std::this_thread::sleep_for(std::chrono::nanoseconds(kTickNs));
            std::lock_guard<std::mutex> g(mu_);
            if (done_) continue;   // flush_exit wrote the last lines; the process is about to _exit
            uint64_t now = now_ns();
            sample(now);
            if (now < next_line) continue;
            next_line += 1000 * kMs;
            if (next_line <= now) next_line = now + 1000 * kMs;
            line(now, false);
            if (now >= next_hist) { next_hist += 30000 * kMs; hist(now); }
            fflush(f_);
        }
    }

    // Emulator exit: the last partial second, janks still waiting for a sample, the histogram.
    void final_flush() {
        std::unique_lock<std::mutex> g(mu_, std::defer_lock);
        for (int i = 0; i < 100 && !g.try_lock(); i++) std::this_thread::sleep_for(std::chrono::milliseconds(2));
        if (!g.owns_lock() || done_ || !f_) return;   // writer not started yet, or stuck: nothing safe to do
        uint64_t now = now_ns();
        sample(now);
        line(now, true);
        hist(now);
        fprintf(f_, "[perf-end] t=%.3f\n", ts(now));
        fflush(f_);
        done_ = true;
    }

private:
    static constexpr uint64_t kTickNs = 20 * kMs;
    static constexpr int kJs = 1024;      // global samples: 20 s at 20 ms
    static constexpr int kTr = 6;         // tracked (presenting / swapping) threads
    static constexpr int kTs = 200;       // snapshots per tracked thread: 4 s at 20 ms
    std::mutex mu_;
    bool done_ = false;
    FILE* f_ = nullptr;
    Sample js_[kJs];
    uint64_t js_n_ = 0;
    uint64_t jit_blocks_last_ = 0, jit_bytes_last_ = 0;
    bool jit_first_ = true;
    Sample p_{};   // global counters at the previous [perf] line
    unsigned long long p_rec_bytes_ = 0;
    uint64_t pj_ns_[kMaxAccts] = {}, pj_blocks_[kMaxAccts] = {};   // per record: JIT totals at the last line (jit_top)
    uint32_t pj_gen_[kMaxAccts] = {};
    uint64_t pj_lock_[kMaxAccts][kLockCauses] = {}, pj_inval_[kMaxAccts] = {};
    uint64_t p_sc_ = 0, p_lookups_ = 0, p_lookup_hits_ = 0;
    uint64_t pj_lk_[kMaxAccts] = {}, pj_lkh_[kMaxAccts] = {};   // per record: lookups / hits at the last line (lookup_top)
    uint64_t p_lock_ns_[kLockCauses] = {}, p_lock_n_[kLockCauses] = {}, p_lock_sc_ns_ = 0, p_lock_sc_n_ = 0;
    uint64_t p_src_[kInvalSrcs] = {}, p_src_q_[kInvalSrcs] = {}, p_queued_ = 0;
    uint64_t p_inval_req_ = 0, p_inval_bytes_ = 0, p_fastmem_ = 0, p_slow_drop_ = 0, p_bails_ = 0, p_jit_lock_n_ = 0, p_inval_blocks_ = 0;
    uint64_t p_swaps_ = 0, p_presented_ = 0, p_shown_ = 0, p_ticks_ = 0, p_missed_ = 0, p_gl_ns_ = 0, p_gl_calls_ = 0,
             p_rb_ns_ = 0, p_rb_n_ = 0;
    Stat swap_, compose_, present_, copy_, mainq_, vsync_;
    // vsync history for the jank windows: (time, lateness us)
    struct VS { uint64_t t; uint32_t late; };
    VS vh_[512];
    uint64_t vh_n_ = 0;
    uint64_t hist_all_[7] = {}, hist_anim_[7] = {};
    std::vector<int> pending_;   // jank slots whose window is newer than the last sample
    struct Tracked {
        Acct* a = nullptr;
        uint32_t gen = 0;
        std::vector<TSnap> ring;
        uint64_t n = 0;
        char name[64] = "?";   // host thread name (pid.exe.tid) when tracking started
        uint64_t cpu_prev[kCpus] = {};   // [cores]: cpu_h at the previous line
        uint64_t pres_prev = 0, swaps_prev = 0;
    };
    Tracked tr_[kTr];

    static uint64_t sc_blocks() { return purplish_jit_sc_blocks(); }
    static uint64_t pool_bytes() {
#ifdef OAKNUT_DUAL_MAP
        size_t live = 0, hw = 0, sz = 0;
        if (purplish_jit_pool_usage(&live, &hw, &sz)) return live;
#endif
        return 0;
    }
    static Sample global(uint64_t now) {
        unsigned long long rec = 0, rb = 0, af = 0, sm = 0, bl = 0;
        dynarmic_jit_pressure_stats(&rec, &rb, &af, &sm, &bl);
        auto L = [](std::atomic<uint64_t>& a) { return a.load(std::memory_order_relaxed); };
        return Sample{now, sc_blocks(), L(c_jit_blocks), L(c_jit_ns), L(c_jit_lock_ns), L(c_inval_n), L(c_inval_ns), L(c_clear_n),
                      L(c_clear_ns), L(c_fault_n), L(c_fault_ns), L(c_slow), rec, L(c_lookup_n), L(c_lookup_hits)};
    }

    void sample(uint64_t now) {
        js_[js_n_++ % kJs] = global(now);
        track(now);
        for (auto& tr : tr_) if (tr.a) snap(tr, now);
    }

    // Keep up to kTr threads that presented (GL) or swapped (framebuffer) in the last 2 s.
    void track(uint64_t now) {
        int n = n_accts.load(std::memory_order_acquire);
        for (int i = 0; i < n; i++) {
            Acct* a = accts[i];
            if (!a->live.load(std::memory_order_acquire)) continue;
            uint64_t last = std::max(a->last_present.load(std::memory_order_relaxed), a->last_swap.load(std::memory_order_relaxed));
            if (!last || last + 2000 * kMs < now) continue;
            uint32_t gen = a->gen.load(std::memory_order_acquire);
            Tracked* slot = nullptr;
            for (auto& tr : tr_) if (tr.a == a && tr.gen == gen) { slot = &tr; break; }
            if (slot) continue;
            for (auto& tr : tr_) if (!tr.a) { slot = &tr; break; }
            if (!slot) {   // full: replace one idle for over 2 s or gone
                for (auto& tr : tr_) {
                    uint64_t l = std::max(tr.a->last_present.load(std::memory_order_relaxed), tr.a->last_swap.load(std::memory_order_relaxed));
                    if (tr.gen != tr.a->gen.load(std::memory_order_relaxed) || l + 2000 * kMs < now) { slot = &tr; break; }
                }
            }
            if (!slot) continue;
            slot->a = a; slot->gen = gen; slot->n = 0;
            slot->ring.assign(kTs, TSnap{});
            for (int c = 0; c < kCpus; c++) slot->cpu_prev[c] = a->cpu_h[c].load(std::memory_order_relaxed);
            slot->pres_prev = a->presents.load(std::memory_order_relaxed);
            slot->swaps_prev = a->swaps.load(std::memory_order_relaxed);
            thread_name(a, slot->name, sizeof slot->name);
        }
    }

    static void thread_name(const Acct* a, char* out, size_t n) {
#ifdef __APPLE__
        thread_extended_info_data_t ei;
        mach_msg_type_number_t c = THREAD_EXTENDED_INFO_COUNT;
        mach_port_t p = a->mport.load(std::memory_order_relaxed);
        if (a->live.load(std::memory_order_relaxed) && p &&
            thread_info(p, THREAD_EXTENDED_INFO, (thread_info_t)&ei, &c) == KERN_SUCCESS && ei.pth_name[0]) {
            snprintf(out, n, "%s", ei.pth_name);
            for (char* q = out; *q; q++) if (*q == ' ') *q = '_';
        }
#else
        const uint32_t tid = a->mport.load(std::memory_order_relaxed);
        if (!tid || !a->live.load(std::memory_order_relaxed)) return;
        char path[48], name[32] = "";
        snprintf(path, sizeof path, "/proc/self/task/%u/comm", tid);
        FILE* f = fopen(path, "re");
        if (!f) return;
        if (fgets(name, sizeof name, f)) name[strcspn(name, "\n")] = 0;
        fclose(f);
        for (char* q = name; *q; q++) if (*q == ' ') *q = '_';
        if (*name) snprintf(out, n, "%s", name);
#endif
    }

    static uint64_t thread_cpu_ns(Acct* a) {
#ifdef __APPLE__
        thread_basic_info_data_t bi;
        mach_msg_type_number_t c = THREAD_BASIC_INFO_COUNT;
        mach_port_t p = a->mport.load(std::memory_order_relaxed);
        if (p && thread_info(p, THREAD_BASIC_INFO, (thread_info_t)&bi, &c) == KERN_SUCCESS)
            return (uint64_t)(bi.user_time.seconds + bi.system_time.seconds) * 1000000000ull +
                   (uint64_t)(bi.user_time.microseconds + bi.system_time.microseconds) * 1000ull;
#else
        // The clock pthread_getcpuclockid gives for a thread, from its id: that call needs a thread known to be alive.
        const uint32_t tid = a->mport.load(std::memory_order_relaxed);
        timespec t;
        if (tid && clock_gettime((clockid_t)(~tid << 3 | 6), &t) == 0) return (uint64_t)t.tv_sec * 1000000000ull + (uint64_t)t.tv_nsec;
#endif
        return 0;
    }

    void snap(Tracked& tr, uint64_t now) {
        Acct* a = tr.a;
        if (a->gen.load(std::memory_order_acquire) != tr.gen) { tr.a = nullptr; return; }
        TSnap& s = tr.ring[tr.n++ % kTs];
        auto L = [](const std::atomic<uint64_t>& x) { return x.load(std::memory_order_relaxed); };
        s.t = now;
        s.cpu_ns = a->live.load(std::memory_order_relaxed) ? thread_cpu_ns(a) : 0;
        s.jit_ns = L(a->jit_ns); s.jit_blocks = L(a->jit_blocks); s.jit_lock_ns = L(a->jit_lock_ns);
        s.presents = L(a->presents); s.swaps = L(a->swaps);
        for (int i = 0; i <= kSlots; i++) { s.h[i] = L(a->h[i]); s.b[i] = L(a->b[i]); s.n[i] = L(a->n[i]); }
        s.ph_key = s.pb_key = 0; s.ph = s.pb = 0;
        uint32_t st = a->st.load(std::memory_order_relaxed);
        auto clamp = [&](uint64_t from, uint64_t to) { return from && to > from && to - from < 600000 * kMs ? to - from : 0; };
        uint64_t tc = L(a->t_call), bd = L(a->blk_done), tw = L(a->t_wait);
        if (st == kHost) {
            s.ph_key = a->key.load(std::memory_order_relaxed);
            uint64_t w = clamp(tc, now);
            s.ph = w > bd ? w - bd : 0;
        } else if (st == kWait) {
            s.pb_key = a->wkey.load(std::memory_order_relaxed);
            s.pb = clamp(tw, now);
            if (tc && tw > tc) {   // waiting inside a call: the call's handler time before this wait
                s.ph_key = a->key.load(std::memory_order_relaxed);
                uint64_t w = clamp(tc, tw);
                s.ph = w > bd ? w - bd : 0;
            }
        }
    }

    // Samples bracketing [a, b]: last at or before a (else the oldest), first at or after b.
    bool js_between(uint64_t a, uint64_t b, const Sample** lo, const Sample** hi) {
        uint64_t n = std::min<uint64_t>(js_n_, kJs);
        if (!n) return false;
        *lo = nullptr; *hi = nullptr;
        for (uint64_t i = 0; i < n; i++) {
            const Sample& s = js_[(js_n_ - 1 - i) % kJs];   // newest first
            if (s.t >= b) *hi = &s;
            if (s.t <= a) { *lo = &s; break; }
        }
        if (!*hi) return false;          // window not closed by a sample yet
        if (!*lo) *lo = &js_[(js_n_ - n) % kJs];
        return true;
    }
    static const TSnap* tsnap_at_or_before(const Tracked& tr, uint64_t t) {
        uint64_t n = std::min<uint64_t>(tr.n, kTs);
        for (uint64_t i = 0; i < n; i++) {
            const TSnap& s = tr.ring[(tr.n - 1 - i) % kTs];
            if (s.t <= t) return &s;
        }
        return n ? &tr.ring[(tr.n - n) % kTs] : nullptr;
    }
    static const TSnap* tsnap_at_or_after(const Tracked& tr, uint64_t t) {
        uint64_t n = std::min<uint64_t>(tr.n, kTs);
        const TSnap* r = nullptr;
        for (uint64_t i = 0; i < n; i++) {
            const TSnap& s = tr.ring[(tr.n - 1 - i) % kTs];
            if (s.t < t) break;
            r = &s;
        }
        return r;
    }

    double vsync_late_between(uint64_t a, uint64_t b) {
        uint32_t m = 0;
        uint64_t n = std::min<uint64_t>(vh_n_, 512);
        for (uint64_t i = 0; i < n; i++) {
            const VS& v = vh_[(vh_n_ - 1 - i) % 512];
            if (v.t < a) break;
            if (v.t <= b) m = std::max(m, v.late);
        }
        return m / 1000.0;
    }

    static int bin(uint32_t us) {
        static const uint32_t lim[6] = {17000, 20000, 25000, 33000, 50000, 100000};
        for (int i = 0; i < 6; i++) if (us <= lim[i]) return i;
        return 6;
    }

    double ts(uint64_t t) const { return (double)((int64_t)(t - g_t0)) / 1e9; }

    // Per-key totals of one snapshot: slots (keys as they are now; a slot's key never changes within a
    // record's generation, and its counters were 0 before the key was set) plus the in-progress part.
    struct KV { uint64_t h = 0, b = 0, n = 0; };
    static void totals(const Acct* a, const TSnap& s, std::unordered_map<uint32_t, KV>& m) {
        for (int i = 0; i <= kSlots; i++) {
            uint32_t k = a->keys[i].load(std::memory_order_acquire);
            if (!k || (!s.h[i] && !s.b[i] && !s.n[i])) continue;
            KV& v = m[k];
            v.h += s.h[i]; v.b += s.b[i]; v.n += s.n[i];
        }
        if (s.ph_key) m[s.ph_key].h += s.ph;
        if (s.pb_key) m[s.pb_key].b += s.pb;
    }

    // [jank-thr] for the presenting / swapping threads of one jank window [a, b].
    void jank_threads(uint64_t a, uint64_t b) {
        struct Row { const Tracked* tr; const TSnap *lo, *hi; uint64_t pres, swaps; };
        std::vector<Row> rows;
        for (auto& tr : tr_) {
            if (!tr.a || !tr.n) continue;
            const TSnap* hi = tsnap_at_or_after(tr, b);
            const TSnap* lo = tsnap_at_or_before(tr, a);
            const TSnap* sec = tsnap_at_or_before(tr, b > 1000 * kMs ? b - 1000 * kMs : 0);
            if (!hi || !lo || !sec) continue;
            uint64_t pres = hi->presents - sec->presents, swaps = hi->swaps - sec->swaps;
            if (!pres && !swaps) continue;   // relevant: presented or swapped in the second up to the jank's end
            rows.push_back({&tr, lo, hi, pres, swaps});
        }
        std::sort(rows.begin(), rows.end(), [](const Row& x, const Row& y) {
            if ((x.swaps > 0) != (y.swaps > 0)) return x.swaps > 0;   // the framebuffer swapper first
            return x.pres > y.pres;                                    // then the busiest presenter (the game)
        });
        if (rows.size() > 4) rows.resize(4);
        for (auto& r : rows) {
            const Acct* acct = r.tr->a;
            std::unordered_map<uint32_t, KV> mhi, mlo;
            totals(acct, *r.hi, mhi);
            totals(acct, *r.lo, mlo);
            struct D { uint32_t k; double h, b; uint64_t n; };
            std::vector<D> d;
            double host = 0, blk = 0;
            for (auto& [k, v] : mhi) {
                KV l = mlo.count(k) ? mlo[k] : KV{};
                double dh = v.h > l.h ? (v.h - l.h) / 1e6 : 0, db = v.b > l.b ? (v.b - l.b) / 1e6 : 0;
                uint64_t dn = v.n > l.n ? v.n - l.n : 0;
                if (dh <= 0 && db <= 0 && !dn) continue;
                d.push_back({k, dh, db, dn});
                host += dh; blk += db;
            }
            auto top = [&](bool by_blocked, char* out, size_t n) {
                std::sort(d.begin(), d.end(), [&](const D& x, const D& y) { return by_blocked ? x.b > y.b : x.h > y.h; });
                size_t o = 0;
                out[0] = 0;
                for (size_t i = 0, shown = 0; i < d.size() && shown < 3 && o < n; i++) {
                    double v = by_blocked ? d[i].b : d[i].h;
                    if (v < 0.05) break;
                    char nm[64];
                    o += snprintf(out + o, n - o, "%s%s:%.1f/%llu", shown ? "," : "", key_name(d[i].k, nm, sizeof nm), v, (unsigned long long)d[i].n);
                    shown++;
                }
                if (!out[0]) snprintf(out, n, "-");
            };
            char th[256], tb[256];
            top(false, th, sizeof th);
            top(true, tb, sizeof tb);
            double span = (r.hi->t - r.lo->t) / 1e6;
            double jit = (r.hi->jit_ns - r.lo->jit_ns) / 1e6, lock = (r.hi->jit_lock_ns - r.lo->jit_lock_ns) / 1e6;
            double guest = span - jit - lock - host - blk;
            double cpu = r.hi->cpu_ns && r.lo->cpu_ns && r.hi->cpu_ns >= r.lo->cpu_ns ? (r.hi->cpu_ns - r.lo->cpu_ns) / 1e6 : -1;
            char name[64];
            snprintf(name, sizeof name, "%s", r.tr->name);
            thread_name(acct, name, sizeof name);   // current name (exec renames)
            char role[48];
            if (r.swaps) snprintf(role, sizeof role, "swap:%llu", (unsigned long long)r.swaps);
            else snprintf(role, sizeof role, "present:%llu", (unsigned long long)r.pres);
            fprintf(f_, "[jank-thr] t=%.3f thr=%s role=%s span_ms=%.1f cpu_ms=%.1f jit_ms=%.1f jit_blocks=%llu jit_lock_ms=%.1f "
                        "host_ms=%.1f host_top=%s blocked_ms=%.1f wait_top=%s guest_ms=%.1f\n",
                    ts(b), name, role, span, cpu, jit, (unsigned long long)(r.hi->jit_blocks - r.lo->jit_blocks), lock, host, th, blk, tb,
                    guest < 0 ? 0.0 : guest);
        }
    }

    void drain_janks(bool force) {
        uint64_t end = jank_idx.load(std::memory_order_acquire);
        if (end - jank_rd > 64) jank_rd = end - 64;
        for (; jank_rd < end; jank_rd++) {
            Jank& j = janks[jank_rd % 64];
            if (j.seq.load(std::memory_order_acquire) != jank_rd + 1) break;
            pending_.push_back((int)(jank_rd % 64));
        }
        std::vector<int> keep;
        for (int k : pending_) {
            Jank& j = janks[k];
            const Sample *lo, *hi;
            if (!js_between(j.t - j.dt, j.t, &lo, &hi)) {
                if (!force) { keep.push_back(k); continue; }
                fprintf(f_, "[jank] t=%.3f dt_ms=%.1f compose_ms=%.2f (window not closed by a sample at exit)\n", ts(j.t), j.dt / 1e6, j.compose_us / 1000.0);
                continue;
            }
            fprintf(f_, "[jank] t=%.3f dt_ms=%.1f compose_ms=%.2f mainq_ms=%.2f gl_ms_window=%.1f jit_blocks_window=%llu vsync_late_ms=%.2f "
                        "jit_all_blocks_window=%llu jit_ms_window=%.1f jit_lock_ms_window=%.1f jit_inval_window=%llu/%.2f jit_clear_window=%llu "
                        "jit_reclaim_window=%llu fault_window=%llu/%.2f slowcalls_window=%llu jit_lookup_window=%llu/%llu sample_span_ms=%.0f\n",
                    ts(j.t), j.dt / 1e6, j.compose_us / 1000.0, j.mainq_us / 1000.0, j.gl / 1e6, (unsigned long long)(hi->blocks - lo->blocks),
                    vsync_late_between(j.t - j.dt, j.t), (unsigned long long)(hi->all - lo->all), (hi->jit_ns - lo->jit_ns) / 1e6,
                    (hi->lock_ns - lo->lock_ns) / 1e6, (unsigned long long)(hi->inval_n - lo->inval_n), (hi->inval_ns - lo->inval_ns) / 1e6,
                    (unsigned long long)(hi->clear_n - lo->clear_n), (unsigned long long)(hi->reclaims - lo->reclaims),
                    (unsigned long long)(hi->fault_n - lo->fault_n), (hi->fault_ns - lo->fault_ns) / 1e6, (unsigned long long)(hi->slow - lo->slow),
                    (unsigned long long)(hi->lookups - lo->lookups), (unsigned long long)(hi->lookup_hits - lo->lookup_hits), (hi->t - lo->t) / 1e6);
            jank_threads(j.t - j.dt, j.t);
        }
        pending_.swap(keep);
    }

    // [vsync] t= who=pid.exe n= dt_ms=min/mean/max sd_ms= gaps= late_ms=p50/max, one per client that got
    // vsync messages this second (dt over the timestamps it was sent).
    void vsync_clients(uint64_t now) {
        std::lock_guard<std::mutex> g(vst_mu);
        for (auto it = vst.begin(); it != vst.end();) {
            VsyncClient& c = it->second;
            if (c.late_us.empty()) { it = vst.erase(it); continue; }
            double mean = c.n ? c.s / c.n : 0, var = c.n ? c.s2 / c.n - mean * mean : 0;
            Stat late;
            late.v.swap(c.late_us);
            fprintf(f_, "[vsync] t=%.1f who=%s n=%llu dt_ms=%.3f/%.3f/%.3f sd_ms=%.3f gaps=%llu late_ms=%.2f/%.2f\n", ts(now), c.who.c_str(),
                    (unsigned long long)c.n, c.dmin, mean, c.dmax, var > 0 ? std::sqrt(var) : 0.0, (unsigned long long)c.gaps, late.pct(0.5), late.max());
            c.n = c.gaps = 0; c.dmin = c.dmax = c.s = c.s2 = 0;
            late.v.clear();
            late.v.swap(c.late_us);   // keep the capacity
            ++it;
        }
    }

    // [cores] t= thr= role= P= E= cpus=n:count,...: per tracked (presenting / swapping) thread, the host core
    // type seen at its GL traps and SwapEnds this second (R5b). Threads that did neither this second: no line.
    void cores(uint64_t now) {
        for (auto& tr : tr_) {
            if (!tr.a || tr.gen != tr.a->gen.load(std::memory_order_acquire)) continue;
            uint64_t p = 0, e = 0;
            char cpus[256];
            size_t o = 0;
            cpus[0] = 0;
            for (int c = 0; c < kCpus; c++) {
                uint64_t v = tr.a->cpu_h[c].load(std::memory_order_relaxed), d = v - tr.cpu_prev[c];
                tr.cpu_prev[c] = v;
                if (!d) continue;
                if (c < g_ncpu_e) e += d; else p += d;
                if (o < sizeof cpus) o += snprintf(cpus + o, sizeof cpus - o, "%s%d:%llu", o ? "," : "", c, (unsigned long long)d);
            }
            uint64_t pr = tr.a->presents.load(std::memory_order_relaxed), sw = tr.a->swaps.load(std::memory_order_relaxed);
            uint64_t dpr = pr - tr.pres_prev, dsw = sw - tr.swaps_prev;
            tr.pres_prev = pr; tr.swaps_prev = sw;
            if (!p && !e) continue;
            char name[64];
            snprintf(name, sizeof name, "%s", tr.name);
            thread_name(tr.a, name, sizeof name);
            char role[48];
            if (dsw) snprintf(role, sizeof role, "swap:%llu", (unsigned long long)dsw);
            else snprintf(role, sizeof role, "present:%llu", (unsigned long long)dpr);
            fprintf(f_, "[cores] t=%.1f thr=%s role=%s P=%llu E=%llu cpus=%s\n", ts(now), name, role, (unsigned long long)p,
                    (unsigned long long)e, cpus);
        }
    }

    void line(uint64_t now, bool final) {
        {
            std::vector<std::string> n;
            { std::lock_guard<std::mutex> g(notes_mu); n.swap(notes); }
            for (auto& s : n) fprintf(f_, "%s t=%.3f\n", s.c_str(), ts(now));
            std::vector<std::string> r;
            { std::lock_guard<std::mutex> g(raw_mu); r.swap(raw_lines); }
            for (auto& s : r) fprintf(f_, "%s\n", s.c_str());
        }
        r_swap.drain([&](uint64_t, uint32_t v) {
            uint32_t us = v & 0x7fffffffu;
            swap_.add(us);
            hist_all_[bin(us)]++;
            if (v & 0x80000000u) hist_anim_[bin(us)]++;
        });
        r_compose.drain([&](uint64_t, uint32_t v) { compose_.add(v); });
        r_present.drain([&](uint64_t, uint32_t v) { present_.add(v); });
        r_copy.drain([&](uint64_t, uint32_t v) { copy_.add(v); });
        r_mainq.drain([&](uint64_t, uint32_t v) { mainq_.add(v); });
        r_vsync.drain([&](uint64_t t, uint32_t v) { vsync_.add(v); vh_[vh_n_++ % 512] = {t, v}; });
        drain_janks(final);
        vsync_clients(now);
        cores(now);
        g_pace.line(f_, ts(now));

        uint64_t swaps = c_swaps.load(std::memory_order_relaxed), pres = c_presented.load(std::memory_order_relaxed),
                 shown = c_shown.load(std::memory_order_relaxed), ticks = c_ticks.load(std::memory_order_relaxed),
                 missed = c_missed.load(std::memory_order_relaxed), gl_ns = c_gl_ns.load(std::memory_order_relaxed),
                 gl_calls = c_gl_calls.load(std::memory_order_relaxed), rb_ns = c_rb_ns.load(std::memory_order_relaxed),
                 rb_n = c_rb_n.load(std::memory_order_relaxed);
        uint64_t blocks = sc_blocks(), bytes = pool_bytes();
        if (jit_first_) { jit_blocks_last_ = blocks; jit_bytes_last_ = bytes; jit_first_ = false; }
        long long d_blocks = (long long)blocks - (long long)jit_blocks_last_, d_bytes = (long long)bytes - (long long)jit_bytes_last_;
        jit_blocks_last_ = blocks; jit_bytes_last_ = bytes;
        uint64_t d_pres = pres - p_presented_, d_shown = shown - p_shown_;
        // JIT / faults / slow calls since the last line.
        Sample g = global(now);
        unsigned long long rec = 0, rec_bytes = 0, af = 0, sm = 0, bails = 0;
        dynarmic_jit_pressure_stats(&rec, &rec_bytes, &af, &sm, &bails);
        auto L = [](std::atomic<uint64_t>& a) { return a.load(std::memory_order_relaxed); };
        uint64_t inval_req = L(c_inval_req), inval_bytes = L(c_inval_bytes), fastmem = L(c_fastmem), slow_drop = L(c_slow_drop),
                 lock_n = L(c_jit_lock_n), inval_blocks = L(c_inval_blocks);
        char jit[2048];
        snprintf(jit, sizeof jit,
                 "jit_all_blocks=%llu jit_sc_blocks=%llu jit_ms=%.1f jit_lock_ms=%.1f/%llu jit_inval_req=%llu/%llu jit_inval=%llu/%llu/%.2f "
                 "jit_clear=%llu/%.2f jit_reclaim=%llu/%lluKB jit_bails=%llu fastmem_fault=%llu fault=%llu/%.2f slowcalls=%llu slowcall_dropped=%llu",
                 (unsigned long long)(g.all - p_.all), (unsigned long long)(L(c_jit_sc_blocks) - p_sc_), (g.jit_ns - p_.jit_ns) / 1e6,
                 (g.lock_ns - p_.lock_ns) / 1e6, (unsigned long long)(lock_n - p_jit_lock_n_), (unsigned long long)(inval_req - p_inval_req_),
                 (unsigned long long)(inval_bytes - p_inval_bytes_), (unsigned long long)(g.inval_n - p_.inval_n),
                 (unsigned long long)(inval_blocks - p_inval_blocks_), (g.inval_ns - p_.inval_ns) / 1e6, (unsigned long long)(g.clear_n - p_.clear_n),
                 (g.clear_ns - p_.clear_ns) / 1e6, (unsigned long long)(g.reclaims - p_.reclaims), (rec_bytes - p_rec_bytes_) >> 10,
                 (unsigned long long)(bails - p_bails_), (unsigned long long)(fastmem - p_fastmem_), (unsigned long long)(g.fault_n - p_.fault_n),
                 (g.fault_ns - p_.fault_ns) / 1e6, (unsigned long long)(g.slow - p_.slow), (unsigned long long)(slow_drop - p_slow_drop_));
        p_ = g;
        p_sc_ = L(c_jit_sc_blocks);
        // Lock waits by holder cause, shared-cache share; invalidation requests by source (requested/queued).
        {
            size_t o = strlen(jit);
            o += snprintf(jit + o, sizeof jit - o, " jit_lock_by=");
            for (int c = 0; c < kLockCauses && o < sizeof jit; c++) {
                uint64_t ns = L(c_lock_ns[c]), n = L(c_lock_n[c]);
                o += snprintf(jit + o, sizeof jit - o, "%s%s:%.1f/%llu", c ? "," : "", kLockCauseName[c], (ns - p_lock_ns_[c]) / 1e6, (unsigned long long)(n - p_lock_n_[c]));
                p_lock_ns_[c] = ns; p_lock_n_[c] = n;
            }
            uint64_t sns = L(c_lock_sc_ns), sn = L(c_lock_sc_n), q = L(c_inval_queued);
            if (o < sizeof jit)
                o += snprintf(jit + o, sizeof jit - o, " jit_lock_sc=%.1f/%llu jit_inval_queued=%llu", (sns - p_lock_sc_ns_) / 1e6,
                              (unsigned long long)(sn - p_lock_sc_n_), (unsigned long long)(q - p_queued_));
            p_lock_sc_ns_ = sns; p_lock_sc_n_ = sn; p_queued_ = q;
            if (o < sizeof jit)
                o += snprintf(jit + o, sizeof jit - o, " jit_lookup=%llu/%llu", (unsigned long long)(g.lookups - p_lookups_),
                              (unsigned long long)(g.lookup_hits - p_lookup_hits_));
            p_lookups_ = g.lookups; p_lookup_hits_ = g.lookup_hits;
            if (o < sizeof jit) o += snprintf(jit + o, sizeof jit - o, " jit_inval_src=");
            for (int i = 0; i < kInvalSrcs && o < sizeof jit; i++) {
                uint64_t r = L(c_inval_src[i]), qq = L(c_inval_src_q[i]);
                o += snprintf(jit + o, sizeof jit - o, "%s%s:%llu/%llu", i ? "," : "", kInvalSrcName[i], (unsigned long long)(r - p_src_[i]), (unsigned long long)(qq - p_src_q_[i]));
                p_src_[i] = r; p_src_q_[i] = qq;
            }
        }
        // Who compiled this second: top 3 threads by JIT ms (compile + lock wait + invalidation), with their
        // lock wait split by holder cause; and the top 3 threads by invalidation requests.
        {
            struct JT { double ms; uint64_t blocks; Acct* a; double lk[kLockCauses]; uint64_t lookups, hits; };
            struct IT { uint64_t n; Acct* a; };
            struct LT { uint64_t n, hits; Acct* a; };
            std::vector<JT> jt;
            std::vector<IT> it;
            std::vector<LT> lt;
            int na = n_accts.load(std::memory_order_acquire);
            for (int i = 0; i < na; i++) {
                Acct* a = accts[i];
                uint32_t gen = a->gen.load(std::memory_order_acquire);
                uint64_t ns = L(a->jit_ns) + L(a->jit_lock_ns), nb = L(a->jit_blocks), iv = L(a->inval_req), lk[kLockCauses];
                for (int c = 0; c < kLockCauses; c++) lk[c] = L(a->lock_by[c]);
                if (pj_gen_[i] != gen) {
                    pj_gen_[i] = gen; pj_ns_[i] = 0; pj_blocks_[i] = 0; pj_inval_[i] = 0; pj_lk_[i] = 0; pj_lkh_[i] = 0;
                    for (auto& v : pj_lock_[i]) v = 0;
                }
                bool live = a->live.load(std::memory_order_relaxed);
                uint64_t lkn = L(a->lookups), lkh = L(a->lookup_hits);
                uint64_t dlk = lkn >= pj_lk_[i] ? lkn - pj_lk_[i] : 0, dlkh = lkh >= pj_lkh_[i] ? lkh - pj_lkh_[i] : 0;
                if (ns > pj_ns_[i] && live) {
                    JT e{(ns - pj_ns_[i]) / 1e6, nb >= pj_blocks_[i] ? nb - pj_blocks_[i] : 0, a, {}, dlk, dlkh};
                    for (int c = 0; c < kLockCauses; c++) e.lk[c] = lk[c] >= pj_lock_[i][c] ? (lk[c] - pj_lock_[i][c]) / 1e6 : 0;
                    jt.push_back(e);
                }
                if (iv > pj_inval_[i] && live) it.push_back({iv - pj_inval_[i], a});
                if (dlk && live) lt.push_back({dlk, dlkh, a});
                pj_lk_[i] = lkn; pj_lkh_[i] = lkh;
                pj_ns_[i] = ns; pj_blocks_[i] = nb; pj_inval_[i] = iv;
                for (int c = 0; c < kLockCauses; c++) pj_lock_[i][c] = lk[c];
            }
            size_t k = std::min<size_t>(3, jt.size());
            std::partial_sort(jt.begin(), jt.begin() + k, jt.end(), [](const JT& x, const JT& y) { return x.ms > y.ms; });
            size_t o = strlen(jit);
            o += snprintf(jit + o, sizeof jit - o, " jit_top=");
            for (size_t i = 0; i < k && o < sizeof jit; i++) {
                char nm[64] = "?";
                thread_name(jt[i].a, nm, sizeof nm);
                o += snprintf(jit + o, sizeof jit - o, "%s%s:%.1f/%llu/l%.1fc%.1fi%.1fo%.1f/k%llu/%llu", i ? "," : "", nm, jt[i].ms,
                              (unsigned long long)jt[i].blocks, jt[i].lk[0], jt[i].lk[1], jt[i].lk[2], jt[i].lk[3],
                              (unsigned long long)jt[i].lookups, (unsigned long long)jt[i].hits);
            }
            if (!k && o < sizeof jit) o += snprintf(jit + o, sizeof jit - o, "-");
            size_t ki = std::min<size_t>(3, it.size());
            std::partial_sort(it.begin(), it.begin() + ki, it.end(), [](const IT& x, const IT& y) { return x.n > y.n; });
            if (o < sizeof jit) o += snprintf(jit + o, sizeof jit - o, " inval_top=");
            for (size_t i = 0; i < ki && o < sizeof jit; i++) {
                char nm[64] = "?";
                thread_name(it[i].a, nm, sizeof nm);
                o += snprintf(jit + o, sizeof jit - o, "%s%s:%llu", i ? "," : "", nm, (unsigned long long)it[i].n);
            }
            if (!ki && o < sizeof jit) o += snprintf(jit + o, sizeof jit - o, "-");
            size_t kl = std::min<size_t>(3, lt.size());
            std::partial_sort(lt.begin(), lt.begin() + kl, lt.end(), [](const LT& x, const LT& y) { return x.n > y.n; });
            if (o < sizeof jit) o += snprintf(jit + o, sizeof jit - o, " lookup_top=");
            for (size_t i = 0; i < kl && o < sizeof jit; i++) {
                char nm[64] = "?";
                thread_name(lt[i].a, nm, sizeof nm);
                o += snprintf(jit + o, sizeof jit - o, "%s%s:%llu/%llu", i ? "," : "", nm, (unsigned long long)lt[i].n, (unsigned long long)lt[i].hits);
            }
            if (!kl && o < sizeof jit) snprintf(jit + o, sizeof jit - o, "-");
        }
        p_rec_bytes_ = rec_bytes; p_bails_ = bails; p_inval_req_ = inval_req; p_inval_bytes_ = inval_bytes; p_fastmem_ = fastmem;
        p_slow_drop_ = slow_drop; p_jit_lock_n_ = lock_n; p_inval_blocks_ = inval_blocks;
        char extra[512] = "";
        if (g_extra) g_extra(extra, sizeof extra);
        fprintf(f_,
                "[perf] t=%.1f swaps=%llu shown=%llu coalesced=%lld host_ticks=%llu missed=%llu swap_dt_ms=%.1f/%.1f/%.1f "
                "compose_ms=%.2f/%.2f present_ms=%.2f/%.2f copy_ms=%.2f/%.2f mainq_ms=%.2f/%.2f vsync_jitter_ms=%.2f "
                "gl_ms=%.1f gl_calls=%llu readback_ms=%.1f readbacks=%llu jit_blocks=%+lld jit_bytes=%+lld %s "
                "swaps_total=%llu presented_total=%llu shown_total=%llu%s%s\n",
                ts(now), (unsigned long long)(swaps - p_swaps_), (unsigned long long)d_shown, (long long)d_pres - (long long)d_shown,
                (unsigned long long)(ticks - p_ticks_), (unsigned long long)(missed - p_missed_), swap_.pct(0.5), swap_.pct(0.95),
                swap_.max(), compose_.pct(0.5), compose_.max(), present_.pct(0.5), present_.max(), copy_.pct(0.5), copy_.max(),
                mainq_.pct(0.5), mainq_.max(), vsync_.max(), (gl_ns - p_gl_ns_) / 1e6, (unsigned long long)(gl_calls - p_gl_calls_),
                (rb_ns - p_rb_ns_) / 1e6, (unsigned long long)(rb_n - p_rb_n_), d_blocks, d_bytes, jit, (unsigned long long)swaps,
                (unsigned long long)pres, (unsigned long long)shown, extra[0] ? " " : "", extra);
        p_swaps_ = swaps; p_presented_ = pres; p_shown_ = shown; p_ticks_ = ticks; p_missed_ = missed;
        p_gl_ns_ = gl_ns; p_gl_calls_ = gl_calls; p_rb_ns_ = rb_ns; p_rb_n_ = rb_n;
        swap_.clear(); compose_.clear(); present_.clear(); copy_.clear(); mainq_.clear(); vsync_.clear();
    }

    void hist(uint64_t now) {
        auto put = [&](const char* name, const uint64_t* h) {
            fprintf(f_, "[perf-hist] t=%.1f %s <=17:%llu <=20:%llu <=25:%llu <=33:%llu <=50:%llu <=100:%llu >100:%llu\n", ts(now), name,
                    (unsigned long long)h[0], (unsigned long long)h[1], (unsigned long long)h[2], (unsigned long long)h[3],
                    (unsigned long long)h[4], (unsigned long long)h[5], (unsigned long long)h[6]);
        };
        put("swap_dt", hist_all_);        // every swap interval since start (idle gaps included)
        put("swap_dt_anim", hist_anim_);  // only intervals that started while animating
    }
};

Writer* g_writer = nullptr;

// The perf clock's origin is set here even with the logger off, so t_s() / purplish_perf_t() tag run.log
// lines (PURPLISH_GL_PROF, [proc]) on the same clock as a perf.log taken in another run.
struct AutoInit { AutoInit() { g_t0 = now_ns(); init(); } } g_auto_init;

}  // namespace

uint64_t now_ns() {
    return (uint64_t)std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
}

void set_log_path(const char* p) { if (!g_writer) g_path = p ? p : ""; }
void set_line_extra(void (*fn)(char*, size_t)) { g_extra = fn; }

double t_s() { return (double)((int64_t)(now_ns() - g_t0)) / 1e9; }

void flush_exit() {
    if (on && g_writer) g_writer->final_flush();
}

// ---- per-thread split ----

uint64_t call_begin_slow(uint32_t key) {
    Acct* a = me();
    if (a->st.load(std::memory_order_relaxed) != kGuest) return 0;   // nested (never expected): only the outer call counts
    uint64_t t = now_ns();
    a->key.store(key, std::memory_order_relaxed);
    a->blk_done.store(0, std::memory_order_relaxed);
    a->t_call.store(t, std::memory_order_relaxed);
    a->st.store(kHost, std::memory_order_relaxed);
    return t;
}

void call_end_slow(uint64_t t0) {
    Acct* a = tl_acct.a;
    if (!a) return;
    uint64_t t = now_ns(), wall = t > t0 ? t - t0 : 0, blk = a->blk_done.load(std::memory_order_relaxed);
    uint64_t hns = wall > blk ? wall - blk : 0;
    uint32_t key = a->key.load(std::memory_order_relaxed);
    int s = slot_of(a, key);
    add(a->h[s], hns);
    add(a->n[s], 1);
    a->t_call.store(0, std::memory_order_relaxed);
    a->st.store(kGuest, std::memory_order_relaxed);
    if (hns >= slow_ns()) slow_log(key, hns, blk, t);
}

void set_call_key_slow(uint32_t key) {
    Acct* a = tl_acct.a;
    if (a && a->st.load(std::memory_order_relaxed) == kHost) a->key.store(key, std::memory_order_relaxed);
}

uint32_t intern(const char* s) {
    // Per-thread cache by pointer (service names are stable std::strings), then the shared table.
    thread_local const char* c_ptr[8] = {};
    thread_local uint32_t c_id[8] = {};
    thread_local unsigned c_next = 0;
    for (int i = 0; i < 8; i++) if (c_ptr[i] == s) return c_id[i];
    uint32_t id = 0;
    {
        std::lock_guard<std::mutex> g(intern_mu);
        for (size_t i = 1; i < interned.size(); i++) if (interned[i] == s) { id = (uint32_t)i; break; }
        if (!id && interned.size() < 256) { id = (uint32_t)interned.size(); interned.emplace_back(s); }
    }
    c_ptr[c_next % 8] = s; c_id[c_next % 8] = id; c_next++;
    return id;
}

uint32_t top_label(const Acct* a) { return a->nlabels > 0 ? a->labels[std::min(a->nlabels, 4) - 1] : 0; }

uint64_t wait_begin_slow(uint32_t wp) {
    Acct* a = me();
    uint32_t st = a->st.load(std::memory_order_relaxed);
    if (st == kWait) return 0;   // nested wait (not expected): the outer one counts
    uint64_t t = now_ns();
    a->wait_in_call = st == kHost;
    // Charged to: the WaitLabel in force, else the syscall in progress, else the wait point / label itself.
    uint32_t key = top_label(a);
    if (!key) key = a->wait_in_call ? a->key.load(std::memory_order_relaxed) : (wp >> 24) ? wp : kKeyWait | (wp & 0xff);
    a->wkey.store(key, std::memory_order_relaxed);
    a->t_wait.store(t, std::memory_order_relaxed);
    a->st.store(kWait, std::memory_order_relaxed);
    return t;
}

void wait_end_slow(uint64_t t0) {
    Acct* a = tl_acct.a;
    if (!a) return;
    uint64_t t = now_ns(), dt = t > t0 ? t - t0 : 0;
    int s = slot_of(a, a->wkey.load(std::memory_order_relaxed));
    add(a->b[s], dt);
    if (a->wait_in_call) {
        add(a->blk_done, dt);
        a->st.store(kHost, std::memory_order_relaxed);
    } else {
        add(a->n[s], 1);
        a->st.store(kGuest, std::memory_order_relaxed);
    }
    a->t_wait.store(0, std::memory_order_relaxed);
}

void io_end_slow(int fd, uint64_t t0) {
    uint64_t dt = now_ns() - t0;
    if (dt < kMs) return;
    struct stat st;
    if (fstat(fd, &st) == 0 && S_ISREG(st.st_mode)) return;   // file IO stays host time ([slowcall] sees it)
    Acct* a = tl_acct.a;
    if (!a || a->st.load(std::memory_order_relaxed) != kHost) return;
    int s = slot_of(a, top_label(a) ? top_label(a) : a->key.load(std::memory_order_relaxed));
    add(a->b[s], dt);
    add(a->blk_done, dt);
}

void push_wait_label(uint32_t key) {
    Acct* a = me();
    if (a->nlabels < 4) a->labels[a->nlabels] = key;
    a->nlabels++;
}

uint32_t pop_wait_label() {
    Acct* a = tl_acct.a;
    if (!a || a->nlabels <= 0) return 0;
    a->nlabels--;
    return 0;
}

void set_call_namer(const char* (*fn)(uint32_t, char*, size_t)) { g_namer = fn; }

void jit_inval_request_slow(uint32_t len, int src, bool applied) {
    if (src < 0 || src >= kInvalSrcs) src = kInvalSrcs - 1;
    c_inval_req.fetch_add(1, std::memory_order_relaxed);
    c_inval_src[src].fetch_add(1, std::memory_order_relaxed);
    c_inval_bytes.fetch_add(len, std::memory_order_relaxed);
    add(me()->inval_req, 1);
    if (!applied) return;
    c_inval_queued.fetch_add(1, std::memory_order_relaxed);
    c_inval_src_q[src].fetch_add(1, std::memory_order_relaxed);
}

void fault_end_slow(uint64_t t0) {
    uint64_t dt = now_ns() - t0;
    c_fault_n.fetch_add(1, std::memory_order_relaxed);
    c_fault_ns.fetch_add(dt, std::memory_order_relaxed);
    if (dt >= slow_ns()) slow_log(kKeyLabel | 104, dt, 0, now_ns());
}

void note(const char* line) {
    if (!on) return;
    std::lock_guard<std::mutex> g(notes_mu);
    if (notes.size() < 256) notes.emplace_back(line);
}

void init() {
    static std::once_flag once;
    const char* e = getenv("IOSUSER_PERF");
    if (!e || atoi(e) == 0) return;   // not yet: a later init() (after the app's setenv) may still turn it on
    std::call_once(once, [] {
        if (g_path.empty())
            if (const char* p = getenv("IOSUSER_PERF_LOG")) g_path = p;
        if (!g_t0) g_t0 = now_ns();
#ifdef __APPLE__
        g_log = os_log_create("com.olliemunday.purplish", "PointsOfInterest");
#endif
        gles_perf_hook = gl_hook;
        gles_pace_hook = pace_present_slow;
        dynarmic_perf_hook = jit_hook;
        g_writer = new Writer;
        std::thread([] { g_writer->run(); }).detach();
        on = true;
    });
}

void vsync_stamp_slow(const void* client, const char* who, uint64_t stamp_ns, uint64_t late_ns) {
    std::lock_guard<std::mutex> g(vst_mu);
    VsyncClient& c = vst[client];
    if (c.who != who) c.who = who;
    if (c.last && stamp_ns > c.last) {
        double d = (stamp_ns - c.last) / 1e6;
        if (d > 50) {
            c.gaps++;
        } else {
            if (!c.n || d < c.dmin) c.dmin = d;
            if (!c.n || d > c.dmax) c.dmax = d;
            c.s += d; c.s2 += d * d; c.n++;
        }
    }
    c.last = stamp_ns;
    c.late_us.push_back(to_us(late_ns));
}

// ---- [pace] hooks (P1) ----
void pace_present_slow(uint32_t va, uint32_t w, uint32_t h) {
    uint64_t t = now_ns();
    uint32_t s = pace_serial.fetch_add(1, std::memory_order_relaxed) + 1, wh = w << 16 | (h & 0xffff);
    int slot = -1;
    for (int i = 0; i < 8; i++)
        if (pace_base[i].va.load(std::memory_order_relaxed) == va && pace_base[i].wh.load(std::memory_order_relaxed) == wh) { slot = i; break; }
    if (slot < 0) {
        slot = (int)(pace_base_rr.fetch_add(1, std::memory_order_relaxed) % 8);
        pace_base[slot].va.store(va, std::memory_order_relaxed);
        pace_base[slot].wh.store(wh, std::memory_order_relaxed);
    }
    pace_base[slot].serial.store(s, std::memory_order_release);
    r_pace_pres.push(t, s);
}
uint32_t pace_lookup(uint32_t va, uint32_t w, uint32_t h) {
    uint32_t wh = w << 16 | (h & 0xffff);
    for (auto& b : pace_base)
        if (b.va.load(std::memory_order_relaxed) == va && b.wh.load(std::memory_order_relaxed) == wh) return b.serial.load(std::memory_order_acquire);
    return 0;
}
void pace_tag(uint32_t id, uint32_t serial) {
    int free_slot = -1;
    for (int i = 0; i < 16; i++) {
        uint32_t x = pace_tags[i].id.load(std::memory_order_relaxed);
        if (x == id) { pace_tags[i].serial.store(serial, std::memory_order_relaxed); return; }
        if (!x && free_slot < 0) free_slot = i;
    }
    int i = free_slot >= 0 ? free_slot : (int)(id % 16);
    pace_tags[i].serial.store(serial, std::memory_order_relaxed);
    pace_tags[i].id.store(id, std::memory_order_relaxed);
}
uint32_t pace_tag_get(uint32_t id) {
    for (auto& x : pace_tags)
        if (x.id.load(std::memory_order_relaxed) == id) return x.serial.load(std::memory_order_relaxed);
    return 0;
}
void pace_latch_slow(uint32_t serial, uint64_t t_start) {
    r_pace_lstart.push(t_start, serial);
    r_pace_latch.push(now_ns(), serial);
}
void pace_swap_slow(uint32_t serial) {
    pace_cur.store(serial, std::memory_order_relaxed);
    r_pace_swap.push(now_ns(), serial);
}
uint32_t pace_current() { return pace_cur.load(std::memory_order_relaxed); }
void pace_shown_slow(uint32_t serial) { r_pace_shown.push(now_ns(), serial); }
void pace_scan(bool waited, bool timed_out, uint64_t ns) {
    pace_scans.fetch_add(1, std::memory_order_relaxed);
    if (waited) { pace_waits.fetch_add(1, std::memory_order_relaxed); pace_wait_ns.fetch_add(ns, std::memory_order_relaxed); }
    if (timed_out) pace_timeouts.fetch_add(1, std::memory_order_relaxed);
}
void pace_note(uint32_t kind, uint32_t v) { r_pace_note.push(now_ns(), kind << 28 | (v & 0x0fffffffu)); }

void vsync_sent_slow(uint64_t deadline_ns) {
    uint64_t t = now_ns();
    {   // [pace]: one tick per due time (every client's loop sends on the same grid / display-link tick)
        uint64_t prev = pace_last_due.load(std::memory_order_relaxed);
        if (deadline_ns > prev + 2000000 && pace_last_due.compare_exchange_strong(prev, deadline_ns, std::memory_order_relaxed))
            r_pace_tick.push(deadline_ns, 0);
    }
    static std::atomic<bool> first{true};
    if (first.exchange(false, std::memory_order_relaxed)) note_qos("vsync");
    r_vsync.push(t, to_us(t > deadline_ns ? t - deadline_ns : 0));
#ifdef __APPLE__
    os_signpost_event_emit(g_log, OS_SIGNPOST_ID_EXCLUSIVE, "vsync");
#endif
}

void swap_begin_slow() {
    uint64_t t = now_ns();
    static std::atomic<bool> first{true};
    if (first.exchange(false, std::memory_order_relaxed)) note_qos("first SwapEnd");
    uint64_t n = c_swaps.fetch_add(1, std::memory_order_relaxed);
    swap_ts[n % 64].store(t, std::memory_order_relaxed);
    uint64_t prev = last_swap_t.exchange(t, std::memory_order_relaxed);
    uint64_t gl = c_gl_ns.load(std::memory_order_relaxed);
    uint64_t gl_prev = last_swap_gl.exchange(gl, std::memory_order_relaxed);
    tl_begin = t;
    tl_jank = false;
    Acct* a = me();   // this thread swaps the framebuffer (backboardd's SwapEnd): [jank-thr] role=swap
    core_sample(a);
    add(a->swaps, 1);
    a->last_swap.store(t, std::memory_order_relaxed);
    if (prev && t > prev) {
        uint64_t dt = t - prev;
        // Animating before the gap: the 10 swaps up to and including the previous one span <= 250 ms.
        bool anim = n >= (uint64_t)kAnimSwaps && swap_ts[(n - kAnimSwaps) % 64].load(std::memory_order_relaxed) + kAnimWindowNs >= prev;
        r_swap.push(t, to_us(dt) | (anim ? 0x80000000u : 0));
        if (anim && dt > kJankNs) { tl_jank = true; tl_jank_dt = dt; tl_jank_gl = gl - gl_prev; }
    }
#ifdef __APPLE__
    os_signpost_interval_begin(g_log, OS_SIGNPOST_ID_EXCLUSIVE, "compose");
#endif
}

void swap_composed_slow() {
    uint64_t t = now_ns();
    tl_composed = t;
    uint64_t c = tl_begin && t > tl_begin ? t - tl_begin : 0;
    r_compose.push(t, to_us(c));
#ifdef __APPLE__
    os_signpost_interval_end(g_log, OS_SIGNPOST_ID_EXCLUSIVE, "compose");
    os_signpost_interval_begin(g_log, OS_SIGNPOST_ID_EXCLUSIVE, "present");
#endif
    if (tl_jank) {
        tl_jank = false;
        uint64_t i = jank_idx.fetch_add(1, std::memory_order_relaxed);
        Jank& j = janks[i % 64];
        j.seq.store(0, std::memory_order_relaxed);
        j.t = tl_begin; j.dt = tl_jank_dt; j.gl = tl_jank_gl;
        j.compose_us = to_us(c);
        j.mainq_us = last_mainq_us.load(std::memory_order_relaxed);
        j.seq.store(i + 1, std::memory_order_release);
#ifdef __APPLE__
        os_signpost_event_emit(g_log, OS_SIGNPOST_ID_EXCLUSIVE, "jank", "dt_ms=%llu", (unsigned long long)(tl_jank_dt / kMs));
#endif
    }
}

void swap_presented_slow() {
    uint64_t t = now_ns();
    r_present.push(t, to_us(tl_composed && t > tl_composed ? t - tl_composed : 0));
#ifdef __APPLE__
    os_signpost_interval_end(g_log, OS_SIGNPOST_ID_EXCLUSIVE, "present");
#endif
}

void present_copied_slow(uint64_t copy_ns) {
    c_presented.fetch_add(1, std::memory_order_relaxed);
    r_copy.push(now_ns(), to_us(copy_ns));
}

void shown_slow(uint64_t t_enqueued) {
    uint64_t t = now_ns();
    uint32_t us = to_us(t > t_enqueued ? t - t_enqueued : 0);
    last_mainq_us.store(us, std::memory_order_relaxed);
    c_shown.fetch_add(1, std::memory_order_relaxed);
    r_mainq.push(t, us);
}

// Main thread only (display link). A tick is missed when no new frame was shown since the previous tick
// while the guest is animating (>= 10 swaps in the last 250 ms, from this thread's own tick history).
void host_tick_slow() {
    static uint64_t tick_t[32], tick_swaps[32], n = 0, last_shown = 0;
    uint64_t t = now_ns(), swaps = c_swaps.load(std::memory_order_relaxed), shown = c_shown.load(std::memory_order_relaxed);
    r_pace_htick.push(t, 0);
    tick_t[n % 32] = t;
    tick_swaps[n % 32] = swaps;
    bool anim = false;
    for (uint64_t i = 1; i <= std::min<uint64_t>(n, 31); i++) {
        uint64_t k = (n - i) % 32;
        if (tick_t[k] + kAnimWindowNs < t) { anim = swaps - tick_swaps[k] >= (uint64_t)kAnimSwaps; break; }
        if (i == std::min<uint64_t>(n, 31)) anim = swaps - tick_swaps[k] >= (uint64_t)kAnimSwaps;
    }
    c_ticks.fetch_add(1, std::memory_order_relaxed);
    if (n > 0 && shown == last_shown && anim) c_missed.fetch_add(1, std::memory_order_relaxed);
    last_shown = shown;
    n++;
}

}  // namespace perf

extern "C" double purplish_perf_t(void) { return perf::t_s(); }

// Performance Monitor (host app): the app's phys_footprint and the JIT code cache in use. jit_size is the pool's size;
// without a pool (Mac, no debugger) jit_used is the code space dynarmic has reserved (A32 + A64) and jit_size is 0.
extern "C" void purplish_perf_usage(uint64_t* memory, uint64_t* jit_used, uint64_t* jit_size) {
#ifdef __APPLE__
    task_vm_info_data_t ti;
    mach_msg_type_number_t n = TASK_VM_INFO_COUNT;
    *memory = task_info(mach_task_self(), TASK_VM_INFO, (task_info_t)&ti, &n) == KERN_SUCCESS ? ti.phys_footprint : 0;
#else
    plat::MemInfo mi;
    *memory = plat::mem_info(&mi) ? mi.footprint : 0;
#endif
#ifdef OAKNUT_DUAL_MAP
    size_t live = 0, hw = 0, size = 0;
    if (purplish_jit_pool_usage(&live, &hw, &size)) {
        *jit_used = live;
        *jit_size = size;
        return;
    }
#endif
    size_t sc = 0, task = 0, spaces = 0, tails = 0;
    dynarmic_jit_space_stats(&sc, &task, &spaces, &tails);
    *jit_used = sc + task;
    *jit_size = 0;
}
#endif  // !IOS_USER_COOPERATIVE
