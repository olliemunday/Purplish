// plat/alias.h (T20). Linux and Android only: Apple keeps kern/host_vm.h.
//   alias_test            every check, with the default method
//   PURPLISH_ALIAS=memfd alias_test      the same with the memfd pool
// Protection and unmapped pages are checked with read() into them (EFAULT), so nothing faults.
#ifdef __APPLE__
#include <cstdio>
int main() { puts("alias_test: Apple keeps kern/host_vm.h; nothing to test"); return 0; }
#else
#include "plat/alias.h"
#include "plat/platform.h"

#include <fcntl.h>
#include <sys/mman.h>
#include <unistd.h>

#include <atomic>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <thread>
#include <vector>

static std::atomic<int> g_fail{0}, g_checks{0};
#define CHECK(c) do { g_checks++; if (!(c)) { g_fail++; fprintf(stderr, "FAIL %s:%d: %s (errno %d %s)\n", __FILE__, __LINE__, #c, errno, strerror(errno)); } } while (0)

static size_t PS;
static int g_zerofd = -1;

// The kernel can store 4 bytes at p (mapped and writable). Destroys them.
#ifdef _WIN32   // the calls are made in this process there, and would fault
extern "C" __declspec(dllimport) int IsBadReadPtr(const void*, size_t);
extern "C" __declspec(dllimport) int IsBadWritePtr(void*, size_t);
static bool writable(void* p) { return !IsBadWritePtr(p, 4); }
static bool readable(const void* p) { return !IsBadReadPtr(p, 4); }
#else
static bool writable(void* p) { ssize_t r = read(g_zerofd, p, 4); return r == 4; }
// The kernel can load 4 bytes from p.
static bool readable(const void* p) {
    int fd[2];
    if (pipe(fd)) return false;
    const bool ok = write(fd[1], p, 4) == 4;
    close(fd[0]); close(fd[1]);
    return ok;
}
#endif
static size_t mappings() {
    FILE* f = fopen("/proc/self/maps", "r");
    size_t n = 0;
    for (int c; f && (c = fgetc(f)) != EOF;) n += c == '\n';
    if (f) fclose(f);
    return n;
}
static uint8_t* A(void* p) { return (uint8_t*)p; }
static bool all(const uint8_t* p, size_t n, uint8_t v) {
    for (size_t i = 0; i < n; i++) if (p[i] != v) return false;
    return true;
}

static void basic() {
    uint8_t* s = A(plat::alias_alloc(4 * PS));
    CHECK(s && all(s, 4 * PS, 0));
    uint8_t* v = A(plat::alias_view(s, 4 * PS));
    CHECK(v && v != s);
    memset(s, 0x11, PS);
    CHECK(all(v, PS, 0x11));
    memset(v + PS, 0x22, PS);
    CHECK(all(s + PS, PS, 0x22));
    // A view of part of the source, and a view of a view.
    uint8_t* part = A(plat::alias_view(s + PS, 2 * PS));
    CHECK(part && all(part, PS, 0x22));
    uint8_t* again = A(plat::alias_view(part, PS));
    CHECK(again && all(again, PS, 0x22));
    // Protection is per view.
    CHECK(mprotect(v, PS, PROT_READ) == 0);
    CHECK(!writable(v) && readable(v) && writable(s + 8));
    CHECK(mprotect(v, PS, PROT_NONE) == 0);
    CHECK(!readable(v) && readable(s));
    CHECK(mprotect(v, PS, PROT_READ | PROT_EXEC) == 0);   // aliases can be made executable
    CHECK(mprotect(v, PS, PROT_READ | PROT_WRITE) == 0);
    // Partial unmap of one view: the rest of it, and the source, stay.
    plat::alias_unmap(v + PS, PS);
    CHECK(!readable(v + PS) && readable(v) && readable(v + 2 * PS) && all(s + PS, PS, 0x22));
    // The source goes; views keep the pages, however much is allocated afterwards.
    plat::alias_unmap(s, 4 * PS);
    CHECK(!readable(s));
    std::vector<void*> more;
    for (int i = 0; i < 64; i++) {
        void* m = plat::alias_alloc(PS * (1 + i % 4));
        CHECK(m && all(A(m), PS * (1 + i % 4), 0));
        if (m) memset(m, 0xee, PS * (1 + i % 4));
        more.push_back(m);
    }
    CHECK(all(part, PS, 0x22));
    for (int i = 0; i < 64; i++) plat::alias_unmap(more[i], PS * (1 + i % 4));
    plat::alias_unmap(v, PS);
    plat::alias_unmap(v + 2 * PS, 2 * PS);
    plat::alias_unmap(part, 2 * PS);
    plat::alias_unmap(again, PS);
}

