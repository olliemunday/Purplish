// Shared guest memory off Apple (T20): mem/guest_mem_soft.cpp and kern/host_vm.cpp over plat/alias.h.
//   guest_mem_test [dir]      dir for a scratch file (default /tmp); PURPLISH_ALIAS=memfd for the pool
// Guest "protection" is a software table; host protection per view is alias_test's business.
#ifdef __APPLE__
#include <cstdio>
int main() { puts("guest_mem_test: Apple uses vm_remap; nothing to test"); return 0; }
#else
#include "kern/host_vm.h"
#include "mem/guest_mem.h"
#include "plat/meminfo.h"
#include "plat/alias.h"
#include "plat/meminfo.h"
#include "plat/platform.h"

#include <fcntl.h>
#include <unistd.h>

#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <thread>
#include <vector>

using mem::GuestMem;

static std::atomic<int> g_fail{0}, g_checks{0};
#define CHECK(c) do { g_checks++; if (!(c)) { g_fail++; fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); } } while (0)

static const uint8_t R = 1, W = 2;
static uint32_t HP;   // host page

static size_t mappings() {
    FILE* f = fopen("/proc/self/maps", "r");
    size_t n = 0;
    for (int c; f && (c = fgetc(f)) != EOF;) n += c == '\n';
    if (f) fclose(f);
    return n;
}
static size_t rss_kb() {
#ifdef _WIN32
    plat::MemInfo mi;
    return plat::mem_info(&mi) ? mi.footprint / 1024 : 0;   // the commit charge: does not grow on touching
#endif
    FILE* f = fopen("/proc/self/statm", "r");
    unsigned long size = 0, res = 0;
    if (f) { if (fscanf(f, "%lu %lu", &size, &res) != 2) res = 0; fclose(f); }
    return res * (plat::page_size() / 1024);
}
static void fill(GuestMem& m, uint32_t a, uint32_t n, uint32_t v) {
    for (uint32_t o = 0; o < n; o += 4096) m.w32(a + o, v + o);
}
static bool holds(GuestMem& m, uint32_t a, uint32_t n, uint32_t v) {
    for (uint32_t o = 0; o < n; o += 4096) if (m.r32(a + o) != v + o) return false;
    return true;
}

// Task memory that another task maps (mach_vm_remap, memory entries), then fork.
static void share_and_fork() {
    GuestMem a, b, child;
    const uint32_t A = 0x100000, n = 4 * HP;
    CHECK(a.map(A, n + HP, R | W));
    fill(a, A, n, 1000);
    a.w32(A + n, 77);   // next to the range: stays private
    const uint32_t B = b.map_shared_from(a, A, n, R | W, 0x20000000);
    CHECK(B && holds(b, B, n, 1000) && holds(a, A, n, 1000));
    a.w32(A, 1); CHECK(b.r32(B) == 1);
    b.w32(B + 4096, 2); CHECK(a.r32(A + 4096) == 2);
    fill(a, A, n, 1000);
    // A memory entry of the same range: an alias held by the kernel, mapped again.
    uint8_t* sp = a.share_range(A, n);
    CHECK(sp);
    void* entry = kern::host_alias(sp, n);
    CHECK(entry);
    const uint32_t E = entry ? b.map_shared((uint8_t*)entry + HP, n - HP, R | W) : 0;
    CHECK(E && holds(b, E, n - HP, 1000 + HP));
    // Fork: the child gets copies of memory that was private to a, shares what it shared itself.
    const uint32_t S = 0x400000;
    CHECK(a.map_shared_anon(S, HP, R | W));
    a.w32(S, 5);
    child.fork_from(a);
    CHECK(holds(child, A, n, 1000) && child.r32(S) == 5 && child.r32(A + n) == 77);
    child.w32(A, 9); CHECK(a.r32(A) == 1000 && b.r32(B) == 1000 && child.r32(A) == 9);
    a.w32(A + 4096, 11); CHECK(child.r32(A + 4096) == 1000 + 4096 && b.r32(B + 4096) == 11);
    a.w32(A + n, 78); CHECK(child.r32(A + n) == 77);
    child.w32(S, 6); CHECK(a.r32(S) == 6);
    // A fork of a task holding another's views keeps sharing them.
    GuestMem child_b;
    child_b.fork_from(b);
    child_b.w32(B + 8192, 33); CHECK(a.r32(A + 8192) == 33 && b.r32(B + 8192) == 33);
    // Copy-on-write copy of shared-writable memory is a copy.
    GuestMem copy;
    copy.cow_copy_from(a, A, n);
    a.w32(A + 12288, 44); CHECK(copy.r32(A + 12288) == 1000 + 12288);
    // Protection is per task.
    b.protect(B, n, R);
    CHECK(a.r32(A + 12288) == 44 && b.r32(B + 12288) == 44);
    // Unmap one side: the others keep the pages, after the source task is gone too.
    a.unmap(A, n);
    CHECK(!a.is_mapped(A) && b.r32(B + 12288) == 44);
    a.clear();
    CHECK(b.r32(B + 12288) == 44 && (!E || b.r32(E) == b.r32(B + HP)));
    const uint32_t last = b.r32(B + HP);
    b.unmap(B, n);
    kern::host_unalias(entry, n);
    CHECK(!E || b.r32(E) == last);
}

