// plat/meminfo.h: the real figures move the right way, and fixture trees cover cgroup v2, v1, "no limit" and
// unreadable files (Android). Off Apple only. `meminfo_test show` prints the real values and exits.
#include <cstdio>
#ifdef __APPLE__
int main() { puts("meminfo_test: skipped on Apple"); return 0; }
#else
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

#include <string>
#include <thread>

#include "mem/guest_mem.h"
#include "plat/meminfo.h"

// host/memstat.cpp's hooks, and the one thing it takes from the guest memory code.
extern "C" void ios_user_host_headroom(long* va_free_mb, long* ram_avail_mb);
extern "C" void ios_user_mem_line(char* buf, size_t n);
extern "C" void ios_user_mem_tags(char* buf, size_t n);
namespace mem { void pool_stats(PoolStats& out) { out = PoolStats{}; } }

namespace plat { void meminfo_test_roots(const char* proc, const char* cgroup); }

namespace {
int g_fail = 0, g_checks = 0;
#define CHECK(cond, ...) do { g_checks++; if (!(cond)) { g_fail++; printf("FAIL line %d: %s: ", __LINE__, #cond); printf(__VA_ARGS__); puts(""); } } while (0)
constexpr uint64_t MB = 1u << 20;

std::string g_root;
void put(const std::string& rel, const std::string& text) {
    const std::string path = g_root + "/" + rel;
    for (size_t p = g_root.size() + 1; (p = path.find('/', p)) != std::string::npos; p++) mkdir(path.substr(0, p).c_str(), 0700);
    if (FILE* f = fopen(path.c_str(), "w")) { fputs(text.c_str(), f); fclose(f); }
}
void show(const char* what, const plat::MemInfo& m) {
    printf("%s: footprint %.1f MB, mapped %.0f MB, va free %.0f GB, available %.0f MB\n", what, m.footprint / (double)MB,
           m.virtual_size / (double)MB, m.va_free / (1024.0 * MB), m.ram_available / (double)MB);
}
int64_t avail() { plat::MemInfo m; return plat::mem_info(&m) ? m.ram_available : -2; }
}  // namespace

