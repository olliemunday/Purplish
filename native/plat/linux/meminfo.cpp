// plat/meminfo.h on Linux and Android, from /proc/self, /proc/meminfo and the memory cgroup (v2 or v1).
// Android hides some of these: whatever cannot be read is left out or reported as -1, never guessed.
#include "plat/meminfo.h"

#include <fcntl.h>
#include <sys/auxv.h>
#include <sys/resource.h>
#include <sys/sysinfo.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string>

#include "plat/platform.h"

namespace plat {
namespace {
std::mutex g_mu;
std::string g_proc = "/proc", g_cgroup = "/sys/fs/cgroup";
std::atomic<uint64_t> g_limit{0};
// smaps_rollup walks every page table under the mmap lock: 12 ms for a booted iOS 6 (830 MB resident), and the
// governor asks every 250 ms. So between reads the footprint is the last Pss plus the change in statm's resident
// size. It is read again after kPssMaxAge, and sooner once the resident size has moved too far: kPssStepNear while
// little memory is left (the governor's thresholds start at 1000 MB), kPssStepFar otherwise.
uint64_t g_pss = 0, g_pss_resident = 0;   // bytes; g_pss_resident: statm's figure when g_pss was read
std::chrono::steady_clock::time_point g_pss_at{};
constexpr auto kPssMaxAge = std::chrono::seconds(30);
constexpr auto kPssGapNear = std::chrono::milliseconds(500), kPssGapFar = std::chrono::milliseconds(2000);
constexpr uint64_t kPssStepNear = 4ull << 20, kPssStepFar = 32ull << 20;
constexpr int64_t kPssNear = 1536ll << 20;
// Android's policy keeps apps out of /sys/fs/cgroup and logs every try, so one refusal ends the trying.
bool g_cgroup_refused = false;

bool read_file(const std::string& path, std::string* out) {
    const int fd = open(path.c_str(), O_RDONLY | O_CLOEXEC);
    if (fd < 0) return false;
    out->clear();
    char b[4096];
    ssize_t n;
    while ((n = read(fd, b, sizeof b)) > 0 && out->size() < (1u << 20)) out->append(b, (size_t)n);
    const int e = errno;
    close(fd);
    errno = e;
    return n >= 0;
}

// "Key:   123 kB" or "key 123": the number after `key` at the start of a line.
bool field(const std::string& text, const char* key, uint64_t* v) {
    const size_t k = strlen(key);
    for (size_t p = 0; p < text.size();) {
        if (!text.compare(p, k, key) && p + k < text.size() && (text[p + k] == ' ' || text[p + k] == '\t')) {
            char* end = nullptr;
            const char* s = text.c_str() + p + k;
            *v = strtoull(s, &end, 10);
            return end != s;
        }
        p = text.find('\n', p);
        if (p == std::string::npos) break;
        p++;
    }
    return false;
}

// A one-number cgroup file. "max" (v2) and anything near 2^63 (v1's "no limit") give false, as does no access.
bool number(const std::string& path, uint64_t* v) {
    std::string s;
    if (!read_file(path, &s)) return false;
    char* end = nullptr;
    *v = strtoull(s.c_str(), &end, 10);
    return end != s.c_str() && *v < (1ull << 62);
}

// Bytes still free under the tightest memory limit from the process's cgroup up to the root; -1 = no limit seen.
// Page cache that can be dropped (inactive_file) is not counted as used.
int64_t cgroup_headroom() {
    if (g_cgroup_refused) return -1;
    std::string self;
    if (!read_file(g_proc + "/self/cgroup", &self)) return -1;
    int64_t best = -1;
    for (size_t p = 0; p < self.size();) {
        size_t nl = self.find('\n', p);
        if (nl == std::string::npos) nl = self.size();
        const std::string line = self.substr(p, nl - p);
        p = nl + 1;
        const size_t c1 = line.find(':'), c2 = c1 == std::string::npos ? c1 : line.find(':', c1 + 1);
        if (c2 == std::string::npos) continue;
        const std::string ctl = "," + line.substr(c1 + 1, c2 - c1 - 1) + ",";
        const bool v2 = ctl == ",,";
        if (!v2 && ctl.find(",memory,") == std::string::npos) continue;
        const std::string root = v2 ? g_cgroup : g_cgroup + "/memory";
        std::string dir = line.substr(c2 + 1);
        if (dir == "/") dir.clear();
        for (;;) {
            const std::string d = root + dir;
            uint64_t max = 0, used = 0, inactive = 0;
            if (number(d + (v2 ? "/memory.max" : "/memory.limit_in_bytes"), &max) &&
                number(d + (v2 ? "/memory.current" : "/memory.usage_in_bytes"), &used)) {
                std::string st;
                if (read_file(d + "/memory.stat", &st)) field(st, v2 ? "inactive_file" : "total_inactive_file", &inactive);
                used -= std::min(used, inactive);
                const int64_t free = max > used ? (int64_t)(max - used) : 0;
                if (best < 0 || free < best) best = free;
            } else if (best < 0 && access(d.c_str(), X_OK) && errno == EACCES) {
                g_cgroup_refused = true;
                return -1;
            }
            if (dir.empty()) break;
            const size_t slash = dir.rfind('/');
            dir.erase(slash == std::string::npos ? 0 : slash);
        }
    }
    return best;
}

// The size of the user address space: the kernel puts the main stack (which AT_RANDOM points into) at the top.
uint64_t va_range() {
    const unsigned long top = getauxval(AT_RANDOM);
    if (!top) return 0;
    return 1ull << (64 - __builtin_clzll(top));
}
}  // namespace

// For plat/tests/meminfo_test.cpp: read from fixture trees instead of /proc and /sys/fs/cgroup (nullptr = real).
void meminfo_test_roots(const char* proc, const char* cgroup) {
    std::lock_guard<std::mutex> g(g_mu);
    g_proc = proc ? proc : "/proc";
    g_cgroup = cgroup ? cgroup : "/sys/fs/cgroup";
    g_pss_at = {};
    g_cgroup_refused = false;
}

void set_ram_limit(uint64_t bytes) { g_limit.store(bytes, std::memory_order_relaxed); }

bool mem_info(MemInfo* out) {
    std::lock_guard<std::mutex> g(g_mu);
    *out = MemInfo{};
    std::string s;
    // statm: size resident shared ... in pages.
    if (!read_file(g_proc + "/self/statm", &s)) return false;
    char* end = nullptr;
    const uint64_t size = strtoull(s.c_str(), &end, 10), resident = strtoull(end, nullptr, 10);
    if (!size) { errno = EIO; return false; }
    out->virtual_size = size * page_size();

    const uint64_t range = va_range();
    if (range > out->virtual_size) out->va_free = (int64_t)(range - out->virtual_size);
    struct rlimit rl{};
    if (getrlimit(RLIMIT_AS, &rl) == 0 && rl.rlim_cur != RLIM_INFINITY) {
        const int64_t left = rl.rlim_cur > out->virtual_size ? (int64_t)(rl.rlim_cur - out->virtual_size) : 0;
        if (out->va_free < 0 || left < out->va_free) out->va_free = left;
    }

    int64_t avail = -1;
    auto take = [&](int64_t v) { if (v >= 0 && (avail < 0 || v < avail)) avail = v; };
    std::string mi;
    uint64_t kb = 0;
    if (read_file(g_proc + "/meminfo", &mi) && field(mi, "MemAvailable:", &kb)) {
        take((int64_t)(kb << 10));
    } else {
        struct sysinfo si{};
        if (sysinfo(&si) == 0) take((int64_t)(((uint64_t)si.freeram + si.bufferram) * (si.mem_unit ? si.mem_unit : 1)));
    }
    take(cgroup_headroom());

    const uint64_t rss = resident * page_size();
    const uint64_t limit = g_limit.load(std::memory_order_relaxed);
    auto estimate = [&]() -> uint64_t {
        if (rss >= g_pss_resident) return g_pss + (rss - g_pss_resident);
        const uint64_t down = g_pss_resident - rss;
        return g_pss > down ? g_pss - down : 0;
    };
    const auto now = std::chrono::steady_clock::now();
    const auto age = now - g_pss_at;
    const bool near = (avail >= 0 && avail < kPssNear) || (limit && limit < estimate() + (uint64_t)kPssNear);
    const uint64_t moved = rss > g_pss_resident ? rss - g_pss_resident : g_pss_resident - rss;
    if (g_pss_at == std::chrono::steady_clock::time_point{} || age >= kPssMaxAge ||
        (moved > (near ? kPssStepNear : kPssStepFar) && age >= (near ? kPssGapNear : kPssGapFar))) {
        std::string roll;
        uint64_t pss = 0, swap = 0;
        if (read_file(g_proc + "/self/smaps_rollup", &roll) && field(roll, "Pss:", &pss)) {
            field(roll, "SwapPss:", &swap);   // swapped (zram) pages are still ours, as Darwin counts compressed ones
            g_pss = (pss + swap) << 10;
        } else {
            g_pss = rss;   // counts an aliased page once per view: too high, never too low
        }
        g_pss_resident = rss;
        g_pss_at = now;
    }
    out->footprint = estimate();
    if (limit) take(limit > out->footprint ? (int64_t)(limit - out->footprint) : 0);
    out->ram_available = avail;
    return true;
}
}  // namespace plat
