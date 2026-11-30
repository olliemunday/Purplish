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

#if __has_include("legacy/syscalls_ios3.inc")   // local only, not working (legacy/README.md)
#include "legacy/syscalls_ios3.inc"
#endif

}  // namespace kern
