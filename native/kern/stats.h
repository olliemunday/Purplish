// Opt-in measurement counters (IOSUSER_STATS=1). With the variable unset every hook is one
// branch on a const bool and nothing else runs; dynarmic cycle counting stays off.
//   insns     guest instructions executed (dynarmic cycle counting: 1 tick per instruction)
//   svc       all svc callbacks; svc80 = real syscalls/traps (svc #0x80)
//   code_reads dynarmic MemoryReadCode calls (instruction words fetched for translation)
//   rootfs    bytes read from rootfs files, per file (host path under --root)
//   blocks    syscalls that took longer than 1 ms wall (a duration heuristic for "blocked")
#pragma once
#include <algorithm>
#include <atomic>
#include <climits>
#include <sys/param.h>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <map>
#include <mutex>
#include <string>
#include <sys/stat.h>
#include <unistd.h>
#include <vector>
#ifndef __APPLE__
#include "kern/file_abi.h"
#endif

namespace stats {

inline const bool on = [] {
    const char* e = getenv("IOSUSER_STATS");
    return e && *e && strcmp(e, "0") != 0;
}();

inline std::atomic<uint64_t> insns{0}, svc{0}, svc80{0}, code_reads{0};

// --- rootfs reads ---
inline std::string root_real;   // realpath(--root), set by main
struct FileRec {
    uint64_t bytes = 0, reads = 0, size = 0, maxend = 0;
    std::vector<bool> pages;    // 4K pages touched (distinct bytes)
    bool mmap_shared = false;   // some bytes came from a MAP_SHARED mapping (length only: upper bound)
};
inline std::mutex fmu;
inline std::map<std::string, FileRec> files;
inline uint64_t rootfs_bytes = 0, rootfs_reads = 0, rootfs_mmap_bytes = 0;   // under fmu (mmap: MAP_SHARED lengths)

inline void path_read(const std::string& host, int64_t off, int64_t n, uint64_t size, bool shared_map = false) {
    if (!on || n <= 0 || root_real.empty()) return;
    if (host.compare(0, root_real.size(), root_real) != 0 || (host.size() > root_real.size() && host[root_real.size()] != '/')) return;
    std::string g = host.substr(root_real.size());
    std::lock_guard<std::mutex> l(fmu);
    FileRec& r = files[g];
    r.bytes += (uint64_t)n;
    r.reads++;
    r.size = size;
    if (shared_map) r.mmap_shared = true;
    if (off >= 0) {
        uint64_t e = (uint64_t)off + (uint64_t)n;
        if (e > r.maxend) r.maxend = e;
        uint64_t np = (std::max(size, e) + 4095) >> 12;
        if (r.pages.size() < np) r.pages.resize(np, false);
        for (uint64_t p = (uint64_t)off >> 12; p < ((e + 4095) >> 12); p++) r.pages[p] = true;
    }
    rootfs_bytes += (uint64_t)n;
    if (shared_map) rootfs_mmap_bytes += (uint64_t)n;
    rootfs_reads++;
}
// Host fd read of n bytes at off (off < 0: the read just advanced the file position by n).
inline void fd_read(int fd, int64_t off, int64_t n, bool shared_map = false) {
    if (!on || n <= 0 || fd < 0) return;
#ifdef IOS_USER_HOSTIO_EXTERN   // web: no host fds behind handles (stats are native-only)
    return;
#else
    struct stat st;
    if (fstat(fd, &st) != 0 || !S_ISREG(st.st_mode)) return;
    char p[PATH_MAX];
#ifdef __APPLE__
    if (fcntl(fd, F_GETPATH, p) != 0) return;
#else
    if (kern::fileabi::fd_path(fd, p) != 0) return;
#endif
    if (off < 0) { off_t cur = lseek(fd, 0, SEEK_CUR); off = cur >= 0 ? cur - n : -1; }
    path_read(p, off, n, (uint64_t)st.st_size, shared_map);
#endif
}

// --- blocking (duration heuristic) ---
// Slot: BSD syscall n -> n (0..599); Mach trap -n -> 600+n (n < 400); mach_msg with a receive -> 1000.
struct BlockRec { std::atomic<uint64_t> calls{0}, slow{0}, slow_ns{0}; };
inline BlockRec blocks[1024];
inline int block_slot(int key) { return key == -310 ? 1000 : key >= 0 ? (key < 600 ? key : 1023) : (-key < 400 ? 600 - key : 1023); }
inline void sys_done(int key, uint64_t ns) {
    BlockRec& b = blocks[block_slot(key)];
    b.calls.fetch_add(1, std::memory_order_relaxed);
    if (ns > 1000000) { b.slow.fetch_add(1, std::memory_order_relaxed); b.slow_ns.fetch_add(ns, std::memory_order_relaxed); }
}

// Distinct bytes touched so far (4K granularity): all files, and files never MAP_SHARED. Caller holds fmu.
inline void distinct_bytes(uint64_t& all, uint64_t& no_mmap) {
    all = no_mmap = 0;
    for (auto& [path, r] : files) {
        uint64_t d = 0;
        for (bool x : r.pages) d += x;
        d = std::min<uint64_t>(d * 4096, std::max<uint64_t>(r.size, 1));
        all += d;
        if (!r.mmap_shared) no_mmap += d;
    }
}

}  // namespace stats
