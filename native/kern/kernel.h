// The "kernel": serves every svc from the guest. No XNU; BSD syscalls, Mach traps, Mach IPC
// and host-side MIG servers (task/thread/host/semaphore/clock, IOKit, a bootstrap stand-in)
// are implemented here on top of the host.
#pragma once
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

#include "cpu/cpu.h"
#include "kern/ipc/ipc.h"
#include "kern/task.h"
#include "kern/vfs.h"
#include "mem/guest_mem.h"

namespace kern {

// iOS 9 GL override (main.cpp): dyld 360 takes a cache dylib's override only from a DYLD_VERSIONED_FRAMEWORK_PATH
// directory holding a newer current_version. Set before launchd starts; exec then adds the variable
// for every program that may draw (proc.cpp wants_gl_override).
inline const char* g_dyld_versioned_framework_path = nullptr;

// Before iOS 9 dyld takes a file over a cached dylib only while this file exists, and asks at each start. main.cpp sets
// the flag on iOS 6 with GL on: programs that draw nothing are then told there is none (proc.cpp wants_gl_override).
inline constexpr char kDyldOverrideSwitch[] = "/System/Library/Caches/com.apple.dyld/enable-dylibs-to-override-cache";
inline bool g_dyld_override_filter = false;
bool wants_gl_override(const std::string& path);

struct Ret {
    int64_t val = 0;
    int err = 0;          // BSD errno (carry set) when non-zero
    bool wide = false;    // 64-bit result in r0:r1
    bool keep = false;    // handler already set registers
    static Ret ok(int64_t v = 0) { return Ret{v, 0, false, false}; }
    static Ret ok64(int64_t v) { return Ret{v, 0, true, false}; }
    static Ret fail(int e) { return Ret{-1, e, false, false}; }
    static Ret none() { return Ret{0, 0, false, true}; }
};

// iPhone OS 1.x/2.x shared region: dylib text 0x30000000-0x37ffffff (data above), see map_file_tiger (bsd_misc.cpp).
inline constexpr uint32_t kSharedRegionLo = 0x30000000, kSharedRegionHi = 0x38000000;

class Kernel;
using BsdFn = Ret (*)(Kernel&, const uint32_t* a);

// Per-OS-version syscall table: number -> handler + name.
struct SyscallTable {
    std::unordered_map<int, BsdFn> bsd;
    std::map<int, const char*> bsd_names;
    std::map<int, const char*> trap_names;
    std::map<int, const char*> mig_names;
};
const SyscallTable& ios4_table();   // xnu-1504 base table (ios6_table builds on it)
const SyscallTable& ios1_table();   // ios4_table + xnu-933 deltas (kern/syscalls_ios4.cpp)
const SyscallTable& ios2_table();   // ios1_table + xnu-1228 deltas (kern/syscalls_ios4.cpp)
const SyscallTable& ios3_table();   // ios4_table + xnu-1357 deltas (kern/syscalls_ios4.cpp)
const SyscallTable& ios30_table();  // ios3_table + 2.x-style 295 (3.0 has no shared cache; kern/syscalls_ios4.cpp)
const SyscallTable& ios43_table();  // ios4_table + xnu-1735 428..437 (kern/syscalls_ios6.cpp)
const SyscallTable& ios5_table();  // ios6_table minus the xnu-2107-only calls (xnu-1878; kern/syscalls_ios6.cpp)
const SyscallTable& ios6_table();   // ios4_table + xnu-2107 deltas (kern/syscalls_ios6.cpp)
const SyscallTable& ios7_table();   // ios6_table + xnu-2423 deltas (kern/syscalls_ios7.cpp)
const SyscallTable& ios8_table();   // ios7_table + xnu-2782 deltas (kern/syscalls_ios8.cpp)
const SyscallTable& ios9_table();   // ios8_table + xnu-3248 deltas (kern/syscalls_ios9.cpp)
const SyscallTable& ios10_table();   // ios9_table + xnu-3789 deltas (kern/syscalls_ios10.cpp)

namespace iokit { class Registry; }
class Bootstrap;
class TimerService;

class Kernel {
public:
    Kernel(Vfs& v, const SyscallTable& t, bool trace);
    ~Kernel();

