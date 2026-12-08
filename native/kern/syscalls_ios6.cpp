// iOS 6.x (xnu-2107) syscall table: the iOS 4 table plus deltas, from a diff of the libsystem_kernel
// syscall stubs (`mov r12,#n[; orr r12,#m]; svc 0x80`) of 10B329 against 8C148. Almost every number
// is unchanged (stat/statfs/getfsstat already used the 64-bit variants at 338..347 in iOS 4).
// New in iOS 6: psynch_* pthreads support (301..312), process_policy 323, ledger 373,
// audit_session_port 432, shared_region_map_and_slide_np 438, kas_info 439, memorystatus_control
// 440, guarded_open_np / guarded_close_np 441/442, and fileport/pid_* renumbered 430..436.
#include "kern/kernel.h"

namespace kern {

const SyscallTable& ios6_table() {
    static SyscallTable t = [] {
        SyscallTable s = ios4_table();
        register_bsd_ios6(s);
        return s;
    }();
    return t;
}

// iOS 5.0 (xnu-1878, bring-up on branch ios-versions): the 9A334 kernelcache syscallnames[] match xnu-2107 for
// every call 1878 has (psynch 301..312, kevent64 369, ledger 373, fileport_* 430/431, audit_session_port 432,
// pid_* 433..436, shared_region_map_and_slide_np 438). Only the 2107 additions are absent: csops_audittoken 170,
// kas_info 439, memorystatus_control 440, guarded_open_np / guarded_close_np 441/442.
const SyscallTable& ios5_table() {
    static SyscallTable t = [] {
        SyscallTable s = ios6_table();
        for (int n : {170, 439, 440, 441, 442}) { s.bsd.erase(n); s.bsd_names.erase(n); }
        return s;
    }();
    return t;
}

// iOS 4.3.5 (8L1, xnu-1735.47, bring-up on branch ios-versions): the 8L1 kernelcache syscallnames[] are the
// xnu-1504 ones except 428..437, which already use the xnu-1878 numbers: audit_session_self/join 428/429,
// fileport_makeport/makefd 430/431, audit_session_port 432, pid_suspend/resume/hibernate/shutdown_sockets 433..436,
// plus shared_region_slide_np 437. No psynch (301..312 unused), no kevent64 change, 216 is mkcomplex.
// So: the iOS 4 table with 428..436 taken from the iOS 6 table (handlers only; iOS 6 itself is untouched).
const SyscallTable& ios43_table() {
    static SyscallTable t = [] {
        SyscallTable s = ios4_table();
        const SyscallTable& six = ios6_table();
        for (int n = 428; n <= 437; n++) {
            s.bsd.erase(n);
            s.bsd_names.erase(n);
            if (six.bsd.count(n)) s.bsd[n] = six.bsd.at(n);
            if (six.bsd_names.count(n)) s.bsd_names[n] = six.bsd_names.at(n);
        }
        if (!s.bsd_names.count(428)) s.bsd_names[428] = "audit_session_self";
        if (!s.bsd_names.count(429)) s.bsd_names[429] = "audit_session_join";
        s.bsd_names[437] = "shared_region_slide_np";
        return s;
    }();
    return t;
}

}  // namespace kern
