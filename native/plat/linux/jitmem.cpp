// plat/jitmem.h on Linux and Android: one memfd, mapped RW and RX. T02: the pair works inside an app under
// SELinux, and MADV_REMOVE through the writable view gives memory back. No mprotect, no write toggle.
#include "plat/jitmem.h"

#include <sys/mman.h>
#include <unistd.h>

#include <cerrno>
#include <cstdint>
#include <cstring>

#include "plat/platform.h"

#ifndef MFD_EXEC
#define MFD_EXEC 0x0010U   // kernel 6.3+: ask for an executable memfd (vm.memfd_noexec may make the default not so)
#endif

namespace plat {
namespace {
size_t round_up(size_t v, size_t a) { return (v + a - 1) & ~(a - 1); }

bool near_enough(const void* p, size_t size, const void* target) {
    const intptr_t a = (intptr_t)p - (intptr_t)target, b = a + (intptr_t)size;
    constexpr intptr_t kRange = 128 << 20;
    return a > -kRange && a < kRange && b > -kRange && b < kRange;
}

// The RX view. With a hint: try addresses on both sides of it (the kernel treats a hint as a wish), else anywhere.
void* map_rx(int fd, size_t size, const void* near_hint) {
    if (near_hint) {
        const uintptr_t h = (uintptr_t)near_hint & ~(uintptr_t)(page_size() - 1);
        const intptr_t steps[] = {2 << 20, -(intptr_t)(size + (2 << 20)), 32 << 20, -(intptr_t)(size + (32 << 20))};
        for (intptr_t d : steps) {
            void* p = mmap((void*)(h + d), size, PROT_READ | PROT_EXEC, MAP_SHARED, fd, 0);
            if (p == MAP_FAILED) break;
            if (near_enough(p, size, near_hint)) return p;
            munmap(p, size);
        }
    }
    return mmap(nullptr, size, PROT_READ | PROT_EXEC, MAP_SHARED, fd, 0);
}
}  // namespace

bool jit_map(size_t size, const void* near_hint, JitRegion* out) {
    *out = JitRegion{};
    if (!size || size > SIZE_MAX / 2) { errno = EINVAL; return false; }
    size = round_up(size, page_size());
    int fd = memfd_create("purplish-jit", MFD_CLOEXEC | MFD_EXEC);
    if (fd < 0 && errno == EINVAL) fd = memfd_create("purplish-jit", MFD_CLOEXEC);   // older kernel: no MFD_EXEC
    if (fd < 0) return false;
    if (ftruncate(fd, (off_t)size) != 0) { const int e = errno; close(fd); errno = e; return false; }
    void* rw = mmap(nullptr, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (rw == MAP_FAILED) { const int e = errno; close(fd); errno = e; return false; }
    void* rx = map_rx(fd, size, near_hint);
    const int e = errno;   // EACCES / EPERM here: the system refuses executable shared memory (SELinux, noexec)
    close(fd);             // the two mappings keep the memory alive
    if (rx == MAP_FAILED) { munmap(rw, size); errno = e; return false; }
    out->rx = rx;
    out->rw = rw;
    out->size = size;
    return true;
}

void jit_unmap(JitRegion& r) {
    if (r.rx) munmap(r.rx, r.size);
    if (r.rw) munmap(r.rw, r.size);
    r = JitRegion{};
}

bool jit_discard(const JitRegion& r, size_t off, size_t len) {
    if (!r.rw || off > r.size || len > r.size - off) { errno = EINVAL; return false; }
    // Whole host pages only: madvise rounds the length up, which on a 16 or 64 KB kernel would wipe a live
    // neighbour. The partial pages at the ends are zeroed in place, so the whole range reads zero.
    const size_t ps = page_size(), first = round_up(off, ps), last = (off + len) & ~(ps - 1);
    char* rw = (char*)r.rw;
    if (first >= last) { memset(rw + off, 0, len); return true; }
    if (madvise(rw + first, last - first, MADV_REMOVE) != 0) return false;
    memset(rw + off, 0, first - off);
    memset(rw + last, 0, off + len - last);
    return true;
}
}  // namespace plat
