// Guest address space: one 4 GB host reservation, guest 4K pages tracked in software.
// Host pages are 16K on Apple Silicon, so host protection is only "mapped (RW) or not";
// the real guest protection lives in prot_[] (used for find_free / logging, not enforced).
#pragma once
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <algorithm>
#include <atomic>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <new>
#include <string>
#include <vector>

namespace mem {

constexpr uint32_t kPageSize = 0x1000;       // guest page
constexpr uint32_t kPageMask = kPageSize - 1;

enum Prot : uint8_t { R = 1, W = 2, X = 4, Mapped = 0x80 };

#ifdef IOSUSER_SOFTMEM
// Per-guest-page protection bytes (1 MB per task), mmap'd like the page table so host pages
// stay untouched zero-fill until a guest page in them is mapped. Copy only touches non-zero pages.
class ProtTable {
public:
    explicit ProtTable(size_t n);
    ~ProtTable();
    ProtTable(const ProtTable&) = delete;
    ProtTable& operator=(const ProtTable& o);
    uint8_t& operator[](size_t i) { return p_[i]; }
    const uint8_t& operator[](size_t i) const { return p_[i]; }
    size_t size() const { return n_; }
    uint8_t* begin() { return p_; }
    uint8_t* end() { return p_ + n_; }
    const uint8_t* begin() const { return p_; }
    const uint8_t* end() const { return p_ + n_; }
private:
    uint8_t* p_ = nullptr;
    size_t n_ = 0;
};
#else
using ProtTable = std::vector<uint8_t>;
#endif

// Host address space exhausted when a new task's tables are made (iPhone: ~8 GB of VA without the extended
// entitlement; iOS 9 starts many apps at once after Setup). The kernel sets the relief hook: kill what jetsam
// would kill (guest-suspended apps), returns how many. The constructor retries, then throws HostVaExhausted,
// which posix_spawn / fork turn into ENOMEM instead of aborting the whole emulator.
inline int (*g_host_va_relief)() = nullptr;
struct HostVaExhausted : std::bad_alloc {
    const char* what() const noexcept override { return "host address space exhausted"; }
};

class GuestMem {
public:
    GuestMem();
    ~GuestMem();

    // Shared API vs native-only (ios-web provides its own GuestMem with the shared API):
    // - shared: map/unmap/protect, cow_copy_from/fork_from/clear, find_free*, is_mapped,
    //   range_free, read/write/r32/w32/read_cstr/read_str, xchg32/store32_sc, GuestSpan, mu,
    //   tag_hook/print_unmaps, prot_table, map_shared_anon, map_shared_from.
    // - native-only (host memory addresses): base()/ptr() (dynarmic fastmem and mem/, cpu/
    //   only), host_pages() (host VM sharing: host_vm mem entries, GL zero-copy, stats census),
    //   map_shared(host_ptr)/unmap_shared, map_shared_file(hostfd), host_page().
#ifndef IOSUSER_SOFTMEM
    uint8_t* base() const { return base_; }
    // Native-only: page table for dynarmic page-table mode (1<<20 entries; base() for mapped pages, null otherwise).
    uint8_t* const* page_table() const { return pt_; }
    uint8_t* ptr(uint32_t a) const { return base_ + a; }
    // Native-only: host address of guest address a, for code that shares host pages
    // (mach_make_memory_entry / host_vm, GL translate, IOSUSER_STATS memscan).
    uint8_t* host_pages(uint32_t a) const { return base_ + a; }
    // [addr, addr+len) is now aliased by another host mapping (mach_make_memory_entry, vm_remap
    // share). Unmapping or remapping part of a 16K host page zeroes the freed 4K guest pages in
    // place. For a page inside an exported range that zeroing would show through the alias, and
    // xnu keeps the pages of an entry or a shared mapping after the source drops its mapping
    // (vm_map_delete only drops the map entry's object reference). So such a host page is first
    // given a private copy in this space, and the alias keeps the old pages.
    void note_exported(uint32_t addr, uint32_t len);
#else
    // Soft-table memory (IOSUSER_SOFTMEM): no flat host mapping of the guest space, no ptr()/base().
    // Page table for dynarmic (1<<20 entries): host pointer of the 4K guest page | flags, null = unmapped.
    //   bit 0 = NOWRITE (shared with another task / zero page / file-backed private: stores take the slow
    //           path, which breaks the sharing: write_fault), bit 1 = POOL (refcounted frame of the pool).
    // Table the JIT loads from. Tagged offset page table (default when the host has Top Byte Ignore; off with
    // IOSUSER_SPLIT_PT=0 or no TBI): entry = (host page - guest page) | NOWRITE << 63 | POOL << 62, 0 = unmapped, so
    // a JIT load is one LDR [entry + addr] (TBI drops the tag) and a store tests bit 63 first. Same 8 MB per task as
    // the classic layout. Classic: host page | flags (bit 0 = NOWRITE, bit 1 = POOL), which the JIT masks. Host code
    // goes through pte()/set_pte() either way and never sees a tagged pointer.
    static bool split_pt_on();
    // JIT memory groups on (IOSUSER_PT_GROUP, default on with the tagged table): JIT code may keep a writable page's
    // host pointer to the end of a block, so frames that leave a page table are freed only after a grace period.
    static bool mem_group_on();
    static constexpr unsigned kTagNoWrite = 63, kTagPool = 62;   // entry bits (TBI tag byte, clear of MTE 56-59)
    uint8_t* const* jit_page_table() const { return reinterpret_cast<uint8_t* const*>(rt_ ? rt_ : pt_); }
    // The page of a is NOWRITE (zero page / COW / file page): a store breaks it first (stats only, racy).
    bool page_nowrite(uint32_t a) const;
    // Host address of guest address a (valid to the end of its 4K page only), or null if unmapped.
    // write=true breaks copy-on-write first, so the page may be stored to.
    uint8_t* page_ptr(uint32_t a, bool write);
    // Host-contiguous shared memory backing [addr, addr+len) (any 4K pages): pages that are not already backed that way
    // are moved into a fresh shared region (contents kept). Returns the host page that holds addr; null on failure.
    // The region stays alive as long as this task maps it.
    uint8_t* share_range(uint32_t addr, uint32_t len);
    // Store to a page that is NOWRITE: gives it a private frame. False if unmapped.
    bool write_fault(uint32_t a);
    // Pages of the pool currently allocated (stats / tests).
    static size_t frames_in_use();
    // Host VA census to stderr (regions by tag, ours by kind): the script command `vm` and allocation failures.
    static void dump_host_va(const char* why);
#endif