// audio/audio.cpp: the ring twice in a row, then that whole block mapped again for the guest.
static void ring() {
    const size_t n = 4 * PS;
    uint8_t* p = A(plat::alias_alloc(2 * n));
    CHECK(p && plat::alias_view_at(p + n, p, n));
    p[0] = 1; CHECK(p[n] == 1);
    p[n + 1] = 2; CHECK(p[1] == 2);
    uint8_t* v = A(plat::alias_view(p, 2 * n));
    CHECK(v);
    if (v) {
        v[5] = 5; CHECK(v[n + 5] == 5 && p[5] == 5 && p[n + 5] == 5);
        v[n + 6] = 6; CHECK(v[6] == 6 && p[6] == 6);
        uint8_t* mid = A(plat::alias_view(v + n - PS, 2 * PS));   // over the seam
        CHECK(mid);
        if (mid) { mid[PS] = 9; CHECK(p[0] == 9 && v[n] == 9); mid[0] = 8; CHECK(p[n - PS] == 8); plat::alias_unmap(mid, 2 * PS); }
        plat::alias_unmap(v, 2 * n);
    }
    plat::alias_unmap(p, 2 * n);
    // Two separate allocations side by side, viewed as one.
    uint8_t* r = A(plat::alias_alloc(2 * PS));
    uint8_t* a = A(plat::alias_alloc(PS));
    uint8_t* b = A(plat::alias_alloc(PS));
    CHECK(r && a && b && plat::alias_view_at(r, a, PS) && plat::alias_view_at(r + PS, b, PS));
    uint8_t* w = A(plat::alias_view(r, 2 * PS));
    CHECK(w);
    if (w) { a[3] = 3; b[4] = 4; CHECK(w[3] == 3 && w[PS + 4] == 4); plat::alias_unmap(w, 2 * PS); }
    plat::alias_unmap(r, 2 * PS); plat::alias_unmap(a, PS); plat::alias_unmap(b, PS);
}

static void failures() {
    uint8_t* priv = A(mmap(nullptr, 2 * PS, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0));
    CHECK(priv != MAP_FAILED);
    priv[0] = 7;
    errno = 0;
    CHECK(!plat::alias_view(priv, PS) && errno == EINVAL);   // never a silent copy
    uint8_t* d = A(plat::alias_alloc(PS));
    d[0] = 42;
    CHECK(!plat::alias_view_at(d, priv, PS) && d[0] == 42);   // dst untouched
    CHECK(!plat::alias_view(d + 1, PS) && errno == EINVAL);
    CHECK(!plat::alias_view(d, PS - 1) && errno == EINVAL);
    CHECK(!plat::alias_view(d, 0) && !plat::alias_alloc(0) && !plat::alias_alloc(PS + 1));
    CHECK(!plat::alias_view_at(d, d, PS) && d[0] == 42);      // overlap
    CHECK(!plat::alias_discard(priv, PS) && priv[0] == 7);
    plat::alias_unmap(d, PS);
    munmap(priv, 2 * PS);
}

