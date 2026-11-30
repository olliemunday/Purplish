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

}  // namespace kern
