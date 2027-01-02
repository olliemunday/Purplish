// Persistent JIT block cache for A64 and A32 guests: dynarmic hooks in external-sources/dynarmic
// src/dynarmic/backend/arm64/pcache.h (in the olliemunday/dynarmic fork).
// A32 blocks only come from page-table mode (the phone, or IOSUSER_PT=1 on the Mac): fastmem blocks carry patch
// sites with host addresses and are never recorded.
//
// One file per iOS package (IOSUSER_JIT_PCACHE=<path>). With no valid file, the boot records: every block
// the shared-cache/dyld space or a system task's space emits (apps under /Applications and /var excluded) is
// appended to <path>.tmp, once per (descriptor, guest code hash); after IOSUSER_JIT_PCACHE_RECORD_S seconds
// (default 600) or at exit the file gets its sorted index and is renamed to <path>. With a valid file
// (same format and host build: LC_UUID of this image), a block missing from a code space is looked up there
// first and, if the guest code it was made from hashes the same, copied in and linked instead of translated.
// IOSUSER_JIT_PCACHE_VERIFY=1 (with a valid file): translate as usual and compare each block with its cached
// copy (relocation and link sites masked); counts and the first mismatches go to stderr.
//
// Layout: Header (64 bytes) | records (8-aligned) | index (sorted {desc, offset}). A file without an index
// (index_off 0: recording was cut short) is not valid.

#include "cpu/jit_pcache.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_set>
#include <vector>

#include <dlfcn.h>
#include <fcntl.h>
#ifdef __APPLE__
#include <mach-o/loader.h>
#else
#include <link.h>
#endif
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

#include "dynarmic/backend/arm64/pcache.h"