    bool map(uint32_t addr, uint32_t len, uint8_t prot);  // zero-filled
    void unmap(uint32_t addr, uint32_t len);
    void protect(uint32_t addr, uint32_t len, uint8_t prot);

    // Copy-on-write copy of [addr, addr+len) from another address space (host mach_vm_remap with
    // copy semantics for whole host pages, memcpy for partial ones). Page table entries are copied.
    void cow_copy_from(const GuestMem& src, uint32_t addr, uint32_t len);
    // fork: COW copy of the whole space; MAP_SHARED regions stay shared with the parent.
    void fork_from(const GuestMem& parent);
    // Unmap everything (exec).
    void clear();

    // MAP_SHARED: host-shared pages at a host-page-aligned guest address. Returns false if
    // addr/len/off are not host-page aligned (the caller falls back to a private copy).
    bool map_shared_file(uint32_t addr, uint32_t len, uint8_t prot, int hostfd, int64_t off);
    // Private (copy-on-write) file mapping: clean pages stay file-backed and droppable, only written
    // pages become dirty. addr and off must be host-page (16K) aligned, or congruent mod 16K for off.
    bool map_private_file(uint32_t addr, uint32_t len, uint8_t prot, int hostfd, int64_t off);
    bool map_shared_anon(uint32_t addr, uint32_t len, uint8_t prot);
    // Expose existing host memory (e.g. an IOSurface backing store) to this guest, shared, not
    // copied: writes on either side are seen by the other, and fork children share it too.
    // host_ptr and the mapping are host-page (16K) aligned; size is rounded up. Returns the
    // guest address, or 0 on failure. Map the same host_ptr into several tasks to share it
    // across tasks. unmap_shared drops the guest view (the host memory stays with its owner).
    uint32_t map_shared(void* host_ptr, uint32_t size, uint8_t prot, uint32_t from = 0x10000000);
    void unmap_shared(uint32_t addr, uint32_t size);
    uint32_t host_page() const { return (uint32_t)host_page_; }
    // Free range aligned to the host page (for MAP_SHARED placement).
    uint32_t find_free_aligned(uint32_t len, uint32_t from) const;
    // VM granule of the task: 16K for a 64-bit task (arm64 vm_page_size), else 4K. Anywhere-allocations round to it.
    uint32_t gran_mask() const { return is64 ? 0x3fffu : (uint32_t)kPageMask; }
    bool is_mapped(uint32_t addr) const { return prot_[addr >> 12] & Mapped; }
    bool range_free(uint32_t addr, uint32_t len) const;
    // First fit at or above `from`, page aligned. Returns 0 on failure.
    uint32_t find_free(uint32_t len, uint32_t from = 0x00100000) const;

