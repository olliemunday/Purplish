// Soft-table guest memory (IOS_USER_SOFTMEM): no 4 GB window per task.
//
// Each task has a page table of 1<<20 uintptr_t entries (what dynarmic's page-table mode loads):
//   entry = host address of the 4K guest page | flags, 0 = unmapped.
//   F_NOWRITE (bit 0): stores must not go through the entry (shared frame, zero page, file-backed
//                      private page); JIT stores take the slow path (GuestMem::write -> write_fault).
//   F_POOL    (bit 1): the page is a refcounted frame of the global pool.
// Backing is one of: the zero page (map() = demand zero, no frame until the first write), a pool
// frame (private, or shared COW between tasks after fork / cow_copy_from), or host memory owned by a
// Region (file maps, shared anon, aliases of other tasks' memory) that Mapping records keep alive.
//
// Threading: map/unmap/protect/fork/cow take `mu`. JIT loads and stores race with them like guest
// threads race each other. Known small race: a store that already passed the NOWRITE check can land
// in a frame that fork()/cow_copy_from() is just sharing (the copy then sees or misses that store).
#ifdef IOSUSER_SOFTMEM
#include <setjmp.h>
#include <signal.h>
#include "mem/guest_mem.h"

#include <mach/vm_statistics.h>
#include "host/perf.h"

#include <mach/mach.h>
#include <sys/mman.h>
#include <unistd.h>
#ifndef __APPLE__
#include "plat/alias.h"
#endif

#include <algorithm>
#include <sys/stat.h>
#include <map>
#include <tuple>
#include <memory>
#include <mutex>
#include <fcntl.h>
#include <atomic>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <deque>
#include <new>

namespace mem {

static void dump_host_vm(const char* why, bool force = false);

// Host address space held per kind (bytes), printed by dump_host_vm: who uses the host VA budget.
enum VaKind { VA_PT, VA_POOL, VA_FILE_SH, VA_FILE_PRIV, VA_ANON_SH, VA_SHARE, VA_REMAP, VA_N };
static std::atomic<int64_t> g_va[VA_N], g_va_n[VA_N];
static inline void va_add(int k, int64_t b) { g_va[k] += b; g_va_n[k] += b > 0 ? 1 : -1; }

// The first failed operator new (host VA out: iOS 10 first boot died in a dynarmic block-table rehash, 2026-12-20)
// prints the host VA census once; the retry then throws as before.
static const bool g_new_handler_set = [] {
    std::set_new_handler([] { std::set_new_handler(nullptr); dump_host_vm("operator new"); });
    return true;
}();

namespace {

constexpr uintptr_t F_NOWRITE = 1, F_POOL = 2, F_MASK = 0xfff;
constexpr uint32_t kPages = 1u << 20;
constexpr size_t kChunk = 1u << 20;   // 256 frames; frame 0 holds the header

#ifdef _WIN32
alignas(4096) uint8_t g_zero[16384];   // 4K host pages; PE sections stop at 8192
#else
alignas(16384) uint8_t g_zero[16384];
#endif

struct ChunkHdr {
    std::atomic<uint32_t> ref[256];
    uint16_t freecnt[256];   // per host-page group of frames: free frames
    uint8_t released[256];   // group given back with MADV_FREE_REUSABLE (not yet taken again)
};

struct Pool {
    std::mutex mu;
    std::vector<uint8_t*> freelist;
    std::atomic<size_t> in_use{0};
    size_t chunks = 0;           // under mu
    size_t released_pages = 0;   // host pages given back with MADV_FREE_REUSABLE (under mu)
    size_t fpg;   // frames per host page
#ifdef __APPLE__
    Pool() { size_t hp = (size_t)getpagesize(); fpg = hp > 4096 ? hp / 4096 : 1; }
#else   // give back 16K at a time on 4K hosts too, not one madvise for every freed frame
    Pool() { size_t hp = (size_t)getpagesize(); fpg = (hp > 16384 ? hp : 16384) / 4096; }
#endif

    static ChunkHdr* hdr(const uint8_t* p) { return (ChunkHdr*)((uintptr_t)p & ~(uintptr_t)(kChunk - 1)); }
    static size_t idx(const uint8_t* p) { return ((uintptr_t)p & (kChunk - 1)) >> 12; }

