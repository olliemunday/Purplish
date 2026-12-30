// Host memory breakdown for the app's log: what the process footprint is made of.
//
// ios_user_mem_line (every few seconds, cheap): guest frames (soft pool), JIT code, host malloc, graphics ledger and
// the rest, from TASK_VM_INFO + malloc_zone_statistics + the pool counters.
// ios_user_mem_tags (every minute or so, a region walk): dirty + compressed bytes per VM tag. Our own anonymous
// mappings carry VM_MAKE_TAG(240..) (mem/guest_mem.h kTag*), so they are told apart from untagged memory.
#ifdef __APPLE__
#include "mem/guest_mem.h"

#include <mach/mach.h>
#include <malloc/malloc.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <TargetConditionals.h>
#if TARGET_OS_IPHONE
#include <os/proc.h>
#endif

#include <algorithm>
#include <map>
#include <set>
#include <string>
#include <vector>

#ifdef OAKNUT_DUAL_MAP
extern "C" bool purplish_jit_pool_mem(size_t* live, size_t* resident, size_t* size);   // cpu/dual_map.cpp
#endif

namespace {
constexpr double kMB = 1048576.0;

const char* tag_name(unsigned t) {
    switch (t) {
    case 0: return "untagged";
    case 1: case 2: case 3: case 4: case 6: case 7: case 8: case 9: case 11: case 12: case 13: return "malloc";
    case 20: return "mach_msg";
    case 21: return "iokit";
    case 30: return "stack";
    case 33: return "dylib";
    case 35: return "pmap";
    case 51: return "layerkit";
    case 52: return "cgimage";
    case 60: case 61: return "dyld";
    case 66: return "glsl";
    case 74: return "dispatch";
    case 82: case 83: return "swift";
    case 86: return "scenekit";
    case 88: return "iosurface";
    case 90: return "audio";
    case 100: return "ioaccel";
    case mem::kTagGuestPool: return "guest-frames";
    case mem::kTagGuestTables: return "guest-tables";
    case mem::kTagGuestShared: return "guest-shared";
    default: return nullptr;
    }
}
}  // namespace

// Host headroom for the guest jetsam (kern/proc.cpp memstatus): free address space (max - min - virtual_size; only
// where the range is a real limit, i.e. iOS: macOS's 128 TB gives -1) and memory iOS still lets the app use
// (os_proc_available_memory, iOS only; -1 elsewhere). Test fakes: IOSUSER_FAKE_VA_FREE_MB=<n> = free VA at the first
// call less what the process maps after; IOSUSER_JIT_BUDGET_MB=<n> = n less phys_footprint (as the JIT governor).
extern "C" void ios_user_host_headroom(long* va_free_mb, long* ram_avail_mb) {
    *va_free_mb = *ram_avail_mb = -1;
    task_vm_info_data_t i{};
    mach_msg_type_number_t n = TASK_VM_INFO_COUNT;
    if (task_info(mach_task_self(), TASK_VM_INFO, (task_info_t)&i, &n) != KERN_SUCCESS) return;
    static const char* fake_va = getenv("IOSUSER_FAKE_VA_FREE_MB");
    if (fake_va) {
        static const uint64_t vs0 = i.virtual_size;
        *va_free_mb = atol(fake_va) - (long)(((int64_t)i.virtual_size - (int64_t)vs0) >> 20);
    } else if (i.max_address > i.min_address && i.max_address - i.min_address < (1ull << 42)) {
        const uint64_t range = i.max_address - i.min_address;
        *va_free_mb = (long)((range - std::min<uint64_t>(i.virtual_size, range)) >> 20);
    }
    static const char* fake_ram = getenv("IOSUSER_JIT_BUDGET_MB");
    if (fake_ram) *ram_avail_mb = std::max(atol(fake_ram) - (long)(i.phys_footprint >> 20), 0L);
#if TARGET_OS_IPHONE
    else *ram_avail_mb = (long)(os_proc_available_memory() >> 20);
#endif
}

// Host graphics memory (GL textures, IOSurfaces, the window's own drawables): the phys_footprint graphics ledger.
// The guest memorystatus counts it as guest RAM, as GPU memory is on a device. 0 where the ledger is missing.
extern "C" uint64_t ios_user_gfx_bytes() {
    task_vm_info_data_t vi{};
    mach_msg_type_number_t cnt = TASK_VM_INFO_COUNT;
    if (task_info(mach_task_self(), TASK_VM_INFO, (task_info_t)&vi, &cnt) != KERN_SUCCESS || cnt < TASK_VM_INFO_REV6_COUNT) return 0;
    return vi.ledger_tag_graphics_footprint + vi.ledger_tag_graphics_footprint_compressed;
}