    // Creates a task over `mem` with its kernel ports and initial name space. With a parent, the
    // task inherits its special ports (bootstrap...), cwd, umask; without one it gets host stdio
    // and the bootstrap stand-in. pid 0 = allocate.
    Task* create_task(mem::GuestMem* mem, const std::string& exe, Task* parent = nullptr, int pid = 0);
    // Loads an executable + dyld + shared cache into `m` and builds the initial stack.
    // Returns false + err. On success ctx holds the entry registers.
    bool load_image(mem::GuestMem& m, const std::string& guest_path, const std::vector<std::string>& argv,
                    const std::vector<std::string>& envp, cpu::Context& ctx, std::string& err, std::string* exe_out = nullptr);
    void wire_cpu(Thread* raw, cpu::Cpu* c);
    bool load_image64(mem::GuestMem& m, const std::string& guest, const std::string& path, const std::vector<std::string>& argv,
                      const std::vector<std::string>& envp, cpu::Context& ctx, std::string& err, std::string* exe_out);
    // The shared cache is loaded once into this template and COW-remapped into each task.
    std::unique_ptr<mem::GuestMem> cache_template;
    uint32_t cache_lo = 0, cache_hi = 0;
    std::unique_ptr<mem::GuestMem> cache_template64;   // dyld_shared_cache_arm64 (64-bit device), window offsets
    uint32_t cache_lo64 = 0, cache_hi64 = 0;
    // iOS is off (every task gone): the templates go too, the next boot's first task loads them again.
    void drop_cache_templates() { cache_template.reset(); cache_template64.reset(); }
    // dyld's all_image_infos (load_image): dyld always loads at its preferred address, so one value for every task.
    // task_info TASK_DYLD_INFO returns it (xnu task_set_dyld_info at exec); cynject finds dyld in its target with it.
    std::atomic<uint32_t> dyld_info_addr{0}, dyld_info_size{0};
    std::atomic<uint32_t> dyld_info_addr64{0}, dyld_info_size64{0};   // 64-bit tasks' dyld (window offset)
    // All threads of a task have left their Jits: release its resources, become a zombie,
    // notify the parent (SIGCHLD, EVFILT_PROC). Ipc::mu held.
    void task_died(Task& t);
    void patch_swp(mem::GuestMem& m, uint32_t lo, uint32_t hi);
    void patch_layerkit1(mem::GuestMem& m, uint32_t lo, uint32_t hi);
    void patch_quartzcore2(mem::GuestMem& m, uint32_t lo, uint32_t hi);   // 5A347/5H11 QuartzCore: CoreSurface contents in the sw renderer   // 1A543a LayerKit: software render-client fallback
    void patch_mis(mem::GuestMem& m, const std::string& cache_path);
    void patch_mis64(mem::GuestMem& m, const std::string& cache_path);   // arm64 cache twin (iOS 7/8 installd)
    void patch_mis_file(mem::GuestMem& m, int hfd, uint32_t at, uint64_t file_off, uint32_t size);   // same, libmis mapped from its file (no shared cache: iPhone OS 1/2)   // libmis signature check -> success (IOSUSER_REAL_MIS=1 keeps it)
    void arm_breakpoints(Task& t);   // debug: IOSUSER_BKPT (kernel.cpp)
    void arm_one(Task& t, uint32_t addr, bool thumb);
    void rearm_breakpoints(Task& t, uint32_t lo, uint32_t hi);   // after a file mapping over [lo, hi)
    Task* find_task(int pid);                  // Ipc::mu held; live or zombie
    int next_pid = 100;
    // Signals (kern/proc.cpp).
    // Ipc::mu held. `only`: aim at that thread (pthread_kill). `info`: siginfo (default SI_USER from the caller).
    void post_signal(Task& t, int sig, const SigInfoRec* info = nullptr, Thread* only = nullptr);
    // JIT code pool full (cpu::set_pool_victim): SIGKILL the app (installed or stock /Applications) with the most
    // translated code, suspended ones first, as jetsam would. Never system processes or SpringBoard. False: nothing to kill.
    bool kill_for_code_pool(bool suspended_only);
    // Host memory pressure (app backgrounded / memory warning): SIGKILL guest-suspended apps as jetsam would, largest
    // guest memory first, at most max_kills (-1: all), then post EVFILT_VM pressure to the running apps (each at most
    // once per 10 s). Returns apps killed. Takes Ipc::mu.
    int relieve_memory_pressure(const char* why, int max_kills = -1);
    // Memory governor critical (cpu/dual_map.cpp): SIGKILL one app: suspended ones first, then those iOS runs in the
    // background, then the one on screen; the one holding the most guest memory + code within a group. Background stops
    // before any app that may be on screen. A running app started under 20 s ago (an app launch is the usual footprint
    // spike) gets 3 s of critical of its own first, counted from crit_since_ns (steady clock, start of this critical
    // spell) or its start, whichever is later; AnyNow: no such wait. Returns the MB it held (at least 1), 0: nothing to
    // kill. Takes Ipc::mu.
    enum class KillScope { Suspended, Background, Any, AnyNow };
    int kill_for_memory(KillScope scope, uint64_t crit_since_ns);
    // Starts the guest memorystatus thread (see kern::memstatus) unless IOSUSER_MEMSTATUS=0. Once per process.
    void memstatus_start();
    // Host memory pressure (relieve_memory_pressure) holds a guest pressure episode open until then (steady ns):
    // every running app with an EVFILT_VM knote gets its one note (daemons too only when guest memory is low).
    std::atomic<uint64_t> host_pressure_until_ns_{0};
    // Job control and pid_suspend (Ipc::mu held). stop_task: default action of SIGSTOP/TSTP/TTIN/TTOU, parks every
    // thread at its next safe point and tells the parent (SIGCHLD CLD_STOPPED). continue_task: SIGCONT.
    // hold_task: pid_suspend / pid_resume / POSIX_SPAWN_START_SUSPENDED, invisible to wait4. Native only
    // (the cooperative scheduler has no safe-point parking: suspend_point is a no-op there).
    void stop_task(Task& t, int sig);
    void continue_task(Task& t);
    void hold_task(Task& t, uint8_t bit, bool on);
    Thread* thread_from_port(Task& t, uint32_t name);   // thread kobject behind a port name, or null
    void kick(Thread& th);                     // interrupt: leave the Jit / host syscall to look at signals
    void suspend_point(Thread& th);
    // Soft memory fork: fork_from marks the parent's pages copy-on-write while its other threads may hold a
    // page-table entry read just before (a Jit store, GuestMem::write): that store then lands in a frame the
    // parent may leave on its next write fault, and is lost. fork_quiesce parks the other threads outside the
    // Jit (or in a syscall) first, as xnu's fork runs with the map locked; fork_gate_wait is their park point.
    void fork_quiesce(Task& t, bool on);
    void fork_quiesce(Task& t, bool on, std::unique_lock<std::mutex>& lk);   // ipc.mu held via lk
    void fork_quiesce_jit_wait(Task& t, Thread* me, std::unique_lock<std::mutex>& lk);   // after the park timeout
    void fork_gate_wait(Thread& th);            // block while thread_suspend'ed (native only)
    bool deliver_signals(Thread& th);          // at a syscall boundary or after a kick; true if a frame was built
    void sigreturn(uint32_t uctx);
    bool deliver_signal64(Thread& th, int sig, const SigAction& act, const SigInfoRec& rec, uint32_t oldmask, const cpu::Context& ctx);
    void sigreturn64(uint32_t uctx);
    // Host fd of a guest fd in the current task (-1 if none).
    int hfd(uint32_t gfd) { return task().fds.host((int)gfd); }
    int new_fd(int hostfd, bool cloexec = false, bool kq = false);   // install, returns guest fd
    std::string gpath(uint32_t a) { std::string s = str(a); return s.empty() ? s : vfs.normalize(s, cwd()); }   // "": ENOENT (Vfs::resolve)
    std::string hpath(uint32_t a, bool follow = true) { return vfs.resolve(str(a), cwd(), follow); }
    std::string hpath_w(uint32_t a, bool follow = true) { return vfs.resolve_write(str(a), cwd(), follow); }
    // Creates a guest thread. If `start` is set, a host thread is spawned that builds the Jit,
    // sets the registers through `init` and runs; otherwise the caller's thread is used (main thread).
    // Returns nullptr when the host refuses a thread (start only; nothing is registered then). `host` is a host thread
    // reserved earlier with reserve_host_thread (fork / posix_spawn take it before the child task exists).
    Thread* create_thread(Task& t, bool start, std::function<void(cpu::Cpu&)> init, std::shared_ptr<struct HostLaunch> host = nullptr);
    static std::shared_ptr<struct HostLaunch> reserve_host_thread(Task& creator);
    static int host_threads();   // live host threads running guest threads
    void run_current(Thread& th);              // run loop of the calling host thread
    void thread_exit(Thread& th);              // end of a thread's run loop (run_current / run_slice)
#ifdef IOS_USER_COOPERATIVE
    // ios-web scheduler runner (SCHED-SEAMS.md S1): one slice of `budget` guest instructions.
    sched::Stop run_slice(Thread& th, uint64_t budget);
    void coop_before_svc(Thread& th);
    bool coop_after_svc(Thread& th);           // true: the syscall parked, thread rewound to its svc
    static void set_current(Thread* th);
#endif
    void exit_task(Task& t, int code, bool set_status = true);   // halt every thread, wake every waiter
    void exit_task_locked(Task& t, int code, bool set_status = true);
    void join_threads(Task& t);