static void discard() {
    uint8_t* s = A(plat::alias_alloc(4 * PS));
    uint8_t* v = A(plat::alias_view(s, 4 * PS));
    CHECK(s && v);
    memset(s, 0x5a, 4 * PS);
    CHECK(plat::alias_discard(v + PS, 2 * PS));
    CHECK(all(s, PS, 0x5a) && all(s + PS, 2 * PS, 0) && all(v + PS, 2 * PS, 0) && all(s + 3 * PS, PS, 0x5a));
    s[PS] = 1; CHECK(v[PS] == 1);   // still shared afterwards
    CHECK(mprotect(v, PS, PROT_READ) == 0);
    // Through a read-only view the header promises nothing: kernels differ (Android refuses).
    const bool ro = plat::alias_discard(v, PS);
    printf("discard through a read-only view: %s\n", ro ? "done" : "refused");
    CHECK(all(s, PS, ro ? 0 : 0x5a));
    plat::alias_unmap(s, 4 * PS);
    plat::alias_unmap(v, 4 * PS);
    // Freed memory comes back zeroed.
    for (int i = 0; i < 8; i++) {
        uint8_t* n = A(plat::alias_alloc(4 * PS));
        CHECK(n && all(n, 4 * PS, 0));
        memset(n, 0x33, 4 * PS);
        plat::alias_unmap(n, 4 * PS);
    }
}

static void files(const char* dir) {
    std::string path = std::string(dir) + "/alias_test.XXXXXX";
    const int fd = mkstemp(&path[0]);
    CHECK(fd >= 0);
    if (fd < 0) return;
    unlink(path.c_str());
    CHECK(ftruncate(fd, 4 * PS) == 0);
    CHECK(pwrite(fd, "file", 4, PS) == 4);
    uint8_t* m = A(plat::alias_map_file(fd, PS, 2 * PS, true));
    CHECK(m && !memcmp(m, "file", 4));
    uint8_t* v = A(plat::alias_view(m, 2 * PS));
    CHECK(v && !memcmp(v, "file", 4));
    const int rofd = open(("/proc/self/fd/" + std::to_string(fd)).c_str(), O_RDONLY);
    uint8_t* ro = A(plat::alias_map_file(rofd, PS, PS, false));
    CHECK(rofd >= 0 && ro && !memcmp(ro, "file", 4));
    uint8_t* rov = A(plat::alias_view(ro, PS));
    CHECK(rov && readable(rov) && !writable(rov));
    CHECK(!plat::alias_map_file(rofd, PS, PS, true));
    close(rofd);
    if (v) {
        v[0] = 'F';
        char c = 0;
        CHECK(pread(fd, &c, 1, PS) == 1 && c == 'F' && ro[0] == 'F' && rov[0] == 'F');
        CHECK(!plat::alias_discard(v, PS) && errno == EINVAL && v[0] == 'F');   // never punch a file
    }
    close(fd);
    plat::alias_unmap(m, 2 * PS); plat::alias_unmap(v, 2 * PS); plat::alias_unmap(ro, PS); plat::alias_unmap(rov, PS);
}

static void threads() {
    std::vector<std::thread> t;
    for (int k = 0; k < 8; k++)
        t.emplace_back([k] {
            unsigned r = 12345u + k;
            for (int i = 0; i < 1500; i++) {
                const size_t np = 1 + rand_r(&r) % 6, n = np * PS;
                const uint8_t mark = (uint8_t)(1 + rand_r(&r) % 250);
                uint8_t* s = A(plat::alias_alloc(n));
                if (!s || !all(s, n, 0)) { CHECK(!"alloc"); continue; }
                memset(s, mark, n);
                uint8_t* v = A(plat::alias_view(s, n));
                if (!v) { CHECK(!"view"); continue; }
                CHECK(all(v, n, mark));
                mprotect(v, PS, PROT_READ);
                if (np > 2) plat::alias_unmap(v + PS, PS);
                CHECK(all(s, n, mark));
                if (np > 1) CHECK(plat::alias_discard(s + (np - 1) * PS, PS) && all(v + (np - 1) * PS, PS, 0));
                if (rand_r(&r) & 1) {
                    plat::alias_unmap(s, n);
                    CHECK(all(v, PS, mark));
                    if (np > 2) { plat::alias_unmap(v, PS); plat::alias_unmap(v + 2 * PS, n - 2 * PS); }
                    else plat::alias_unmap(v, n);
                } else {
                    // Around the hole: another thread may have mapped there since.
                    if (np > 2) { plat::alias_unmap(v, PS); plat::alias_unmap(v + 2 * PS, n - 2 * PS); }
                    else plat::alias_unmap(v, n);
                    CHECK(s[0] == mark);
                    plat::alias_unmap(s, n);
                }
            }
        });
    for (auto& x : t) x.join();
}

