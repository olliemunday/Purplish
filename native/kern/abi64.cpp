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
    for (uint64_t base : {kCommPage64, kCommPage64New, kCommPage64Ios10})
        if (va >= base && va + (uint64_t)size <= base + 0x1000)
            return k.on_unmapped_read(profile::os().comm_base + (uint32_t)(va - base), size, out);
    return false;
}

void iov_at(const mem::GuestMem& m, uint32_t iov, uint32_t i, uint32_t& base, uint32_t& len) {
    if (m.is64) { base = m.r32(iov + 16 * i); len = m.r32(iov + 16 * i + 8); }   // window offset = low 32 bits
    else { base = m.r32(iov + 8 * i); len = m.r32(iov + 8 * i + 4); }
}

uint32_t rd_size(const mem::GuestMem& m, uint32_t addr) {
    if (!m.is64) return m.r32(addr);
    uint64_t v = 0;
    m.read(addr, &v, 8);
    return v > 0xffffffffull ? 0xffffffffu : (uint32_t)v;
}
void wr_size(mem::GuestMem& m, uint32_t addr, uint32_t v) {
    if (!m.is64) { m.w32(addr, v); return; }
    uint64_t x = v;
    m.write(addr, &x, 8);
}
bool read_tvs(const mem::GuestMem& m, uint32_t addr, int32_t* out, int n) {
    if (!m.is64) return m.read(addr, out, 8 * n);
    for (int i = 0; i < n; i++) {
        int64_t v[2];
        if (!m.read(addr + 16 * i, v, 16)) return false;
        out[2 * i] = (int32_t)v[0]; out[2 * i + 1] = (int32_t)v[1];
    }
    return true;
}
bool write_tvs(mem::GuestMem& m, uint32_t addr, const int32_t* in, int n) {
    if (!m.is64) return m.write(addr, in, 8 * n);
    for (int i = 0; i < n; i++) {
        int64_t v[2] = {in[2 * i], in[2 * i + 1]};
        if (!m.write(addr + 16 * i, v, 16)) return false;
    }
    return true;
}
bool write_rusage(mem::GuestMem& m, uint32_t addr, const uint32_t r[18]) {
    if (!m.is64) return m.write(addr, r, 72);
    uint64_t w[18];
    for (int i = 0; i < 4; i++) w[i] = (uint64_t)(int64_t)(int32_t)r[i];   // ru_utime, ru_stime
    for (int i = 4; i < 18; i++) w[i] = r[i];
    return m.write(addr, w, 144);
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
    case 301:   // psynch_mutexwait(mutex, mgen, ugen, u64 tid, flags)
    case 302:   // psynch_mutexdrop
        a[3] = lo(x[3]); a[4] = hi(x[3]); a[5] = lo(x[4]); break;
    case 303:   // psynch_cvbroad(cv, u64 cvlsgen, u64 cvudgen, flags, mutex, u64 mugen, u64 tid)
        a[1] = lo(x[1]); a[2] = hi(x[1]); a[3] = lo(x[2]); a[4] = hi(x[2]); a[5] = lo(x[3]); a[6] = lo(x[4]); a[7] = lo(x[5]); break;
    case 304:   // psynch_cvsignal(cv, u64 cvlsgen, cvugen, thread_port, mutex, u64 mugen, u64 tid, flags)
        a[1] = lo(x[1]); a[2] = hi(x[1]); a[3] = lo(x[2]); a[4] = lo(x[3]); a[5] = lo(x[4]); a[6] = lo(x[5]); a[7] = hi(x[5]); break;
    case 305:   // psynch_cvwait(cv, u64 cvlsgen, cvugen, mutex, u64 mugen, flags, i64 sec, u32 nsec): sec/nsec read from x6/x7
        a[1] = lo(x[1]); a[2] = hi(x[1]); a[3] = lo(x[2]); a[4] = lo(x[3]); a[5] = lo(x[4]); a[6] = hi(x[4]); a[7] = lo(x[5]); break;
    case 323:   // process_policy(scope, action, policy, subtype, attrp, pid, u64 target_threadid)
        a[6] = lo(x[6]); a[7] = hi(x[6]); break;
    case 334:   // __semwait_signal(cond, mutex, timeout, relative, i64 tv_sec, i32 tv_nsec)
    case 423:   // __semwait_signal_nocancel
        a[4] = lo(x[4]); a[5] = hi(x[4]); a[6] = lo(x[5]); break;
    case 486:   // guarded_pwrite_np(fd, guard, buf, nbyte, off) (iOS 8)
        a[4] = lo(x[4]); a[5] = hi(x[4]); break;
    case 427:   // fsgetpath(buf, bufsize, fsid, u64 objid)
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
