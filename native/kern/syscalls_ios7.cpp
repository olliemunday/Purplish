// iOS 7.x (xnu-2423) syscall table: the iOS 6 table plus the deltas the 11D257 boot needs.
// Numbers from xnu-2422 (OS X 10.9) bsd/kern/syscalls.master, which iOS 7 shares.
#include "kern/kernel.h"

namespace kern {

const SyscallTable& ios7_table() {
    static SyscallTable t = [] {
        SyscallTable s = ios6_table();
        // guarded_kqueue_np(guard*, guardflags): a kqueue with an fd guard. Guards are not modeled
        // (same as guarded_open_np / guarded_close_np 441/442), so it is plain kqueue().
        s.bsd[443] = s.bsd.at(362);
        s.bsd[444] = [](Kernel&, const uint32_t*) { return Ret::ok(0); };   // change_fdguard_np
        s.bsd[446] = [](Kernel&, const uint32_t*) { return Ret::ok(0); };   // proc_rlimit_control
        s.bsd_names[443] = "guarded_kqueue_np";
        s.bsd_names[444] = "change_fdguard_np";
        s.bsd_names[446] = "proc_rlimit_control";
        return s;
    }();
    return t;
}

}  // namespace kern