    // Called from the Jit of the current thread.
    void on_svc(uint32_t imm);
    void dump_threads();   // debug: every live thread's syscall + frame chain (stderr)
    void dump_task(Task& t, bool ipc_locked);   // debug: same for one task
    void print_frames(Task& t, uint32_t fp);
    void print_frames64(Task& t, uint64_t fp, uint64_t lr);   // debug: r7 frame chain, images outside the shared cache located
    bool on_unmapped_read(uint32_t addr, int size, uint64_t& out);

    // Current guest thread (thread_local).
    static Thread* current();
    Thread& thread() { return *current(); }
    Task& task() { return *current()->task; }
    // Directory relative paths start from: the thread's own (__pthread_fchdir) if set, else the task's.
    const std::string& cwd() { Thread* t = current(); return !t->cwd.empty() ? t->cwd : t->task->cwd; }
    cpu::Cpu& cpu() { return *current()->cpu; }
    mem::GuestMem& mem() { return *current()->task->mem; }
    // Every Jit of the task drops its blocks in the range (before it runs again). Skipped when no
    // Jit of the task translated code from the range (Task::code_pages), except for Exec.
    // src: who asked ([perf] jit_inval_src; order = perf.cpp kInvalSrcName).
    enum class Inval : uint8_t { Mmap, Munmap, Mprotect, VmAlloc, VmDealloc, VmWrite, VmMap, OolDealloc, CacheFlush, Exec, Other, Count };
    void invalidate(Task& t, uint32_t addr, uint32_t len, Inval src = Inval::Other);
    // Diagnostic: report an unmap that frees another live thread's kernel-allocated stack.
    void check_stack_unmap(Task& t, uint32_t addr, uint32_t len, const char* via);

