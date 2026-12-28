#pragma once
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <memory>

#include "cpu/cpu.h"

namespace cpu {

// One exclusive monitor shared by every Jit of a task (LDREX/STREX across guest threads).
// `slots` is the maximum number of live Jits; each Jit gets a unique slot (processor id).
class ExclusiveMonitorHandle;
std::shared_ptr<ExclusiveMonitorHandle> make_exclusive_monitor(size_t slots);
// Free processor ids in the process-wide A32 exclusive monitor (one per live Jit, parked spare Jits included).
size_t free_monitor_slots();

// 32-bit ARM (ARMv7: ARM + Thumb-2 + VFPv3/NEON) through dynarmic's A32 JIT with fastmem.
// Construct it on the host thread that will run it (Apple Silicon JIT write protection is per thread).
std::unique_ptr<Cpu> make_dynarmic_a32(mem::GuestMem& mem, bool trace, std::shared_ptr<ExclusiveMonitorHandle> monitor, size_t slot);
// arm64 guest threads (cpu/dynarmic_a64.cpp). Same monitor slots as the A32 Jits of the task.
std::unique_ptr<Cpu> make_dynarmic_a64(mem::GuestMem& mem, bool trace, std::shared_ptr<ExclusiveMonitorHandle> monitor, size_t slot);
// arm64 guest PCs in [lo, hi) (full 64-bit VAs: the arm64 dyld shared cache) are identical in every 64-bit task:
// translated once into one code space shared by all A64 Jits (dual-map JIT only; IOSUSER_JIT_SC64=0 turns it off).
void set_shared_code_range64(uint64_t lo, uint64_t hi);
// arm64 dyld's text, run from the shared-cache code space too (same file, same address in every 64-bit task).
void set_shared_dyld_range64(uint64_t lo, uint64_t hi);

// Guest service trap `mcr p15, 3, Rt, c15, c15, 0` (qemu-ios GL device; Rt = guest address of the
// call struct). Runs synchronously on the trapping guest thread with that thread's address space.
// Set once at startup, before any Jit exists; unset = the mcr is a no-op.
using GuestServiceFn = void (*)(mem::GuestMem& mem, uint32_t rt);
void set_guest_service(GuestServiceFn fn);
GuestServiceFn guest_service();
// arm64 guests trap with `svc #kSvcGuestService` instead (x0 = call struct VA, low 32 bits = window offset).
constexpr uint32_t kSvcGuestService = 0x4751;
// JIT code pool still full: kill one guest app to free code memory (the kernel picks it). suspended_only: only an
// app the guest has suspended (a background app, as jetsam would pick first); tried after a short wait. Without it
// (after 30 s) any installed app, the front one included. Returns false when there is nothing to kill; with
// suspended_only false the run then ends (code_pool_exhausted).
using PoolVictimFn = bool (*)(bool suspended_only);
void set_pool_victim(PoolVictimFn fn);
// Waits for code memory: reclaim idle task spaces, back off. again() returns false once `limit` has
// passed without code memory (the caller gives up). A zero limit (running thread): after 2 s kill a suspended
// (background) guest app if there is one, after 30 s any app (the kernel picks the biggest), and wait again; with
// no app left, lift the governor's red limit (given-back pages may be used) and wait once more; only then does the
// run end. A running thread keeps one for each run() call and says where it is stuck (at).
struct CodeMemoryWait {
    using clock = std::chrono::steady_clock;
    clock::time_point since{}, last{}, next_bg_try{};
    unsigned n = 0;
    uint64_t pc = 0;
    // No code memory for the block at guest PC `p`. Another PC than last time, or no wait for a second: the thread ran
    // meanwhile, so this is a new wait. Without that a thread that got its memory each time still ended an app after 30 s.
    void at(uint64_t p) {
        if (n && (p != pc || clock::now() - last > std::chrono::seconds(1))) n = 0;
        pc = p;
    }
    // Stuck for 1 s: the thread may take one small chunk in red and critical too (purplish_jit_pool_growing). A daemon
    // that waited the full 30 s had the app on screen closed to free code memory for it; at 5 s a chunk, whatever
    // waits for that daemon times out.
    bool overdue() const {
        if (!n) return false;
        const auto now = clock::now();
        return now - since > std::chrono::seconds(1) && now - last < std::chrono::seconds(1);
    }
    bool again(const char* what, std::chrono::seconds limit = std::chrono::seconds(0));
};
// Guest PCs in [lo,hi) hold identical code in every task (dyld shared cache): translate once, share (needs the dual-map JIT).
void set_shared_code_range(uint32_t lo, uint32_t hi);
// armv7 dyld's text: translated in the same cross-task space as the shared cache (kern/kernel.cpp load_image).
void set_shared_dyld_range(uint32_t lo, uint32_t hi);
// A boot mapped a different shared cache (another OS build or device, booted in the same process: the iPhone and Mac
// apps switch firmware without restarting). The cross-task shared-cache JIT space still holds code translated from the
// previous cache at the same guest addresses: it is cleared before the next CPU uses it.
void reset_shared_code();
void drop_shared_code64();
bool release_shared_code();   // power off: both cross-task code spaces and the pool's free pages go back now
struct CpuCount {   // first member of each Cpu: guest CPUs alive
    inline static std::atomic<int> live{0};
    CpuCount() { live++; }
    ~CpuCount() { live--; }
};
void reset_shared_code_all();   // Kernel ctor: drop every shared-cache range and code space of the previous boot

}  // namespace cpu