    void new_chunk() {   // under mu
        uint8_t* m = (uint8_t*)mmap(nullptr, 2 * kChunk, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, VM_MAKE_TAG(kTagGuestPool), 0);
        if (m == MAP_FAILED) { perror("[mem] frame pool mmap"); dump_host_vm("frame pool"); abort(); }
        va_add(VA_POOL, (int64_t)kChunk);
        uint8_t* b = (uint8_t*)(((uintptr_t)m + kChunk - 1) & ~(uintptr_t)(kChunk - 1));
        if (b > m) munmap(m, b - m);
        if (b + kChunk < m + 2 * kChunk) munmap(b + kChunk, (m + 2 * kChunk) - (b + kChunk));
        ChunkHdr* h = (ChunkHdr*)b;
        chunks++;
        for (size_t g = 0; g < 256; g++) h->freecnt[g] = (uint16_t)fpg;
        h->freecnt[0] = (uint16_t)(fpg - 1);   // frame 0 is the header
        for (size_t i = 255; i >= 1; i--) freelist.push_back(b + i * 4096);
    }
    uint8_t* alloc() {
        uint8_t* p;
        {
            std::lock_guard<std::mutex> g(mu);
            if (freelist.empty()) new_chunk();
            p = freelist.back();
            freelist.pop_back();
            ChunkHdr* h = hdr(p);
            size_t grp = idx(p) / fpg;
            if (h->released[grp]) {   // host page was given back (unref): take it again first
#ifdef __APPLE__   // (MADV_DONTNEED needs no counterpart: the next touch takes a fresh zero page)
                madvise((uint8_t*)h + grp * fpg * 4096, fpg * 4096, MADV_FREE_REUSE);
#endif
                h->released[grp] = 0;
                released_pages--;
            }
            h->freecnt[grp]--;
            h->ref[idx(p)].store(1, std::memory_order_relaxed);
        }
        memset(p, 0, 4096);
        in_use.fetch_add(1, std::memory_order_relaxed);
        return p;
    }
    void ref(const uint8_t* p) { hdr(p)->ref[idx(p)].fetch_add(1, std::memory_order_relaxed); }
    uint32_t refs(const uint8_t* p) { return hdr(p)->ref[idx(p)].load(std::memory_order_acquire); }
    // Debug (IOSUSER_POOL_QUARANTINE=N): freed frames are poisoned and reused only after N later frees,
    // so a stale host pointer into a freed frame shows up as poison instead of corrupting the next owner.
    size_t quarantine = getenv("IOSUSER_POOL_QUARANTINE") ? strtoul(getenv("IOSUSER_POOL_QUARANTINE"), nullptr, 0) : 0;
    std::deque<uint8_t*> quar;
    void unref(uint8_t* p) {
        ChunkHdr* h = hdr(p);
        if (h->ref[idx(p)].fetch_sub(1, std::memory_order_acq_rel) != 1) return;
        std::lock_guard<std::mutex> g(mu);
        if (quarantine) {
            for (size_t o = 0; o < 4096; o += 4) *(uint32_t*)(p + o) = 0xe7f000f0u;   // udf
            quar.push_back(p);
            if (quar.size() <= quarantine) return;
            p = quar.front();
            quar.pop_front();
            h = hdr(p);
            for (size_t o = 0; o < 4096; o += 4)
                if (*(uint32_t*)(p + o) != 0xe7f000f0u) { fprintf(stderr, "[mem] freed frame %p written at +0x%zx: %08x\n", p, o, *(uint32_t*)(p + o)); break; }
        }
        freelist.push_back(p);
        size_t grp = idx(p) / fpg;
        // Whole host page free: give it back. MADV_FREE_REUSABLE (what libmalloc uses), not MADV_FREE: Darwin
        // takes REUSABLE pages out of phys_footprint at once, MADV_FREE ones stay counted until the kernel
        // reclaims them, and iOS jetsams a suspended app by footprint. alloc() pairs it with MADV_FREE_REUSE.
        if (++h->freecnt[grp] == fpg && grp != 0) {
#ifdef __APPLE__
            madvise((uint8_t*)h + grp * fpg * 4096, fpg * 4096, MADV_FREE_REUSABLE);
#else   // private anonymous memory: the pages leave the RSS at once and read zero afterwards
            madvise((uint8_t*)h + grp * fpg * 4096, fpg * 4096, MADV_DONTNEED);
#endif
            h->released[grp] = 1;
            released_pages++;
        }
        in_use.fetch_sub(1, std::memory_order_relaxed);
    }
};

Pool& pool() { static Pool* p = new Pool; return *p; }

}  // namespace

// Frame pool use, for the host app's footprint log (background / memory warning).
void pool_stats(PoolStats& o) {
    Pool& p = pool();
    std::lock_guard<std::mutex> g(p.mu);
    o.frames_in_use = p.in_use.load(std::memory_order_relaxed);
    o.frames_free = p.freelist.size();
    o.chunks = p.chunks;
    o.host_page = p.fpg * 4096;
    o.released_host_pages = p.released_pages;
    // Host pages with some free frames that cannot go back (another frame of the same page is in use).
    size_t partial = 0;
    if (p.fpg > 1) {
        for (uint8_t* f : p.freelist) {
            ChunkHdr* h = Pool::hdr(f);
            size_t grp = Pool::idx(f) / p.fpg;
            if (h->freecnt[grp] != p.fpg) partial++;
        }
    }
    o.frames_free_stuck = partial;
}

namespace {

inline uintptr_t ld(const uintptr_t* e) { return __atomic_load_n(e, __ATOMIC_RELAXED); }
inline void st(uintptr_t* e, uintptr_t v) { __atomic_store_n(e, v, __ATOMIC_RELAXED); }
inline uint8_t* hp_of(uintptr_t e) { return (uint8_t*)(e & ~F_MASK); }

}  // namespace

#ifdef __x86_64__
static bool host_tbi_ok() { return false; }   // no top-byte ignore on x86
#else
namespace {
sigjmp_buf g_tbi_jb;
void tbi_fault(int) { siglongjmp(g_tbi_jb, 1); }
// The host ignores the top byte of data addresses (TBI) for a load and a store through a pointer tagged with bits 63
// and 62 (the bits the tagged page table uses). Faults are caught with temporary SIGSEGV/SIGBUS handlers (the ones
// in place are put back), as cpu/dual_map.cpp's probes do.
bool host_tbi_ok() {
#if !defined(__APPLE__) && defined(__aarch64__)
    return true;   // arm64 Linux and Android ignore the top byte of loads, stores and atomics (T02)
#endif
    void* pg = mmap(nullptr, 0x4000, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
    if (pg == MAP_FAILED) return false;
    struct sigaction sa = {}, osegv, obus;
    sa.sa_handler = tbi_fault;
    sigemptyset(&sa.sa_mask);
    sigaction(SIGSEGV, &sa, &osegv);
    sigaction(SIGBUS, &sa, &obus);
    bool ok = false;
    if (sigsetjmp(g_tbi_jb, 1) == 0) {
        volatile uint32_t* plain = (volatile uint32_t*)pg;
        volatile uint32_t* tagged = (volatile uint32_t*)((uintptr_t)pg | (uintptr_t(1) << 63) | (uintptr_t(1) << 62));
        plain[1] = 0x5a5a1234u;
        const uint32_t a = tagged[1];
        tagged[2] = 0x13572468u;
        ok = a == 0x5a5a1234u && plain[2] == 0x13572468u;
    }
    sigaction(SIGSEGV, &osegv, nullptr);
    sigaction(SIGBUS, &obus, nullptr);
    munmap(pg, 0x4000);
    return ok;
}
}  // namespace
#endif

bool GuestMem::mem_group_on() {
    static const bool on = [] {
        const char* e = getenv("IOSUSER_PT_GROUP");
        return split_pt_on() && !(e && atoi(e) == 0);
    }();
    return on;
}

bool GuestMem::split_pt_on() {
    static const bool on = [] {
        const char* e = getenv("IOSUSER_SPLIT_PT");
        if (e && atoi(e) == 0) return false;
        const bool tbi = host_tbi_ok();
        fprintf(stderr, tbi ? "[mem] TBI page table on\n" : "[mem] TBI off: classic page table\n");
        return tbi;
    }();
    return on;
}

// Tagged offset layout (split_pt_on): rt_[i] = (host page - guest page i) | NOWRITE << 63 | POOL << 62, 0 = unmapped.
// The JIT does LDR/STR [entry + UXTW(addr)] (Top Byte Ignore drops bits 56-63 of the address) and a store takes the
// slow path when bit 63 is set. Host code sees the classic entry (host page | F_NOWRITE | F_POOL) through pte(), so no
// host path ever holds a tagged pointer. Pointer and flags are one word, as in the classic table, so the ordering is the
// classic one (a JIT access sees both from one load); no new window. A writable page whose host page equals its guest
// page would encode as 0: arm64 Darwin maps nothing below 4 GB (__PAGEZERO), so set_pte() aborts on it.
// Off (IOSUSER_SPLIT_PT=0, or the host faults on tagged addresses): pt_ holds the classic entry, JIT code as before.
namespace {
constexpr uintptr_t kTagMask = (uintptr_t(1) << GuestMem::kTagNoWrite) | (uintptr_t(1) << GuestMem::kTagPool);
inline uintptr_t enc_pte(uint32_t i, uintptr_t v) {
    if (!v) return 0;
    const uintptr_t r = ((uintptr_t)hp_of(v) - ((uintptr_t)i << 12)) | ((v & F_NOWRITE) ? uintptr_t(1) << GuestMem::kTagNoWrite : 0) |
                        ((v & F_POOL) ? uintptr_t(1) << GuestMem::kTagPool : 0);
    if (!r || ((uintptr_t)hp_of(v) - ((uintptr_t)i << 12)) & (kTagMask | (uintptr_t(0xff) << 56))) {
        fprintf(stderr, "[mem] host page %p cannot be put in the tagged page table (IOSUSER_SPLIT_PT=0)\n", (void*)hp_of(v));
        abort();
    }
    return r;
}
inline uintptr_t dec_pte(uint32_t i, uintptr_t r) {
    if (!r) return 0;
    return ((r & ~kTagMask) + ((uintptr_t)i << 12)) | ((r >> GuestMem::kTagNoWrite) & 1 ? F_NOWRITE : 0) |
           ((r >> GuestMem::kTagPool) & 1 ? F_POOL : 0);
}
}  // namespace

uintptr_t GuestMem::pte(uint32_t i) const { return rt_ ? dec_pte(i, ld(&rt_[i])) : ld(&pt_[i]); }

// Every table store goes through here; callers hold mu (of the task that owns the table).
void GuestMem::set_pte(uint32_t i, uintptr_t v) const {
    if (rt_) st(&rt_[i], enc_pte(i, v));
    else st(&pt_[i], v);
}

bool GuestMem::page_nowrite(uint32_t a) const { return pte(a >> 12) & F_NOWRITE; }


// Host memory kept alive by Mapping records (munmap when the last record goes).
struct GuestMem::Region {
    uint8_t* base = nullptr;
    size_t len = 0;
    uint32_t gaddr = 0;      // guest address base maps at (linear: guest a -> base + (a - gaddr))
    bool shared = false;     // writable, shared with other mappers (not a private file map)
    bool fork_copy = false;  // share_range: private memory another task maps; a fork child gets a copy
    int kind = -1;           // VaKind for the host VA counters
#ifdef __APPLE__
    ~Region() { if (base) { munmap(base, len); if (kind >= 0) va_add(kind, -(int64_t)len); } }
#else   // alias_unmap also drops what plat/alias.h keeps about the mapping; plain mmap memory goes the same way
    ~Region() { if (base) { plat::alias_unmap(base, len); if (kind >= 0) va_add(kind, -(int64_t)len); } }
#endif
};

size_t GuestMem::frames_in_use() { return pool().in_use.load(); }

std::function<uint64_t()> GuestMem::tag_hook;

ProtTable::ProtTable(size_t n) : n_(n) {
    void* t = mmap(nullptr, n, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, VM_MAKE_TAG(kTagGuestTables), 0);
    if (t == MAP_FAILED) { perror("mmap prot table"); abort(); }
    p_ = (uint8_t*)t;
}

ProtTable::~ProtTable() { munmap(p_, n_); }

ProtTable& ProtTable::operator=(const ProtTable& o) {
    if (this == &o) return *this;
    const size_t blk = 0x4000;   // copy per 16K block, skipping blocks that are zero on both sides
    const auto zero = [](const uint8_t* q, size_t len) {
        const uint64_t* w = (const uint64_t*)q;
        for (size_t i = 0; i < len / 8; i++) if (w[i]) return false;
        return true;
    };
    for (size_t off = 0; off < n_ && off < o.n_; off += blk) {
        const size_t len = std::min(blk, std::min(n_, o.n_) - off);
        if (!zero(o.p_ + off, len) || !zero(p_ + off, len)) memcpy(p_ + off, o.p_ + off, len);
    }
    return *this;
}

GuestMem::GuestMem() : prot_(kPages) {
    host_page_ = (size_t)getpagesize();
    // IOSUSER_ZERO_TRIPWIRE=1: the shared zero page becomes host read-only, so any store through
    // a NOWRITE zero-page pointer (host code that skipped write_fault) crashes right there.
    static const bool tripwire = [] {
        if (!getenv("IOSUSER_ZERO_TRIPWIRE")) return false;
        if (mprotect(g_zero, sizeof g_zero, PROT_READ) != 0) { perror("[mem] zero-page tripwire"); return false; }
        fprintf(stderr, "[mem] zero-page tripwire armed (%p)\n", (void*)g_zero);
        return true;
    }();
    (void)tripwire;
    const size_t pt_bytes = (size_t)kPages * sizeof(uintptr_t);   // tagged offset or classic table, 8 MB either way
    void* t = mmap(nullptr, pt_bytes, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, VM_MAKE_TAG(kTagGuestTables), 0);
    if (t == MAP_FAILED) {
        perror("mmap page table");
        dump_host_vm("page table");
        // Jetsam the suspended apps, then wait for their tasks to end and give the space back (up to 2 s).
        const int killed = g_host_va_relief ? g_host_va_relief() : 0;
        for (int i = 0; killed > 0 && i < 40 && t == MAP_FAILED; i++) {
            usleep(50000);
            t = mmap(nullptr, pt_bytes, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, VM_MAKE_TAG(kTagGuestTables), 0);
        }
        if (t == MAP_FAILED) {
            fprintf(stderr, "[mem] page table: host address space exhausted (%d app(s) killed): new task refused\n", killed);
            throw HostVaExhausted();
        }
        fprintf(stderr, "[mem] page table: mapped after %d app(s) killed\n", killed);
    }
    (split_pt_on() ? rt_ : pt_) = (uintptr_t*)t;
    va_add(VA_PT, (int64_t)pt_bytes + (int64_t)kPages);   // page table + prot table
}

GuestMem::~GuestMem() {
    clear();
    delete[] sc_page_bits.load();
    const size_t pt_bytes = (size_t)kPages * sizeof(uintptr_t);
    munmap(rt_ ? (void*)rt_ : (void*)pt_, pt_bytes);
    va_add(VA_PT, -((int64_t)pt_bytes + (int64_t)kPages));
}

void GuestMem::release_pages(uint32_t addr, uint32_t len) {
    uint64_t end = ((uint64_t)addr + len + kPageMask) >> 12;
    static const bool no_defer = getenv("IOSUSER_PT_NODEFER") != nullptr;   // debug only: shows what deferral prevents
    const bool defer = mem_group_on() && !no_defer;
    for (uint64_t i = addr >> 12; i < end && i < kPages; i++) {
        uintptr_t e = pte(i);
        if (!e) continue;
        set_pte((uint32_t)i, 0);
        if (e & F_POOL) {
            if (defer) dfr_pend_frames_.push_back(hp_of(e));
            else pool().unref(hp_of(e));
            pool_frames.fetch_sub(1, std::memory_order_relaxed);
        }
    }
    if (defer) dfr_commit();
}

void GuestMem::jit_attach(JitPresence* p) {
    std::lock_guard<std::mutex> g(jp_mu_);
    jp_.push_back(p);
}

void GuestMem::jit_detach(JitPresence* p) {
    std::lock_guard<std::mutex> g(jp_mu_);
    jp_.erase(std::remove(jp_.begin(), jp_.end(), p), jp_.end());
}

namespace {
std::atomic<size_t> g_dfr_held{0}, g_dfr_peak{0}, g_dfr_forced{0};
constexpr size_t kDfrCap = 8192;   // frames one address space may hold back (32 MB): over it, free now
}

// Deferred release (memory groups). Callers hold mu. The table entries are already cleared; the fence orders those
// stores before the presence loads (the Jit side: jit_enter's seq_cst RMW before its next table load), so a thread
// seen out of JIT code here reloads the cleared entry when it comes back, and a thread seen in it is waited for
// until its word changes (it left at a block end / SVC; its earlier stores through a cached pointer come first).
void GuestMem::dfr_commit() {
    dfr_reclaim(false);
    if (dfr_pend_frames_.empty() && dfr_pend_regs_.empty()) return;
    DeferBatch b;
    b.frames.swap(dfr_pend_frames_);
    b.regs.swap(dfr_pend_regs_);
    std::atomic_thread_fence(std::memory_order_seq_cst);
    {
        std::lock_guard<std::mutex> g(jp_mu_);
        for (JitPresence* p : jp_) {
            const uint64_t w = p->word.load(std::memory_order_seq_cst);
            if (w & 1) {
                b.snap.push_back({p, w});
                if (p->kick) p->kick(p->arg);
            }
        }
    }
    if (b.snap.empty()) {
        for (uint8_t* f : b.frames) pool().unref(f);
        return;   // regions drop with b
    }
    dfr_held_ += b.frames.size();
    const size_t held = g_dfr_held.fetch_add(b.frames.size()) + b.frames.size();
    size_t pk = g_dfr_peak.load();
    while (held > pk && !g_dfr_peak.compare_exchange_weak(pk, held)) {}
    if (held > pk && (held & (held - 1)) == 0 && getenv("IOSUSER_PT_GROUP_STATS"))
        fprintf(stderr, "[mem] deferred frames peak %zu (forced %zu)\n", held, g_dfr_forced.load());
    dfr_.push_back(std::move(b));
    if (dfr_held_ > kDfrCap) {
        g_dfr_forced.fetch_add(1);
        dfr_reclaim(true);
    }
}

void GuestMem::dfr_reclaim(bool force) {
    std::lock_guard<std::mutex> g(jp_mu_);
    while (!dfr_.empty()) {
        DeferBatch& b = dfr_.front();
        if (!force) {
            bool passed = true;
            for (auto& [p, w] : b.snap) {
                if (std::find(jp_.begin(), jp_.end(), p) == jp_.end()) continue;   // detached
                if (p->word.load(std::memory_order_seq_cst) == w) { passed = false; break; }
            }
            if (!passed) return;   // later batches wait behind it (their snapshots are no older)
        }
        for (uint8_t* f : b.frames) pool().unref(f);
        dfr_held_ -= b.frames.size();
        g_dfr_held.fetch_sub(b.frames.size());
        dfr_.pop_front();
    }
}

void GuestMem::trim_maps(uint32_t addr, uint32_t len) {
    if (maps_.empty()) return;
    uint64_t s = addr & ~(uint64_t)kPageMask, e = ((uint64_t)addr + len + kPageMask) & ~(uint64_t)kPageMask;
    std::vector<Mapping> keep;
    keep.reserve(maps_.size());
    for (auto& m : maps_) {
        uint64_t ms = m.addr, me = ms + m.len;
        if (me <= s || ms >= e) { keep.push_back(m); continue; }
        if (mem_group_on()) dfr_pend_regs_.push_back(m.reg);   // host memory stays until dfr_commit's grace period
        if (ms < s) keep.push_back({(uint32_t)ms, (uint32_t)(s - ms), m.reg});
        if (me > e) keep.push_back({(uint32_t)e, (uint32_t)(me - e), m.reg});
    }
    maps_.swap(keep);
}

void GuestMem::add_map(uint32_t addr, uint32_t len, std::shared_ptr<Region> r) { maps_.push_back({addr, len, std::move(r)}); }

void GuestMem::copy_maps_from(const GuestMem& src, uint32_t addr, uint32_t len) {
    uint64_t s = addr & ~(uint64_t)kPageMask, e = ((uint64_t)addr + len + kPageMask) & ~(uint64_t)kPageMask;
    for (auto& m : src.maps_) {
        uint64_t ms = m.addr, me = ms + m.len;
        uint64_t os = std::max(ms, s), oe = std::min(me, e);
        if (os < oe) maps_.push_back({(uint32_t)os, (uint32_t)(oe - os), m.reg});
    }
}

// Backs [addr, addr+len) with host memory at base (len a multiple of 4K), owned by r.
void GuestMem::install(uint32_t addr, std::shared_ptr<Region> r, uint8_t* base, uint32_t len, uint8_t prot, uintptr_t flags) {
    trim_maps(addr, len);
    release_pages(addr, len);
    r->gaddr = addr - (uint32_t)(base - r->base);   // region offset 0 maps here
    for (uint32_t o = 0; o < len; o += kPageSize) {
        uint32_t i = (addr + o) >> 12;
        prot_[i] = Mapped | (prot & 7);
        set_pte(i, (uintptr_t)(base + o) | flags);
    }
    add_map(addr, len, std::move(r));
}

bool GuestMem::map(uint32_t addr, uint32_t len, uint8_t prot) {
    std::lock_guard<std::recursive_mutex> g(mu);
    if (len == 0) return true;
    uint64_t end = ((uint64_t)addr + len + kPageMask) & ~(uint64_t)kPageMask;
    addr &= ~kPageMask;
    if (end > (1ull << 32)) return false;
    trim_maps(addr, (uint32_t)(end - addr));
    release_pages(addr, (uint32_t)(end - addr));
    for (uint64_t a = addr; a < end; a += kPageSize) {
        prot_[a >> 12] = Mapped | (prot & 7);
        set_pte((uint32_t)(a >> 12), (uintptr_t)g_zero | F_NOWRITE);   // demand zero: first store breaks it
    }
    return true;
}

void GuestMem::print_unmaps(FILE* f, const uint32_t* addrs, int n) const {
    std::lock_guard<std::recursive_mutex> g(mu);
    uint32_t cnt = unmap_n_ < 128 ? unmap_n_ : 128;
    for (uint32_t i = 0; i < cnt; i++) {
        const UnmapRec& r = unmaps_[(unmap_n_ - 1 - i) % 128];   // newest first
        for (int j = 0; j < n; j++)
            if (addrs[j] >= r.addr && addrs[j] - r.addr < r.len) {
                fprintf(f, "[mem] 0x%08x was unmapped by [0x%x, +0x%x) tid %u in syscall/trap %d (%u unmaps ago)\n", addrs[j], r.addr, r.len,
                        (unsigned)(r.tag >> 32), (int)(int32_t)(uint32_t)r.tag, i);
                break;
            }
    }
}

void GuestMem::unmap(uint32_t addr, uint32_t len) {
    std::lock_guard<std::recursive_mutex> g(mu);
    unmaps_[unmap_n_++ % 128] = UnmapRec{addr, len, tag_hook ? tag_hook() : 0};
    uint64_t end = ((uint64_t)addr + len + kPageMask) & ~(uint64_t)kPageMask;
    addr &= ~kPageMask;
    if (end > (1ull << 32)) end = 1ull << 32;
    uint32_t n = (uint32_t)(end - addr);
    trim_maps(addr, n);
    release_pages(addr, n);
    for (uint64_t a = addr; a < end; a += kPageSize) prot_[a >> 12] = 0;
}

void GuestMem::protect(uint32_t addr, uint32_t len, uint8_t prot) {
    std::lock_guard<std::recursive_mutex> g(mu);
    uint64_t end = ((uint64_t)addr + len + kPageMask) & ~(uint64_t)kPageMask;
    for (uint64_t a = addr & ~(uint64_t)kPageMask; a < end && a < (1ull << 32); a += kPageSize)
        if (prot_[a >> 12] & Mapped) prot_[a >> 12] = Mapped | (prot & 7);
}

// Take one more reference on the page of entry e (pool frames) and return the entry a second
// holder gets. Holder `owner` (its mu held by the caller: cow_copy_from / fork_from) keeps entry i = e; for a pool frame both
// holders become NOWRITE. Off: the CAS keeps today's atomic update of the one table word. Split: set_pte (under mu)
// revokes the write entry and FL_W before the frame is shared.
uintptr_t GuestMem::share_entry(const GuestMem& owner, uint32_t i, uintptr_t e) {
    if (e & F_POOL) {
        pool().ref(hp_of(e));
        if (!(e & F_NOWRITE)) {
            // CAS on the owner's entry word (classic or tagged: same word, same ordering as before).
            uintptr_t* slot = owner.rt_ ? &owner.rt_[i] : &owner.pt_[i];
            auto enc = [&](uintptr_t v) { return owner.rt_ ? enc_pte(i, v) : v; };
            uintptr_t cur = enc(e);
            while (!__atomic_compare_exchange_n(slot, &cur, enc(e | F_NOWRITE), false, __ATOMIC_RELAXED, __ATOMIC_RELAXED)) {
                e = owner.rt_ ? dec_pte(i, cur) : cur;
                if (e & F_NOWRITE) break;
            }
        }
        return (e | F_NOWRITE);
    }
    return e;   // zero page / file-private (NOWRITE already) / shared-writable (stays shared)
}

void GuestMem::cow_copy_from(const GuestMem& src, uint32_t addr, uint32_t len) {
    std::lock_guard<std::recursive_mutex> g(mu);
    std::lock_guard<std::recursive_mutex> g2(src.mu);
    uint64_t end = (uint64_t)addr + len;
    addr &= ~kPageMask;
    uint32_t n = (uint32_t)(end - addr);
    trim_maps(addr, n);
    release_pages(addr, n);
    for (uint64_t a = addr; a < end; a += kPageSize) {
        uint32_t i = (uint32_t)(a >> 12);
        prot_[i] = src.prot_[i];
        uintptr_t e = src.pte(i);
        if (!e) continue;
        if (!(e & F_POOL) && !(e & F_NOWRITE)) {
            // Shared-writable host memory: a COW copy gets its own bytes (the old mach_vm_remap copy did too).
            uint8_t* f = pool().alloc();
            memcpy(f, hp_of(e), kPageSize);
            set_pte(i, (uintptr_t)f | F_POOL);
            pool_frames.fetch_add(1, std::memory_order_relaxed);
            continue;
        }
        set_pte(i, share_entry(src, i, e));
        if (e & F_POOL) pool_frames.fetch_add(1, std::memory_order_relaxed);
    }
    copy_maps_from(src, addr, n);
}

void GuestMem::fork_from(const GuestMem& parent) {
    std::lock_guard<std::recursive_mutex> g(mu);
    std::lock_guard<std::recursive_mutex> g2(parent.mu);
    clear();
    is64 = parent.is64;
    sc_private.store(parent.sc_private.load());
    if (std::atomic<uint64_t>* pb = parent.sc_page_bits.load()) {   // the child keeps the parent's patched pages
        const uint32_t words = (sc_page_count() + 63) / 64;
        std::atomic<uint64_t>* b = sc_page_bits.load();
        if (!b) {
            b = new std::atomic<uint64_t>[words];
            for (uint32_t i = 0; i < words; i++) b[i].store(0, std::memory_order_relaxed);
        }
        for (uint32_t i = 0; i < words; i++) b[i].store(pb[i].load(std::memory_order_relaxed), std::memory_order_relaxed);
        sc_page_bits.store(b, std::memory_order_seq_cst);
        sc_pages_gen.fetch_add(1);
    }
    prot_ = parent.prot_;
    for (uint32_t i = 0; i < kPages; i++) {
        if (!(prot_[i] & Mapped)) continue;
        uintptr_t e = parent.pte(i);
        if (!e) continue;
        set_pte(i, share_entry(parent, i, e));   // MAP_SHARED pages stay shared
        if (e & F_POOL) pool_frames.fetch_add(1, std::memory_order_relaxed);
    }
    maps_ = parent.maps_;
    // share_range regions are the parent's private memory (inherit copy) that another task maps
    // (CA remap / memory entry): xnu gives the child a copy, not the parent's pages. Shared, the
    // child's stores (atfork unlocks in libSystem) landed in the parent's mutexes.
    for (auto& m : parent.maps_) {
        if (!m.reg->fork_copy) continue;
        for (uint32_t o = 0; o < m.len; o += kPageSize) {
            uint32_t i = (m.addr + o) >> 12;
            uintptr_t e = parent.pte(i);
            if (!(prot_[i] & Mapped) || !e || (e & F_POOL)) continue;
            uint8_t* f = pool().alloc();
            memcpy(f, hp_of(e), kPageSize);
            set_pte(i, (uintptr_t)f | F_POOL);
            pool_frames.fetch_add(1, std::memory_order_relaxed);
        }
        if (getenv("IOSUSER_THR_LOG")) fprintf(stderr, "[mem] fork: child copies share_range region [0x%x, +0x%x)\n", m.addr, m.len);
        trim_maps(m.addr, m.len);
    }
}

void GuestMem::clear() {
    std::lock_guard<std::recursive_mutex> g(mu);
    for (uint32_t i = 0; i < kPages; i++) {
        if (!(prot_[i] & Mapped)) continue;
        uintptr_t e = pte(i);
        set_pte(i, 0);
        if (e & F_POOL) { pool().unref(hp_of(e)); pool_frames.fetch_sub(1, std::memory_order_relaxed); }
        prot_[i] = 0;
    }
    maps_.clear();
    for (uint8_t* f : dfr_pend_frames_) pool().unref(f);   // teardown / exec: no other thread runs this table
    dfr_pend_frames_.clear();
    dfr_pend_regs_.clear();
    dfr_reclaim(true);
    sc_private.store(false);
    if (std::atomic<uint64_t>* b = sc_page_bits.load()) {   // exec: the new image has unpatched shared code again
        const uint32_t words = (sc_page_count() + 63) / 64;
        for (uint32_t i = 0; i < words; i++) b[i].store(0, std::memory_order_relaxed);
        sc_pages_gen.fetch_add(1);
    }
}

bool GuestMem::sc_perpage_on() {
    static const bool on = [] { const char* e = getenv("IOSUSER_SC_PERPAGE"); return !e || atoi(e) != 0; }();
    return on;
}

bool GuestMem::write_fault(uint32_t a) {
    // perf: a host-handled write fault (copy-on-write break or re-enable), lock wait included.
    struct PerfFault { uint64_t t0 = perf::fault_begin(); bool hit = false; ~PerfFault() { if (hit) perf::fault_end(t0); } } pf;
    std::lock_guard<std::recursive_mutex> g(mu);   // keeps fork/cow from sharing the frame under us
    uintptr_t e = pte(a >> 12);
    if (!e) return false;
    if (!(e & F_NOWRITE)) return true;
    pf.hit = true;
    // The range is the 32-bit cache's (or shared region's): a 64-bit task's address there is something else, its own dyld's
    // data for one. Counting it took every arm64 process off the shared JIT space once any 32-bit process had run
    // (jailbreak on iOS 8/9: the Cydia tools), and the private copies filled the pool.
    const bool in_sc = !is64 && a >= sc_text_lo.load(std::memory_order_relaxed) && a < sc_text_hi.load(std::memory_order_relaxed);
    if (!host_loading && in_sc && sc_perpage_on() && !sc_private.load(std::memory_order_relaxed)) {
        // 32-bit task, shared-cache text: only this page leaves the shared JIT space for this task.
        const uint32_t i = (a - sc_text_lo.load(std::memory_order_relaxed)) >> 12;
        std::atomic<uint64_t>* b = sc_page_bits.load();
        if (!b) {
            const uint32_t words = (sc_page_count() + 63) / 64;
            b = new std::atomic<uint64_t>[words];
            for (uint32_t w = 0; w < words; w++) b[w].store(0, std::memory_order_relaxed);
            sc_page_bits.store(b, std::memory_order_seq_cst);
        }
        const uint64_t bit = uint64_t(1) << (i & 63);
        if (!(b[i >> 6].fetch_or(bit, std::memory_order_seq_cst) & bit)) {
            sc_pages_gen.fetch_add(1, std::memory_order_seq_cst);
            fprintf(stderr, "[jit] tag %llx: store into shared-cache code at 0x%08x: page 0x%08x leaves the shared JIT space for this task\n",
                    tag_hook ? (unsigned long long)tag_hook() : 0ull, a, a & ~kPageMask);
        }
        // Before the store lands (our caller writes after we return): the cross-task space stops reaching into the page.
        if (auto hook = sc_page_hook) hook(a);
    } else if (!host_loading && (in_sc ||
         (is64 ? (a >= dl_text_lo.load(std::memory_order_relaxed) && a < dl_text_hi.load(std::memory_order_relaxed)) ||
                 (a >= sc64_text_lo.load(std::memory_order_relaxed) && a < sc64_text_hi.load(std::memory_order_relaxed))
               : (a >= dl32_text_lo.load(std::memory_order_relaxed) && a < dl32_text_hi.load(std::memory_order_relaxed)))) &&
        !sc_private.exchange(true))
        fprintf(stderr, "[jit] tag %llx: store into shared-cache code at 0x%08x: this task leaves the shared JIT space\n",
                tag_hook ? (unsigned long long)tag_hook() : 0ull, a);
    uint8_t* src = hp_of(e);
    if ((e & F_POOL) && pool().refs(src) == 1) {   // last holder: just make it writable again
        set_pte(a >> 12, e & ~F_NOWRITE);
        return true;
    }
    uint8_t* f = pool().alloc();
    memcpy(f, src, kPageSize);
    set_pte(a >> 12, (uintptr_t)f | F_POOL);
    if (e & F_POOL) pool().unref(src);
    else pool_frames.fetch_add(1, std::memory_order_relaxed);   // was the zero page or a file page
    return true;
}

uint8_t* GuestMem::page_ptr(uint32_t a, bool write) {
    uintptr_t e = pte(a >> 12);
    if (!e) return nullptr;
    if (write && (e & F_NOWRITE)) {
        if (!write_fault(a)) return nullptr;
        e = pte(a >> 12);
        if (!e) return nullptr;
    }
    return hp_of(e) + (a & kPageMask);
}

// First host mmap ENOMEM: prints the host address space (total, span, biggest regions, size by VM tag) once.
void GuestMem::dump_host_va(const char* why) { dump_host_vm(why, true); }

static void dump_host_vm(const char* why, bool force) {
    static std::atomic<bool> once{false};
    if (!force && once.exchange(true)) return;   // a forced (script) dump leaves the one failure dump armed
#ifdef __APPLE__
    vm_address_t a = 0; vm_size_t sz = 0;
    uint64_t total = 0, hi = 0, nreg = 0, bytag[256] = {}, ntag[256] = {}, hist[8] = {}, big_a[12] = {}, big_s[12] = {}; int big_t[12] = {};
    for (;;) {
        vm_region_extended_info_data_t info; mach_msg_type_number_t cnt = VM_REGION_EXTENDED_INFO_COUNT; mach_port_t obj;
        if (vm_region_64(mach_task_self(), &a, &sz, VM_REGION_EXTENDED_INFO, (vm_region_info_t)&info, &cnt, &obj) != KERN_SUCCESS) break;
        total += sz; nreg++; hi = a + sz; bytag[info.user_tag & 255] += sz; ntag[info.user_tag & 255]++;
        { int b = 0; for (uint64_t lim = 16 << 10; b < 7 && sz > lim; lim <<= 2) b++; hist[b]++; }
        for (int i = 0; i < 12; i++) if (sz > big_s[i]) {
            for (int j = 11; j > i; j--) { big_s[j] = big_s[j-1]; big_a[j] = big_a[j-1]; big_t[j] = big_t[j-1]; }
            big_s[i] = sz; big_a[i] = a; big_t[i] = info.user_tag; break;
        }
        a += sz;
    }
    fprintf(stderr, "[mem] host VM at %s: %llu regions, %llu MB mapped, top 0x%llx\n", why, (unsigned long long)nreg, (unsigned long long)(total >> 20), (unsigned long long)hi);
    for (int i = 0; i < 12 && big_s[i]; i++) fprintf(stderr, "[mem]   0x%llx %llu MB tag %d\n", (unsigned long long)big_a[i], (unsigned long long)(big_s[i] >> 20), big_t[i]);
    for (int t = 0; t < 256; t++) if (bytag[t] >= (32ull << 20) || ntag[t] >= 500) fprintf(stderr, "[mem]   tag %d: %llu MB in %llu regions\n", t, (unsigned long long)(bytag[t] >> 20), (unsigned long long)ntag[t]);
    {
        task_vm_info_data_t ti; mach_msg_type_number_t tn = TASK_VM_INFO_COUNT;
        uint64_t inrange = 0;
        if (task_info(mach_task_self(), TASK_VM_INFO, (task_info_t)&ti, &tn) == KERN_SUCCESS) {
            for (vm_address_t b = (vm_address_t)ti.min_address;;) {
                vm_size_t z = 0; vm_region_basic_info_data_64_t bi; mach_msg_type_number_t c = VM_REGION_BASIC_INFO_COUNT_64; mach_port_t o;
                if (vm_region_64(mach_task_self(), &b, &z, VM_REGION_BASIC_INFO_64, (vm_region_info_t)&bi, &c, &o) != KERN_SUCCESS) break;
                if (b >= ti.max_address) break;
                inrange += std::min<uint64_t>(b + z, ti.max_address) - b;
                b += z;
            }
            fprintf(stderr, "[mem]   task range 0x%llx-0x%llx (%llu MB): %llu MB mapped inside\n", (unsigned long long)ti.min_address,
                    (unsigned long long)ti.max_address, (unsigned long long)((ti.max_address - ti.min_address) >> 20), (unsigned long long)(inrange >> 20));
        }
        static const char* nm[VA_N] = {"page tables", "frame pool", "file shared", "file private", "anon shared", "share_range", "vm_remap"};
        for (int k = 0; k < VA_N; k++)
            fprintf(stderr, "[mem]   ours: %-12s %6lld MB in %lld\n", nm[k], (long long)(g_va[k].load() >> 20), (long long)g_va_n[k].load());
    }
    fprintf(stderr, "[mem]   sizes <=16K %llu, <=64K %llu, <=256K %llu, <=1M %llu, <=4M %llu, <=16M %llu, <=64M %llu, more %llu\n", (unsigned long long)hist[0], (unsigned long long)hist[1], (unsigned long long)hist[2], (unsigned long long)hist[3], (unsigned long long)hist[4], (unsigned long long)hist[5], (unsigned long long)hist[6], (unsigned long long)hist[7]);
#else
    // The number of mappings is what runs out first (Android: about 65,530 a process). No allocations: the
    // operator new handler comes through here.
    uint64_t n = 0, total = 0, shared = 0, lo = 0, hi = 0;
    const int fd = open("/proc/self/maps", O_RDONLY | O_CLOEXEC);
    if (fd >= 0) {
        char buf[4096];
        int field = 0;   // of the line: 0 start address, 1 end, 2 permissions, 3 the rest
        for (ssize_t got; (got = ::read(fd, buf, sizeof buf)) > 0;)
            for (ssize_t i = 0; i < got; i++) {
                const char c = buf[i];
                if (c == '\n') { n++; total += hi - lo; lo = hi = 0; field = 0; }
                else if (field < 2) {
                    if (c == '-' || c == ' ') field++;
                    else (field ? hi : lo) = (field ? hi : lo) * 16 + (c <= '9' ? c - '0' : c - 'a' + 10);
                } else if (field == 2) {
                    if (c == 's') shared++;
                    else if (c == ' ') field = 3;
                }
            }
        close(fd);
    }
    fprintf(stderr, "[mem] host VM at %s: %llu mappings (%llu shared), %llu MB mapped\n", why, (unsigned long long)n,
            (unsigned long long)shared, (unsigned long long)(total >> 20));
    static const char* nm[VA_N] = {"page tables", "frame pool", "file shared", "file private", "anon shared", "share_range", "vm_remap"};
    for (int k = 0; k < VA_N; k++)
        fprintf(stderr, "[mem]   ours: %-12s %6lld MB in %lld\n", nm[k], (long long)(g_va[k].load() >> 20), (long long)g_va_n[k].load());
#endif
}

bool GuestMem::map_shared_file(uint32_t addr, uint32_t len, uint8_t prot, int hostfd, int64_t off) {
    std::lock_guard<std::recursive_mutex> g(mu);
    uint64_t hp = host_page_;
    if ((addr & (hp - 1)) || (off & (int64_t)(hp - 1))) return false;
    uint64_t hlen = ((uint64_t)len + hp - 1) & ~(hp - 1);
    uintptr_t flags = 0;
    // One host mapping per (file, offset, length), shared by every task that maps it MAP_SHARED: the same file
    // pages either way, and each task's own copy cost host VA (iOS 16: 61 maps, 315 MB, ran the range out).
    struct stat sb;
    const int acc = fcntl(hostfd, F_GETFL) & O_ACCMODE;   // a read-only fd asking for write keeps the old path
    const bool keyed = fstat(hostfd, &sb) == 0 && (acc == O_RDWR || !(prot & W));
    // Read-only host maps (a read-only fd) are shared too, under their own key: every task gets them F_NOWRITE (a
    // store copies the page), as when each had its own. iOS 9: 123 daemons each mapped the same 25 MB file (ICU
    // data) and ran the iPhone's ~8 GB of host VA out right after Setup.
    using Key = std::tuple<uint64_t, uint64_t, int64_t, uint64_t, bool>;
    const Key key{(uint64_t)sb.st_dev, (uint64_t)sb.st_ino, off, hlen, false};
    const Key key_ro{(uint64_t)sb.st_dev, (uint64_t)sb.st_ino, off, hlen, true};
    static std::mutex cmu;
    static std::map<Key, std::weak_ptr<Region>> cache;
    if (keyed) {
        std::lock_guard<std::mutex> cg(cmu);
        for (const Key* k : {&key, &key_ro}) {
            const bool ro = k == &key_ro;
            if (ro && (prot & W)) break;   // a writable map needs a RW host mapping
            auto it = cache.find(*k);
            if (it == cache.end()) continue;
            if (auto r = it->second.lock()) {
                install(addr, r, r->base, (uint32_t)hlen, prot, ro ? F_NOWRITE : 0);
                return true;
            }
            cache.erase(it);
        }
    }
#ifdef __APPLE__
    void* p = mmap(nullptr, hlen, PROT_READ | PROT_WRITE, MAP_SHARED, hostfd, off);
#else   // through plat/alias.h: share_range can hand this region out as an alias source
    void* p = plat::alias_map_file(hostfd, off, hlen, true);
    if (!p) p = MAP_FAILED;
#endif
    if (p == MAP_FAILED && errno == EACCES) {   // read-only fd: stores become private copies (the old build faulted)
#ifdef __APPLE__
        p = mmap(nullptr, hlen, PROT_READ, MAP_SHARED, hostfd, off);
#else
        p = plat::alias_map_file(hostfd, off, hlen, false);
        if (!p) p = MAP_FAILED;
#endif
        flags = F_NOWRITE;
    }
    if (p == MAP_FAILED) { fprintf(stderr, "[mem] mmap MAP_SHARED %llu KB off 0x%llx: %s\n", (unsigned long long)(hlen >> 10), (unsigned long long)off, strerror(errno)); if (errno == ENOMEM) dump_host_vm("MAP_SHARED"); return false; }
    auto r = std::make_shared<Region>();
    r->base = (uint8_t*)p; r->len = hlen; r->shared = !flags; r->kind = VA_FILE_SH; va_add(VA_FILE_SH, (int64_t)hlen);
    if (keyed) { std::lock_guard<std::mutex> cg(cmu); cache[flags ? key_ro : key] = r; }
    install(addr, r, r->base, (uint32_t)hlen, prot, flags);
    return true;
}

bool GuestMem::map_private_file(uint32_t addr, uint32_t len, uint8_t prot, int hostfd, int64_t off) {
    std::lock_guard<std::recursive_mutex> g(mu);
    uint64_t hp = host_page_;
    // The page table maps 4K pages anywhere, so only the file offset of the host map needs a host page start.
    const uint64_t skip = (uint64_t)off & (hp - 1);
    if ((addr & kPageMask) || (off & (int64_t)kPageMask) || off < 0 || !len) return false;
    uint64_t hlen = (skip + len + hp - 1) & ~(hp - 1);
    if ((uint64_t)addr + len > (1ull << 32)) return false;
    // Clean pages stay file-backed and droppable, shared by every task mapping them; a store copies the 4K. (The host
    // map is never written: every task's pages are F_NOWRITE.)
#ifdef __APPLE__
    void* p = mmap(nullptr, hlen, PROT_READ, MAP_PRIVATE, hostfd, off - (int64_t)skip);
#else   // host pages may be smaller than the 16K the caller rounds to: past the file's last page they are zeros, not SIGBUS
    void* p = mmap(nullptr, hlen, PROT_READ, MAP_PRIVATE | MAP_ANON, -1, 0);
    struct stat st;
    const uint64_t left = fstat(hostfd, &st) == 0 && st.st_size > off - (int64_t)skip ? (uint64_t)st.st_size - (uint64_t)(off - (int64_t)skip) : 0;
    const uint64_t flen = std::min<uint64_t>(hlen, (left + hp - 1) & ~(hp - 1));
    if (p != MAP_FAILED && flen && mmap(p, flen, PROT_READ, MAP_PRIVATE | MAP_FIXED, hostfd, off - (int64_t)skip) == MAP_FAILED) {
        const int e = errno;
        munmap(p, hlen);
        p = MAP_FAILED;
        errno = e;
    }
#endif
    if (p == MAP_FAILED) { perror("[mem] mmap MAP_PRIVATE"); if (errno == ENOMEM) dump_host_vm("MAP_PRIVATE"); return false; }
    auto r = std::make_shared<Region>();
    r->base = (uint8_t*)p; r->len = hlen; r->kind = VA_FILE_PRIV; va_add(VA_FILE_PRIV, (int64_t)hlen);
    uint32_t n4 = (uint32_t)((((uint64_t)len + kPageMask) & ~(uint64_t)kPageMask));
    install(addr, r, r->base + skip, n4, prot, F_NOWRITE);
    return true;
}

bool GuestMem::map_shared_anon(uint32_t addr, uint32_t len, uint8_t prot) {
    std::lock_guard<std::recursive_mutex> g(mu);
    uint64_t hp = host_page_;
    if (addr & (hp - 1)) return false;
    uint64_t hlen = ((uint64_t)len + hp - 1) & ~(hp - 1);
#ifdef __APPLE__
    void* p = mmap(nullptr, hlen, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANON, VM_MAKE_TAG(kTagGuestShared), 0);
#else
    void* p = plat::alias_alloc(hlen);
    if (!p) p = MAP_FAILED;
#endif
    if (p == MAP_FAILED) { if (errno == ENOMEM) dump_host_vm("MAP_SHARED|MAP_ANON"); return false; }
    auto r = std::make_shared<Region>();
    r->base = (uint8_t*)p; r->len = hlen; r->shared = true; r->kind = VA_ANON_SH; va_add(VA_ANON_SH, (int64_t)hlen);
    install(addr, r, r->base, (uint32_t)hlen, prot, 0);
    return true;
}

uint32_t GuestMem::map_shared(void* host_ptr, uint32_t size, uint8_t prot, uint32_t from) {
    std::lock_guard<std::recursive_mutex> g(mu);
    uint64_t hp = host_page_;
    if (!host_ptr || ((uintptr_t)host_ptr & (hp - 1)) || !size) return 0;
    uint64_t hlen = ((uint64_t)size + hp - 1) & ~(hp - 1);
    uint32_t addr = find_free_aligned((uint32_t)hlen, from);
    if (!addr) return 0;
    // Our own alias of the host pages: stays valid after the owner drops its mapping, like the old remap.
#ifdef __APPLE__
    vm_address_t d = 0;
    vm_prot_t cur, max;
    kern_return_t kr = vm_remap(mach_task_self(), &d, (vm_size_t)hlen, 0, VM_FLAGS_ANYWHERE, mach_task_self(),
                                (vm_address_t)host_ptr, FALSE, &cur, &max, VM_INHERIT_NONE);
    if (kr != KERN_SUCCESS) {
        fprintf(stderr, "[mem] map_shared(%p, 0x%llx) failed: %d\n", host_ptr, (unsigned long long)hlen, kr);
        if (kr == KERN_NO_SPACE) dump_host_vm("vm_remap");
        return 0;
    }
#else
    void* d = plat::alias_view(host_ptr, hlen);   // host_ptr must be shared memory
    if (!d) {
        fprintf(stderr, "[mem] map_shared(%p, 0x%llx) failed: %s\n", host_ptr, (unsigned long long)hlen, strerror(errno));
        if (errno == ENOMEM) dump_host_vm("alias_view");
        return 0;
    }
#endif
    auto r = std::make_shared<Region>();
    r->base = (uint8_t*)d; r->len = hlen; r->shared = true; r->kind = VA_REMAP; va_add(VA_REMAP, (int64_t)hlen);
    install(addr, r, r->base, (uint32_t)hlen, prot, 0);
    return addr;
}

uint32_t GuestMem::map_shared_from(GuestMem& src, uint32_t src_addr, uint32_t len, uint8_t prot, uint32_t from) {
    uint8_t* p = src.share_range(src_addr, len);
    return p ? map_shared(p, len, prot, from) : 0;
}

void GuestMem::unmap_shared(uint32_t addr, uint32_t size) { unmap(addr, size); }

uint8_t* GuestMem::share_range(uint32_t addr, uint32_t len) {
    std::lock_guard<std::recursive_mutex> g(mu);
    const uint64_t hp = host_page_;
    const uint64_t s = addr & ~(uint64_t)kPageMask, e = ((uint64_t)addr + len + kPageMask) & ~(uint64_t)kPageMask;
    if (!len || e > (1ull << 32)) return nullptr;
    const uint32_t hs = (uint32_t)(s & ~(hp - 1));
    // Already one shared region?
    for (auto& m : maps_)
        if (m.reg->shared && m.addr <= s && (uint64_t)m.addr + m.len >= e)
            return m.reg->base + (hs - m.reg->gaddr);
    const uint32_t hlen = (uint32_t)(((e + hp - 1) & ~(hp - 1)) - hs);
#ifdef __APPLE__
    void* p = mmap(nullptr, hlen, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, VM_MAKE_TAG(kTagGuestShared), 0);   // zero-filled
#else   // an alias source must be shared; fork still copies it (fork_copy, fork_from)
    void* p = plat::alias_alloc(hlen);
    if (!p) { p = MAP_FAILED; if (errno == ENOMEM) dump_host_vm("share_range"); }
#endif
    if (p == MAP_FAILED) return nullptr;
    auto r = std::make_shared<Region>();
    r->base = (uint8_t*)p; r->len = hlen; r->shared = true; r->gaddr = hs; r->fork_copy = true;
    r->kind = VA_SHARE; va_add(VA_SHARE, (int64_t)hlen);
    // The range asked for, and the rest of its host pages, except pages there that are shared already: another task maps
    // those where they are. (iOS 7 mediaserverd on 4K pages: two audio queue buffers side by side in one 16K host page, each
    // shared by itself. The second share moved the first buffer away from the app that filled it, so the server read a packet
    // of size 0 for ever, and Temple Run 2 froze when a run started.)
    auto stays = [&](uint64_t a) {
        if (a >= s && a < e) return false;
        for (auto& m : maps_)
            if (m.reg->shared && a >= m.addr && a < (uint64_t)m.addr + m.len) return true;
        return false;
    };
    std::vector<std::pair<uint32_t, uint32_t>> runs;   // offset, length
    for (uint32_t o = 0; o < hlen; o += kPageSize) {
        if (stays((uint64_t)hs + o)) continue;
        if (!runs.empty() && runs.back().first + runs.back().second == o) runs.back().second += kPageSize;
        else runs.push_back({o, kPageSize});
    }
    for (auto [ro, rl] : runs) {
        // Pages the guest never wrote are the zero page, and so is the new region: not copied, or sharing a big reservation
        // makes all of it resident (iOS 10 JavaScriptCore remaps its 128 MB code heap: +160 MB when Safari starts).
        for (uint32_t o = ro; o < ro + rl; o += kPageSize) {
            const uintptr_t pe = pte((hs + o) >> 12);
            if (pe && (hp_of(pe) < g_zero || hp_of(pe) >= g_zero + sizeof g_zero)) memcpy(r->base + o, hp_of(pe), kPageSize);
        }
        trim_maps(hs + ro, rl);
        release_pages(hs + ro, rl);
        for (uint32_t o = ro; o < ro + rl; o += kPageSize) {
            uint32_t i = (hs + o) >> 12;
            if (prot_[i] & Mapped) set_pte(i, (uintptr_t)(r->base + o));
        }
        add_map(hs + ro, rl, r);
    }
    return r->base;
}

uint32_t GuestMem::find_free_aligned(uint32_t len, uint32_t from) const {
    std::lock_guard<std::recursive_mutex> g(mu);
    if (is64 && from < kLow64) from = kLow64;
    uint64_t hp = host_page_;
#ifndef __APPLE__
    if (is64 && hp < 0x4000) hp = 0x4000;   // the task's VM granule, which a 16K host gives for free
#endif
    len = (uint32_t)(((uint64_t)len + hp - 1) & ~(hp - 1));
    uint64_t a = ((uint64_t)from + hp - 1) & ~(hp - 1);
    while (a + len <= 0xF0000000ull) {
        uint64_t b = a;
        for (; b < a + len; b += kPageSize)
            if (prot_[b >> 12] & Mapped) break;
        if (b >= a + len) return (uint32_t)a;
        a = (b + hp) & ~(hp - 1);
    }
    return 0;
}

bool GuestMem::range_free(uint32_t addr, uint32_t len) const {
    std::lock_guard<std::recursive_mutex> g(mu);
    uint64_t end = (uint64_t)addr + len;
    if (end > (1ull << 32)) return false;
    for (uint64_t a = addr & ~(uint64_t)kPageMask; a < end; a += kPageSize)
        if (prot_[a >> 12] & Mapped) return false;
    return true;
}

uint32_t GuestMem::find_free(uint32_t len, uint32_t from) const {
    std::lock_guard<std::recursive_mutex> g(mu);
    if (is64 && from < kLow64) from = kLow64;
    // A 64-bit task's VM granule is 16K (arm64 iOS vm_page_size): addresses 16K-aligned, as libmalloc expects.
    const uint64_t gm = is64 ? 0x3fff : kPageMask;
    len = (uint32_t)(((uint64_t)len + gm) & ~gm);
    uint64_t a = ((uint64_t)from + gm) & ~gm;
    while (a + len <= 0xF0000000ull) {
        uint64_t b = a;
        for (; b < a + len; b += kPageSize)
            if (prot_[b >> 12] & Mapped) break;
        if (b >= a + len) return (uint32_t)a;
        a = (b + gm + 1) & ~gm;
    }
    return 0;
}

bool GuestMem::read(uint32_t a, void* dst, size_t n) const {
    for (size_t i = 0; i < n;) {
        uint32_t cur = a + (uint32_t)i;
        uintptr_t e = pte(cur >> 12);
        if (!e) return false;
        size_t chunk = std::min<size_t>(n - i, kPageSize - (cur & kPageMask));
        memcpy((uint8_t*)dst + i, hp_of(e) + (cur & kPageMask), chunk);
        i += chunk;
    }
    return true;
}

bool GuestMem::write(uint32_t a, const void* src, size_t n) {
    for (size_t i = 0; i < n;) {
        uint32_t cur = a + (uint32_t)i;
        size_t chunk = std::min<size_t>(n - i, kPageSize - (cur & kPageMask));
        // Under mu: fork_from (also under mu) must not share this frame between page_ptr and the copy,
        // or the bytes land in the frame the child now shares and the parent's later COW copy can miss them.
        std::lock_guard<std::recursive_mutex> g(mu);
        uint8_t* p = page_ptr(cur, true);
        if (!p) return false;
        memcpy(p, (const uint8_t*)src + i, chunk);
        i += chunk;
    }
    return true;
}

std::string GuestMem::read_cstr(uint32_t a, size_t max) const {
    std::string s;
    for (size_t i = 0; i < max; i++) {
        uintptr_t e = pte((uint32_t)(a + i) >> 12);
        if (!e) break;
        char c = (char)*(hp_of(e) + ((a + i) & kPageMask));
        if (!c) break;
        s.push_back(c);
    }
    return s;
}

}  // namespace mem
#endif