namespace cpu {
namespace {

constexpr char kMagic[8] = {'P', 'U', 'R', 'P', 'J', 'P', 'C', '1'};
constexpr uint32_t kVersion = 1;

struct Header {
    char magic[8];
    uint32_t version;
    uint32_t flags;
    uint8_t uuid[16];   // host build
    uint64_t index_off;  // 0 = unfinished
    uint64_t n_index;
    uint64_t records;
    uint64_t pad;
};
static_assert(sizeof(Header) == 64);

struct Rec {
    uint32_t total;  // whole record, 8-aligned
    uint32_t code_size;
    uint64_t desc;
    uint64_t end_desc;
    uint64_t guest_hash;
    uint32_t align;
    uint32_t n_relocs;
    uint32_t n_links;
    uint32_t pad;
    // code (padded to 8), relocs, links
};
static_assert(sizeof(Rec) == 48);

struct Idx {
    uint64_t desc;
    uint64_t off;
};

bool g_uuid_ok = false;
uint8_t g_uuid[16];

#ifdef __APPLE__
void host_uuid() {
    Dl_info di{};
    if (!dladdr(reinterpret_cast<const void*>(&host_uuid), &di) || !di.dli_fbase) return;
    auto* mh = static_cast<const mach_header_64*>(di.dli_fbase);
    auto* lc = reinterpret_cast<const load_command*>(mh + 1);
    for (uint32_t i = 0; i < mh->ncmds; ++i) {
        if (lc->cmd == LC_UUID) {
            memcpy(g_uuid, reinterpret_cast<const uuid_command*>(lc)->uuid, 16);
            g_uuid_ok = true;
            return;
        }
        lc = reinterpret_cast<const load_command*>(reinterpret_cast<const char*>(lc) + lc->cmdsize);
    }
}
#elif defined(_WIN32)
void host_uuid() {}   // the cache holds arm64 code: off
#else
// The ELF build-id of the module holding this code (--build-id). None: g_uuid_ok stays false and the cache stays off.
void host_uuid() {
    dl_iterate_phdr([](dl_phdr_info* info, size_t, void*) -> int {
        const auto self = reinterpret_cast<uintptr_t>(&host_uuid);
        bool mine = false;
        for (int i = 0; i < info->dlpi_phnum && !mine; i++) {
            const auto& h = info->dlpi_phdr[i];
            mine = h.p_type == PT_LOAD && self >= info->dlpi_addr + h.p_vaddr && self < info->dlpi_addr + h.p_vaddr + h.p_memsz;
        }
        if (!mine) return 0;
        for (int i = 0; i < info->dlpi_phnum; i++) {
            const auto& h = info->dlpi_phdr[i];
            if (h.p_type != PT_NOTE) continue;
            const auto* p = reinterpret_cast<const uint8_t*>(info->dlpi_addr + h.p_vaddr);
            const auto* end = p + h.p_memsz;
            while (p + sizeof(ElfW(Nhdr)) <= end) {
                const auto* n = reinterpret_cast<const ElfW(Nhdr)*>(p);
                const uint8_t* name = p + sizeof *n;
                const uint8_t* desc = name + ((n->n_namesz + 3) & ~3u);
                if (desc + n->n_descsz > end) break;
                if (n->n_type == NT_GNU_BUILD_ID && n->n_namesz == 4 && !memcmp(name, "GNU", 4) && n->n_descsz >= 16) {
                    memcpy(g_uuid, desc, 16);
                    g_uuid_ok = true;
                    return 1;
                }
                p = desc + ((n->n_descsz + 3) & ~3u);
            }
        }
        return 1;
    }, nullptr);
}
#endif

std::string g_path;
bool (*g_filter)() = nullptr;

// ---- loaded cache ----
const uint8_t* g_map = nullptr;
size_t g_map_len = 0;
const Idx* g_idx = nullptr;
uint64_t g_n_idx = 0;
std::atomic<uint64_t> n_hit{0}, n_miss{0}, n_hash_miss{0};
thread_local DynarmicPcacheBlock t_blk;

const Rec* rec_at(uint64_t off) {
    if (off + sizeof(Rec) > g_map_len) return nullptr;
    auto* r = reinterpret_cast<const Rec*>(g_map + off);
    if (off + r->total > g_map_len) return nullptr;
    return r;
}

void fill(DynarmicPcacheBlock& b, const Rec* r) {
    const uint8_t* p = reinterpret_cast<const uint8_t*>(r + 1);
    const uint32_t code_pad = (r->code_size + 7) & ~7u;
    b.desc = r->desc;
    b.end_desc = r->end_desc;
    b.guest_hash = r->guest_hash;
    b.code = p;
    b.code_size = r->code_size;
    b.align = r->align;
    b.relocs = reinterpret_cast<const DynarmicPcacheReloc*>(p + code_pad);
    b.n_relocs = r->n_relocs;
    b.links = reinterpret_cast<const DynarmicPcacheLink*>(p + code_pad + r->n_relocs * sizeof(DynarmicPcacheReloc));
    b.n_links = r->n_links;
}

// First index entry for desc, or g_n_idx.
uint64_t lower(uint64_t desc) {
    uint64_t lo = 0, hi = g_n_idx;
    while (lo < hi) {
        const uint64_t mid = (lo + hi) / 2;
        if (g_idx[mid].desc < desc) lo = mid + 1; else hi = mid;
    }
    return lo;
}

const Rec* find_rec(uint64_t desc, dynarmic_pcache_hash_fn hash, void* ctx, bool count) {
    uint64_t i = lower(desc);
    if (i >= g_n_idx || g_idx[i].desc != desc) {
        if (count) n_miss.fetch_add(1, std::memory_order_relaxed);
        return nullptr;
    }
    uint64_t last_end = ~0ull, last_h = 0;
    for (; i < g_n_idx && g_idx[i].desc == desc; ++i) {
        const Rec* r = rec_at(g_idx[i].off);
        if (!r) break;
        if (r->end_desc != last_end) { last_end = r->end_desc; last_h = hash(ctx, desc, r->end_desc); }
        if (last_h && last_h == r->guest_hash) {
            if (count) n_hit.fetch_add(1, std::memory_order_relaxed);
            return r;
        }
    }
    if (count) n_hash_miss.fetch_add(1, std::memory_order_relaxed);
    return nullptr;
}

const DynarmicPcacheBlock* find_hook(int, uint64_t desc, dynarmic_pcache_hash_fn hash, void* ctx) {
    const Rec* r = find_rec(desc, hash, ctx, true);
    if (!r) return nullptr;
    fill(t_blk, r);
    return &t_blk;
}

// ---- verify ----
std::atomic<uint64_t> v_same{0}, v_diff{0}, v_absent{0}, v_align{0};
std::mutex v_mu;

void verify_hook(int, const DynarmicPcacheBlock* b) {
    const Rec* r = nullptr;
    {
        uint64_t i = lower(b->desc);
        for (; i < g_n_idx && g_idx[i].desc == b->desc; ++i) {
            const Rec* c = rec_at(g_idx[i].off);
            if (c && c->guest_hash == b->guest_hash && c->end_desc == b->end_desc) { r = c; break; }
        }
    }
    if (!r) { v_absent.fetch_add(1, std::memory_order_relaxed); return; }
    DynarmicPcacheBlock c{};
    fill(c, r);
    if (c.align != b->align) { v_align.fetch_add(1, std::memory_order_relaxed); return; }   // not comparable (installs pad to c.align)
    bool same = c.code_size == b->code_size && c.align == b->align && c.n_relocs == b->n_relocs && c.n_links == b->n_links;
    std::vector<uint8_t> mask;
    if (same) {
        mask.assign(b->code_size, 0);
        auto m = [&](uint32_t off, uint32_t n) { for (uint32_t k = off; k < off + n && k < mask.size(); ++k) mask[k] = 1; };
        for (uint32_t i = 0; i < b->n_relocs; ++i) {
            same &= b->relocs[i].offset == c.relocs[i].offset && b->relocs[i].target == c.relocs[i].target;
            m(b->relocs[i].offset, 4);
        }
        for (uint32_t i = 0; i < b->n_links; ++i) {
            same &= b->links[i].offset == c.links[i].offset && b->links[i].type == c.links[i].type && b->links[i].target == c.links[i].target;
            if (b->links[i].type == 0) m(b->links[i].offset, 4);          // Branch: B / NOP
            else m(b->links[i].offset + 8, 8);                            // MoveToScratch1: the literal
        }
    }
    uint32_t bad = ~0u;
    if (same) {
        for (uint32_t k = 0; k < b->code_size; ++k)
            if (!mask[k] && b->code[k] != c.code[k]) { bad = k; same = false; break; }
    }
    if (same) { v_same.fetch_add(1, std::memory_order_relaxed); return; }
    const uint64_t n = v_diff.fetch_add(1, std::memory_order_relaxed);
    if (n < 20) {
        std::lock_guard<std::mutex> l(v_mu);
        fprintf(stderr, "[pcache] VERIFY MISMATCH desc=%llx size %u/%u align %u/%u relocs %u/%u links %u/%u first diff at +%d",
                (unsigned long long)b->desc, b->code_size, c.code_size, b->align, c.align, b->n_relocs, c.n_relocs, b->n_links, c.n_links,
                bad == ~0u ? -1 : (int)bad);
        if (bad != ~0u) {
            uint32_t w0 = 0, w1 = 0;
            memcpy(&w0, b->code + (bad & ~3u), 4);
            memcpy(&w1, c.code + (bad & ~3u), 4);
            fprintf(stderr, " (%08x vs %08x)", w0, w1);
        }
        fprintf(stderr, "\n");
    }
}

// ---- record ----
std::mutex r_mu;
FILE* r_f = nullptr;
uint64_t r_off = 0;
std::vector<Idx> r_idx;
std::unordered_set<uint64_t> r_seen;
std::atomic<bool> r_on{false};
std::atomic<uint64_t> r_skipped{0};

void record_hook(int, const DynarmicPcacheBlock* b) {
    if (!r_on.load(std::memory_order_relaxed)) return;
    if (g_filter && !g_filter()) { r_skipped.fetch_add(1, std::memory_order_relaxed); return; }
    const uint64_t key = b->desc * 0x9E3779B97F4A7C15ull ^ b->guest_hash ^ (b->end_desc << 1);
    const uint32_t code_pad = (b->code_size + 7) & ~7u;
    const uint32_t total = (uint32_t)(sizeof(Rec) + code_pad + b->n_relocs * sizeof(DynarmicPcacheReloc) + b->n_links * sizeof(DynarmicPcacheLink) + 7) & ~7u;
    std::lock_guard<std::mutex> l(r_mu);
    if (!r_f || !r_seen.insert(key).second) return;
    Rec r{total, b->code_size, b->desc, b->end_desc, b->guest_hash, b->align, b->n_relocs, b->n_links, 0};
    static const uint8_t zeros[8] = {};
    fwrite(&r, sizeof r, 1, r_f);
    fwrite(b->code, 1, b->code_size, r_f);
    fwrite(zeros, 1, code_pad - b->code_size, r_f);
    fwrite(b->relocs, sizeof(DynarmicPcacheReloc), b->n_relocs, r_f);
    fwrite(b->links, sizeof(DynarmicPcacheLink), b->n_links, r_f);
    const uint32_t used = (uint32_t)(sizeof(Rec) + code_pad + b->n_relocs * sizeof(DynarmicPcacheReloc) + b->n_links * sizeof(DynarmicPcacheLink));
    fwrite(zeros, 1, total - used, r_f);
    r_idx.push_back({b->desc, r_off});
    r_off += total;
    static const uint64_t cap = [] { const char* e = getenv("IOSUSER_JIT_PCACHE_MAX_MB"); return (uint64_t)(e ? atol(e) : 768) << 20; }();
    if (r_off > cap) r_on = false;
}

bool load(const std::string& path) {
    int fd = open(path.c_str(), O_RDONLY);
    if (fd < 0) return false;
    struct stat st{};
    if (fstat(fd, &st) != 0 || (size_t)st.st_size < sizeof(Header)) { close(fd); return false; }
    void* p = mmap(nullptr, (size_t)st.st_size, PROT_READ, MAP_PRIVATE, fd, 0);
    close(fd);
    if (p == MAP_FAILED) return false;
    auto* h = static_cast<const Header*>(p);
    const char* why = nullptr;
    if (memcmp(h->magic, kMagic, 8) != 0 || h->version != kVersion) why = "format";
    else if ((!g_uuid_ok || memcmp(h->uuid, g_uuid, 16) != 0) && !getenv("IOSUSER_JIT_PCACHE_ANY_BUILD")) why = "made by another build";   // ANY_BUILD: testing only
    else if (!h->index_off || h->index_off + h->n_index * sizeof(Idx) > (uint64_t)st.st_size) why = "unfinished";
    if (why) {
        fprintf(stderr, "[pcache] %s: ignored (%s)\n", path.c_str(), why);
        munmap(p, (size_t)st.st_size);
        return false;
    }
    g_map = static_cast<const uint8_t*>(p);
    g_map_len = (size_t)st.st_size;
    g_idx = reinterpret_cast<const Idx*>(g_map + h->index_off);
    g_n_idx = h->n_index;
    const uintptr_t skew = (uintptr_t)g_idx % (uintptr_t)getpagesize();   // Linux refuses an unaligned start
    madvise((uint8_t*)const_cast<Idx*>(g_idx) - skew, g_n_idx * sizeof(Idx) + skew, MADV_WILLNEED);
    fprintf(stderr, "[pcache] %s: %llu blocks, %.1f MB\n", path.c_str(), (unsigned long long)g_n_idx, g_map_len / 1048576.0);
    return true;
}

bool g_recording = false;
std::chrono::steady_clock::time_point g_t0;

void status_line() {
    const double t = std::chrono::duration<double>(std::chrono::steady_clock::now() - g_t0).count();
    if (dynarmic_pcache_find)
        fprintf(stderr, "[pcache] %.0f s: installed %llu blocks, %llu not cached, %llu guest code changed\n", t, (unsigned long long)n_hit.load(),
                (unsigned long long)n_miss.load(), (unsigned long long)n_hash_miss.load());
    else if (g_recording && r_on.load())
        fprintf(stderr, "[pcache] %.0f s: recorded %zu blocks, %.1f MB\n", t, r_idx.size(), r_off / 1048576.0);
}

}  // namespace

void jit_pcache_set_filter(bool (*filter)()) { g_filter = filter; }

// A later boot in the same process (iOS restart in the app): goes on as it is if the cache in use is still there and
// wanted, else starts over (no guest code runs between boots, so the hooks and the map can go).
static void reset_state() {
    dynarmic_pcache_find = nullptr;
    dynarmic_pcache_record = nullptr;
    if (g_map) munmap(const_cast<uint8_t*>(g_map), g_map_len);
    g_map = nullptr; g_map_len = 0; g_idx = nullptr; g_n_idx = 0;
    g_recording = false;
    g_path.clear();
}

void jit_pcache_init(const std::string& path) {
    static bool status_thread = false;
    if (!g_path.empty()) {
        struct stat st{};
        if (path == g_path && g_recording && r_on.load()) return;   // still recording (iOS restarted within the window)
        if (path == g_path && dynarmic_pcache_find && stat(path.c_str(), &st) == 0) return;   // in use, still there
        jit_pcache_discard();
        reset_state();
    }
    if (path.empty()) return;   // off for this boot
    g_path = path;
    host_uuid();
    g_t0 = std::chrono::steady_clock::now();
    if (!status_thread) {
        status_thread = true;
        std::thread([] {   // progress in the log (the app shows no other sign of the cache)
            for (int i = 0; i < 10; ++i) { std::this_thread::sleep_for(std::chrono::seconds(60)); status_line(); }
        }).detach();
    }
    if (load(path)) {
        const char* v = getenv("IOSUSER_JIT_PCACHE_VERIFY");
        if (v && atoi(v)) {
            dynarmic_pcache_record = verify_hook;
            fprintf(stderr, "[pcache] verify mode: translating as usual, comparing with the cache\n");
        } else {
            dynarmic_pcache_find = find_hook;
        }
        return;
    }
    if (!g_uuid_ok) return;
    const std::string tmp = path + ".tmp";
    r_f = fopen(tmp.c_str(), "wb");
    if (!r_f) { fprintf(stderr, "[pcache] cannot write %s\n", tmp.c_str()); return; }
    setvbuf(r_f, nullptr, _IOFBF, 1 << 20);
    Header h{};
    memcpy(h.magic, kMagic, 8);
    h.version = kVersion;
    memcpy(h.uuid, g_uuid, 16);
    fwrite(&h, sizeof h, 1, r_f);
    r_off = sizeof h;
    r_skipped = 0;
    r_on = true;
    g_recording = true;
    dynarmic_pcache_record = record_hook;
    const char* e = getenv("IOSUSER_JIT_PCACHE_RECORD_S");
    const double secs = e ? atof(e) : 600;
    fprintf(stderr, "[pcache] recording system code to %s for %.0f s\n", tmp.c_str(), secs);
    static std::atomic<unsigned> gen{0};
    const unsigned my = ++gen;
    std::thread([secs, my] {
        std::this_thread::sleep_for(std::chrono::milliseconds((long long)(secs * 1000)));
        if (my == gen.load()) jit_pcache_finish();   // not a later recording's window
    }).detach();
}

void jit_pcache_checkpoint(double min_secs) {
    if (!g_recording || !r_on.load()) return;
    if (std::chrono::duration<double>(std::chrono::steady_clock::now() - g_t0).count() < min_secs) return;
    jit_pcache_finish();
}

void jit_pcache_finish() {
    if (dynarmic_pcache_find || dynarmic_pcache_record == verify_hook) {
        if (dynarmic_pcache_find)
            fprintf(stderr, "[pcache] installs %llu, not cached %llu, guest code changed %llu\n", (unsigned long long)n_hit.load(),
                    (unsigned long long)n_miss.load(), (unsigned long long)n_hash_miss.load());
        else
            fprintf(stderr, "[pcache] verify: %llu same, %llu DIFFERENT, %llu not in cache, %llu other alignment (not compared)\n", (unsigned long long)v_same.load(),
                    (unsigned long long)v_diff.load(), (unsigned long long)v_absent.load(), (unsigned long long)v_align.load());
        return;
    }
    if (!g_recording) return;
    r_on = false;
    std::lock_guard<std::mutex> l(r_mu);
    if (!r_f) return;
    std::stable_sort(r_idx.begin(), r_idx.end(), [](const Idx& a, const Idx& b) { return a.desc < b.desc; });
    Header h{};
    memcpy(h.magic, kMagic, 8);
    h.version = kVersion;
    memcpy(h.uuid, g_uuid, 16);
    h.index_off = r_off;
    h.n_index = r_idx.size();
    h.records = r_idx.size();
    fwrite(r_idx.data(), sizeof(Idx), r_idx.size(), r_f);
    bool ok = fflush(r_f) == 0;
    ok = ok && fseek(r_f, 0, SEEK_SET) == 0 && fwrite(&h, sizeof h, 1, r_f) == 1 && fflush(r_f) == 0;
    ok = ok && fsync(fileno(r_f)) == 0;
    fclose(r_f);
    r_f = nullptr;
    const std::string tmp = g_path + ".tmp";
    if (ok && rename(tmp.c_str(), g_path.c_str()) == 0) {
        fprintf(stderr, "[pcache] wrote %s: %zu blocks, %.1f MB (%llu app blocks skipped)\n", g_path.c_str(), r_idx.size(),
                (r_off + r_idx.size() * sizeof(Idx)) / 1048576.0, (unsigned long long)r_skipped.load());
    } else {
        fprintf(stderr, "[pcache] writing %s failed\n", g_path.c_str());
        unlink(tmp.c_str());
    }
    std::vector<Idx>().swap(r_idx);
    std::unordered_set<uint64_t>().swap(r_seen);
}

bool jit_pcache_recording() { return g_recording && r_on.load(); }

void jit_pcache_discard() {
    if (!g_recording) return;
    r_on = false;
    std::lock_guard<std::mutex> l(r_mu);
    if (r_f) {
        fclose(r_f);
        r_f = nullptr;
        unlink((g_path + ".tmp").c_str());
        fprintf(stderr, "[pcache] recording discarded\n");
    }
    std::vector<Idx>().swap(r_idx);
    std::unordered_set<uint64_t>().swap(r_seen);
    g_recording = false;
}

}  // namespace cpu
