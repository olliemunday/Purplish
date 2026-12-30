// CPU backend interface. dynarmic A32 now; A64 (dynarmic) or Hypervisor.framework later.
#pragma once
#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cstdlib>
#include <functional>

namespace mem { class GuestMem; }

namespace cpu {

// Guest pages of one address space that a Jit has read code from: one bit per 4 KB page, set by
// the translator before it reads each code word, cleared only at exec. Kernel::invalidate skips a
// range with no bit set (a data munmap has nothing to drop, so it need not halt every Jit).
// Race (a block compiled from a page while the page is unmapped/rewritten): the translator sets
// the bit, then a seq_cst fence, then reads the word; the kernel changes memory, then a seq_cst
// fence, then reads the bits. Either the translator reads the new memory, or the kernel sees the
// bit and queues the range as before (the block, inserted under the space lock, is then dropped
// before that Jit runs again). Bits stay set after the blocks are gone: only extra invalidations.
class CodePages {
public:
    CodePages() : w_(static_cast<std::atomic<uint64_t>*>(calloc(kWords, sizeof(uint64_t)))) {}   // calloc: committed lazily
    ~CodePages() { free(w_); }
    CodePages(const CodePages&) = delete;
    CodePages& operator=(const CodePages&) = delete;
    void mark(uint32_t a) {
        if (!w_) return;
        std::atomic<uint64_t>& w = w_[a >> 18];
        const uint64_t m = 1ull << ((a >> 12) & 63);
        if (!(w.load(std::memory_order_relaxed) & m)) w.fetch_or(m, std::memory_order_seq_cst);
        std::atomic_thread_fence(std::memory_order_seq_cst);   // every time: orders this thread's code read after the bit
    }
    // Call after changing the memory of [addr, addr+len).
    bool any(uint32_t addr, uint32_t len) const {
        if (!w_) return true;
        if (!len) return false;
        std::atomic_thread_fence(std::memory_order_seq_cst);
        const uint32_t p0 = addr >> 12;
        const uint32_t p1 = (uint32_t)(std::min<uint64_t>((uint64_t)addr + len - 1, 0xffffffffull) >> 12);
        for (uint32_t i = p0 >> 6; i <= (p1 >> 6); i++) {
            uint64_t v = w_[i].load(std::memory_order_relaxed);
            if (i == (p0 >> 6)) v &= ~0ull << (p0 & 63);
            if (i == (p1 >> 6)) v &= ~0ull >> (63 - (p1 & 63));
            if (v) return true;
        }
        return false;
    }
    // Pages marked (translated code pages of the task): the JIT-cache victim pick (Kernel::kill_for_code_pool).
    size_t count() const {
        if (!w_) return 0;
        size_t n = 0;
        for (uint32_t i = 0; i < kWords; i++) n += (size_t)__builtin_popcountll(w_[i].load(std::memory_order_relaxed));
        return n;
    }
    // Exec: only after the full invalidation of the old image is queued on every Jit of the task.
    void clear() {
        if (!w_) return;
        for (uint32_t i = 0; i < kWords; i++)
            if (w_[i].load(std::memory_order_relaxed)) w_[i].store(0, std::memory_order_relaxed);
    }

private:
    static constexpr uint32_t kWords = (1u << 20) / 64;
    std::atomic<uint64_t>* w_;
};

// Full user context: fork child start, signal frames, exec.
struct Context {
    uint32_t r[16] = {};
    uint32_t cpsr = 0x10;
    uint32_t fpscr = 0x03000000;   // DN|FZ: XNU's default for 32-bit threads (see default_fpscr, dynarmic_a32.cpp)
    uint32_t ext[64] = {};   // VFP/NEON s0..s63 (= d0..d31)
    uint32_t tls = 0;
    // arm64 threads (Cpu::is64): the full A64 state. r[]/cpsr above are unused for them.
    bool is64 = false;
    struct A64 {
        uint64_t x[31] = {};   // x0..x30 (x29 fp, x30 lr)
        uint64_t sp = 0, pc = 0;
        uint32_t pstate = 0, fpcr = 0, fpsr = 0;
        uint64_t v[64] = {};   // q0..q31, low then high half
        uint64_t tpidrro = 0;
    } a64;
};

class Cpu {
public:
    virtual ~Cpu() = default;

