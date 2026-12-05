// 64-bit task ABI edge (kern/abi64.h).
#include "kern/abi64.h"

#include <cstring>

#include "kern/kernel.h"
#include "mem/guest_mem.h"
#include "profile/profile.h"

namespace kern {
namespace abi64 {

uint64_t out(const mem::GuestMem& m, uint64_t off) { return m.is64 && off ? kBias + (uint32_t)off : off; }

bool unmapped_read(Kernel& k, uint64_t va, int size, uint64_t& out) {
    for (uint64_t base : {kCommPage64, kCommPage64New})
        if (va >= base && va + (uint64_t)size <= base + 0x1000)
            return k.on_unmapped_read(profile::os().comm_base + (uint32_t)(va - base), size, out);
    return false;
}

static inline uint32_t lo(uint64_t v) { return (uint32_t)v; }
static inline uint32_t hi(uint64_t v) { return (uint32_t)(v >> 32); }

void bsd_args(int num, const uint64_t* x, uint32_t* a) {
    for (int i = 0; i < 8; i++) a[i] = lo(x[i]);
    // arm32 passes a 64-bit argument in two consecutive registers (no even-pair alignment on Darwin);
    // A64 has it in one. Repack into the arm32 slots the handlers read.
    switch (num) {
    case 153:   // pread(fd, buf, nbyte, off)
    case 154:   // pwrite
        a[3] = lo(x[3]); a[4] = hi(x[3]); break;
    case 197:   // mmap(addr, len, prot, flags, fd, off)
        a[5] = lo(x[5]); a[6] = hi(x[5]); break;
    case 199:   // lseek(fd, off, whence)
        a[1] = lo(x[1]); a[2] = hi(x[1]); a[3] = lo(x[2]); break;
    case 336:   // proc_info(callnum, pid, flavor, u64 arg, buffer, buffersize)
        a[3] = lo(x[3]); a[4] = hi(x[3]); a[5] = lo(x[4]); a[6] = lo(x[5]); break;
    case 337:   // sendfile(fd, s, off, len*, hdtr*, flags)
        a[2] = lo(x[2]); a[3] = hi(x[2]); a[4] = lo(x[3]); a[5] = lo(x[4]); a[6] = lo(x[5]); break;
    case 414:   // pread_nocancel
    case 415:   // pwrite_nocancel
        a[3] = lo(x[3]); a[4] = hi(x[3]); break;
    case 200:   // truncate(path, len)
    case 201:   // ftruncate(fd, len)
        a[1] = lo(x[1]); a[2] = hi(x[1]); break;
    default: break;
    }
}

bool bsd_returns_addr(int num) {
    switch (num) {
    case 197:   // mmap
    case 360:   // bsdthread_create (the pthread_t)
        return true;
    default:
        return false;
    }
}

bool bsd_returns_pair(int num) {
    switch (num) {
    case 2:     // fork: pid, 0 (child: 1, set in the child's context)
    case 42:    // pipe: fd0, fd1
    case 66:    // vfork
    case 116:   // gettimeofday: sec, usec
        return true;
    default:
        return false;
    }
}

}  // namespace abi64
}  // namespace kern