extern "C" void ios_user_mem_line(char* buf, size_t n) {
    task_vm_info_data_t vi{};
    mach_msg_type_number_t cnt = TASK_VM_INFO_COUNT;
    if (task_info(mach_task_self(), TASK_VM_INFO, (task_info_t)&vi, &cnt) != KERN_SUCCESS) { snprintf(buf, n, "mem: ?"); return; }
    const double fp = vi.phys_footprint / kMB;
    // Graphics ledger (IOSurface / GPU memory charged to us), when this kernel reports it.
    double gfx = 0;
    if (cnt >= TASK_VM_INFO_REV6_COUNT) gfx = (vi.ledger_tag_graphics_footprint + vi.ledger_tag_graphics_footprint_compressed) / kMB;
    malloc_statistics_t ms{};
    malloc_zone_statistics(nullptr, &ms);
    const double heap = ms.size_in_use / kMB;
    mem::PoolStats p;
    mem::pool_stats(p);
    // Guest frames held by the pool: in use, plus free frames whose host page was not given back.
    const double guest = p.frames_in_use * 4096 / kMB;
    const double kept = (p.frames_free * 4096.0 - (double)p.released_host_pages * p.host_page) / kMB;
    double jit = 0;
#ifdef OAKNUT_DUAL_MAP
    size_t live = 0, res = 0, sz = 0;
    if (purplish_jit_pool_mem(&live, &res, &sz)) jit = res / kMB;
#endif
    const double known = guest + std::max(0.0, kept) + jit + heap + gfx;
    snprintf(buf, n,
             "mem: guest %.0f MB (+%.0f free kept), jit %.0f, malloc %.0f, gfx %.0f, other %.0f MB of %.0f "
             "(internal %.0f, compressed %.0f, reusable %.0f)",
             guest, std::max(0.0, kept), jit, heap, gfx, fp - known, fp, vi.internal / kMB, vi.compressed / kMB,
             vi.reusable / kMB);
}

extern "C" void ios_user_mem_tags(char* buf, size_t n) {
    std::map<std::string, uint64_t> by_name;   // dirty + swapped bytes of anonymous memory
    std::set<uint32_t> seen;                   // VM objects already counted (dual-mapped JIT code: RX + RW alias)
    vm_address_t addr = 0;   // vm_region_recurse_64: the iOS SDK has no mach_vm.h
    natural_t depth = 0;
    const uint64_t pg = vm_kernel_page_size;
    for (;;) {
        vm_size_t size = 0;
        vm_region_submap_info_data_64_t info{};
        mach_msg_type_number_t c = VM_REGION_SUBMAP_INFO_COUNT_64;
        if (vm_region_recurse_64(mach_task_self(), &addr, &size, &depth, (vm_region_recurse_info_t)&info, &c) != KERN_SUCCESS)
            break;
        if (info.is_submap) { depth++; continue; }
        addr += size;
        // File-backed pages (shared cache, mapped files) are clean or the file's: not footprint.
        if (info.external_pager || info.share_mode == SM_EMPTY) continue;
        if (info.object_id && !seen.insert(info.object_id).second) continue;
        char tmp[16];
        const char* nm = tag_name(info.user_tag);
        if (!nm) { snprintf(tmp, sizeof tmp, "tag%u", info.user_tag); nm = tmp; }
        by_name[nm] += ((uint64_t)info.pages_dirtied + info.pages_swapped_out) * pg;
    }
    std::vector<std::pair<uint64_t, std::string>> v;
    for (auto& [nm, b] : by_name) if (b >= (1u << 20)) v.push_back({b, nm});
    std::sort(v.rbegin(), v.rend());
    size_t o = snprintf(buf, n, "mem tags (dirty+compressed):");
    for (size_t i = 0; i < v.size() && i < 10 && o < n; i++)
        o += snprintf(buf + o, n - o, " %s %.0f", v[i].second.c_str(), v[i].first / kMB);
    if (o < n) snprintf(buf + o, n - o, " MB");
}
#else   // Linux and Android: the same hooks from plat/meminfo.h, the allocator and /proc/self/smaps
#include <malloc.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <algorithm>
#include <map>
#include <string>
#include <vector>

#include "mem/guest_mem.h"
#include "plat/meminfo.h"

#ifdef OAKNUT_DUAL_MAP
extern "C" bool purplish_jit_pool_mem(size_t* live, size_t* resident, size_t* size);   // cpu/dual_map.cpp
#endif

namespace {
constexpr double kMB = 1048576.0;

double heap_bytes() {
#ifdef __GLIBC__
    const struct mallinfo2 m = mallinfo2();
    return (double)m.uordblks + (double)m.hblkhd;
#else
    const struct mallinfo m = mallinfo();   // bionic: size_t fields, large blocks in hblkhd
    return (double)(size_t)m.uordblks + (double)(size_t)m.hblkhd;
#endif
}
}  // namespace

