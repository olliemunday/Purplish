// BSD process / memory / misc syscalls.
#include <sys/time.h>
#include <unistd.h>

#include <cerrno>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#include "kern/kernel.h"
#include "profile/profile.h"
#include "net/net.h"
#include "net/wifi.h"
#include "kern/stats.h"
#include "kern/hostio.h"

namespace kern {
Ret sysctl_dispatch(Kernel& k, const uint32_t* a);   // kern/sysctl.cpp
namespace {


Ret sys_exit(Kernel& k, const uint32_t* a) {
    fflush(stdout);
    if (k.trace) fprintf(stderr, "[bsd] %d exit(%d)\n", k.task().pid, (int)a[0]);
    k.stop((int)a[0]);
    return Ret::ok(0);
}
Ret sys_zero(Kernel&, const uint32_t*) { return Ret::ok(0); }  // getuid/geteuid/... = root, misc no-op successes
Ret sys_gettimeofday(Kernel& k, const uint32_t* a) {
    // xnu (32-bit process): seconds in r0, microseconds in r1; libSystem's stub stores them.
    struct timeval tv;
    gettimeofday(&tv, nullptr);
    if (a[1]) { int32_t tz[2] = {0, 0}; k.mem().write(a[1], tz, 8); }
    return Ret::ok64((int64_t)(uint32_t)tv.tv_sec | ((int64_t)tv.tv_usec << 32));
}
Ret sys_mmap(Kernel& k, const uint32_t* a) {
    int64_t off = (int64_t)((uint64_t)a[5] | ((uint64_t)a[6] << 32));
    int err;
    uint32_t r = k.do_mmap(a[0], a[1], a[2], a[3], (int)a[4], off, err);
    if (k.trace) fprintf(stderr, "[mm] mmap(0x%x, 0x%x, prot %u, flags 0x%x, fd %d, off 0x%llx) = 0x%x\n", a[0], a[1], a[2], a[3], (int)a[4], (long long)off, r);
    if (!err && (int)a[4] >= 0 && (a[2] & 4) && (!k.task().bkpt_pending.empty() || !k.task().bkpts.empty()))
        k.rearm_breakpoints(k.task(), r, r + a[1]);   // IOSUSER_BKPT in a plug-in mapped now
    return err ? Ret::fail(err) : Ret::ok(r);
}
Ret sys_munmap(Kernel& k, const uint32_t* a) {
    k.check_stack_unmap(k.task(), a[0], a[1], "munmap");
    k.mem().unmap(a[0], a[1]);
    k.invalidate(k.task(), a[0], a[1], Kernel::Inval::Munmap);
    return Ret::ok(0);
}
Ret sys_mprotect(Kernel& k, const uint32_t* a) {
    k.mem().protect(a[0], a[1], (uint8_t)(a[2] & 7));
    if (a[2] & 4) k.invalidate(k.task(), a[0], a[1], Kernel::Inval::Mprotect);
    return Ret::ok(0);
}
Ret sys_gethostuuid(Kernel& k, const uint32_t* a) {
    // gethostuuid(uuid_t, const struct timespec* wait): a fixed host UUID (PersistentConnection
    // asserts without one).
    static const uint8_t uuid[16] = {0x6d, 0x1c, 0x4e, 0x2a, 0x93, 0x5b, 0x4f, 0x10, 0x8a, 0x21, 0x0c, 0x3e, 0x5f, 0x7a, 0x90, 0x01};
    return k.mem().write(a[0], uuid, 16) ? Ret::ok(0) : Ret::fail(EFAULT);
}
Ret sys_umask(Kernel& k, const uint32_t* a) { uint32_t o = k.task().umask; k.task().umask = a[0] & 0777; return Ret::ok(o); }
// csops(pid, ops, useraddr, usersize), xnu csops_internal. 0 STATUS, 1 MARKINVALID, 2 MARKHARD, 3 MARKKILL,
// 4 PIDPATH, 5 CDHASH, 6 PIDOFFSET, 7 ENTITLEMENTS_BLOB, 8 MARKRESTRICT; anything else EINVAL.
Ret sys_csops(Kernel& k, const uint32_t* a) {
    const uint32_t op = a[1], addr = a[2], usize = a[3];
    if (op > 8) return Ret::fail(EINVAL);
    if (op == 7) return net::wifi::csops_entitlements(k, a);   // CS_OPS_ENTITLEMENTS_BLOB (net/wifi.cpp)
    std::lock_guard<std::mutex> g(k.ipc.mu);
    Task* t = a[0] ? k.find_task((int)a[0]) : &k.task();
    if (!t || (t->reaped && t != &k.task())) return Ret::fail(ESRCH);
    switch (op) {
    case 0:   // CS_OPS_STATUS: the flags word
        return k.mem().write(addr, &t->csflags, 4) ? Ret::ok(0) : Ret::fail(EFAULT);
    case 1: t->csflags &= ~1u; return Ret::ok(0);        // MARKINVALID: clear CS_VALID
    case 2: t->csflags |= 0x100; return Ret::ok(0);      // MARKHARD
    case 3: t->csflags |= 0x200; return Ret::ok(0);      // MARKKILL
    case 8: t->csflags |= 0x20000; return Ret::ok(0);    // MARKRESTRICT
    case 4: {   // PIDPATH: the executable path, NUL padded to usize
        if (usize > 4096) return Ret::fail(EOVERFLOW);
        if (t->exe.size() + 1 > usize) return Ret::fail(ERANGE);
        std::vector<char> b(usize, 0);
        memcpy(b.data(), t->exe.c_str(), t->exe.size());
        return !usize || k.mem().write(addr, b.data(), usize) ? Ret::ok(0) : Ret::fail(EFAULT);
    }
    case 5: {   // CDHASH: no code signature blob; 20 zero bytes
        uint8_t z[20] = {};
        return k.mem().write(addr, z, std::min<uint32_t>(usize, 20)) ? Ret::ok(0) : Ret::fail(EFAULT);
    }
    default: {  // PIDOFFSET: the code signature offset in the binary
        uint8_t z[8] = {};
        return k.mem().write(addr, z, std::min<uint32_t>(usize, 8)) ? Ret::ok(0) : Ret::fail(EFAULT);
    }
    }
}
Ret sys_shared_region_check_np(Kernel& k, const uint32_t* a) {
    if (!k.shared_cache_base) return Ret::fail(EINVAL);
    uint64_t b = k.shared_cache_base;
    return k.mem().write(a[0], &b, 8) ? Ret::ok(0) : Ret::fail(EFAULT);
}
Ret sys_shared_region_map_np(Kernel& k, const uint32_t* a) {
    // (fd, count, shared_file_mapping_np[]) {u64 address, u64 size, u64 file_offset, u32 max_prot, u32 init_prot}
    for (uint32_t i = 0; i < a[1]; i++) {
        uint64_t m[3];
        k.mem().read(a[2] + i * 32, m, 24);
        uint32_t ip = k.mem().r32(a[2] + i * 32 + 28);
        k.mem().map((uint32_t)m[0], (uint32_t)m[1], (uint8_t)(ip & 7));
        mem::GuestSpan buf(k.mem(), (uint32_t)m[0], (size_t)m[1], false, true);
        ssize_t got = hostio::pread(k.hfd(a[0]), buf.data(), (size_t)m[1], (off_t)m[2]);
        buf.done(got);
        if (got < 0) return Ret::fail(errno);
        if (stats::on) stats::fd_read(k.hfd(a[0]), (int64_t)m[2], (int64_t)m[1]);
        k.invalidate(k.task(), (uint32_t)m[0], (uint32_t)m[1], Kernel::Inval::Mmap);
        if (i == 0) k.shared_cache_base = (uint32_t)m[0];
    }
    return Ret::ok(0);
}

// --- sysctl: the OID tree lives in kern/sysctl.cpp ---
Ret put_out(Kernel& k, uint32_t oldp, uint32_t oldlenp, const void* data, uint32_t len) {
    if (!oldlenp) return Ret::ok(0);
    uint32_t cap = k.mem().r32(oldlenp);
    if (oldp) {
        if (cap < len) { k.mem().w32(oldlenp, len); return Ret::fail(ENOMEM); }
        k.mem().write(oldp, data, len);
    }
    k.mem().w32(oldlenp, len);
    return Ret::ok(0);
}

// CTL_NET.PF_ROUTE sysctls (getifaddrs' NET_RT_IFLIST, the NET_RT_DUMP routing table) are built in
// net/net.cpp. Without NET_RT_IFLIST getifaddrs() fails, and IPConfiguration's ifl_init() then frees
// an uninitialised pointer (configd: "pointer being freed was not allocated").
Ret sys_sysctl(Kernel& k, const uint32_t* a) {
    uint32_t namelen = a[1];
    int mib[12] = {};
    for (uint32_t i = 0; i < namelen && i < 12; i++) mib[i] = (int)k.mem().r32(a[0] + 4 * i);
    if (namelen == 6 && mib[0] == 4 && mib[1] == 17 && mib[2] == 0 && mib[4] >= 1 && mib[4] <= 3) {  // CTL_NET.PF_ROUTE: DUMP/FLAGS/IFLIST
        auto v = net::route_sysctl(mib[3], mib[4], mib[5]);   // net/: lo0 (+ en0 unless --net off)
        return put_out(k, a[2], a[3], v.data(), (uint32_t)v.size());
    }
    if (std::vector<uint8_t> kp; kern_proc_sysctl(k, mib, namelen, kp)) {   // kern.proc.pid / .all (kern/proc.cpp)
        return put_out(k, a[2], a[3], kp.data(), (uint32_t)kp.size());
    }
    return sysctl_dispatch(k, a);   // kern/sysctl.cpp
}

}  // namespace

// sigaltstack(const stack_t* ss, stack_t* oss): {ss_sp, ss_size, ss_flags}; SS_ONSTACK = 1, SS_DISABLE = 4,
// MINSIGSTKSZ = 32768 on ARM (xnu kern_sig.c).
static Ret sys_sigaltstack(Kernel& k, const uint32_t* a) {
    Thread& th = k.thread();
    uint32_t sp = k.cpu().reg(13);
    bool on = !(th.alt_flags & 4) && sp >= th.alt_sp && sp - th.alt_sp < th.alt_size;
    if (a[1]) {
        uint32_t o[3] = {th.alt_sp, th.alt_size, on ? 1u : th.alt_flags};
        if (!k.mem().write(a[1], o, 12)) return Ret::fail(EFAULT);
    }
    if (a[0]) {
        uint32_t n[3];
        if (!k.mem().read(a[0], n, 12)) return Ret::fail(EFAULT);
        if (on) return Ret::fail(EPERM);
        if (n[2] & ~4u) return Ret::fail(EINVAL);
        if (n[2] & 4) { th.alt_sp = 0; th.alt_size = 0; th.alt_flags = 4; }
        else {
            if (n[1] < 32768) return Ret::fail(ENOMEM);
            th.alt_sp = n[0]; th.alt_size = n[1]; th.alt_flags = 0;
        }
    }
    return Ret::ok(0);
}

// mincore(addr, len, vec): one byte per page, 1 = resident (every mapped page is).
static Ret sys_mincore(Kernel& k, const uint32_t* a) {
    uint32_t start = a[0] & ~mem::kPageMask, end = (a[0] + a[1] + mem::kPageMask) & ~mem::kPageMask;
    if (a[0] & mem::kPageMask) return Ret::fail(EINVAL);
    std::vector<uint8_t> v;
    for (uint32_t p = start; p != end; p += mem::kPageSize) {
        if (!k.mem().is_mapped(p)) return Ret::fail(ENOMEM);
        v.push_back(1);
    }
    if (!v.empty() && !k.mem().write(a[2], v.data(), (uint32_t)v.size())) return Ret::fail(EFAULT);
    return Ret::ok(0);
}

void register_bsd_misc(SyscallTable& t) {
    t.bsd[1] = sys_exit;
    // Credentials as set by setuid & co. (launchd drops jobs with UserName to that user); the host
    // side runs as one user and nothing is enforced.
    t.bsd[24] = [](Kernel& k, const uint32_t*) { return Ret::ok(k.task().uid); };    // getuid
    t.bsd[25] = [](Kernel& k, const uint32_t*) { return Ret::ok(k.task().euid); };   // geteuid
    t.bsd[36] = sys_zero;   // sync
    t.bsd[43] = [](Kernel& k, const uint32_t*) { return Ret::ok(k.task().egid); };   // getegid
    t.bsd[47] = [](Kernel& k, const uint32_t*) { return Ret::ok(k.task().gid); };    // getgid
    t.bsd[53] = sys_sigaltstack;
    t.bsd[78] = sys_mincore;
    t.bsd[203] = sys_zero;   // mlock
    t.bsd[204] = sys_zero;   // munlock
    t.bsd[324] = sys_zero;   // mlockall
    t.bsd[325] = sys_zero;   // munlockall
    t.bsd[60] = sys_umask;
    t.bsd[65] = sys_zero;   // msync
    t.bsd[73] = sys_munmap;
    t.bsd[74] = sys_mprotect;
    t.bsd[75] = sys_zero;   // madvise
    t.bsd[142] = sys_gethostuuid;
    t.bsd[116] = sys_gettimeofday;
    t.bsd[169] = sys_csops;
    t.bsd[197] = sys_mmap;
    t.bsd[202] = sys_sysctl;
    t.bsd[294] = sys_shared_region_check_np;
    t.bsd[295] = sys_shared_region_map_np;
}

}  // namespace kern
