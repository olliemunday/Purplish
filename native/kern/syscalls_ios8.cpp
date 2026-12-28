// iOS 8.x (xnu-2782/2783) syscall table: the iOS 7 table plus the deltas the 12A365 boot needs.
// Numbers from xnu-2782.1.97 (OS X 10.10) bsd/kern/syscalls.master, which iOS 8 shares. The pthread / workqueue
// syscalls now live in the pthread kext (libpthread-105 kern/); bsdthread_register still reports no features, so
// libpthread and libdispatch keep the legacy (iOS 7) workqueue path.
#include "kern/kernel.h"
#include "kern/task.h"
#include "profile/profile.h"

#include <sys/socket.h>
#include <atomic>
#include <cerrno>

namespace kern {

Ret sys_sysctlbyname(Kernel& k, const uint32_t* a);   // kern/bsd_misc.cpp


namespace {

Ret call(Kernel& k, int num, const uint32_t* a) { return ios7_table().bsd.at(num)(k, a); }

// *at() path: an absolute path, or one relative to AT_FDCWD (-2), is passed through; one relative to a directory
// fd is joined to the guest path that fd was opened with and written below the caller's stack pointer (free stack:
// this thread is in the syscall), `slot` keeping two such paths apart. The path handlers then resolve it as usual.
bool at_path(Kernel& k, int32_t dirfd, uint32_t pa, int slot, uint32_t& out, int& err) {
    out = pa;
    if (dirfd == -2 || !pa) return true;
    std::string rel = k.str(pa);
    if (!rel.empty() && rel[0] == '/') return true;
    FileRef f = k.task().fds.get(dirfd);
    if (!f) { err = EBADF; return false; }
    if (f->gpath.empty()) { err = ENOTDIR; return false; }
    std::string full = f->gpath + (f->gpath.back() == '/' ? "" : "/") + rel;
    if (full.size() >= 1024) { err = ENAMETOOLONG; return false; }
    uint32_t sp = k.cpu().is64() ? (uint32_t)k.cpu().xreg(31) : k.cpu().reg(13);
    out = (sp - 256 - 1024 * (uint32_t)(slot + 1)) & ~15u;
    if (!k.mem().write(out, full.c_str(), full.size() + 1)) { err = EFAULT; return false; }
    return true;
}

// One-path *at(fd, path, rest...) -> base(path, rest...).
template <int Base> Ret at1(Kernel& k, const uint32_t* a) {
    uint32_t b[8] = {};
    int err = 0;
    if (!at_path(k, (int32_t)a[0], a[1], 0, b[0], err)) return Ret::fail(err);
    for (int i = 1; i < 7; i++) b[i] = a[i + 1];
    return call(k, Base, b);
}

constexpr uint32_t kAtSymlinkNofollow = 0x20, kAtRemovedir = 0x80;

Ret sys_fchmodat(Kernel& k, const uint32_t* a) { return at1<15>(k, a); }                   // chmod (flag ignored)
Ret sys_faccessat(Kernel& k, const uint32_t* a) { return at1<33>(k, a); }                  // access (AT_EACCESS ignored)
Ret sys_mkdirat(Kernel& k, const uint32_t* a) { return at1<136>(k, a); }
Ret sys_readlinkat(Kernel& k, const uint32_t* a) { return at1<58>(k, a); }
Ret sys_getattrlistat(Kernel& k, const uint32_t* a) { return at1<220>(k, a); }
Ret sys_openat(Kernel& k, const uint32_t* a) { return at1<5>(k, a); }
Ret sys_openat_nocancel(Kernel& k, const uint32_t* a) { return at1<398>(k, a); }
Ret sys_fchownat(Kernel& k, const uint32_t* a) { return (a[4] & kAtSymlinkNofollow) ? at1<364>(k, a) : at1<16>(k, a); }
Ret sys_fstatat(Kernel& k, const uint32_t* a) { return (a[3] & kAtSymlinkNofollow) ? at1<190>(k, a) : at1<188>(k, a); }
Ret sys_fstatat64(Kernel& k, const uint32_t* a) { return (a[3] & kAtSymlinkNofollow) ? at1<340>(k, a) : at1<338>(k, a); }
Ret sys_unlinkat(Kernel& k, const uint32_t* a) { return (a[2] & kAtRemovedir) ? at1<137>(k, a) : at1<10>(k, a); }
// symlinkat(path1, fd, path2) -> symlink(path1, path2): only path2 is relative to fd.
Ret sys_symlinkat(Kernel& k, const uint32_t* a) {
    uint32_t b[8] = {a[0]};
    int err = 0;
    if (!at_path(k, (int32_t)a[1], a[2], 0, b[1], err)) return Ret::fail(err);
    return call(k, 57, b);
}
// renameat(fromfd, from, tofd, to) -> rename(from, to); linkat(fd1, p1, fd2, p2, flag) -> link(p1, p2).
template <int Base> Ret at2(Kernel& k, const uint32_t* a) {
    uint32_t b[8] = {};
    int err = 0;
    if (!at_path(k, (int32_t)a[0], a[1], 0, b[0], err) || !at_path(k, (int32_t)a[2], a[3], 1, b[1], err)) return Ret::fail(err);
    return call(k, Base, b);
}
Ret sys_renameat(Kernel& k, const uint32_t* a) { return at2<128>(k, a); }
Ret sys_linkat(Kernel& k, const uint32_t* a) { return at2<9>(k, a); }

// Guarded variants (fd guards are not modeled, as guarded_open_np 441): the plain call without the guard argument.
// guarded_open_dprotected_np(path, guard, guardflags, flags, dpclass, dpflags, mode) -> open(path, flags, mode)
Ret sys_guarded_open_dprotected(Kernel& k, const uint32_t* a) { uint32_t b[8] = {a[0], a[3], a[6]}; return call(k, 5, b); }
// guarded_write_np(fd, guard, buf, nbyte) -> write; guarded_writev_np(fd, guard, iov, cnt) -> writev
Ret sys_guarded_write(Kernel& k, const uint32_t* a) { uint32_t b[8] = {a[0], a[2], a[3]}; return call(k, 4, b); }
Ret sys_guarded_writev(Kernel& k, const uint32_t* a) { uint32_t b[8] = {a[0], a[2], a[3]}; return call(k, 121, b); }
// guarded_pwrite_np(fd, guard, buf, nbyte, off) -> pwrite(fd, buf, nbyte, off): off arrives as a[4], a[5]
// (arm32 register pair; A64 repacked in kern/abi64.cpp).
Ret sys_guarded_pwrite(Kernel& k, const uint32_t* a) { uint32_t b[8] = {a[0], a[2], a[3], a[4], a[5]}; return call(k, 154, b); }

// connectx(s, src, srclen, dsts, dstlen, ifscope, associd, connid_t* cid) (xnu-2782 uipc_syscalls.c): CFNetwork's
// TCP connects. One TCP/UDP association per socket here (no MPTCP): an optional bind to src, connect to the
// destination (EINPROGRESS for a non-blocking socket, as connect), connection id 1. ifscope (bound interface)
// is not modeled: there is one interface. An ENOSYS here left every iOS 8 HTTP(S) request to time out.
Ret sys_connectx(Kernel& k, const uint32_t* a) {
    const uint32_t s = a[0], src = a[1], srclen = a[2], dst = a[3], dstlen = a[4], cidp = a[7];
    if (!dst || !dstlen) return Ret::fail(EINVAL);
    if (src && srclen) {
        uint32_t b[8] = {s, src, srclen};
        Ret r = call(k, 104, b);   // bind
        if (r.err) return r;
    }
    uint32_t b[8] = {s, dst, dstlen};
    Ret r = call(k, 98, b);        // connect
    if ((!r.err || r.err == EINPROGRESS) && cidp) {
        const uint32_t one = 1;
        if (!k.mem().write(cidp, &one, 4)) return Ret::fail(EFAULT);
    }
    return r;
}

// necp_match_policy's parameters (iOS 9: {u8 type, u32 length, value} packed): is the remote address (13,
// necp_policy_condition_addr {u8 prefix, sockaddr}) loopback, or the bound interface (9, a name) lo0?
bool necp_to_loopback(Kernel& k, uint32_t params, uint32_t size) {
    uint8_t p[1024];
    if (!params || size > sizeof p || !k.mem().read(params, p, size)) return false;
    for (uint32_t o = 0; o + 5 <= size;) {
        uint32_t len;
        memcpy(&len, p + o + 1, 4);
        const uint8_t* v = p + o + 5;
        if (len > size - o - 5) break;
        if (p[o] == 9 && len >= 3 && !memcmp(v, "lo0", 3) && (len == 3 || !v[3])) return true;
        if (p[o] == 13 && len >= 1 + 16) {
            if (v[2] == AF_INET) return v[1 + 4] == 127;
            if (v[2] == 30 /* AF_INET6 */ && len >= 1 + 28) {
                static const uint8_t one[16] = {0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 1};
                return !memcmp(v + 1 + 8, one, 16);
            }
        }
        o += 5 + len;
    }
    return false;
}

}  // namespace

const SyscallTable& ios8_table() {
    static SyscallTable t = [] {
        SyscallTable s = ios7_table();
        // sysctlbyname(name, namelen, old, oldlenp, new, newlen): libc's sysctlbyname now traps directly.
        s.bsd[274] = sys_sysctlbyname;
        s.bsd_names[274] = "sysctlbyname";
        // bsdthread_ctl(cmd, arg1, arg2, arg3) (pthread kext _bsdthread_ctl): QoS set/get and overrides. QoS is not
        // modeled, so the set / override commands succeed as no-ops; libdispatch and libxpc start and end QoS
        // overrides around every message regardless of the features bsdthread_register reported.
        s.bsd[478] = [](Kernel&, const uint32_t* a) {
            switch (a[0]) {
            case 0x10: case 0x40: case 0x80: case 0x100: case 0x200: case 0x400: return Ret::ok(0);
            default: return Ret::fail(EINVAL);
            }
        };
        s.bsd_names[478] = "bsdthread_ctl";
        // coalition(op, uint64_t* cid, flags): launchd puts every job in a coalition. Not modeled: CREATE (1) hands
        // out a fresh id, TERMINATE (2) and REAP (3) succeed.
        s.bsd[458] = [](Kernel& k, const uint32_t* a) {
            static std::atomic<uint64_t> next{2};   // 1 is the kernel's (init) coalition
            switch (a[0]) {
            case 1: {
                uint64_t id = next++;
                return k.mem().write(a[1], &id, 8) ? Ret::ok(0) : Ret::fail(EFAULT);
            }
            case 2: case 3: return Ret::ok(0);
            default: return Ret::fail(EINVAL);
            }
        };
        s.bsd_names[458] = "coalition";
        // system_override(uint64_t timeout, uint64_t flags) (xnu-2782 kern_overrides.c): launchd lifts I/O and CPU
        // throttling for the shutdown and asserts on failure (an ENOSYS here crashed pid 1 before the spinner).
        // Neither throttle is modeled: valid flags (IO_THROTTLE 1 | CPU_THROTTLE 2, not 0) succeed.
        s.bsd[454] = [](Kernel&, const uint32_t* a) {
            uint32_t flags = a[1];
            return flags == 0 || (flags & ~3u) ? Ret::fail(EINVAL) : Ret::ok(0);
        };
        s.bsd_names[454] = "system_override";
        struct { int n; BsdFn f; const char* name; } at[] = {
            {463, sys_openat, "openat"}, {464, sys_openat_nocancel, "openat_nocancel"}, {465, sys_renameat, "renameat"},
            {466, sys_faccessat, "faccessat"}, {467, sys_fchmodat, "fchmodat"}, {468, sys_fchownat, "fchownat"},
            {469, sys_fstatat, "fstatat"}, {470, sys_fstatat64, "fstatat64"}, {471, sys_linkat, "linkat"},
            {472, sys_unlinkat, "unlinkat"}, {473, sys_readlinkat, "readlinkat"}, {474, sys_symlinkat, "symlinkat"},
            {475, sys_mkdirat, "mkdirat"}, {476, sys_getattrlistat, "getattrlistat"},
            {484, sys_guarded_open_dprotected, "guarded_open_dprotected_np"}, {485, sys_guarded_write, "guarded_write_np"},
            {486, sys_guarded_pwrite, "guarded_pwrite_np"}, {487, sys_guarded_writev, "guarded_writev_np"},
        };
        for (auto& e : at) { s.bsd[e.n] = e.f; s.bsd_names[e.n] = e.name; }
        // mremap_encrypted(addr, len, cryptid, cputype, cpusubtype): dyld asks for FairPlay-encrypted segments to be
        // decrypted in place. Binaries here are plaintext (cryptid 0 or already decrypted): nothing to do.
        s.bsd[489] = [](Kernel&, const uint32_t*) { return Ret::ok(0); };
        s.bsd_names[489] = "mremap_encrypted";
        // necp_match_policy(parameters, size, returned_result): no NECP policies are installed, so (as xnu with none)
        // the 40-byte necp_aggregate_result is all zero: routing_result NECP_KERNEL_POLICY_RESULT_NONE.
        s.bsd[460] = [](Kernel& k, const uint32_t* a) {
            // iOS 9 (xnu-3248) widened necp_aggregate_result to 0xd0 bytes; routed_interface_index sits at +0x28.
            // libnetwork's nw_path_network_is_satisfied_update_reason marks a path unsatisfied when it is 0 and the
            // path cannot span interfaces, so every SCNetworkReachability flags word came back 0. The default
            // route runs over en0 (net.cpp Ifc index 2), a loopback destination over lo0 (1): with en0 there,
            // iOS 9 CFNetwork dropped every http://127.0.0.1 load.
            uint8_t z[0xd0] = {};
            size_t n = 40;
            if (profile::ios9plus()) { n = sizeof z; z[0x28] = necp_to_loopback(k, a[0], a[1]) ? 1 : 2; }
            if (a[2] && !k.mem().write(a[2], z, n)) return Ret::fail(EFAULT);
            return Ret::ok(0);
        };
        s.bsd_names[460] = "necp_match_policy";
        s.bsd[447] = sys_connectx;
        s.bsd_names[447] = "connectx";
        // disconnectx(s, associd, connid): the socket's one connection: shutdown both ways.
        s.bsd[448] = [](Kernel& k, const uint32_t* a) {
            uint32_t b[8] = {a[0], 2};
            Ret r = call(k, 134, b);
            return r.err == ENOTCONN ? Ret::ok(0) : r;
        };
        s.bsd_names[448] = "disconnectx";
        s.bsd[477] = [](Kernel&, const uint32_t*) { return Ret::ok(0); };   // proc_trace_log(pid, uniqueid)
        s.bsd_names[477] = "proc_trace_log";
        return s;
    }();
    return t;
}

}  // namespace kern
