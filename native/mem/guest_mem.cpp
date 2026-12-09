#ifndef IOSUSER_SOFTMEM
#include "mem/guest_mem.h"

#include <mach/mach.h>
#include <mach/mach_vm.h>
#include <sys/mman.h>
#include <unistd.h>

#include <cstdio>
#include <cstdlib>
#include <cerrno>
#include <algorithm>

namespace mem {

static constexpr uint64_t kSpace = 1ull << 32;
static bool remap(uint8_t* dst, const uint8_t* src, uint64_t len, bool copy);

GuestMem::GuestMem() : prot_(1u << 20, 0) {
    host_page_ = (size_t)getpagesize();
    void* p = mmap(nullptr, kSpace, PROT_NONE, MAP_PRIVATE | MAP_ANON, -1, 0);
    if (p == MAP_FAILED) { perror("mmap 4GB reservation"); abort(); }
    base_ = (uint8_t*)p;
    // Software page table for dynarmic page-table mode: one 8-byte entry per guest page, lazily
    // committed. Entry = base_ for a mapped page (absolute offset: host = entry + guest address), 0 if not.
    void* t = mmap(nullptr, (size_t)8 << 20, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
    if (t == MAP_FAILED) { perror("mmap page table"); abort(); }
    pt_ = (uint8_t**)t;
}

GuestMem::~GuestMem() { munmap(base_, kSpace); munmap(pt_, (size_t)8 << 20); }

void GuestMem::setp(uint32_t a, uint8_t v) {
    prot_[a >> 12] = v;
    uint8_t* e = (v & Mapped) ? base_ : nullptr;
    if (pt_[a >> 12] != e) pt_[a >> 12] = e;
}

// Rebuild the page table from prot_ (after a bulk copy of prot_).
void GuestMem::rebuild_pt() {
    for (uint32_t i = 0; i < (1u << 20); i++) {
        uint8_t* e = (prot_[i] & Mapped) ? base_ : nullptr;
        if (pt_[i] != e) pt_[i] = e;
    }
}

// Make the host pages covering [addr, addr+len) RW if any guest page in them is mapped,
// PROT_NONE (and zeroed) otherwise.
void GuestMem::host_sync(uint32_t addr, uint32_t len) {
    uint64_t hp = host_page_;
    uint64_t start = addr & ~(hp - 1);
    uint64_t end = ((uint64_t)addr + len + hp - 1) & ~(hp - 1);
    // One host call per run of like pages (a 10 MB munmap was 640 mmap calls).
    uint64_t run = start;
    bool run_any = false;
    for (uint64_t h = start; h <= end; h += hp) {
        bool any = false;
        if (h < end)
            for (uint64_t g = h; g < h + hp; g += kPageSize) any |= (prot_[g >> 12] & Mapped) != 0;
        if (h > run && (h == end || any != run_any)) {
            if (run_any)
                mprotect(base_ + run, h - run, PROT_READ | PROT_WRITE);
            else  // Fresh zero pages, no access, so fastmem faults into the callbacks.
                mmap(base_ + run, h - run, PROT_NONE, MAP_PRIVATE | MAP_ANON | MAP_FIXED, -1, 0);
            run = h;
        }
        run_any = any;
    }
}

static uint32_t watch_addr() { static const uint32_t w = getenv("IOSUSER_WATCH") ? (uint32_t)strtoul(getenv("IOSUSER_WATCH"), nullptr, 16) : 0; return w; }
static void watch_note(const char* what, uint32_t addr, uint32_t len) {   // debug: IOSUSER_WATCH=<hex guest page>
    uint32_t w = watch_addr();
    if (w && w >= (addr & ~0xfffu) && (uint64_t)w < (uint64_t)addr + len) fprintf(stderr, "[watch] %s [0x%x, +0x%x) covers 0x%x tag %llx\n", what, addr, len, w, (unsigned long long)(GuestMem::tag_hook ? GuestMem::tag_hook() : 0));
}

bool GuestMem::map(uint32_t addr, uint32_t len, uint8_t prot) {
    std::lock_guard<std::recursive_mutex> g(mu);
    watch_note("map", addr, len);
    if (len == 0) return true;
    unshare(addr, len);
    uint64_t end = ((uint64_t)addr + len + kPageMask) & ~(uint64_t)kPageMask;
    addr &= ~kPageMask;
    if (end > kSpace) return false;
    for (uint64_t a = addr; a < end; a += kPageSize) {
        if (prot_[a >> 12] & Mapped) zero_page(a);  // remap = fresh zeros
        setp(a, Mapped | (prot & 7));
    }
    drop_exported(addr, end);
    host_sync(addr, (uint32_t)(end - addr));
    return true;
}

void GuestMem::note_exported(uint32_t addr, uint32_t len) {
    std::lock_guard<std::recursive_mutex> g(mu);
    if (!len) return;
    for (auto& x : exported_)
        if (x.addr == addr && x.len == len) return;
    exported_.push_back({addr, len});
}

void GuestMem::drop_exported(uint64_t s, uint64_t e) {
    if (exported_.empty()) return;
    std::vector<Shared> keep;
    for (auto& x : exported_) {
        uint64_t xs = x.addr, xe = xs + x.len;
        if (xe <= s || xs >= e) { keep.push_back(x); continue; }
        if (xs < s) keep.push_back({(uint32_t)xs, (uint32_t)(s - xs)});
        if (xe > e) keep.push_back({(uint32_t)e, (uint32_t)(xe - e)});
    }
    exported_.swap(keep);
}

// Zero one mapped 4K guest page in place. If it is part of an exported range, its host page is
// first replaced by a private copy (same contents), so the alias (memory entry, shared remap in
// another task) keeps the data, as xnu would. PURPLISH_ENTRY_DETACH=0 (Mac: IOSUSER_ENTRY_DETACH=0)
// zeroes through the alias as before; IOSUSER_MEMENTRY_TRACE=1 logs each detach.
void GuestMem::zero_page(uint64_t a) {
    static const bool detach = [] {
        const char* e = getenv("PURPLISH_ENTRY_DETACH");
        if (!e) e = getenv("IOSUSER_ENTRY_DETACH");
        return !e || atoi(e) != 0;
    }();
    static const bool trace = getenv("IOSUSER_MEMENTRY_TRACE") != nullptr;
    if (!exported_.empty()) {
        for (auto& x : exported_) {
            if (a < x.addr || a >= (uint64_t)x.addr + x.len) continue;
            const uint64_t hp = host_page_, h = a & ~(hp - 1);
            if (trace) fprintf(stderr, "[mem] zero exported page 0x%llx (range 0x%x +0x%x)%s\n", (unsigned long long)a, x.addr, x.len, detach ? ": detach host page" : "");
            if (detach) {
                // The copy is built aside and swapped in with one remap, so other guest threads read
                // either the old page or the full copy. A store to another 4K page of this host page
                // between the memcpy and the remap is lost (window: one 16K memcpy).
                void* tmp = mmap(nullptr, hp, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
                if (tmp != MAP_FAILED) {
                    memcpy(tmp, base_ + h, hp);
                    remap(base_ + h, (const uint8_t*)tmp, hp, false);
                    munmap(tmp, hp);
                } else {
                    perror("[mem] detach exported page");
                }
                drop_exported(h, h + hp);   // the whole host page is private now
            }
            break;
        }
    }
    memset(base_ + a, 0, kPageSize);
}

std::function<uint64_t()> GuestMem::tag_hook;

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
    watch_note("unmap", addr, len);
    unmaps_[unmap_n_++ % 128] = UnmapRec{addr, len, tag_hook ? tag_hook() : 0};
    unshare(addr, len);
    uint64_t end = ((uint64_t)addr + len + kPageMask) & ~(uint64_t)kPageMask;
    addr &= ~kPageMask;
    if (end > kSpace) end = kSpace;
    // Host pages wholly inside the range get fresh zero pages from host_sync: only guest pages
    // sharing a host page with memory outside the range are zeroed by hand. (Zeroing them all
    // touched every untouched page: liblaunch maps and unmaps a 10 MB buffer per message.)
    uint64_t hp = host_page_;
    uint64_t full_lo = (addr + hp - 1) & ~(hp - 1), full_hi = end & ~(hp - 1);
    for (uint64_t a = addr; a < end; a += kPageSize) {
        if ((prot_[a >> 12] & Mapped) && (a < full_lo || a >= full_hi)) zero_page(a);
        setp(a, 0);
    }
    drop_exported(addr, end);   // whole host pages get fresh pages below; the alias keeps the old ones
    host_sync(addr, (uint32_t)(end - addr));
}

void GuestMem::protect(uint32_t addr, uint32_t len, uint8_t prot) {
    std::lock_guard<std::recursive_mutex> g(mu);
    uint64_t end = ((uint64_t)addr + len + kPageMask) & ~(uint64_t)kPageMask;
    for (uint64_t a = addr & ~kPageMask; a < end && a < kSpace; a += kPageSize)
        if (prot_[a >> 12] & Mapped) setp(a, Mapped | (prot & 7));
}

// Break host sharing for the host pages covering [addr, addr+len): they get fresh private
// anonymous pages (the caller is about to remap or unmap them). Shared regions are split.
void GuestMem::unshare(uint32_t addr, uint32_t len) {
    if (shared_.empty()) return;
    uint64_t hp = host_page_;
    uint64_t s = addr & ~(hp - 1), e = ((uint64_t)addr + len + hp - 1) & ~(hp - 1);
    std::vector<Shared> keep;
    for (auto& r : shared_) {
        uint64_t rs = r.addr, re = (uint64_t)r.addr + r.len;
        if (re <= s || rs >= e) { keep.push_back(r); continue; }
        uint64_t os = std::max(rs, s), oe = std::min(re, e);
        mmap(base_ + os, oe - os, PROT_NONE, MAP_PRIVATE | MAP_ANON | MAP_FIXED, -1, 0);
        if (rs < os) keep.push_back({(uint32_t)rs, (uint32_t)(os - rs)});
        if (oe < re) keep.push_back({(uint32_t)oe, (uint32_t)(re - oe)});
        // Pages of other guest mappings in the same host page keep their protection via host_sync.
        host_sync((uint32_t)os, (uint32_t)(oe - os));
    }
    shared_ = keep;
}

static bool remap(uint8_t* dst, const uint8_t* src, uint64_t len, bool copy) {
    mach_vm_address_t d = (mach_vm_address_t)dst;
    vm_prot_t cur, max;
    kern_return_t kr = mach_vm_remap(mach_task_self(), &d, len, 0, VM_FLAGS_FIXED | VM_FLAGS_OVERWRITE, mach_task_self(),
                                     (mach_vm_address_t)src, copy, &cur, &max, VM_INHERIT_NONE);
    if (kr != KERN_SUCCESS) fprintf(stderr, "[mem] mach_vm_remap(%p <- %p, 0x%llx, copy %d) failed: %d\n", dst, src, (unsigned long long)len, copy, kr);
    return kr == KERN_SUCCESS;
}

void GuestMem::cow_copy_from(const GuestMem& src, uint32_t addr, uint32_t len) {
    std::lock_guard<std::recursive_mutex> g(mu);
    std::lock_guard<std::recursive_mutex> g2(src.mu);
    uint64_t hp = host_page_;
    uint64_t end = (uint64_t)addr + len;
    uint64_t hs = ((uint64_t)addr + hp - 1) & ~(hp - 1), he = end & ~(hp - 1);
    unshare(addr, len);
    for (uint64_t a = addr & ~(uint64_t)kPageMask; a < end; a += kPageSize) setp(a, src.prot_[a >> 12]);
    if (hs < he) remap(base_ + hs, src.base_ + hs, he - hs, true);
    // Partial host pages at the edges.
    auto partial = [&](uint64_t s, uint64_t e) {
        if (s >= e) return;
        host_sync((uint32_t)s, (uint32_t)(e - s));
        for (uint64_t a = s; a < e; a += kPageSize)
            if (prot_[a >> 12] & Mapped) memcpy(base_ + a, src.base_ + a, kPageSize);
    };
    if (hs >= he) { partial(addr & ~(uint64_t)kPageMask, end); return; }
    partial(addr & ~(uint64_t)kPageMask, hs);
    partial(he, end);
}

void GuestMem::fork_from(const GuestMem& parent) {
    std::lock_guard<std::recursive_mutex> g(mu);
    std::lock_guard<std::recursive_mutex> g2(parent.mu);
    prot_ = parent.prot_;
    is64 = parent.is64;
    rebuild_pt();
    // Whole reservation in one COW remap; untouched PROT_NONE areas come along as they are.
    remap(base_, parent.base_, kSpace, true);
    for (auto& r : parent.shared_) remap(base_ + r.addr, parent.base_ + r.addr, r.len, false);
    shared_ = parent.shared_;
}

void GuestMem::clear() {
    std::lock_guard<std::recursive_mutex> g(mu);
    shared_.clear();
    exported_.clear();
    std::fill(prot_.begin(), prot_.end(), 0);
    rebuild_pt();
    mmap(base_, kSpace, PROT_NONE, MAP_PRIVATE | MAP_ANON | MAP_FIXED, -1, 0);
}

bool GuestMem::map_shared_file(uint32_t addr, uint32_t len, uint8_t prot, int hostfd, int64_t off) {
    std::lock_guard<std::recursive_mutex> g(mu);
    uint64_t hp = host_page_;
    if ((addr & (hp - 1)) || (off & (int64_t)(hp - 1))) return false;
    uint64_t hlen = ((uint64_t)len + hp - 1) & ~(hp - 1);
    unshare(addr, (uint32_t)hlen);
    void* p = mmap(base_ + addr, hlen, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_FIXED, hostfd, off);
    if (p == MAP_FAILED && errno == EACCES)   // read-only fd: guest writes will fault, as on the device
        p = mmap(base_ + addr, hlen, PROT_READ, MAP_SHARED | MAP_FIXED, hostfd, off);
    if (p == MAP_FAILED) { perror("[mem] mmap MAP_SHARED"); host_sync(addr, (uint32_t)hlen); return false; }
    for (uint64_t a = addr; a < addr + hlen; a += kPageSize) setp(a, Mapped | (prot & 7));
    shared_.push_back({addr, (uint32_t)hlen});
    return true;
}

bool GuestMem::map_private_file(uint32_t addr, uint32_t len, uint8_t prot, int hostfd, int64_t off) {
    std::lock_guard<std::recursive_mutex> g(mu);
    uint64_t hp = host_page_;
    if ((addr & (hp - 1)) || (off & (int64_t)(hp - 1)) || !len) return false;
    uint64_t hlen = ((uint64_t)len + hp - 1) & ~(hp - 1);
    if ((uint64_t)addr + hlen > kSpace) return false;
    unshare(addr, (uint32_t)hlen);
    // The host page stays RW; guest protection lives in prot_. The fd may be read-only: MAP_PRIVATE allows PROT_WRITE.
    void* p = mmap(base_ + addr, hlen, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_FIXED, hostfd, off);
    if (p == MAP_FAILED) { perror("[mem] mmap MAP_PRIVATE"); host_sync(addr, (uint32_t)hlen); return false; }
    uint64_t end = ((uint64_t)addr + len + kPageMask) & ~(uint64_t)kPageMask;
    for (uint64_t a = addr; a < end; a += kPageSize) setp(a, Mapped | (prot & 7));
    return true;
}

bool GuestMem::map_shared_anon(uint32_t addr, uint32_t len, uint8_t prot) {
    std::lock_guard<std::recursive_mutex> g(mu);
    uint64_t hp = host_page_;
    if (addr & (hp - 1)) return false;
    uint64_t hlen = ((uint64_t)len + hp - 1) & ~(hp - 1);
    unshare(addr, (uint32_t)hlen);
    void* p = mmap(base_ + addr, hlen, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANON | MAP_FIXED, -1, 0);
    if (p == MAP_FAILED) { host_sync(addr, (uint32_t)hlen); return false; }
    for (uint64_t a = addr; a < addr + hlen; a += kPageSize) setp(a, Mapped | (prot & 7));
    shared_.push_back({addr, (uint32_t)hlen});
    return true;
}

uint32_t GuestMem::map_shared(void* host_ptr, uint32_t size, uint8_t prot, uint32_t from) {
    std::lock_guard<std::recursive_mutex> g(mu);
    uint64_t hp = host_page_;
    if (!host_ptr || ((uintptr_t)host_ptr & (hp - 1)) || !size) return 0;
    uint64_t hlen = ((uint64_t)size + hp - 1) & ~(hp - 1);
    uint32_t addr = find_free_aligned((uint32_t)hlen, from);
    if (!addr) return 0;
    mach_vm_address_t d = (mach_vm_address_t)(base_ + addr);
    vm_prot_t cur, max;
    kern_return_t kr = mach_vm_remap(mach_task_self(), &d, hlen, 0, VM_FLAGS_FIXED | VM_FLAGS_OVERWRITE, mach_task_self(),
                                     (mach_vm_address_t)host_ptr, FALSE, &cur, &max, VM_INHERIT_NONE);
    if (kr != KERN_SUCCESS) {
        fprintf(stderr, "[mem] map_shared(%p, 0x%llx) failed: %d\n", host_ptr, (unsigned long long)hlen, kr);
        return 0;
    }
    for (uint64_t a = addr; a < addr + hlen; a += kPageSize) setp(a, Mapped | (prot & 7));
    shared_.push_back({addr, (uint32_t)hlen});
    host_sync(addr, (uint32_t)hlen);
    return addr;
}

void GuestMem::unmap_shared(uint32_t addr, uint32_t size) { unmap(addr, size); }

uint32_t GuestMem::find_free_aligned(uint32_t len, uint32_t from) const {
    std::lock_guard<std::recursive_mutex> g(mu);
    if (is64 && from < kLow64) from = kLow64;
    uint64_t hp = host_page_;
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
    if (end > kSpace) return false;
    for (uint64_t a = addr & ~kPageMask; a < end; a += kPageSize)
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
        if (!is_mapped(cur)) return false;
        size_t chunk = std::min<size_t>(n - i, kPageSize - (cur & kPageMask));
        memcpy((uint8_t*)dst + i, base_ + cur, chunk);
        i += chunk;
    }
    return true;
}

bool GuestMem::write(uint32_t a, const void* src, size_t n) {
    for (size_t i = 0; i < n;) {
        uint32_t cur = a + (uint32_t)i;
        if (!is_mapped(cur)) return false;
        size_t chunk = std::min<size_t>(n - i, kPageSize - (cur & kPageMask));
        memcpy(base_ + cur, (const uint8_t*)src + i, chunk);
        i += chunk;
    }
    return true;
}

std::string GuestMem::read_cstr(uint32_t a, size_t max) const {
    std::string s;
    for (size_t i = 0; i < max; i++) {
        if (!is_mapped(a + (uint32_t)i)) break;
        char c = (char)base_[(uint32_t)(a + i)];
        if (!c) break;
        s.push_back(c);
    }
    return s;
}

void pool_stats(PoolStats& out) { out = PoolStats{}; }

}  // namespace mem
#endif