    Vfs& vfs;
    const SyscallTable& table;
    TraceFlag trace;
    ipc::Ipc ipc;

    uint32_t shared_cache_base = 0;
    std::vector<std::unique_ptr<Task>> tasks;
    std::vector<std::unique_ptr<Thread>> all_threads;
    ipc::PortRef host_port, host_priv_port, clock_port, io_main_port, bootstrap_port;
    std::unique_ptr<iokit::Registry> registry;
    std::unique_ptr<Bootstrap> bootstrap;
    std::unique_ptr<TimerService> timers;
    std::atomic<uint64_t> next_tid{0x100};
    std::mutex threads_mu;   // guards all_threads (taken after ipc.mu, never the other way)
    // reboot(2) from launchd (pid 1) at the end of a system shutdown: main.cpp ends the run
    // (RB_HALT: "iOS powered off") or restarts it. Called on a guest thread; does not return.
    std::function<void(int howto)> on_reboot;
    // A task's address space is going away (task_died, under ipc.mu; exec, without it): main.cpp has the surfaces
    // give back what the task held and the GL host drop the native contexts it made. Must not block or take ipc.mu.
    std::function<void(mem::GuestMem*)> on_task_mem_gone;
    // A task has exited (task_died, under ipc.mu, after its "[proc] ... exited" line). Must not block or take ipc.mu.
    std::function<void(const Task&)> on_task_exit;
    // exit_task marked a task exiting and halted its threads (under ipc.mu): main.cpp wakes those waiting outside the
    // kernel's own waits (the GL gate). Must not take ipc.mu.
    std::function<void()> on_task_halt;

