// xnu-1504 (iOS 4.x) base syscall table. ios6_table (kern/syscalls_ios6.cpp) starts from it and
// overrides the numbers that moved. Only iOS 6.1.3 is a supported profile; this is the shared base.
#include "kern/kernel.h"

#include "kern/ios4_names.inc"
#include "kern/mig_names.inc"
#include "kern/sync.h"

namespace kern {

const SyscallTable& ios4_table() {
    static SyscallTable t = [] {
        SyscallTable s;
        s.bsd_names = {IOS4_BSD_NAMES};
        s.trap_names = {IOS4_TRAP_NAMES};
        s.mig_names = {MIG_NAMES};
        register_bsd_file(s);
        register_bsd_misc(s);
        register_bsd_thread(s);
        register_bsd_kqueue(s);
        register_bsd_proc(s);
        register_bsd_net(s);
        register_bsd_workq(s);
        register_bsd_extra(s);
        return s;
    }();
    return t;
}

// iOS 3.1.3 (xnu-1357), bring-up on branch ios-versions.
// iOS 3 __semwait_signal(cond, mutex, timeout, relative, const struct timespec* ts): 370, and
// 371 = _nocancel. The timeout is a pointer to a 32-bit {tv_sec, tv_nsec}, not values in r4-r6.
static Ret sys_semwait_signal_ios3(Kernel& k, const uint32_t* a) {
    int64_t sec = 0;
    int32_t nsec = 0;
    if (a[2] && a[4]) { sec = (int32_t)k.mem().r32(a[4]); nsec = (int32_t)k.mem().r32(a[4] + 4); }
    int e = semwait_signal(k, a[0], a[1], a[2] != 0, a[3] != 0, sec, nsec);
    return e ? Ret::fail(e) : Ret::ok(0);
}

// iOS 3.x (xnu-1357): the iOS 4 table plus deltas, from a diff of the libSystem syscall stubs
// (`mov r12,#n[; orr r12,#m]; svc 0x80`) of 7E18 against 8C148. Numbers not listed here match.
const SyscallTable& ios3_table() {
    static SyscallTable t = [] {
        SyscallTable s = ios4_table();
        // 334 / 423 are iOS 4's __semwait_signal(+_nocancel); iOS 3 has them at 370 / 371.
        s.bsd.erase(334);
        s.bsd.erase(423);
        s.bsd[370] = sys_semwait_signal_ios3;
        s.bsd[371] = sys_semwait_signal_ios3;
        s.bsd_names[370] = "__semwait_signal";
        s.bsd_names[371] = "__semwait_signal_nocancel";
        s.bsd_names.erase(334);
        s.bsd_names.erase(423);
        // fsgetpath: 427 in iOS 4; 7E18 has both 224 (__fsgetpath) and 427 (__fsgetpath_1).
        if (s.bsd.count(427)) { s.bsd[224] = s.bsd[427]; s.bsd_names[224] = "fsgetpath"; }
        return s;
    }();
    return t;
}

}  // namespace kern
