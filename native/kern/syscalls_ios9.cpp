// iOS 9.x (xnu-3248) syscall table: the iOS 8 table plus the xnu-3248 deltas. Numbers and arguments from
// xnu-3248.60.10 (OS X 10.11) bsd/kern/syscalls.master, which iOS 9 shares.
#include "kern/abi64.h"
#include "kern/kernel.h"
#include "kern/task.h"

#include <cerrno>

namespace kern {

namespace {

Ret call(Kernel& k, int num, const uint32_t* a) { return ios8_table().bsd.at(num)(k, a); }

// Scratch below the caller's stack pointer (free stack: this thread is in the syscall).
uint32_t scratch(Kernel& k, uint32_t size) {
    uint32_t sp = k.cpu().is64() ? (uint32_t)k.cpu().xreg(31) : k.cpu().reg(13);
    return (sp - 256 - size) & ~15u;
}

// connectx(s, const sa_endpoints_t* eps, associd, flags, iov, iovcnt, size_t* len, connid_t* cid) (xnu-3248
// uipc_syscalls.c; the argument list changed from xnu-2782). 32-bit sa_endpoints_t: {srcif, srcaddr, srcaddrlen,
// dstaddr, dstaddrlen}. One TCP/UDP association per socket (no MPTCP): an optional bind to srcaddr, connect to
// dstaddr (EINPROGRESS for a non-blocking socket, as connect), connection id 1. srcif (bound interface) is not
// modeled. Data in iov (TCP fast open / idempotent data) is written once the connect completes synchronously;
// otherwise *len reports 0 bytes sent and the caller writes it later.
Ret sys_connectx(Kernel& k, const uint32_t* a) {
    const uint32_t s = a[0], epsp = a[1], iov = a[4], iovcnt = a[5], lenp = a[6], cidp = a[7];
    // LP64: the two addresses are 8 bytes and aligned (40 bytes); their low words are the window offsets.
    const bool lp64 = k.mem().is64;
    uint32_t eps[10] = {};
    if (!epsp || !k.mem().read(epsp, eps, lp64 ? 40 : 20)) return Ret::fail(epsp ? EFAULT : EINVAL);
    const uint32_t src = eps[lp64 ? 2 : 1], srclen = eps[lp64 ? 4 : 2], dst = eps[lp64 ? 6 : 3], dstlen = eps[lp64 ? 8 : 4];
    if (!dst || !dstlen) return Ret::fail(EINVAL);
    if (src && srclen) {
        uint32_t b[8] = {s, src, srclen};
        Ret r = call(k, 104, b);   // bind
        if (r.err) return r;
    }
    uint32_t b[8] = {s, dst, dstlen};
    Ret r = call(k, 98, b);        // connect
    if (r.err && r.err != EINPROGRESS) return r;
    uint32_t sent = 0;
    if (!r.err && iov && iovcnt) {
        uint32_t w[8] = {s, iov, iovcnt};
        Ret wr = call(k, 121, w);  // writev
        if (!wr.err) sent = (uint32_t)wr.val;
    }
    const uint64_t sent64 = sent;   // size_t
    if (lenp && !k.mem().write(lenp, &sent64, lp64 ? 8 : 4)) return Ret::fail(EFAULT);
    const uint32_t one = 1;
    if (cidp && !k.mem().write(cidp, &one, 4)) return Ret::fail(EFAULT);
    return r;
}

// pselect(nd, in, ou, ex, const timespec* ts, const sigset_t* mask) -> select(nd, in, ou, ex, timeval*). The
// signal mask is not swapped in for the wait (signals are delivered at syscall return either way). Both structs are
// 16 bytes for a 64-bit task: with the 32-bit layout select read the microseconds from stale stack, EINVAL now and
// then, and CFFileDescriptor (CFNetwork file: loads) never polled again.
Ret sys_pselect(Kernel& k, const uint32_t* a) {
    uint32_t b[8] = {a[0], a[1], a[2], a[3], 0};
    if (a[4]) {
        int32_t ts[2];
        if (!abi64::read_tvs(k.mem(), a[4], ts, 1)) return Ret::fail(EFAULT);
        if (ts[1] < 0 || ts[1] >= 1000000000) return Ret::fail(EINVAL);
        int32_t tv[2] = {ts[0], ts[1] / 1000};
        b[4] = scratch(k, 16);
        if (!abi64::write_tvs(k.mem(), b[4], tv, 1)) return Ret::fail(EFAULT);
    }
    return call(k, 93, b);
}

}  // namespace

const SyscallTable& ios9_table() {
    static SyscallTable t = [] {
        SyscallTable s = ios8_table();
        // kevent_qos: iOS 9 libdispatch's only kevent call (ENOSYS left its manager spinning).
        s.bsd[374] = sys_kevent_qos;
        s.bsd_names[374] = "kevent_qos";
        s.bsd[447] = sys_connectx;
        s.bsd_names[447] = "connectx";
        s.bsd[394] = sys_pselect;
        s.bsd_names[394] = "pselect";
        s.bsd[395] = sys_pselect;
        s.bsd_names[395] = "pselect_nocancel";
        // kdebug_trace_string (178) / kdebug_trace64 (179): no tracing here, as kdebug_trace (180). The string call
        // returns a string id: 0 (none) is what xnu gives when tracing is off.
        s.bsd[178] = [](Kernel&, const uint32_t*) { return Ret::ok(0); };
        s.bsd_names[178] = "kdebug_trace_string";
        s.bsd[179] = [](Kernel&, const uint32_t*) { return Ret::ok(0); };
        s.bsd_names[179] = "kdebug_trace64";
        // usrctl(flags) (xnu-3248 kern_proc.c): the only flag is USRCTL_REPLY_ACK... nothing to model: succeed.
        s.bsd[445] = [](Kernel&, const uint32_t*) { return Ret::ok(0); };
        s.bsd_names[445] = "usrctl";
        // persona (494) and quotactl (165) are not configured in iOS 9 release kernels: ENOSYS, without the
        // unimplemented-call log line. work_interval_ctl (499) is not modeled (no CLPC): ENOTSUP, as a kernel
        // without the feature.
        s.bsd[494] = [](Kernel&, const uint32_t*) { return Ret::fail(ENOSYS); };
        s.bsd_names[494] = "persona";
        s.bsd[165] = [](Kernel&, const uint32_t*) { return Ret::fail(ENOSYS); };
        s.bsd_names[165] = "quotactl";
        s.bsd[427] = sys_fsgetpath;   // file reference URLs (bsd_file.cpp)
        s.bsd_names[427] = "fsgetpath";
        s.bsd[499] = [](Kernel&, const uint32_t*) { return Ret::fail(ENOTSUP); };
        s.bsd_names[499] = "work_interval_ctl";
        return s;
    }();
    return t;
}

}  // namespace kern