    // helpers
    std::string str(uint32_t a) { return mem().read_cstr(a); }
    void stop(int code) { exit_task(task(), code); }
    uint32_t do_mmap(uint32_t addr, uint32_t len, uint32_t prot, uint32_t flags, int fd, int64_t off, int& err) {
        return do_mmap(task(), addr, len, prot, flags, fd, off, err);
    }
    // In task t's map (mach_vm_allocate / vm_map on another task: cynject into launchd).
    uint32_t do_mmap(Task& t, uint32_t addr, uint32_t len, uint32_t prot, uint32_t flags, int fd, int64_t off, int& err);
    const char* mig_name(int id) const;

    // Kernel MIG server for task/thread/host/clock ports (kern/mach.cpp).
    void kernel_mig(Task& sender, std::unique_ptr<ipc::Message> m, Task* target, Thread* target_thread);

private:
    void bsd(int num, const uint32_t* a);
    void mach_trap(int num);
    void platform(uint32_t r3);
    std::mutex comm_mu_;
    std::map<uint32_t, bool> commpage_logged_;
};

// bsd_*.cpp register into the table.
void register_bsd_file(SyscallTable& t);
void register_bsd_misc(SyscallTable& t);
void register_bsd_thread(SyscallTable& t);
void register_bsd_kqueue(SyscallTable& t);
void register_bsd_proc(SyscallTable& t);
void register_bsd_net(SyscallTable& t);
void register_bsd_workq(SyscallTable& t);
void register_bsd_extra(SyscallTable& t);
void register_bsd_ios6(SyscallTable& t);
void register_bsd_ios1(SyscallTable& t);
void register_bsd_misc_ios1(SyscallTable& t);   // Tiger-style shared_region_map_file_np 299 / make_private 300 (kern/bsd_misc.cpp)   // old 32-bit statfs family (kern/bsd_file.cpp)
void register_bsd_misc_ios2(SyscallTable& t);   // 2.x shared_region_map_np 295 with 20-byte Tiger records (kern/bsd_misc.cpp)
void register_bsd_psynch(SyscallTable& t);   // kern/bsd_ios6.cpp
Ret sys_pid_suspend(Kernel& k, const uint32_t* a);   // kern/proc.cpp (ios4 430 / ios6 433)
Ret sys_pid_resume(Kernel& k, const uint32_t* a);    // kern/proc.cpp (ios4 431 / ios6 434)
void psynch_forget_task(Kernel& k, Task& t);  // kern/psynch.cpp: exec in place drops lock state
// sysctl kern.proc (KERN_PROC_ALL / KERN_PROC_PID): kinfo_proc records (kern/proc.cpp); false if not that mib.
bool kern_proc_sysctl(Kernel& k, const int* mib, uint32_t namelen, std::vector<uint8_t>& out);   // kern/bsd_extra.cpp: reboot, POSIX semaphores, xattrs, misc
void kqueue_closed(int fd);
// kevent workqueue (iOS 10; bsd_kqueue.cpp, workq.cpp)
int64_t kq_workq_changes(Kernel& k, uint32_t changes, uint32_t nchanges, uint32_t events, uint32_t nevents, uint32_t qflags, unsigned* touched);
// timeout_ns >= 0: give up after that long with 0 events (an idle kevent thread retires, workq.cpp kev_return).
int64_t kq_workq_wait(Kernel& k, int which, uint32_t buf, uint32_t max, uint32_t data, uint32_t dsize, int64_t timeout_ns = -1);
void kq_workq_poke(Kernel& k, int which);
bool kq_workq_watch(Kernel& k, Task& t, int which);   // no kevent thread left on that queue: wake one when it has events
void workq_stats_line(const char* label);   // [wqstat]: workqueue spawn counts (script `threads`)
void workq_kev_ensure(Kernel& k, unsigned which_mask, bool watch = false);   // a kqueue took a change: make sure a thread serves it
void workq_kev_wakeup(Kernel& k, Task& t, int which, bool now = false);   // Ipc::mu held
void kq_watch_forget(Kernel& k);   // kernel teardown: the kevent queue watch drops it (bsd_kqueue.cpp)
void workq_forget(Kernel& k);   // kernel teardown: drop owed workqueue threads (workq.cpp spawn retry)
Ret sys_kevent64_ios6(Kernel& k, const uint32_t* a);
Ret sys_kevent_qos(Kernel& k, const uint32_t* a);   // iOS 9 (kern/bsd_kqueue.cpp)
Ret sys_fsgetpath(Kernel& k, const uint32_t* a);    // iOS 9 (kern/bsd_file.cpp)
void reset_data_mounted();   // Kernel ctor: unmounted again for the next boot
void set_data_mounted();   // mount(hfs, /private/var): the data partition appears (iOS 9 boot order, kern/bsd_file.cpp)
void kq_dump_ring(int pid);   // debug: IOSUSER_KQ_RING
void kq_fd_closed(FdTable* fdt, int gfd, int hostfd);   // guest fd closed: drop its host knotes
// Host fd now names a new host file (dup2 over it, net::network_resume): register the guest's knotes on it again.
int kq_host_fd_replaced(int hostfd);
// Synthetic knotes (kern/bsd_kqueue.cpp), Ipc::mu held.
void kq_post_signal(Task& t, int sig);
void kq_post_proc(int pid, uint32_t note, int32_t data);
void kq_wake_all();
// Guest memory pressure (EVFILT_VM NOTE_VM_PRESSURE) to every kqueue that asked, or only `only`'s. Returns kqueues hit.
int kq_post_vm_pressure(const Task* only = nullptr);

// Guest memorystatus (kern/proc.cpp; xnu-2050 kern_memorystatus.c + vm_pressure.c): free memory of the emulated
// device = profile RAM - guest pool frames in use - host graphics memory since start - a fixed reserve for what the
// guest does not hold here (kernel, wired, file cache). Drives kern.memorystatus_level, vm.page_free_count,
// host_statistics, and EVFILT_VM pressure notes at 15% free (once per task per episode, as xnu), and kills a
// suspended app at 5% (critical). Off (iOS < 4 by default, IOSUSER_MEMSTATUS=0, a build without soft memory): the old
// constants.
namespace memstatus {
bool on();
uint32_t total_pages();       // 4 KB pages of profile RAM
uint32_t available_pages();   // xnu memorystatus_available_pages (updated in 5% steps, as xnu)
uint32_t level();             // xnu memorystatus_level: available * 100 / total
}

#ifdef IOS_USER_COOPERATIVE
// Restart helpers for blocking sites (SCHED-SEAMS.md): the state lives in Thread::restart, begun
// by Kernel::coop_before_svc and finished by coop_after_svc when the call does not park.
namespace coop {
// True the first time per call: a side effect before the wait (signal, send) is done once.
inline bool first(Thread& th, uint32_t bit) { if (th.restart.has(bit)) return false; th.restart.set(bit); return true; }
// The deadline of the first entry; restarts keep it (no extension by spurious wakes).
template <class TP> TP deadline_once(Thread& th, TP d) {
    auto now = TP::clock::now();
    int64_t rel = std::chrono::duration_cast<std::chrono::nanoseconds>(d - now).count();
    uint64_t n = now_ns(), dl = th.restart.deadline_once(n, rel > 0 ? (uint64_t)rel : 0);
    return now + std::chrono::duration_cast<typename TP::duration>(std::chrono::nanoseconds((int64_t)(dl - n)));
}
}  // namespace coop
#endif

#ifdef IOSUSER_SOFTMEM
// mach.cpp: src->mem->share_range with src's other threads parked. Called with ipc.mu held.
uint8_t* share_range_quiesced(Kernel& k, Task& src, uint32_t addr, uint32_t len);
#endif

}  // namespace kern
