// BSD process / memory / misc syscalls.
#include "abi64.h"
#include <sys/time.h>
#include <unistd.h>

#include <cerrno>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#include "kern/kernel.h"
#include "kern/abi64.h"
#include "profile/profile.h"
#include "net/net.h"
#include "net/wifi.h"
#include "kern/stats.h"
#include "kern/hostio.h"

namespace kern {
Ret sysctl_dispatch(Kernel& k, const uint32_t* a);   // kern/sysctl.cpp
Ret sysctl_dispatch_mib(Kernel& k, const int* mib, uint32_t namelen, const uint32_t* a);
bool sysctl_name2oid(const std::string& name, std::vector<int>& ids);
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
    if (k.trace) fprintf(stderr, "[mm] p%d mmap(0x%x, 0x%x, prot %u, flags 0x%x, fd %d, off 0x%llx) = 0x%x\n", k.task().pid, a[0], a[1], a[2], a[3], (int)a[4], (long long)off, r);
    // A mapping inside the shared region that map_file_tiger did not make: this task's shared-region code may differ.
    if (!err && !k.shared_cache_base && (a[2] & 4) && r < kSharedRegionHi && r + a[1] > kSharedRegionLo && !k.mem().sc_private.exchange(true))
        fprintf(stderr, "[jit] pid %d: mmap 0x%x+0x%x inside the shared region: this task leaves the shared JIT space\n", k.task().pid, r, a[1]);
    static const bool maplog = getenv("IOSUSER_MAPLOG") != nullptr;   // debug: executable file mappings (sharing study)
    if (maplog && !err && (int)a[4] >= 0 && (a[2] & 4)) {
        FileRef f = k.task().fds.get((int)a[4]);
        fprintf(stderr, "[maplog] pid %d exe %s map 0x%08x-0x%08x off 0x%llx %s\n", k.task().pid, k.task().exe.c_str(), r, r + a[1], (long long)off, f ? f->gpath.c_str() : "?");
    }
    if (!err && (int)a[4] >= 0 && (a[2] & 4) && (!k.task().bkpt_pending.empty() || !k.task().bkpts.empty()))
        k.rearm_breakpoints(k.task(), r, r + a[1]);   // IOSUSER_BKPT in a plug-in mapped now
    // No shared cache (iPhone OS 1.x): dyld maps libSystem from its file, so its SWP spin locks / unbarriered unlock
    // get the same rewrite the cache template gets (Kernel::patch_swp), on this task's private copy of the text.
    if (!err && (int)a[4] >= 0 && (a[2] & 4) && !k.shared_cache_base) {
        FileRef f = k.task().fds.get((int)a[4]);
        static const std::string lib = "/usr/lib/libSystem.B.dylib";
        if (f && f->gpath.size() >= lib.size() && f->gpath.compare(f->gpath.size() - lib.size(), lib.size(), lib) == 0) {
            k.patch_swp(k.mem(), r, r + a[1]);
            k.invalidate(k.task(), r, a[1], Kernel::Inval::Mmap);
        }
        static const std::string mis = "/usr/lib/libmis.dylib";   // signature check stub (Kernel::patch_mis_file)
        if (f && f->gpath.size() >= mis.size() && f->gpath.compare(f->gpath.size() - mis.size(), mis.size(), mis) == 0) {
            k.patch_mis_file(k.mem(), k.hfd((int)a[4]), r, (uint64_t)off, a[1]);
            k.invalidate(k.task(), r, a[1], Kernel::Inval::Mmap);
        }
    }
    return err ? Ret::fail(err) : Ret::ok(r);
}
Ret sys_munmap(Kernel& k, const uint32_t* a) {
    k.check_stack_unmap(k.task(), a[0], a[1], "munmap");
    if (k.trace) fprintf(stderr, "[mm] p%d munmap(0x%x, 0x%x)\n", k.task().pid, a[0], a[1]);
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
    // xnu-2422+ (iOS 7) adds 9 SET_STATUS, 10 BLOB, 11 IDENTITY, 12 CLEARINSTALLER, 13 CLEARPLATFORM, 14 TEAMID.
    if (op > 8 && !(profile::ios7plus() && op <= 14)) return Ret::fail(EINVAL);
    if (op == 7) return net::wifi::csops_entitlements(k, a);   // CS_OPS_ENTITLEMENTS_BLOB (net/wifi.cpp)
    if (op == 11) return net::wifi::csops_identity(k, a);
    if (op == 14) return Ret::fail(ENOENT);                     // TEAMID: Apple's own binaries carry none
    if (op == 10) return Ret::fail(EINVAL);                     // BLOB: no CodeDirectory handed out
    if (op == 9 || op == 12 || op == 13) return Ret::ok(0);
    std::lock_guard<std::mutex> g(k.ipc.mu);
    Task* t = a[0] ? k.find_task((int)a[0]) : &k.task();
    if (!t || (t->reaped && t != &k.task())) return Ret::fail(ESRCH);
    switch (op) {
    case 0: {   // CS_OPS_STATUS: the flags word
        // iOS 8+ (xnu-2782): CS_PLATFORM_BINARY (0x4000000) for Apple's own binaries (cdhash in the kernel trust
        // cache): everything from the OS image, not apps installed under /var. iOS 9 launchd panics unless the
        // tasks it boots carry it ("boot task is not a platform binary").
        uint32_t f = t->csflags;
        if (profile::ios8plus() && (f & 1) && t->exe.compare(0, 5, "/var/") != 0 && t->exe.compare(0, 13, "/private/var/") != 0)
            f |= 0x4000000;
        return k.mem().write(addr, &f, 4) ? Ret::ok(0) : Ret::fail(EFAULT);
    }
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
    if (k.mem().is64) {   // 64-bit task: the arm64 cache, as a 64-bit address
        if (!k.cache_lo64) return Ret::fail(EINVAL);
        uint64_t b = abi64::va(k.cache_lo64);
        return k.mem().write(a[0], &b, 8) ? Ret::ok(0) : Ret::fail(EFAULT);
    }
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
        if (k.trace) fprintf(stderr, "[mm]   map_np %u: addr 0x%llx size 0x%llx off 0x%llx init 0x%x\n", i, (unsigned long long)m[0],
                             (unsigned long long)m[1], (unsigned long long)m[2], ip);
        // 32-bit guest: a mapping must fit below 4 GB (garbage records must fail, not size a host buffer).
        if (!k.mem().is64 && (!m[1] || m[0] + m[1] > 0x100000000ull)) return Ret::fail(EINVAL);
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
// iPhone OS 1.x (xnu-933, Tiger-style shared regions). shared_region_map_file_np(fd, count,
// shared_file_mapping_np[] {u32 address, u32 size, u32 file_offset, u32 max_prot, u32 init_prot}, u64* slide_p):
// dyld maps a split-seg dylib's segments at their preferred addresses in the shared region
// (text 0x30000000-0x37ffffff, data 0x38000000-0x3fffffff). init_prot bit 0x10 (VM_PROT_ZF) is zero fill, 0x8
// (VM_PROT_COW) copy on write. Every task has its own memory here, so a private copy is the same thing. A range
// already in use fails (EINVAL, as map_shared_file's KERN_FAILURE) unless slide_p allows a slide; dyld then
// privatizes (300) and retries.
// iPhone OS 2.x (xnu-1228 embedded) dyld calls 295 (shared_region_map_np) with the same 20-byte records and three
// arguments (r3 is whatever the caller left there, often the first address): no slide pointer, so an occupied range
// fails and dyld loads that image privately.
static Ret map_file_tiger(Kernel& k, const uint32_t* a, uint32_t slide_p) {
    const uint32_t n = a[1];
    if (n == 0 || n > 64) return Ret::fail(EINVAL);
    struct M { uint32_t addr, size, off, prot; bool zf; };
    std::vector<M> ms;
    for (uint32_t i = 0; i < n; i++) {
        uint32_t m[5];   // 1.x: 32-bit fields, 20 bytes each
        if (!k.mem().read(a[2] + i * 20, m, 20)) return Ret::fail(EFAULT);
        if (k.trace) fprintf(stderr, "[mm]   map_file_np %u: addr 0x%x size 0x%x off 0x%x max %u init 0x%x\n", i, m[0], m[1], m[2], m[3], m[4]);
        if ((m[0] & 0xfff) || (uint64_t)m[0] + m[1] > 0x100000000ull) return Ret::fail(EINVAL);
        ms.push_back({m[0], (m[1] + 0xfffu) & ~0xfffu, m[2], m[4] & 7, (m[4] & 0x10) != 0});
    }
    auto fits = [&](uint32_t slide) {
        for (const M& m : ms) {
            uint64_t s = (uint64_t)m.addr + slide;
            if (s + m.size > 0x100000000ull) return false;
            for (uint64_t p = s; p < s + m.size; p += 0x1000) if (k.mem().is_mapped((uint32_t)p)) return false;
        }
        return true;
    };
    uint32_t slide = 0;
    if (!fits(0)) {
        if (!slide_p) return Ret::fail(EINVAL);
        bool ok = false;   // the caller allows a slide: keep the layout, stay inside the shared region
        for (slide = 0x100000; slide < 0x10000000; slide += 0x100000) {
            bool in = true;
            for (const M& m : ms) if ((uint64_t)m.addr + slide + m.size > 0x40000000ull) in = false;
            if (!in) break;
            if (fits(slide)) { ok = true; break; }
        }
        if (!ok) return Ret::fail(EINVAL);
    }
    int hfd = k.hfd(a[0]);
    for (const M& m : ms) {
        const uint32_t at = m.addr + slide;
        // The fill and the host patches below are not guest stores into shared code (GuestMem::write_fault).
        struct HostLoad { mem::GuestMem& g; explicit HostLoad(mem::GuestMem& mm) : g(mm) { g.host_loading = true; } ~HostLoad() { g.host_loading = false; } } hl(k.mem());
        k.mem().map(at, m.size, (uint8_t)(m.prot | 2));   // writable while filled
        if (!m.zf && m.size) {
            mem::GuestSpan buf(k.mem(), at, (size_t)m.size, false, true);
            ssize_t got = hostio::pread(hfd, buf.data(), (size_t)m.size, (off_t)m.off);
            buf.done(got);
            if (got < 0) return Ret::fail(errno);
            if (stats::on) stats::fd_read(hfd, (int64_t)m.off, (int64_t)m.size);
        }
        k.mem().protect(at, m.size, (uint8_t)m.prot);
        if (m.prot & 4) {
            FileRef f = k.task().fds.get((int)a[0]);
            static const std::string lib = "/usr/lib/libSystem.B.dylib";   // same rewrite as sys_mmap
            if (f && f->gpath.size() >= lib.size() && f->gpath.compare(f->gpath.size() - lib.size(), lib.size(), lib) == 0)
                k.patch_swp(k.mem(), at, at + m.size);
            static const std::string lk = "/LayerKit.framework/LayerKit";
            if (f && f->gpath.size() >= lk.size() && f->gpath.compare(f->gpath.size() - lk.size(), lk.size(), lk) == 0)
                k.patch_layerkit1(k.mem(), at, at + m.size);
            static const std::string mis = "/usr/lib/libmis.dylib";
            if (f && f->gpath.size() >= mis.size() && f->gpath.compare(f->gpath.size() - mis.size(), mis.size(), mis) == 0)
                k.patch_mis_file(k.mem(), hfd, at, (uint64_t)m.off, m.size);
            static const std::string qc = "/QuartzCore.framework/QuartzCore";
            if (f && f->gpath.size() >= qc.size() && f->gpath.compare(f->gpath.size() - qc.size(), qc.size(), qc) == 0)
                k.patch_quartzcore2(k.mem(), at, at + m.size);
            if (!k.task().bkpt_pending.empty() || !k.task().bkpts.empty()) k.rearm_breakpoints(k.task(), at, at + m.size);
        }
        k.invalidate(k.task(), at, m.size, Kernel::Inval::Mmap);
    }
    if (slide && !k.shared_cache_base && !k.mem().sc_private.exchange(true))   // a slid dylib: not at the address the others have
        fprintf(stderr, "[jit] pid %d: shared region mapping slid by 0x%x: this task leaves the shared JIT space\n", k.task().pid, slide);
    if (k.trace) fprintf(stderr, "[mm] shared_region_map (tiger)(fd %d, %u mappings @0x%x) slide 0x%x\n", (int)a[0], n, ms[0].addr, slide);
    if (slide_p) { uint64_t s = slide; k.mem().write(slide_p, &s, 8); }
    return Ret::ok(0);
}
Ret sys_shared_region_map_file_np(Kernel& k, const uint32_t* a) { return map_file_tiger(k, a, a[3]); }
Ret sys_shared_region_map_np_v2(Kernel& k, const uint32_t* a) { return map_file_tiger(k, a, 0); }
// shared_region_make_private_np(rangeCount, ranges): the shared region is already private to each task.
Ret sys_shared_region_make_private_np(Kernel&, const uint32_t*) { return Ret::ok(0); }

// --- sysctl: the OID tree lives in kern/sysctl.cpp ---
Ret put_out(Kernel& k, uint32_t oldp, uint32_t oldlenp, const void* data, uint32_t len) {
    if (!oldlenp) return Ret::ok(0);
    uint32_t cap = abi64::rd_size(k.mem(), oldlenp);
    if (oldp) {
        if (cap < len) { abi64::wr_size(k.mem(), oldlenp, len); return Ret::fail(ENOMEM); }
        k.mem().write(oldp, data, len);
    }
    abi64::wr_size(k.mem(), oldlenp, len);
    return Ret::ok(0);
}

// CTL_NET.PF_ROUTE sysctls (getifaddrs' NET_RT_IFLIST, the NET_RT_DUMP routing table) are built in
// net/net.cpp. Without NET_RT_IFLIST getifaddrs() fails, and IPConfiguration's ifl_init() then frees
// an uninitialised pointer (configd: "pointer being freed was not allocated").
static Ret sysctl_mib(Kernel& k, const int* mib, uint32_t namelen, const uint32_t* a);
Ret sys_sysctl(Kernel& k, const uint32_t* a) {
    uint32_t namelen = a[1];
    if (namelen < 1 || namelen > 12) return Ret::fail(EINVAL);
    int mib[12] = {};
    for (uint32_t i = 0; i < namelen; i++) mib[i] = (int)k.mem().r32(a[0] + 4 * i);
    Ret r = sysctl_mib(k, mib, namelen, a);
    if (r.err == ENOENT && k.trace) {
        fprintf(stderr, "[sysctl] %d mib", k.task().pid);
        for (uint32_t i = 0; i < namelen; i++) fprintf(stderr, " %d", mib[i]);
        fprintf(stderr, " -> ENOENT\n");
    }
    return r;
}
// sysctlbyname(name, namelen, old, oldlenp, new, newlen) (xnu-2782, syscall 274): name2oid, then sysctl.
Ret sysctlbyname_impl(Kernel& k, const uint32_t* a) {
    if (a[1] < 1 || a[1] > 1024) return Ret::fail(EINVAL);
    std::string name = k.mem().read_str(a[0], a[1]);
    while (!name.empty() && name.back() == 0) name.pop_back();
    std::vector<int> ids;
    if (!sysctl_name2oid(name, ids)) {
        if (k.trace) fprintf(stderr, "[sysctl] %d sysctlbyname(%s) -> ENOENT\n", k.task().pid, name.c_str());
        return Ret::fail(ENOENT);
    }
    return sysctl_mib(k, ids.data(), (uint32_t)ids.size(), a);
}
static Ret sysctl_mib(Kernel& k, const int* mib, uint32_t namelen, const uint32_t* a) {
    if (namelen == 6 && mib[0] == 4 && mib[1] == 17 && mib[2] == 0 && mib[4] >= 1 && mib[4] <= 3) {  // CTL_NET.PF_ROUTE: DUMP/FLAGS/IFLIST
        auto v = net::route_sysctl(mib[3], mib[4], mib[5]);   // net/: lo0 (+ en0 unless --net off)
        return put_out(k, a[2], a[3], v.data(), (uint32_t)v.size());
    }
    if (std::vector<uint8_t> kp; kern_proc_sysctl(k, mib, namelen, kp)) {   // kern.proc.pid / .all (kern/proc.cpp)
        return put_out(k, a[2], a[3], kp.data(), (uint32_t)kp.size());
    }
    return sysctl_dispatch_mib(k, mib, namelen, a);   // kern/sysctl.cpp
}

}  // namespace

Ret sys_sysctlbyname(Kernel& k, const uint32_t* a) { return sysctlbyname_impl(k, a); }   // ios8_table

// sigaltstack(const stack_t* ss, stack_t* oss): {ss_sp, ss_size, ss_flags}; SS_ONSTACK = 1, SS_DISABLE = 4,
// MINSIGSTKSZ = 32768 on ARM (xnu kern_sig.c).
static Ret sys_sigaltstack(Kernel& k, const uint32_t* a) {
    Thread& th = k.thread();
    // LP64 stack_t: {u64 ss_sp, u64 ss_size, i32 ss_flags} (24 bytes); ss_sp kept as a window offset.
    const bool lp = k.mem().is64;
    uint32_t sp = lp ? (uint32_t)k.cpu().xreg(31) : k.cpu().reg(13);
    bool on = !(th.alt_flags & 4) && sp >= th.alt_sp && sp - th.alt_sp < th.alt_size;
    if (a[1]) {
        if (lp) {
            uint32_t o[6] = {th.alt_sp, th.alt_sp ? 1u : 0u, th.alt_size, 0, on ? 1u : th.alt_flags, 0};
            if (!k.mem().write(a[1], o, 24)) return Ret::fail(EFAULT);
        } else {
            uint32_t o[3] = {th.alt_sp, th.alt_size, on ? 1u : th.alt_flags};
            if (!k.mem().write(a[1], o, 12)) return Ret::fail(EFAULT);
        }
    }
    if (a[0]) {
        uint32_t n[6];
        if (!k.mem().read(a[0], n, lp ? 24 : 12)) return Ret::fail(EFAULT);
        if (lp) { n[0] = (uint32_t)abi64::win(n[0] | (uint64_t)n[1] << 32); n[1] = n[2]; n[2] = n[4]; }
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

void register_bsd_misc_ios1(SyscallTable& t) {   // 299/300 are psynch rwlock calls from iOS 4 on
    t.bsd[299] = sys_shared_region_map_file_np;
    t.bsd[300] = sys_shared_region_make_private_np;
    t.bsd_names[299] = "shared_region_map_file_np";
    t.bsd_names[300] = "shared_region_make_private_np";
}
void register_bsd_misc_ios2(SyscallTable& t) {   // 295 with 1.x-style records; 294 stays (no shared cache: EINVAL)
    t.bsd[295] = sys_shared_region_map_np_v2;
}

}  // namespace kern
