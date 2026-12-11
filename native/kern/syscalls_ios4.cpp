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

// iPhone OS 3.0 (7A341): the 3.x table, but no dyld shared cache yet, so its dyld maps split-seg dylibs through 295
// with the 2.x 20-byte records (shared_region_map_np 0x30000000 ..., as 5A347). Read as 3.1's 32-byte cache records,
// the sizes were garbage (0x500000000): EINVAL on the Mac, std::bad_alloc in the phone build.
const SyscallTable& ios30_table() {
    static SyscallTable t = [] {
        SyscallTable s = ios3_table();
        register_bsd_misc_ios2(s);
        return s;
    }();
    return t;
}

// iPhone OS 1.0 (1A543a, xnu-933), bring-up on branch ios-versions. From the libSystem.B.dylib syscall stubs
// (189, `mov r12,#n; svc 0x80`): every number that iOS 4's traced name list also has matches it, including
// __semwait_signal at 334 (iOS 3 moved it to 370), so this starts from the iOS 4 table, not iOS 3's. Deltas: the old
// 32-bit statfs family (no statfs64 in 1.0), and getaudit (355; launchd calls it at start).
// Not handled yet: 301-312 are the old in-kernel __pthread_mutex_* / __pthread_cond_* (xnu-1504 psynch reuses some).
static Ret sys_getaudit_ios1(Kernel& k, const uint32_t* a) {
    // struct auditinfo { au_id_t auid; au_mask_t mask (2 x u32); au_tid_t termid (2 x u32); au_asid_t asid; }: unset.
    uint32_t ai[6] = {0xffffffffu, 0, 0, 0, 0, 0};
    k.mem().write(a[0], ai, sizeof ai);
    return Ret::ok(0);
}
const SyscallTable& ios1_table() {
    static SyscallTable t = [] {
        SyscallTable s = ios4_table();
        register_bsd_ios1(s);
        register_bsd_misc_ios1(s);
        s.bsd[355] = sys_getaudit_ios1;
        s.bsd_names[355] = "getaudit";
        return s;
    }();
    return t;
}

// iPhone OS 2.x __semwait_signal(cond, mutex, timeout, relative, time_t tv_sec, int32 tv_nsec): time_t is 32 bits
// (xnu-1228), so tv_nsec is in r5, not r6 as in iOS 4's int64 tv_sec. Read the iOS 4 way, every usleep/nanosleep
// (mediaserverd's 100 ms waits: 0, 100000000) became an endless sleep and every client of mediaserverd stalled.
static Ret sys_semwait_signal_ios2(Kernel& k, const uint32_t* a) {
    int e = semwait_signal(k, a[0], a[1], a[2] != 0, a[3] != 0, (int32_t)a[4], (int32_t)a[5]);
    return e ? Ret::fail(e) : Ret::ok(0);
}

// iPhone OS 2.0 (5A347, xnu-1228), bring-up on branch ios-versions (iPhone 3G). Starts from the 1.0 table; deltas from
// a diff of the 5A347 libSystem syscall stubs get added here.
const SyscallTable& ios2_table() {
    static SyscallTable t = [] {
        SyscallTable s = ios1_table();
        register_bsd_misc_ios2(s);
        s.bsd[334] = sys_semwait_signal_ios2;   // __semwait_signal
        s.bsd[423] = sys_semwait_signal_ios2;   // __semwait_signal_nocancel
        return s;
    }();
    return t;
}

}  // namespace kern