int main(int argc, char** argv) {
    plat::MemInfo a, b;
    CHECK(plat::mem_info(&a), "mem_info");
    show("real", a);
    if (argc > 1 && !strcmp(argv[1], "show")) return 0;
    CHECK(a.footprint > 0 && a.virtual_size > a.footprint, "sizes");
    CHECK(a.ram_available > 0, "available");
    CHECK(a.va_free > 0, "va free");

    void* p = mmap(nullptr, 128 * MB, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
    memset(p, 1, 64 * MB);
    std::this_thread::sleep_for(std::chrono::milliseconds(1100));   // the footprint is cached for 1 s
    CHECK(plat::mem_info(&b), "mem_info");
    CHECK(b.footprint >= a.footprint + 60 * MB && b.footprint < a.footprint + 100 * MB, "footprint +%.1f MB after touching 64",
          (double)(int64_t)(b.footprint - a.footprint) / MB);
    CHECK(b.virtual_size >= a.virtual_size + 128 * MB, "virtual size");
    CHECK(a.va_free - b.va_free >= (int64_t)(128 * MB), "va free did not shrink");
    {   // host/memstat.cpp
        long va = 0, ram = 0;
        ios_user_host_headroom(&va, &ram);
        // Free address space is a real limit with a 39-bit space (Android), not with 48 bits (a Linux desktop).
        CHECK((b.va_free < (int64_t)(1ull << 42) ? va > 0 : va == -1) && ram > 0, "headroom: va %ld ram %ld", va, ram);
        char line[512];
        ios_user_mem_line(line, sizeof line);
        printf("%s\n", line);
        CHECK(!strncmp(line, "mem: guest 0 MB", 15), "mem line");
        ios_user_mem_tags(line, sizeof line);
        printf("%s\n", line);
        const char* anon = strstr(line, " anon ");
        CHECK(anon && atoi(anon + 6) >= 60 && atoi(anon + 6) < 100, "64 MB touched is not in the tags");
        char small[16];
        ios_user_mem_tags(small, sizeof small);
        CHECK(strlen(small) < sizeof small, "small buffer");
    }
    munmap(p, 128 * MB);

    plat::set_ram_limit(b.footprint + 40 * MB);
    CHECK(avail() > 0 && avail() <= (int64_t)(105 * MB), "budget: available %lld", (long long)avail());
    plat::set_ram_limit(1);
    CHECK(avail() == 0, "over budget: available %lld", (long long)avail());
    plat::set_ram_limit(0);
    CHECK(avail() > (int64_t)(105 * MB), "budget cleared");

    char tmpl[] = "meminfo_test.XXXXXX";   // in the current directory
    if (!mkdtemp(tmpl)) { perror("mkdtemp"); return 2; }
    g_root = tmpl;
    const std::string proc = g_root + "/proc", cg = g_root + "/cg";
    auto use = [&] { plat::meminfo_test_roots(proc.c_str(), cg.c_str()); };
    put("proc/self/statm", "1000 500 100 0 0 0 0\n");
    put("proc/self/smaps_rollup", "00000000-ffffffff ---p 00000000 00:00 0 [rollup]\nRss:    9999 kB\nPss:    2048 kB\nPss_Anon:  1 kB\nSwapPss:  1024 kB\n");
    put("proc/meminfo", "MemTotal: 8000000 kB\nMemFree: 1 kB\nMemAvailable:    1048576 kB\n");
    use();
    CHECK(plat::mem_info(&b), "fixture");
    CHECK(b.footprint == 3 * MB, "Pss + SwapPss: %llu", (unsigned long long)b.footprint);
    CHECK(b.virtual_size == 1000ull * (uint64_t)sysconf(_SC_PAGESIZE), "statm size");
    CHECK(b.ram_available == (int64_t)(1024 * MB), "MemAvailable without a cgroup: %lld", (long long)b.ram_available);

    // cgroup v2: the tightest ancestor wins, droppable page cache is not counted, "max" is no limit.
    put("proc/self/cgroup", "0::/a/b\n");
    put("cg/memory.max", "max\n");
    put("cg/memory.current", "1\n");
    put("cg/a/memory.max", std::to_string(300 * MB) + "\n");
    put("cg/a/memory.current", std::to_string(200 * MB) + "\n");
    put("cg/a/memory.stat", "anon 5\ninactive_file " + std::to_string(50 * MB) + "\n");
    put("cg/a/b/memory.max", "max\n");
    put("cg/a/b/memory.current", std::to_string(100 * MB) + "\n");
    use();
    CHECK(avail() == (int64_t)(150 * MB), "v2: %lld", (long long)avail());
    put("cg/a/b/memory.max", std::to_string(120 * MB) + "\n");
    CHECK(avail() == (int64_t)(20 * MB), "v2 inner limit: %lld", (long long)avail());
    put("cg/a/b/memory.current", std::to_string(500 * MB) + "\n");
    CHECK(avail() == 0, "v2 over limit: %lld", (long long)avail());

    // cgroup v1, with its huge "no limit" number and a path that is not visible (a container).
    put("proc/self/cgroup", "5:cpu,cpuacct:/x\n4:memory:/docker/abc\n");
    put("cg/memory/memory.limit_in_bytes", std::to_string(200 * MB) + "\n");
    put("cg/memory/memory.usage_in_bytes", std::to_string(90 * MB) + "\n");
    put("cg/memory/memory.stat", "total_inactive_file " + std::to_string(10 * MB) + "\n");
    use();
    CHECK(avail() == (int64_t)(120 * MB), "v1: %lld", (long long)avail());
    put("cg/memory/memory.limit_in_bytes", "9223372036854771712\n");
    CHECK(avail() == (int64_t)(1024 * MB), "v1 no limit: %lld", (long long)avail());

    // Unreadable files, as under Android's policy.
    if (geteuid() != 0) {
        put("cg/memory/memory.limit_in_bytes", std::to_string(200 * MB) + "\n");
        chmod((cg + "/memory/memory.usage_in_bytes").c_str(), 0);
        CHECK(avail() == (int64_t)(1024 * MB), "unreadable usage: %lld", (long long)avail());
        chmod((proc + "/meminfo").c_str(), 0);
        CHECK(avail() > 0, "sysinfo fallback: %lld", (long long)avail());
        chmod((proc + "/self/cgroup").c_str(), 0);
        CHECK(avail() > 0, "no cgroup file");
        chmod((proc + "/self/smaps_rollup").c_str(), 0);
        use();   // drops the cached footprint
        CHECK(plat::mem_info(&b) && b.footprint == 500ull * (uint64_t)sysconf(_SC_PAGESIZE), "resident fallback: %llu", (unsigned long long)b.footprint);
        chmod((proc + "/self/statm").c_str(), 0);
        CHECK(!plat::mem_info(&b), "no statm: should fail");
    }
    plat::meminfo_test_roots(nullptr, nullptr);
    const std::string rm = "rm -rf " + g_root;
    if (system(rm.c_str()) != 0) printf("left %s\n", g_root.c_str());
    printf("meminfo_test: %d checks, %d failed\n", g_checks, g_fail);
    return g_fail ? 1 : 0;
}
#endif