static void host_memory(const char* dir) {
    GuestMem a, b;
    // MAP_MEM_NAMED_CREATE and audio.cpp's mirrored ring.
    const uint32_t ring = 4 * HP;
    uint8_t* p = (uint8_t*)kern::host_alloc(2 * ring);
    CHECK(p && kern::host_alias_at(p + ring, p, ring));
    const uint32_t A = a.map_shared(p, 2 * ring, R | W), B = b.map_shared(p, 2 * ring, R | W);
    CHECK(A && B);
    a.w32(A + 8, 123); CHECK(b.r32(B + ring + 8) == 123 && a.r32(A + ring + 8) == 123);
    b.w32(B + ring + 16, 321); CHECK(a.r32(A + 16) == 321);
    CHECK(plat::alias_discard(p, ring) && a.r32(A + 8) == 0 && b.r32(B + ring + 8) == 0);
    kern::host_unalias(p, 2 * ring);
    a.w32(A + 24, 4); CHECK(b.r32(B + ring + 24) == 4);
    // Private memory can never be an alias source: no address, not a copy.
    static uint8_t* priv = (uint8_t*)aligned_alloc(65536, 65536);
    CHECK(!a.map_shared(priv, HP, R | W) && !kern::host_alias(priv, HP));
    // A shared file mapping, then a range of it shared with another task (share_range returns the region).
    std::string path = std::string(dir) + "/guest_mem_test.XXXXXX";
    const int fd = mkstemp(&path[0]);
    CHECK(fd >= 0 && ftruncate(fd, 4 * HP) == 0);
    CHECK(a.map_shared_file(0x800000, 4 * HP, R | W, fd, 0));
    const uint32_t F = b.map_shared_from(a, 0x800000 + HP, HP, R | W, 0x30000000);
    CHECK(F);
    a.w32(0x800000 + HP, 55);
    uint32_t got = 0;
    CHECK(b.r32(F) == 55 && pread(fd, &got, 4, HP) == 4 && got == 55);
    // Read-only descriptor: a store gets a private copy.
    const int rofd = open(path.c_str(), O_RDONLY);
    CHECK(rofd >= 0 && b.map_shared_file(0x900000, HP, R | W, rofd, HP) && b.r32(0x900000) == 55);
    b.w32(0x900000, 56); CHECK(a.r32(0x800000 + HP) == 55 && b.r32(0x900000) == 56);
    close(rofd); close(fd); unlink(path.c_str());
    // 64-bit task: 16K granule whatever the host page is.
    GuestMem c;
    c.is64 = true;
    c.map(0x10000000, 4096, R | W);
    CHECK((c.find_free_aligned(4096, 0x10000000) & 0x3fff) == 0);
}

// Frames go back to the host and come back zeroed.
static void give_back() {
    GuestMem a;
    const uint32_t n = 256u << 20;
    const size_t r0 = rss_kb();
    CHECK(a.map(0x10000000, n, R | W));
    fill(a, 0x10000000, n, 3);
    const size_t r1 = rss_kb();
    a.unmap(0x10000000, n);
    const size_t r2 = rss_kb();
    mem::PoolStats st;
    mem::pool_stats(st);
    printf("give back: RSS %zu MB, %zu MB with %u MB written, %zu MB after unmap; released %zu groups of %zu KB, in use %zu frames\n",
           r0 >> 10, r1 >> 10, n >> 20, r2 >> 10, st.released_host_pages, st.host_page >> 10, st.frames_in_use);
#ifndef __SANITIZE_THREAD__   // ThreadSanitizer's shadow memory stays resident and hides the drop
    CHECK(r1 > r0 + (n >> 10) * 9 / 10 && r2 < r0 + (n >> 10) / 10);
#else
    (void)r1; (void)r2;
#endif
    CHECK(a.map(0x10000000, n, R | W) && a.r32(0x10000000) == 0);
    for (uint32_t o = 0; o < n; o += 4096) {   // every frame taken again, zero before the store
        a.w32(0x10000000 + o + 4, 1);
        if (a.r32(0x10000000 + o) != 0 || a.r32(0x10000000 + o + 8) != 0) { CHECK(!"zero fill"); break; }
    }
}