    // Checked helpers (return false / 0 on unmapped).
    bool read(uint32_t a, void* dst, size_t n) const;
    bool write(uint32_t a, const void* src, size_t n);
    uint32_t r32(uint32_t a) const { uint32_t v = 0; read(a, &v, 4); return v; }
    uint64_t r64(uint32_t a) const { uint64_t v = 0; read(a, &v, 8); return v; }
    void w32(uint32_t a, uint32_t v) { write(a, &v, 4); }
    std::string read_cstr(uint32_t a, size_t max = 4096) const;
    // n bytes as a string (unmapped bytes read as zero).
    std::string read_str(uint32_t a, size_t n) const { std::string s(n, '\0'); read(a, s.data(), n); return s; }
    // Atomic word ops for the SWP / spin-unlock svc patches. Caller checks alignment + mapping.
#ifndef IOSUSER_SOFTMEM
    uint32_t xchg32(uint32_t a, uint32_t v) { return __atomic_exchange_n((uint32_t*)(base_ + a), v, __ATOMIC_SEQ_CST); }
    void store32_sc(uint32_t a, uint32_t v) { __atomic_store_n((uint32_t*)(base_ + a), v, __ATOMIC_SEQ_CST); }
#else
    uint32_t xchg32(uint32_t a, uint32_t v) { std::lock_guard<std::recursive_mutex> g(mu); return __atomic_exchange_n((uint32_t*)page_ptr(a, true), v, __ATOMIC_SEQ_CST); }
    void store32_sc(uint32_t a, uint32_t v) { std::lock_guard<std::recursive_mutex> g(mu); __atomic_store_n((uint32_t*)page_ptr(a, true), v, __ATOMIC_SEQ_CST); }
#endif
    // Share [src_addr, src_addr+len) of src into this space at/above `from` (mach_vm_remap
    // without copy). Returns the guest address or 0. Same alignment rules as map_shared.
#ifndef IOSUSER_SOFTMEM
    uint32_t map_shared_from(const GuestMem& src, uint32_t src_addr, uint32_t len, uint8_t prot, uint32_t from) {
        return map_shared(src.base_ + src_addr, len, prot, from);
    }
#else
    uint32_t map_shared_from(GuestMem& src, uint32_t src_addr, uint32_t len, uint8_t prot, uint32_t from);
#endif

#ifdef IOSUSER_SOFTMEM
    // JIT presence (memory groups, mem_group_on): one per guest thread's Jit. word is odd while the thread runs JIT
    // code (jit_enter / jit_leave around Jit::Run and around each SVC). Frames and host regions that leave the page
    // table go back only after every thread that was in JIT code then has left it once (or detached): JIT code may
    // hold a writable page's host pointer until a block boundary or SVC. kick(arg) asks the Jit to leave soon (a halt
    // that only re-runs). See dfr_commit().
    struct JitPresence {
        std::atomic<uint64_t> word{0};
        void (*kick)(void*) = nullptr;
        void* arg = nullptr;
    };
    void jit_attach(JitPresence* p);
    void jit_detach(JitPresence* p);
    static void jit_enter(JitPresence& p) { p.word.fetch_add(1, std::memory_order_seq_cst); }
    static void jit_leave(JitPresence& p) { p.word.fetch_add(1, std::memory_order_seq_cst); }
#endif

    // Guards the page table (map/unmap/protect/find_free). Recursive so callers can hold it
    // across find_free + map. Reads/writes of guest data are not locked (guest threads race
    // like real threads would).
    mutable std::recursive_mutex mu;
    // The image in this address space is arm64 (set by Kernel::load_image, copied by fork_from): its threads
    // get A64 Jits and the 64-bit ABI; guest addresses are offset + 4 GB (kern/abi64.h).
    bool is64 = false;
    // Lowest window offset given out to a 64-bit task: [0, kLow64) stays unmapped, so the A64 Jit's 32-bit-indexed
    // page table sends NULL-page and commpage (0xffffff80001fc000 -> offset 0x1fc000) accesses to the callbacks.
    static constexpr uint32_t kLow64 = 0x00400000;