    // Runs until halt() is called from a callback. Returns when stopped.
    virtual void run() = 0;
    virtual void halt() = 0;
#ifndef __APPLE__
    // Another thread: run() comes out of guest code once, and goes on (cpu/gl_hold.h).
    virtual void poke() {}
#endif
    // Debug (IOSUSER_PCSAMPLE): print pc/lr at the next block boundary, then keep running. A64 only.
    virtual void sample(int /*pid*/, uint64_t /*tid*/) {}

    virtual uint32_t reg(int i) const = 0;
    virtual void set_reg(int i, uint32_t v) = 0;
    virtual uint32_t cpsr() const = 0;
    virtual void set_cpsr(uint32_t v) = 0;
    void set_carry(bool c) { set_cpsr(c ? (cpsr() | (1u << 29)) : (cpsr() & ~(1u << 29))); }

    // Thread pointer (TPIDRURO, cp15 c13 c0 3) used by libSystem's pthread_self.
    virtual void set_tls(uint32_t v) = 0;
    virtual uint32_t tls() const = 0;

    virtual void invalidate(uint32_t addr, uint32_t len) = 0;
    // True if this backend marks code_pages before every code read (Kernel::invalidate may then
    // skip ranges without code). Set code_pages before run().
    virtual bool tracks_code_pages() const { return false; }
    CodePages* code_pages = nullptr;
    // Drop every compiled block (exec into a fresh image over the same address space).
    virtual void clear_cache() = 0;
    // Stop using the cross-task shared-cache code space (the task patched shared-cache code).
    virtual void drop_shared_code() {}

    virtual void save(Context& c) const = 0;
    virtual void load(const Context& c) = 0;
    // Clear a pending halt so run() can be entered again (exec in place).
    virtual void resume() = 0;

    // svc callback: imm = svc immediate. Kernel reads/writes regs through this interface.
    std::function<void(uint32_t imm)> on_svc;
    // Fault / undefined instruction: return to stop.
    std::function<void(uint32_t pc, const char* what)> on_fault;
    uint32_t fault_addr = 0;   // address of the last data fault (set before on_fault)
    bool fault_write = false;
    // Read of an unmapped guest address (commpage is served this way). Return false = fault.
    std::function<bool(uint32_t addr, int size, uint64_t& out)> on_unmapped_read;

    uint64_t svc_count = 0;
    // IOSUSER_STATS: per-task guest instruction counter (kern/stats.h), null when stats are off.
    std::atomic<uint64_t>* insn_sink = nullptr;

    // 64-bit (A64) threads. The uint32_t view above stays what the kernel uses: in a 64-bit task every
    // guest address is in [4 GB, 8 GB) (kern/abi64.h), so the low 32 bits of a pointer are its GuestMem
    // offset. reg(i) maps the ARM32 register roles onto A64: 0-6 = x0-x6, 7 = x29 (fp), 8 = x7 (the 8th
    // syscall argument), 9-11 = x9-x11, 12 = x16 (syscall number), 13 = sp, 14 = x30 (lr), 15 = pc.
    // xreg / set_xreg give the full 64-bit registers (index 31 = sp, 32 = pc).
    std::function<bool(uint64_t va, int size, uint64_t& out)> on_unmapped_read64;   // A64: reads outside the window
    virtual bool is64() const { return false; }
    // Inside Jit::Run (guest code or a callback from it); false once a halt has taken it out. A64 only.
    virtual bool in_guest() const { return false; }
    // Soft memory JIT presence word (mem::GuestMem::JitPresence): odd while in JIT code, changes at every entry /
    // exit / SVC. null = not tracked.
    virtual const std::atomic<uint64_t>* jit_presence() const { return nullptr; }
    virtual uint64_t xreg(int i) const { return reg(i); }
    virtual void set_xreg(int i, uint64_t v) { set_reg(i, (uint32_t)v); }
};

}  // namespace cpu
