// iOS 7.x (xnu-2423) syscall table: the iOS 6 table plus the deltas the 11D257 boot needs.
// Numbers from xnu-2422 (OS X 10.9) bsd/kern/syscalls.master, which iOS 7 shares.
#include "kern/kernel.h"
#include "kern/task.h"

#include <cerrno>

namespace kern {

Ret sys_memorystatus_control10(Kernel& k, const uint32_t* a);   // proc.cpp

namespace {
// connectx(s, src, srclen, dsts, dstlen, ifscope, associd, connid_t* cid) (xnu-2422 uipc_syscalls.c, OS X 10.9 / iOS 7:
// MPTCP). CFNetwork's TCP connects on iOS 7.1 go through it; with ENOSYS every HTTP(S) request (Safari, Cydia's apt
// methods) stalled until it timed out. One association per socket here (no MPTCP): an optional bind to src, then
// connect to the destination (EINPROGRESS for a non-blocking socket, as connect); connection id 1. ifscope is not
// modeled (one interface). ios8_table() registers the same call.
Ret connectx7(Kernel& k, const uint32_t* a) {
    const SyscallTable& six = ios6_table();
    const uint32_t s = a[0], src = a[1], srclen = a[2], dst = a[3], dstlen = a[4], cidp = a[7];
    if (!dst || !dstlen) return Ret::fail(EINVAL);
    if (src && srclen) {
        uint32_t b[8] = {s, src, srclen};
        Ret r = six.bsd.at(104)(k, b);   // bind
        if (r.err) return r;
    }
    uint32_t b[8] = {s, dst, dstlen};
    Ret r = six.bsd.at(98)(k, b);        // connect
    if ((!r.err || r.err == EINPROGRESS) && cidp) {
        const uint32_t one = 1;
        if (!k.mem().write(cidp, &one, 4)) return Ret::fail(EFAULT);
    }
    return r;
}
}  // namespace

const SyscallTable& ios7_table() {
    static SyscallTable t = [] {
        SyscallTable s = ios6_table();
        // guarded_kqueue_np(guard*, guardflags): a kqueue with an fd guard. Guards are not modeled
        // (same as guarded_open_np / guarded_close_np 441/442), so it is plain kqueue().
        s.bsd[443] = s.bsd.at(362);
        s.bsd[444] = [](Kernel&, const uint32_t*) { return Ret::ok(0); };   // change_fdguard_np
        s.bsd[440] = sys_memorystatus_control10;   // proc.cpp: which app is on screen, for the memory governor
        s.bsd[446] = [](Kernel&, const uint32_t*) { return Ret::ok(0); };   // proc_rlimit_control
        s.bsd[447] = connectx7;
        // disconnectx(s, associd, connid): the socket's one connection: shutdown both ways.
        s.bsd[448] = [](Kernel& k, const uint32_t* a) {
            uint32_t b[8] = {a[0], 2};
            Ret r = ios6_table().bsd.at(134)(k, b);   // shutdown(s, SHUT_RDWR)
            return r.err == ENOTCONN ? Ret::ok(0) : r;
        };
        s.bsd_names[447] = "connectx";
        s.bsd_names[448] = "disconnectx";
        s.bsd_names[443] = "guarded_kqueue_np";
        s.bsd_names[444] = "change_fdguard_np";
        s.bsd_names[446] = "proc_rlimit_control";
        return s;
    }();
    return t;
}

}  // namespace kern