    // Executable mappings of the dyld shared cache (set once by loader::map_shared_cache). The cpu
    // translates code there once for every task (cross-task JIT space), so a store into it makes
    // this space's code differ from the shared translations (Substrate MSHookFunction): sc_private
    // is then set (soft memory: write_fault), the task's Jits stop using the shared space, and fork
    // children inherit it.
    static inline std::atomic<uint32_t> sc_text_lo{0}, sc_text_hi{0};
    // arm64 dyld's text (the same file at the same address in every 64-bit task): translated once for all tasks too,
    // in the same cross-task space (kern/kernel.cpp load_image64), so a store into it also sets sc_private.
    static inline std::atomic<uint32_t> dl_text_lo{0}, dl_text_hi{0};
    static inline std::atomic<uint32_t> sc64_text_lo{0}, sc64_text_hi{0};   // the arm64 cache's text (window offsets): a hook there
    // armv7 dyld's text, the same for 32-bit tasks (kern/kernel.cpp load_image): shared like dl_text_*.
    static inline std::atomic<uint32_t> dl32_text_lo{0}, dl32_text_hi{0};
    // Pool frames this task's page table holds (soft build; shared frames count for each holder). Kept at frame
    // install/release only, never per access: jetsam ranks victims by it (kern/proc.cpp).
    std::atomic<int64_t> pool_frames{0};
    std::atomic<bool> sc_private{false};
    // The task draws the screen: the highest JIT governor level (cpu/dual_map.cpp) in which its threads may still grow
    // their code. 2 (red): an app (a suspended one's threads are parked) and the tools it runs. 3 (critical):
    // SpringBoard, backboardd.
    // 0: any other task. Set at exec (kern/proc.cpp).
    std::atomic<int> grow_level{0};
    // Per-page instead (32-bit tasks, shared-cache text; IOSUSER_SC_PERPAGE=0: off, whole task as before): a store
    // into a page of [sc_text_lo, sc_text_hi) sets the page's bit here, bumps sc_pages_gen and marks the page
    // hooked in the cross-task space (sc_page_hook, before the store lands). The task's Jits translate only those
    // pages privately (dynarmic Jit::SetPrivateSharedPages). Bitmap allocated on the first such store, kept until
    // the GuestMem goes (Jits read it unlocked); fork copies it, exec (clear) zeroes it.
    std::atomic<std::atomic<uint64_t>*> sc_page_bits{nullptr};
    std::atomic<uint32_t> sc_pages_gen{0};
    static inline void (*sc_page_hook)(uint32_t addr) = nullptr;
    static uint32_t sc_page_count() {
        const uint32_t lo = sc_text_lo.load(), hi = sc_text_hi.load();
        return hi > lo ? (hi - lo + 4095) >> 12 : 0;
    }
    static bool sc_perpage_on();
    bool host_loading = false;   // the loader writes an image (load_image64): its stores are not guest stores into shared code

    // Debug: the last 128 unmaps (address, length, tag), so a guest fault on unmapped memory can
    // name who unmapped it. tag_hook (set by the kernel) returns the caller's tag
    // (guest tid << 32 | syscall/trap in progress). print_unmaps lists the records that cover
    // any of `addrs` (all records when none match and `all` is set).
    static std::function<uint64_t()> tag_hook;
    void print_unmaps(FILE* f, const uint32_t* addrs, int n) const;