// As on Apple, but: the address space figure is only given where it is a real limit (39-bit VA, as on many
// Android kernels, or RLIMIT_AS); available memory is MemAvailable / cgroup / budget (plat/meminfo.h).
extern "C" void ios_user_host_headroom(long* va_free_mb, long* ram_avail_mb) {
    *va_free_mb = *ram_avail_mb = -1;
    plat::MemInfo m;
    if (!plat::mem_info(&m)) return;
    static const char* fake_va = getenv("IOSUSER_FAKE_VA_FREE_MB");
    if (fake_va) {
        static const uint64_t vs0 = m.virtual_size;
        *va_free_mb = atol(fake_va) - (long)(((int64_t)m.virtual_size - (int64_t)vs0) >> 20);
    } else if (m.va_free >= 0 && m.va_free < (int64_t)(1ull << 42)) {
        *va_free_mb = (long)(m.va_free >> 20);
    }
    static const char* fake_ram = getenv("IOSUSER_JIT_BUDGET_MB");
    if (fake_ram) *ram_avail_mb = atol(fake_ram) - (long)(m.footprint >> 20);
    else if (m.ram_available >= 0) *ram_avail_mb = (long)(m.ram_available >> 20);
}

extern "C" uint64_t ios_user_gfx_bytes() { return 0; }   // no per-process graphics ledger

extern "C" void ios_user_mem_line(char* buf, size_t n) {
    plat::MemInfo m;
    if (!plat::mem_info(&m)) { snprintf(buf, n, "mem: ?"); return; }
    const double fp = m.footprint / kMB, heap = heap_bytes() / kMB;
    mem::PoolStats p;
    mem::pool_stats(p);
    const double guest = p.frames_in_use * 4096 / kMB;
    const double kept = (p.frames_free * 4096.0 - (double)p.released_host_pages * p.host_page) / kMB;
    double jit = 0;
#ifdef OAKNUT_DUAL_MAP
    size_t live = 0, res = 0, sz = 0;
    if (purplish_jit_pool_mem(&live, &res, &sz)) jit = res / kMB;
#endif
    const double known = guest + std::max(0.0, kept) + jit + heap;
    snprintf(buf, n, "mem: guest %.0f MB (+%.0f free kept), jit %.0f, malloc %.0f, other %.0f MB of %.0f (mapped %.0f, available %.0f)",
             guest, std::max(0.0, kept), jit, heap, fp - known, fp, m.virtual_size / kMB,
             m.ram_available < 0 ? -1.0 : m.ram_available / kMB);
}

// Dirty + swapped memory by mapping name (anonymous ones may be named "[anon:...]"), files left out.
extern "C" void ios_user_mem_tags(char* buf, size_t n) {
    std::map<std::string, uint64_t> by_name;
    if (FILE* f = fopen("/proc/self/smaps", "re")) {
        char line[512];
        std::string name;
        uint64_t pss_dirty = 0, dirty = 0, swap = 0;
        bool have_pss_dirty = false, skip = true;
        auto flush = [&] {
            if (!skip) by_name[name] += ((have_pss_dirty ? pss_dirty : dirty) + swap) << 10;
            pss_dirty = dirty = swap = 0;
            have_pss_dirty = false;
        };
        while (fgets(line, sizeof line, f)) {
            unsigned long long lo, hi, v;
            int at = 0;
            char perms[8];
            if (sscanf(line, "%llx-%llx %7s %*s %*s %*s %n", &lo, &hi, perms, &at) == 3 && at) {
                flush();
                name = line + at;
                while (!name.empty() && name.back() == '\n') name.pop_back();
                if (name.empty()) name = "anon";
                // Files are the file's, not ours; a memfd (the JIT pool) is ours.
                skip = name[0] == '/' && name.compare(0, 7, "/memfd:") != 0;
                if (!name.compare(0, 7, "/memfd:")) name = name.substr(7, name.find(" (deleted)") - 7);
            } else if (sscanf(line, "Pss_Dirty: %llu", &v) == 1) {
                pss_dirty = v;
                have_pss_dirty = true;
            } else if (sscanf(line, "Private_Dirty: %llu", &v) == 1 || sscanf(line, "Shared_Dirty: %llu", &v) == 1) {
                dirty += v;
            } else if (sscanf(line, "SwapPss: %llu", &v) == 1) {
                swap = v;
            }
        }
        flush();
        fclose(f);
    }
    std::vector<std::pair<uint64_t, std::string>> v;
    for (auto& [nm, b] : by_name) if (b >= (1u << 20)) v.push_back({b, nm});
    std::sort(v.rbegin(), v.rend());
    size_t o = snprintf(buf, n, "mem tags (dirty+swapped):");
    for (size_t i = 0; i < v.size() && i < 10 && o < n; i++)
        o += snprintf(buf + o, n - o, " %s %.0f", v[i].second.c_str(), v[i].first / kMB);
    if (o < n) snprintf(buf + o, n - o, " MB");
}
#endif