static void threads() {
    GuestMem server;
    std::mutex smu;   // the kernel serialises these (ipc.mu, fork_quiesce)
    std::vector<std::thread> t;
    for (int k = 0; k < 8; k++)
        t.emplace_back([&, k] {
            unsigned r = 99u + k;
            for (int i = 0; i < 60; i++) {
                GuestMem app, child;
                const uint32_t A = 0x100000, n = (1 + rand_r(&r) % 4) * HP, v = (uint32_t)rand_r(&r);
                app.map(A, n, R | W);
                fill(app, A, n, v);
                const uint32_t S = server.map_shared_from(app, A, n, R | W, 0x10000000 + k * 0x1000000);
                CHECK(S && holds(server, S, n, v));
                uint8_t* sp = app.share_range(A, n);
                void* entry = sp ? kern::host_alias(sp, n) : nullptr;
                CHECK(entry);
                child.fork_from(app);
                fill(app, A, n, v + 1);
                CHECK(holds(server, S, n, v + 1) && holds(child, A, n, v));
                app.unmap(A, n);
                app.map(A, n, R | W);
                CHECK(app.r32(A) == 0 && holds(server, S, n, v + 1));
                kern::host_unalias(entry, n);
                server.unmap(S, n);
            }
        });
    for (auto& x : t) x.join();
}

// Mapping count of a boot-like pattern. Android stops at about 65,530.
static void count() {
    std::vector<GuestMem*> tasks;
    const size_t m0 = mappings();
    for (int i = 0; i < 100; i++) tasks.push_back(new GuestMem);
    const size_t m1 = mappings();
    // 50,000 small guest ranges, every other page, all written.
    for (int i = 0; i < 50000; i++) {
        GuestMem& m = *tasks[i % 100];
        const uint32_t a = 0x10000000 + (i / 100) * 0x2000;
        m.map(a, 4096, R | W);
        m.w32(a, i);
    }
    const size_t m2 = mappings();
    printf("count: %zu mappings; +100 tasks %zu; +50,000 written 4K ranges %zu\n", m0, m1, m2);
    CHECK((long)m2 - (long)m0 < 2000);
    // 2,000 ranges shared with a second task (share_range + view), 2,000 memory entries (+ entry view).
    const int k = 2000;
    for (int i = 0; i < k; i++) {
        GuestMem& m = *tasks[i % 50];
        const uint32_t a = 0x40000000 + (i / 50) * 2 * HP;
        m.map(a, HP, R | W);
        CHECK(tasks[50 + i % 50]->map_shared_from(m, a, HP, R | W, 0x50000000));
    }
    const size_t m3 = mappings();
    std::vector<void*> entries;
    for (int i = 0; i < k; i++) {
        GuestMem& m = *tasks[i % 50];
        const uint32_t a = 0x60000000 + (i / 50) * 2 * HP;
        m.map(a, HP, R | W);
        uint8_t* sp = m.share_range(a, HP);
        void* e = sp ? kern::host_alias(sp, HP) : nullptr;
        CHECK(e && tasks[50 + i % 50]->map_shared(e, HP, R | W, 0x70000000));
        entries.push_back(e);
    }
    const size_t m4 = mappings();
    printf("count: +%d shared ranges %zu (%.2f each); +%d memory entries mapped %zu (%.2f each)\n", k, m3, (double)(m3 - m2) / k, k, m4,
           (double)(m4 - m3) / k);
    GuestMem::dump_host_va("end of count");
    for (void* e : entries) kern::host_unalias(e, HP);
    for (GuestMem* m : tasks) delete m;
    printf("count: everything freed: %zu mappings\n", mappings());
}

int main(int argc, char** argv) {
    HP = (uint32_t)plat::page_size();
    printf("guest_mem_test: page %u, method %s, TBI table %d\n", HP, plat::alias_method(), (int)GuestMem::split_pt_on());
    give_back();
    share_and_fork();
    host_memory(argc > 1 ? argv[1] : "/tmp");
    threads();
    count();
    printf("guest_mem_test: %d checks, %d failures\n", g_checks.load(), g_fail.load());
    return g_fail ? 1 : 0;
}
#endif