    // Stats (IOSUSER_STATS, read without the lock): the per-page Mapped|prot table.
    const ProtTable& prot_table() const { return prot_; }

private:
    struct UnmapRec { uint32_t addr, len; uint64_t tag; };
    UnmapRec unmaps_[128] = {};
    uint32_t unmap_n_ = 0;   // under mu
    void host_sync(uint32_t addr, uint32_t len);
    void setp(uint32_t addr, uint8_t v);   // prot_ + page table entry for the page of addr
#ifndef IOSUSER_SOFTMEM
    void rebuild_pt();
    void unshare(uint32_t addr, uint32_t len);
    struct Shared { uint32_t addr, len; };
    std::vector<Shared> shared_;
    std::vector<Shared> exported_;            // note_exported ranges, under mu
    void zero_page(uint64_t a);               // memset a 4K guest page, detaching an exported host page first
    void drop_exported(uint64_t s, uint64_t e);
    uint8_t* base_ = nullptr;
    uint8_t** pt_ = nullptr;
#else
    struct Region;                      // host memory a Mapping keeps alive (file map, shared region, alias)
    struct Mapping { uint32_t addr, len; std::shared_ptr<Region> reg; };
    std::vector<Mapping> maps_;         // host-backed ranges (not pool frames), under mu
    uintptr_t* pt_ = nullptr;           // off: host page | flags per page; offset layout: null
    uintptr_t* rt_ = nullptr;           // tagged offset layout (see jit_page_table); off: null
    uintptr_t pte(uint32_t i) const;                 // entry i as host page | F_NOWRITE | F_POOL, 0 = unmapped
    void set_pte(uint32_t i, uintptr_t v) const;     // all table stores (writes through the table pointers)
    static uintptr_t share_entry(const GuestMem& owner, uint32_t i, uintptr_t e);
    void release_pages(uint32_t addr, uint32_t len);    // drop frames / mappings of the pages, PTEs -> 0 (prot_ untouched)
    // Deferred release (JitPresence): frames / regions taken out of the table wait in dfr_pend_* (under mu) until
    // dfr_commit() turns them into a batch with a snapshot of the threads in JIT code; dfr_reclaim() frees batches
    // whose threads have all moved on (force: all of them).
    struct DeferBatch {
        std::vector<uint8_t*> frames;
        std::vector<std::shared_ptr<Region>> regs;
        std::vector<std::pair<JitPresence*, uint64_t>> snap;
    };
    std::vector<uint8_t*> dfr_pend_frames_;
    std::vector<std::shared_ptr<Region>> dfr_pend_regs_;
    std::deque<DeferBatch> dfr_;
    size_t dfr_held_ = 0;
    mutable std::mutex jp_mu_;
    std::vector<JitPresence*> jp_;
    void dfr_commit();
    void dfr_reclaim(bool force);
    void trim_maps(uint32_t addr, uint32_t len);
    void add_map(uint32_t addr, uint32_t len, std::shared_ptr<Region> r);
    void copy_maps_from(const GuestMem& src, uint32_t addr, uint32_t len);
    void install(uint32_t addr, std::shared_ptr<Region> r, uint8_t* base, uint32_t len, uint8_t prot, uintptr_t flags);
#endif
    ProtTable prot_;  // per guest page
    size_t host_page_ = 0x4000;
};

// Host-contiguous buffer for guest [a, a+n), to hand to a host call (read, pread, sendto, ...).
// Native: points straight into the reservation, no copy and no check (the host call reports
// EFAULT on unmapped pages, as before). A soft-MMU GuestMem may use a bounce buffer instead:
// filled from guest memory when `in`, copied back by done(n) when `out` (n < 0: nothing).
#ifndef IOSUSER_SOFTMEM
class GuestSpan {
public:
    GuestSpan(GuestMem& m, uint32_t a, size_t n, bool in, bool out) : p_(m.ptr(a)) {}
    uint8_t* data() const { return p_; }
    void done(long n) {}
private:
    uint8_t* p_;
};
#else
// Soft-table memory: always a bounce buffer, filled from guest memory when `in` (unmapped parts read as
// zero: the host call then reports what it can), copied back by done(n) when `out` (n < 0: nothing).
// The destructor does not copy back: callers that write must call done().
class GuestSpan {
public:
    GuestSpan(GuestMem& m, uint32_t a, size_t n, bool in, bool out) : m_(&m), a_(a), out_(out), buf_(n ? n : 1) {
        if (in && n) m.read(a, buf_.data(), n);
    }
    uint8_t* data() { return buf_.data(); }
    void done(long n) {
        if (out_ && n > 0) m_->write(a_, buf_.data(), std::min<size_t>((size_t)n, buf_.size()));
    }
private:
    GuestMem* m_;
    uint32_t a_;
    bool out_;
    std::vector<uint8_t> buf_;
};
#endif

// Soft-table frame pool (IOS_USER_SOFTMEM; all zero in the window build, whose freed pages go back via mmap).
struct PoolStats {
    size_t frames_in_use = 0, frames_free = 0, frames_free_stuck = 0, chunks = 0, host_page = 0, released_host_pages = 0;
};
void pool_stats(PoolStats& out);

// VM tags on our own anonymous host mappings (mmap fd = VM_MAKE_TAG(t)), so a region walk (host/memstat.cpp) tells
// guest memory apart from the rest of the footprint. 240+ = VM_MEMORY_APPLICATION_SPECIFIC_1...
constexpr unsigned kTagGuestPool = 240;     // soft-table frame pool chunks
constexpr unsigned kTagGuestTables = 241;   // per-task page and prot tables
constexpr unsigned kTagGuestShared = 242;   // shared anonymous regions, fork copies

}  // namespace mem
