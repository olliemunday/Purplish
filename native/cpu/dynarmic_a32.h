#pragma once
#include <cstddef>
#include <memory>

#include "cpu/cpu.h"

namespace cpu {

// One exclusive monitor shared by every Jit of a task (LDREX/STREX across guest threads).
// `slots` is the maximum number of live Jits; each Jit gets a unique slot (processor id).
class ExclusiveMonitorHandle;
std::shared_ptr<ExclusiveMonitorHandle> make_exclusive_monitor(size_t slots);

// 32-bit ARM (ARMv7: ARM + Thumb-2 + VFPv3/NEON) through dynarmic's A32 JIT with fastmem.
// Construct it on the host thread that will run it (Apple Silicon JIT write protection is per thread).
std::unique_ptr<Cpu> make_dynarmic_a32(mem::GuestMem& mem, bool trace, std::shared_ptr<ExclusiveMonitorHandle> monitor, size_t slot);
// arm64 guest threads (cpu/dynarmic_a64.cpp). Same monitor slots as the A32 Jits of the task.
std::unique_ptr<Cpu> make_dynarmic_a64(mem::GuestMem& mem, bool trace, std::shared_ptr<ExclusiveMonitorHandle> monitor, size_t slot);

// Guest service trap `mcr p15, 3, Rt, c15, c15, 0` (qemu-ios GL device; Rt = guest address of the
// call struct). Runs synchronously on the trapping guest thread with that thread's address space.
// Set once at startup, before any Jit exists; unset = the mcr is a no-op.
using GuestServiceFn = void (*)(mem::GuestMem& mem, uint32_t rt);
void set_guest_service(GuestServiceFn fn);
GuestServiceFn guest_service();
// arm64 guests trap with `svc #kSvcGuestService` instead (x0 = call struct VA, low 32 bits = window offset).
constexpr uint32_t kSvcGuestService = 0x4751;
// JIT code pool still full after a running thread waited 30 s: kill one guest task to free code memory (the kernel
// picks it). Returns false when there is nothing to kill; the run then ends (code_pool_exhausted).
using PoolVictimFn = bool (*)();
void set_pool_victim(PoolVictimFn fn);
// Guest PCs in [lo,hi) hold identical code in every task (dyld shared cache): translate once, share (needs the dual-map JIT).
void set_shared_code_range(uint32_t lo, uint32_t hi);

}  // namespace cpu
