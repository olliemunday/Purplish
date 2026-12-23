// 64-bit (arm64) tasks on a 64-bit device (iPhone 5s): address window and syscall ABI edge.
//
// Window: every guest address of a 64-bit task is in [4 GB, 8 GB). __PAGEZERO covers the low 4 GB, the main
// executable sits just above it, dyld at 0x120000000, the arm64 shared cache at 0x180000000, the stack under
// 0x16fe00000. GuestMem stays 32-bit: offset = va - 4 GB = the low 32 bits of va. So the uint32_t kernel
// (syscall args from Cpu::reg, memory through GuestMem) sees offsets without any translation, and only these
// edges need care:
//   - results that are addresses (mmap, ...) go back as va = offset + 4 GB;
//   - syscalls whose arm32 form splits a 64-bit argument over two registers (lseek, mmap's offset, ...) are
//     repacked from the single A64 register;
//   - structures in guest memory whose layout differs (pointers, long, size_t: 8 bytes) are converted per call.
// The 64-bit commpage (iOS 7: 0xffffff80001fc000) is outside the window: reads are served from the 32-bit commpage bytes.
#pragma once
#include <cstdint>

namespace mem { class GuestMem; }
namespace kern {
class Kernel;
namespace abi64 {

constexpr uint64_t kBias = 1ull << 32;          // window base
constexpr uint32_t kMainSlide = 0x00400000;     // main executable slide (MH_PIE): above [0, GuestMem::kLow64) (NULL page, commpage alias)
constexpr uint32_t kUsrStack = 0x6fe00000;      // xnu arm64 USRSTACK64 0x16fe00000, as a window offset
constexpr uint64_t kCommPage64 = 0xffffff80001fc000ull;   // arm64 commpage, iOS 7 (kernel VA, EL0-readable)
constexpr uint64_t kCommPage64Ios10 = 0xfffffff0001fc000ull;   // iOS 10 arm64 (kernel base moved to 0xfffffff0...)
constexpr uint64_t kCommPage64New = 0xfffffc000ull;        // _COMM_PAGE64_BASE_ADDRESS of later xnu (iOS 9+)

inline uint64_t va(uint32_t off) { return kBias + off; }
inline uint64_t va_or_null(uint32_t off) { return off ? kBias + off : 0; }
// A 64-bit address argument (MIG mach_vm_*): window addresses become offsets. No 32-bit task value is in [4, 8) GB.
inline uint64_t win(uint64_t v) { return (v >> 32) == 1 ? (uint32_t)v : v; }

// An address result for a task with memory `m` (MIG replies): va for a 64-bit task, else unchanged.
uint64_t out(const mem::GuestMem& m, uint64_t off);

// Entry i of a guest iovec array: 8-byte {base, len} for a 32-bit task, 16-byte {u64 base, u64 len} for 64-bit.
void iov_at(const mem::GuestMem& m, uint32_t iov, uint32_t i, uint32_t& base, uint32_t& len);

// n guest timeval/timespec values <-> int32 {sec, frac} pairs. 32-bit task: 8 bytes each. 64-bit (LP64): 16 bytes,
// i64 sec at +0, frac at +8 (timespec: long tv_nsec, timeval: int tv_usec + pad; both read as the low 32 bits).
bool read_tvs(const mem::GuestMem& m, uint32_t addr, int32_t* out, int n);
bool write_tvs(mem::GuestMem& m, uint32_t addr, const int32_t* in, int n);
// A guest size_t (sysctl oldlenp): 4 bytes for a 32-bit task, 8 for LP64 (the upper half must be
// written: callers leave stack junk there). Reads clamp to 32 bits.
uint32_t rd_size(const mem::GuestMem& m, uint32_t addr);
void wr_size(mem::GuestMem& m, uint32_t addr, uint32_t v);
// struct rusage from its ILP32 form (2 timevals + 14 longs = 18 words). LP64: 2 x 16 + 14 x 8 = 144 bytes.
bool write_rusage(mem::GuestMem& m, uint32_t addr, const uint32_t r[18]);

// Reads outside the window (A64 Jit callback): the commpage. False = fault.
bool unmapped_read(Kernel& k, uint64_t va, int size, uint64_t& out);

// BSD syscall `num` from a 64-bit thread: x0..x7 -> the arm32-shaped uint32_t args the handlers take.
void bsd_args(int num, const uint64_t* x, uint32_t* a);
// True if the result of BSD syscall `num` is a guest address (returned as va).
bool bsd_returns_addr(int num);
// True if a wide (Ret::ok64) result of `num` is two 32-bit values (r0, r1 on arm32: x0, x1), not one 64-bit value.
bool bsd_returns_pair(int num);

}  // namespace abi64
}  // namespace kern