// What small ranges cost. A shared-anonymous mapping never merges with its neighbour.
static void count() {
    const size_t base = mappings();
    size_t max_map = 0;
    if (FILE* f = fopen("/proc/sys/vm/max_map_count", "r")) { if (fscanf(f, "%zu", &max_map) != 1) max_map = 0; fclose(f); }
    std::vector<void*> src, view;
    const int want = 50000;
    for (int i = 0; i < want; i++) {
        void* s = plat::alias_alloc(PS);
        if (!s) { fprintf(stderr, "alloc %d failed: %s\n", i, strerror(errno)); break; }
        *(uint32_t*)s = i;
        src.push_back(s);
    }
    const size_t after_src = mappings();
    printf("count: %zu ranges of one page: mappings %zu -> %zu (max_map_count %zu)\n", src.size(), base, after_src, max_map);
    CHECK((int)src.size() == want);
    // Views of the first 7000: what a shared range costs in all (source + 2 views, as a memory entry and its mapping).
    for (int i = 0; i < 7000 && i < (int)src.size(); i++) {
        void* v = plat::alias_view(src[i], PS);
        void* w = v ? plat::alias_view(v, PS) : nullptr;
        if (!w) { fprintf(stderr, "view %d failed: %s\n", i, strerror(errno)); g_fail++; break; }
        CHECK(*(uint32_t*)w == (uint32_t)i);
        view.push_back(v); view.push_back(w);
    }
    printf("count: + %zu views: mappings %zu\n", view.size(), mappings());
    for (void* v : view) plat::alias_unmap(v, PS);
    for (void* s : src) plat::alias_unmap(s, PS);
    printf("count: after unmap: mappings %zu\n", mappings());
}

#ifdef _WIN32
// Addresses given back are the system's at once: blocks the heap puts there must survive.
static void heap_race() {
    std::atomic<bool> stop{false};
    std::vector<std::thread> t;
    for (int i = 0; i < 6; i++)
        t.emplace_back([&, i] {
            while (!stop) {
                const size_t n = (size_t)(16 + i * 8) << 16;
                char* p = (char*)mmap(nullptr, n, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
                if (p == MAP_FAILED) continue;
                munmap(p + (n >> 1), PS);   // and some in several parts
                munmap(p, n);
            }
        });
    for (int i = 0; i < 6; i++)
        t.emplace_back([&, i] {
            while (!stop) {
                const size_t n = ((size_t)(16 + i * 8) << 16) - 4096;
                char* p = (char*)malloc(n);
                if (!p) continue;
                memset(p, i + 1, n);
                CHECK(p[0] == i + 1 && p[n - 1] == i + 1);
                free(p);
            }
        });
    std::this_thread::sleep_for(std::chrono::seconds(5));
    stop = true;
    for (auto& x : t) x.join();
}
#endif

int main(int argc, char** argv) {
    PS = plat::page_size();
    g_zerofd = open("/dev/zero", O_RDONLY);
    printf("alias_test: page %zu, method %s\n", PS, plat::alias_method());
    basic();
    ring();
    failures();
    discard();
    files(argc > 1 ? argv[1] : "/tmp");
    threads();
#ifdef _WIN32
    heap_race();
#endif
    count();
    printf("alias_test: %d checks, %d failures\n", g_checks.load(), g_fail.load());
    return g_fail ? 1 : 0;
}
#endif
