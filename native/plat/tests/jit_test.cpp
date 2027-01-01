// dynarmic (A32, Thumb, A64) on the real dual-mapped pool, configured as cpu/dynarmic_a32.cpp / _a64.cpp do
// (tagged page table, inline exclusives), with a small flat guest memory of its own.
//   jit_test           results against values computed here (arithmetic, loads/stores, faults, SMC): any host
//   jit_test speed     rough speed of two loops: any host
//   jit_test threads   one Jit per thread: contended exclusives, and what a Jit costs: any host
//   jit_test stress [blocks]   threads, pool full, give-back and reuse: the Linux VM only
//   jit_test governor  the memory governor on a faked budget: the Linux VM only
#include <cstdio>
#include <cstdlib>
#include <cstring>

#if !defined(OAKNUT_DUAL_MAP) && !defined(_WIN32)
int main() { puts("jit_test: skipped (built without IOS_USER_DUAL_MAP)"); return 0; }
#else
#ifdef _WIN32
#include <windows.h>
#include <psapi.h>
#elif defined(__APPLE__)
#include <sys/mman.h>
#include <sys/sysctl.h>
#else
#include <sys/mman.h>
#include <sys/auxv.h>
#endif

#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <memory>
#include <thread>
#include <vector>

#include <dynarmic/interface/A32/a32.h>
#include <dynarmic/interface/A32/config.h>
#include <dynarmic/interface/A64/a64.h>
#include <dynarmic/interface/A64/config.h>
#include <dynarmic/interface/exclusive_monitor.h>

#ifdef _WIN32   // x64: no pool, the classic page table (flags in the low bits), exclusives through the callbacks
#define setenv set_env
static int setenv(const char* k, const char* v, int) { return _putenv_s(k, v); }
static const char* purplish_jit_mode() { return "x64"; }
#else
extern "C" bool purplish_jit_pool_verify(bool reprepare);
extern "C" bool purplish_jit_pool_usage(size_t* live, size_t* high_water, size_t* size);
extern "C" bool purplish_jit_pool_mem(size_t* live, size_t* resident, size_t* size);
extern "C" void purplish_jit_pool_trim(void);
extern "C" const char* purplish_jit_mode(void);
extern "C" void purplish_jit_governor_hooks(int (*pressure)(const char*), bool (*kill)(int, uint64_t));
#endif
extern "C" size_t dynarmic_jit_reclaim(size_t want);
// What dual_map.cpp / pcprof.cpp take from the rest of the emulator.
extern "C" void ios_user_mem_line(char* buf, size_t n) { snprintf(buf, n, "mem: (test)"); }
extern "C" bool ios_user_guest_image(int, uint32_t, char*, size_t, uint32_t*) { return false; }

namespace {
int g_fail = 0, g_checks = 0;
#define CHECK(cond, ...) do { g_checks++; if (!(cond)) { g_fail++; printf("FAIL line %d: %s: ", __LINE__, #cond); printf(__VA_ARGS__); puts(""); } } while (0)

using Dynarmic::HaltReason;

// ---- guest code (assembled with the NDK's clang; the listing is the comment) ----
constexpr uint32_t kA32Arith[] = {0xe1a04000, 0xe3a00000, 0xe3a01000, 0xe3a02000, 0xe3a03000,
    0xe59f5014,   // ldr r5, =0x9E3779B9
    0xe0200494, 0xe0a21594, 0xe02433e3, 0xe2544001, 0x1afffffa,   // 1: mla, umlal, eor ror #7, subs, bne 1b
    0xef000000, 0x9e3779b9};
constexpr uint32_t kA32Mem[] = {0xe3a03000, 0xe4904004, 0xe0833004, 0xe4814004, 0xe2522001, 0x1afffffa,   // copy + sum words
    0xe93100f0, 0xe80100f0,                                     // ldmdb r1!, {r4-r7}; stmda r1, {r4-r7}
    0xe15040b2, 0xe15050d1, 0xe0833004, 0xe0833005, 0xe1a00003, 0xef000000};   // ldrh, ldrsb
constexpr uint32_t kA32Excl[] = {0xe1902f9f, 0xe2822001, 0xe1803f92, 0xe3530000, 0x1afffffa, 0xe2511001, 0x1afffff8, 0xef000000};
constexpr uint32_t kA32Poke[] = {0xe5901000, 0xe5801004, 0xef000000};   // ldr r1,[r0]; str r1,[r0,#4]
constexpr uint32_t kA32Neon[] = {0xf420028f, 0xf2004d42, 0xf3006d52, 0xf401428f, 0xef000000};   // vld1, vadd.f32, vmul.f32, vst1
constexpr uint16_t kT32Sum[] = {0x2100, 0xf010, 0x0f01, 0xbf14, 0xeb00, 0x0240, 0x4602, 0x4411, 0x3801, 0xd1f6,
    0xf245, 0x6378, 0xf2c1, 0x2334, 0xea81, 0x0003, 0xdf00};
constexpr uint32_t kA64Arith[] = {0xaa0003e4, 0xd2800000, 0xd2800001, 0xd28f3725, 0xf2b3c6e5, 0xf2cfe945, 0xf2ef82a5,
    0x9b040080, 0x9bc57c86, 0x8b060021, 0xf1000484, 0x54ffff81, 0xd4000001};
constexpr uint32_t kA64Mem[] = {0xd2800003, 0xa8c11404, 0x8b040063, 0x8b050063, 0xa8811424, 0xf1000442, 0x54ffff61, 0xaa0303e0, 0xd4000001};
constexpr uint32_t kA64Excl[] = {0x885ffc02, 0x11000442, 0x8803fc02, 0x35ffffa3, 0xf1000421, 0x54ffff61, 0xd4000001};
constexpr uint32_t kA64Poke[] = {0xf9400001, 0xf9000401, 0xd4000001};
constexpr uint32_t kA64Q[] = {0x3dc00000, 0x3d800020, 0xd4000001};   // ldr q0, [x0]; str q0, [x1]; svc
constexpr uint32_t kA64ExclP[] = {0xc87f8c02, 0xb1000442, 0x9a1f0063, 0xc8248c02, 0x35ffff84,   // 1: ldaxp, adds, adc, stlxp, cbnz 1b
    0xf1000421, 0x54ffff41, 0xd4000001};
constexpr uint32_t kA64Ret[] = {0x52800020, 0xd4000001};   // mov w0, #1; svc

// ---- guest memory: [kBase, kBase + kSize) backed by one host buffer, seen through a tagged offset page table ----
constexpr uint32_t kBase = 0x10000, kSize = 16u << 20, kCode = kBase, kData = 0x400000, kRo = 0x600000, kHole = 0x700000, kNone = 0x40000000;
struct Guest {
    uint8_t* host;
    std::array<uint8_t*, 1u << 20>* pt;
    std::atomic<int> faults_read{0}, faults_write{0};
    std::atomic<uint32_t> last_fault{0};
    Guest() {
#ifdef _WIN32
        host = (uint8_t*)VirtualAlloc(nullptr, kSize, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
        pt = (std::array<uint8_t*, 1u << 20>*)VirtualAlloc(nullptr, sizeof *pt, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
        for (uint32_t a = kBase; a < kBase + kSize; a += 4096)
            if (a != kHole) (*pt)[a >> 12] = host + (a - kBase) + (a == kRo ? 1 : 0);   // bit 0: stores take the callback
#else
        host = (uint8_t*)mmap(nullptr, kSize, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
        pt = (std::array<uint8_t*, 1u << 20>*)mmap(nullptr, sizeof *pt, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
        if (host == MAP_FAILED || (void*)pt == MAP_FAILED) { perror("mmap"); exit(2); }
        const uintptr_t off = (uintptr_t)host - kBase;
        for (uint32_t a = kBase; a < kBase + kSize; a += 4096)
            if (a != kHole) (*pt)[a >> 12] = (uint8_t*)(off | (a == kRo ? 1ull << 63 : 0));   // bit 63: stores take the callback
#endif
    }
    template<class T> T* at(uint32_t a) { return reinterpret_cast<T*>(host + (a - kBase)); }
    bool mapped(uint64_t a, size_t n) const { return a >= kBase && a + n <= kBase + kSize; }
    template<class T> T rd(uint64_t a) {
        T v{};
        if (mapped(a, sizeof v)) memcpy(&v, host + (a - kBase), sizeof v);
        else { faults_read++; last_fault = (uint32_t)a; }
        return v;
    }
    template<class T> void wr(uint64_t a, T v) {
        const bool ro = (a >> 12) == (kRo >> 12);
        if (mapped(a, sizeof v) && !ro) memcpy(host + (a - kBase), &v, sizeof v);
        else { faults_write++; last_fault = (uint32_t)a; }
    }
    template<class T> bool cas(uint64_t a, T v, T expected) {
        if (!mapped(a, sizeof v)) return false;
        return __atomic_compare_exchange_n(reinterpret_cast<T*>(host + (a - kBase)), &expected, v, false, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST);
    }
    void load(uint32_t a, const void* p, size_t n) { memcpy(at<uint8_t>(a), p, n); }
};

thread_local Dynarmic::A32::Jit* t_jit32 = nullptr;
thread_local Dynarmic::A64::Jit* t_jit64 = nullptr;
thread_local size_t t_slot = 0;
size_t cur_slot() { return t_slot; }
Dynarmic::ExclusiveMonitor g_mon32(64), g_mon64(64);

struct Cb32 final : Dynarmic::A32::UserCallbacks {
    Guest& m;
    explicit Cb32(Guest& g) : m(g) {}
    std::optional<std::uint32_t> MemoryReadCode(std::uint32_t a) override { return m.rd<uint32_t>(a); }
    uint8_t MemoryRead8(uint32_t a) override { return m.rd<uint8_t>(a); }
    uint16_t MemoryRead16(uint32_t a) override { return m.rd<uint16_t>(a); }
    uint32_t MemoryRead32(uint32_t a) override { return m.rd<uint32_t>(a); }
    uint64_t MemoryRead64(uint32_t a) override { return m.rd<uint64_t>(a); }
    void MemoryWrite8(uint32_t a, uint8_t v) override { m.wr(a, v); }
    void MemoryWrite16(uint32_t a, uint16_t v) override { m.wr(a, v); }
    void MemoryWrite32(uint32_t a, uint32_t v) override { m.wr(a, v); }
    void MemoryWrite64(uint32_t a, uint64_t v) override { m.wr(a, v); }
    bool MemoryWriteExclusive8(uint32_t a, uint8_t v, uint8_t e) override { return m.cas(a, v, e); }
    bool MemoryWriteExclusive16(uint32_t a, uint16_t v, uint16_t e) override { return m.cas(a, v, e); }
    bool MemoryWriteExclusive32(uint32_t a, uint32_t v, uint32_t e) override { return m.cas(a, v, e); }
    bool MemoryWriteExclusive64(uint32_t a, uint64_t v, uint64_t e) override { return m.cas(a, v, e); }
    void InterpreterFallback(uint32_t pc, size_t) override { printf("interpreter fallback at %#x\n", pc); exit(2); }
    void CallSVC(uint32_t) override { t_jit32->HaltExecution(HaltReason::UserDefined1); }
    void ExceptionRaised(uint32_t pc, Dynarmic::A32::Exception e) override { printf("exception %d at %#x\n", (int)e, pc); exit(2); }
    void AddTicks(uint64_t) override {}
    uint64_t GetTicksRemaining() override { return 1u << 30; }
};

struct Cb64 final : Dynarmic::A64::UserCallbacks {
    Guest& m;
    explicit Cb64(Guest& g) : m(g) {}
    std::optional<std::uint32_t> MemoryReadCode(uint64_t a) override { return m.rd<uint32_t>(a); }
    uint8_t MemoryRead8(uint64_t a) override { return m.rd<uint8_t>(a); }
    uint16_t MemoryRead16(uint64_t a) override { return m.rd<uint16_t>(a); }
    uint32_t MemoryRead32(uint64_t a) override { return m.rd<uint32_t>(a); }
    uint64_t MemoryRead64(uint64_t a) override { return m.rd<uint64_t>(a); }
    Dynarmic::A64::Vector MemoryRead128(uint64_t a) override { return {m.rd<uint64_t>(a), m.rd<uint64_t>(a + 8)}; }
    void MemoryWrite8(uint64_t a, uint8_t v) override { m.wr(a, v); }
    void MemoryWrite16(uint64_t a, uint16_t v) override { m.wr(a, v); }
    void MemoryWrite32(uint64_t a, uint32_t v) override { m.wr(a, v); }
    void MemoryWrite64(uint64_t a, uint64_t v) override { m.wr(a, v); }
    void MemoryWrite128(uint64_t a, Dynarmic::A64::Vector v) override { m.wr(a, v[0]); m.wr(a + 8, v[1]); }
    bool MemoryWriteExclusive32(uint64_t a, uint32_t v, uint32_t e) override { return m.cas(a, v, e); }
    bool MemoryWriteExclusive64(uint64_t a, uint64_t v, uint64_t e) override { return m.cas(a, v, e); }
    bool MemoryWriteExclusive128(uint64_t a, Dynarmic::A64::Vector v, Dynarmic::A64::Vector e) override {
        unsigned __int128 nv, ev;
        memcpy(&nv, &v, 16); memcpy(&ev, &e, 16);
        return m.cas(a, nv, ev);
    }
    void InterpreterFallback(uint64_t pc, size_t) override { printf("interpreter fallback at %#llx\n", (unsigned long long)pc); exit(2); }
    void CallSVC(uint32_t) override { t_jit64->HaltExecution(HaltReason::UserDefined1); }
    void ExceptionRaised(uint64_t pc, Dynarmic::A64::Exception e) override { printf("exception %d at %#llx\n", (int)e, (unsigned long long)pc); exit(2); }
    void AddTicks(uint64_t) override {}
    uint64_t GetTicksRemaining() override { return 1u << 30; }
    uint64_t GetCNTPCT() override { return 0; }
};

// As the core: CASAL for the inline exclusives where the CPU has FEAT_LSE, else LDAXR/STLXR.
bool host_lse() {
#ifdef _WIN32
    return false;
#elif defined(__APPLE__)
    int v = 0;
    size_t n = sizeof v;
    return sysctlbyname("hw.optional.arm.FEAT_LSE", &v, &n, nullptr, 0) == 0 && v;
#else
    return (getauxval(AT_HWCAP) & HWCAP_ATOMICS) != 0;
#endif
}

Dynarmic::A32::UserConfig config32(Guest& g, Cb32& cb) {
    Dynarmic::A32::UserConfig cfg;
    cfg.arch_version = Dynarmic::A32::ArchVersion::v7;
    cfg.code_cache_size = 64u << 10;
    cfg.page_table = g.pt;
#ifdef _WIN32
    cfg.page_table_pointer_mask_bits = 12;
    cfg.code_cache_size = 64u << 20;
#else
    cfg.tagged_offset_page_table = true;
    cfg.mem_group_reuse = true;
#endif
    cfg.detect_misaligned_access_via_page_table = 16 | 32 | 64 | 128;
    cfg.only_detect_misalignment_via_page_table_on_page_boundary = true;
    cfg.callbacks = &cb;
    cfg.global_monitor = &g_mon32;
    cfg.processor_id_fn = &cur_slot;
#ifdef _WIN32
    cfg.processor_id = t_slot;
#else
    cfg.inline_exclusive_access = true;
    cfg.inline_exclusive_lse = host_lse();
#endif
    cfg.enable_cycle_counting = false;
    cfg.define_unpredictable_behaviour = true;
    return cfg;
}

Dynarmic::A64::UserConfig config64(Guest& g, Cb64& cb, uint64_t* tpidr) {
    Dynarmic::A64::UserConfig cfg;
    cfg.callbacks = &cb;
    cfg.global_monitor = &g_mon64;
    cfg.processor_id = t_slot;
    cfg.tpidrro_el0 = tpidr;
    cfg.tpidr_el0 = tpidr;
    cfg.define_unpredictable_behaviour = true;
    cfg.enable_cycle_counting = false;
    cfg.dczid_el0 = 4;
    cfg.ctr_el0 = 0x8444c004;
    cfg.code_cache_size = 64u << 10;
    cfg.page_table = reinterpret_cast<void**>(g.pt);
    cfg.page_table_address_space_bits = 32;
    cfg.silently_mirror_page_table = true;
    cfg.absolute_offset_page_table = false;
#ifdef _WIN32
    cfg.page_table_pointer_mask_bits = 12;
    cfg.code_cache_size = 64u << 20;
#else
    cfg.tagged_offset_page_table = true;
    cfg.mem_group_reuse = true;
#endif
    cfg.detect_misaligned_access_via_page_table = 16 | 32 | 64 | 128;
    cfg.only_detect_misalignment_via_page_table_on_page_boundary = true;
    return cfg;
}

void set_table(Dynarmic::A32::Jit& j, Guest& g) {
#ifndef _WIN32   // x64 code has the table's address in it: the config's
    j.SetPageTable(g.pt);
#endif
}

// Runs from `pc` to the svc. CodeMemoryLow (pool full): drop this Jit's code, reclaim, go on. Returns how often.
unsigned run32(Dynarmic::A32::Jit& j, uint32_t pc, bool thumb = false) {
    t_jit32 = &j;
    j.Regs()[15] = pc;
    j.SetCpsr(thumb ? 0x30 : 0x10);
    unsigned low = 0;
    for (;;) {
        const HaltReason hr = j.Run();
        j.ClearHalt(hr);
        if ((uint32_t)hr & (uint32_t)HaltReason::UserDefined1) return low;
        if ((uint32_t)hr & (uint32_t)HaltReason::CodeMemoryLow) {
            if (++low > 2000) { puts("FAIL: no code memory after 2000 retries"); exit(1); }
            j.ClearCache();
            dynarmic_jit_reclaim(16u << 20);
        }
    }
}
void run64(Dynarmic::A64::Jit& j, uint64_t pc) {
    t_jit64 = &j;
    j.SetPC(pc);
    for (;;) {
        const HaltReason hr = j.Run();
        j.ClearHalt(hr);
        if ((uint32_t)hr & (uint32_t)HaltReason::UserDefined1) return;
        if ((uint32_t)hr & (uint32_t)HaltReason::CodeMemoryLow) { j.ClearCache(); dynarmic_jit_reclaim(16u << 20); }
    }
}

struct Ref32 { uint32_t r0, r1, r2, r3; };
Ref32 ref_arith32(uint32_t n) {
    Ref32 r{0, 0, 0, 0};
    uint64_t acc = 0;
    for (uint32_t i = n; i; i--) {
        r.r0 += i * i;
        acc += (uint64_t)i * 0x9E3779B9u;
        r.r3 = i ^ ((r.r3 >> 7) | (r.r3 << 25));
    }
    r.r1 = (uint32_t)acc;
    r.r2 = (uint32_t)(acc >> 32);
    return r;
}

enum : uint32_t { kAtArith = kCode, kAtMem = kCode + 0x1000, kAtExcl = kCode + 0x2000, kAtPoke = kCode + 0x3000,
                  kAtNeon = kCode + 0x4000, kAtThumb = kCode + 0x5000, kAt64Arith = kCode + 0x6000,
                  kAt64Mem = kCode + 0x7000, kAt64Excl = kCode + 0x8000, kAt64Poke = kCode + 0x9000,
                  kAtSmc = kCode + 0xa000, kAt64Smc = kCode + 0xb000, kAt64Q = kCode + 0xc000, kAt64ExclP = kCode + 0xd000, kAtChain = 0x800000 };

void load_code(Guest& g) {
    g.load(kAtArith, kA32Arith, sizeof kA32Arith);
    g.load(kAtMem, kA32Mem, sizeof kA32Mem);
    g.load(kAtExcl, kA32Excl, sizeof kA32Excl);
    g.load(kAtPoke, kA32Poke, sizeof kA32Poke);
    g.load(kAtNeon, kA32Neon, sizeof kA32Neon);
    g.load(kAtThumb, kT32Sum, sizeof kT32Sum);
    g.load(kAt64Arith, kA64Arith, sizeof kA64Arith);
    g.load(kAt64Mem, kA64Mem, sizeof kA64Mem);
    g.load(kAt64Excl, kA64Excl, sizeof kA64Excl);
    g.load(kAt64Poke, kA64Poke, sizeof kA64Poke);
    g.load(kAt64Smc, kA64Ret, sizeof kA64Ret);
    g.load(kAt64Q, kA64Q, sizeof kA64Q);
    g.load(kAt64ExclP, kA64ExclP, sizeof kA64ExclP);
}

void basic(Guest& g) {
    Cb32 cb(g);
    Dynarmic::A32::Jit j(config32(g, cb));
    set_table(j, g);
    auto& r = j.Regs();

    for (uint32_t n : {1u, 7u, 1000u, 100000u}) {
        r[0] = n;
        run32(j, kAtArith);
        const Ref32 e = ref_arith32(n);
        CHECK(r[0] == e.r0 && r[1] == e.r1 && r[2] == e.r2 && r[3] == e.r3, "arm arith n=%u: %08x %08x %08x %08x, want %08x %08x %08x %08x",
              n, r[0], r[1], r[2], r[3], e.r0, e.r1, e.r2, e.r3);
    }

    // Copy + sum across page boundaries; the pointer pair is word aligned, one start is 2 bytes short of a page end.
    for (uint32_t src : {kData + 0xff0u, kData + 0x2ffcu}) {
        constexpr uint32_t words = 3000;
        const uint32_t dst = src + 0x10000;
        uint32_t sum = 0;
        for (uint32_t i = 0; i < words; i++) { const uint32_t v = i * 0x01010101u + 0x80; *g.at<uint32_t>(src + i * 4) = v; sum += v; }
        const uint32_t tail = src + words * 4;
        uint16_t h; memcpy(&h, g.at<uint8_t>(tail - 2), 2);
        sum += h; sum += (uint32_t)(int32_t)(int8_t)*g.at<uint8_t>(tail - 1);
        r[0] = src; r[1] = dst; r[2] = words;
        run32(j, kAtMem);
        CHECK(r[0] == sum, "arm mem sum %08x want %08x", r[0], sum);
        // ldmdb r1!, {r4-r7} reads the last four words; stmda r1 stores them ending at the new r1.
        const uint32_t* d = g.at<uint32_t>(dst);
        bool same = true;
        for (uint32_t i = 0; i < words - 7; i++) same = same && d[i] == i * 0x01010101u + 0x80;
        for (uint32_t i = 0; i < 4; i++) same = same && d[words - 7 + i] == (words - 4 + i) * 0x01010101u + 0x80;
        CHECK(same, "arm mem copy / ldm / stm");
    }

    // Unmapped load and store: both reach the callbacks with the guest address.
    {
        const int rf = g.faults_read, wf = g.faults_write;
        r[0] = kNone; r[1] = 0x55;
        run32(j, kAtPoke);
        CHECK(g.faults_read == rf + 1 && g.faults_write == wf + 1 && g.last_fault == kNone + 4 && r[1] == 0,
              "unmapped: reads +%d writes +%d at %#x r1 %#x", g.faults_read - rf, g.faults_write - wf, g.last_fault.load(), r[1]);
        // NOWRITE page: the load is inline, the store is refused.
        *g.at<uint32_t>(kRo) = 0x1234;
        *g.at<uint32_t>(kRo + 4) = 0x9999;
        r[0] = kRo;
        run32(j, kAtPoke);
        CHECK(g.faults_write == wf + 2 && g.faults_read == rf + 1 && r[1] == 0x1234 && *g.at<uint32_t>(kRo + 4) == 0x9999,
              "read-only page: r1 %#x, stored %#x", r[1], *g.at<uint32_t>(kRo + 4));
    }

    {   // NEON
        float* s = g.at<float>(kData);
        for (int i = 0; i < 8; i++) s[i] = 1.25f * (float)(i + 1);
        r[0] = kData; r[1] = kData + 64;
        run32(j, kAtNeon);
        const float* d = g.at<float>(kData + 64);
        for (int i = 0; i < 4; i++) CHECK(d[i] == s[i] + s[i + 4] && d[4 + i] == s[i] * s[i + 4], "neon lane %d: %f %f", i, d[i], d[4 + i]);
    }

    {   // Exclusives on one thread
        *g.at<uint32_t>(kData) = 5;
        r[0] = kData; r[1] = 1000;
        run32(j, kAtExcl);
        CHECK(*g.at<uint32_t>(kData) == 1005, "ldrex/strex: %u", *g.at<uint32_t>(kData));
    }

    for (uint32_t n : {1u, 2u, 100001u}) {   // Thumb-2
        uint32_t sum = 0;
        for (uint32_t i = n; i; i--) sum += (i & 1) ? i * 3 : i;
        r[0] = n;
        run32(j, kAtThumb, true);
        CHECK(r[0] == (sum ^ 0x12345678u), "thumb n=%u: %08x want %08x", n, r[0], sum ^ 0x12345678u);
    }

    {   // Self-modifying code: new bytes, invalidate, new result
        for (uint32_t k = 1; k < 200; k++) {
            *g.at<uint32_t>(kAtSmc) = 0xe3a00000u | (k & 0xff);   // mov r0, #k
            *g.at<uint32_t>(kAtSmc + 4) = 0xef000000u;
            j.InvalidateCacheRange(kAtSmc, 8);
            run32(j, kAtSmc);
            CHECK(r[0] == (k & 0xff), "smc %u: %u", k, r[0]);
        }
    }

    // ---- A64 ----
    Cb64 cb64(g);
    uint64_t tpidr = 0;
    Dynarmic::A64::Jit q(config64(g, cb64, &tpidr));
    for (uint64_t n : {1ull, 1000ull, 300000ull}) {
        uint64_t x0 = 0, x1 = 0;
        for (uint64_t i = n; i; i--) {
            x0 += i * i;
            x1 += (uint64_t)(((unsigned __int128)i * 0x7C157F4A9E3779B9ull) >> 64);
        }
        q.SetRegister(0, n);
        run64(q, kAt64Arith);
        CHECK(q.GetRegister(0) == x0 && q.GetRegister(1) == x1, "a64 arith n=%llu", (unsigned long long)n);
    }
    {
        constexpr uint64_t pairs = 1000;
        const uint32_t src = kData + 0xff8, dst = src + 0x20000;
        uint64_t sum = 0;
        for (uint64_t i = 0; i < pairs * 2; i++) { const uint64_t v = i * 0x0123456789abcdefull; memcpy(g.at<uint8_t>(src + i * 8), &v, 8); sum += v; }
        q.SetRegister(0, src); q.SetRegister(1, dst); q.SetRegister(2, pairs);
        run64(q, kAt64Mem);
        CHECK(q.GetRegister(0) == sum, "a64 mem sum");
        CHECK(!memcmp(g.at<uint8_t>(src), g.at<uint8_t>(dst), pairs * 16), "a64 ldp/stp copy");
    }
    {
        const int rf = g.faults_read, wf = g.faults_write;
        q.SetRegister(0, kNone); q.SetRegister(1, 7);
        run64(q, kAt64Poke);
        CHECK(g.faults_read == rf + 1 && g.faults_write == wf + 1 && q.GetRegister(1) == 0, "a64 unmapped: +%d +%d",
              g.faults_read - rf, g.faults_write - wf);
    }
    {
        *g.at<uint32_t>(kData) = 0;
        q.SetRegister(0, kData); q.SetRegister(1, 1000);
        run64(q, kAt64Excl);
        CHECK(*g.at<uint32_t>(kData) == 1000, "a64 ldaxr/stlxr: %u", *g.at<uint32_t>(kData));
    }
    {   // 128-bit loads and stores: inline, through the callbacks (kHole: mapped, not in the table), and across the two
        for (auto [src, dst] : {std::pair<uint32_t, uint32_t>{kData, kData + 64}, {kHole, kData + 128}, {kData, kHole + 32},
                                {kHole - 8, kHole + 64}, {kData + 0xff8, kHole + 4096 - 8}}) {
            for (int i = 0; i < 16; i++) *g.at<uint8_t>(src + i) = (uint8_t)(src + 17 * i + 3);
            q.SetRegister(0, src); q.SetRegister(1, dst);
            run64(q, kAt64Q);
            CHECK(!memcmp(g.at<uint8_t>(src), g.at<uint8_t>(dst), 16), "a64 q copy %#x -> %#x", src, dst);
        }
    }
    {
        const uint64_t start[2] = {~0ull - 500, 7};
        memcpy(g.at<uint8_t>(kData), start, 16);
        q.SetRegister(0, kData); q.SetRegister(1, 1000);
        run64(q, kAt64ExclP);
        CHECK(*g.at<uint64_t>(kData) == 499 && *g.at<uint64_t>(kData + 8) == 8, "a64 ldaxp/stlxp: %llx %llx",
              (unsigned long long)*g.at<uint64_t>(kData), (unsigned long long)*g.at<uint64_t>(kData + 8));
    }
    run64(q, kAt64Smc);
    CHECK(q.GetRegister(0) == 1, "a64 smc before: %llu", (unsigned long long)q.GetRegister(0));
    *g.at<uint32_t>(kAt64Smc) = 0x52800040u;   // mov w0, #2
    q.InvalidateCacheRange(kAt64Smc, 8);
    run64(q, kAt64Smc);
    CHECK(q.GetRegister(0) == 2, "a64 smc after: %llu", (unsigned long long)q.GetRegister(0));
}

double seconds_since(std::chrono::steady_clock::time_point t) { return std::chrono::duration<double>(std::chrono::steady_clock::now() - t).count(); }

void speed(Guest& g) {
    Cb32 cb(g);
    Dynarmic::A32::Jit j(config32(g, cb));
    set_table(j, g);
    auto& r = j.Regs();
    double best_a = 1e9, best_m = 1e9, best_q = 1e9;
    constexpr uint32_t n = 200000000, words = 1000000;
    for (int rep = 0; rep < 3; rep++) {
        r[0] = n;
        auto t = std::chrono::steady_clock::now();
        run32(j, kAtArith);
        best_a = std::min(best_a, seconds_since(t));
        t = std::chrono::steady_clock::now();
        for (int k = 0; k < 100; k++) { r[0] = kData; r[1] = kData + 0x400000; r[2] = words; run32(j, kAtMem); }
        best_m = std::min(best_m, seconds_since(t));
    }
    Cb64 cb64(g);
    uint64_t tpidr = 0;
    Dynarmic::A64::Jit q(config64(g, cb64, &tpidr));
    for (int rep = 0; rep < 3; rep++) {
        q.SetRegister(0, n);
        const auto t = std::chrono::steady_clock::now();
        run64(q, kAt64Arith);
        best_q = std::min(best_q, seconds_since(t));
    }
    printf("speed (best of 3): a32 arithmetic %.0f M guest instr/s, a32 load/store %.0f M, a64 arithmetic %.0f M\n",
           5.0 * n / best_a / 1e6, 5.0 * words * 100 / best_m / 1e6, 5.0 * n / best_q / 1e6);
}

// One Jit per thread, as the core runs without the dual map: every thread adds to the same counters with exclusives.
void threads(Guest& g) {
    constexpr int kThreads = 8;
    constexpr uint64_t kIncs = 200000;
    for (const uint32_t at : {(uint32_t)kAt64Excl, (uint32_t)kAt64ExclP, (uint32_t)kAtExcl}) {
        memset(g.at<uint8_t>(kData), 0, 16);
        std::vector<std::thread> ts;
        const auto t0 = std::chrono::steady_clock::now();
        for (int t = 0; t < kThreads; t++) ts.emplace_back([&, t] {
            t_slot = (size_t)t + 1;
            if (at == kAtExcl) {
                Cb32 cb(g);
                Dynarmic::A32::Jit j(config32(g, cb));
                set_table(j, g);
                j.Regs()[0] = kData; j.Regs()[1] = (uint32_t)kIncs;
                run32(j, at);
            } else {
                Cb64 cb(g);
                uint64_t tp = 0;
                Dynarmic::A64::Jit j(config64(g, cb, &tp));
                j.SetRegister(0, kData); j.SetRegister(1, kIncs);
                run64(j, at);
            }
        });
        for (auto& t : ts) t.join();
        CHECK(*g.at<uint32_t>(kData) == kThreads * kIncs, "contended exclusives at %#x: %u", at, *g.at<uint32_t>(kData));
        printf("exclusives at %#x: %.0f ns each, %d threads\n", at, seconds_since(t0) * 1e9 / (double)(kThreads * kIncs), kThreads);
    }
#ifdef _WIN32
    auto commit = [] { PROCESS_MEMORY_COUNTERS_EX c{}; GetProcessMemoryInfo(GetCurrentProcess(), (PROCESS_MEMORY_COUNTERS*)&c, sizeof c); return c; };
    Cb64 cb(g);
    uint64_t tp = 0;
    t_slot = 0;
    const auto m0 = commit();
    std::vector<std::unique_ptr<Dynarmic::A64::Jit>> js;
    const auto t0 = std::chrono::steady_clock::now();
    for (int i = 0; i < 100; i++) { js.push_back(std::make_unique<Dynarmic::A64::Jit>(config64(g, cb, &tp))); run64(*js.back(), kAt64Smc); }
    const double dt = seconds_since(t0);
    const auto m1 = commit();
    printf("an A64 Jit: %.2f ms to make, %zu KB committed, %zu KB resident\n", dt * 10, (m1.PrivateUsage - m0.PrivateUsage) / 100 >> 10,
           (m1.WorkingSetSize - m0.WorkingSetSize) / 100 >> 10);
#endif
}

#ifndef _WIN32
// A chain of `n` distinct two-instruction blocks: add r0, r0, #1; b next. Ends in svc.
void build_chain(Guest& g, uint32_t n) {
    uint32_t* p = g.at<uint32_t>(kAtChain);
    for (uint32_t i = 0; i < n; i++) { p[2 * i] = 0xe2800001u; p[2 * i + 1] = 0xeaffffffu; }
    p[2 * n] = 0xef000000u;
}

void stress(Guest& g, uint32_t chain) {
    Cb32 cb(g);
    auto cfg = config32(g, cb);
    size_t live = 0, hw = 0, size = 0;

    // Threads sharing one code space, inline exclusives on one counter, each rewriting and invalidating its own
    // stub. Both forms of the exclusives where the CPU has LSE.
    for (int lse = 0; lse <= (host_lse() ? 1 : 0); lse++) {
        cfg.inline_exclusive_lse = lse != 0;
        Dynarmic::A32::Jit first(cfg);
        auto space = first.GetSharedSpace();
        *g.at<uint32_t>(kData) = 0;
        constexpr int kThreads = 4, kRounds = 200, kIncs = 2000;   // 4: the VM is shared
        std::atomic<int> bad{0};
        std::vector<std::thread> ts;
        for (int t = 0; t < kThreads; t++) ts.emplace_back([&, t] {
            t_slot = (size_t)t + 1;
            auto own = cfg;
            own.processor_id = t_slot;   // the inline exclusives use this id's reservation; cur_slot() must agree
            Dynarmic::A32::Jit j(own, space);
            set_table(j, g);
            auto& r = j.Regs();
            // Own self-modified stub per thread, in the shared space.
            const uint32_t smc = kAtSmc + 0x100 * (uint32_t)(t + 1);
            for (int k = 0; k < kRounds; k++) {
                r[0] = kData; r[1] = kIncs;
                run32(j, kAtExcl);
                *g.at<uint32_t>(smc) = 0xe3a00000u | (uint32_t)(k & 0xff);
                *g.at<uint32_t>(smc + 4) = 0xef000000u;
                j.InvalidateCacheRange(smc, 8);
                run32(j, smc);
                if (r[0] != (uint32_t)(k & 0xff)) bad++;
                r[0] = 1000;
                run32(j, kAtArith);
                if (r[0] != ref_arith32(1000).r0) bad++;
            }
        });
        for (auto& t : ts) t.join();
        CHECK(*g.at<uint32_t>(kData) == (uint32_t)kThreads * kRounds * kIncs, "threads: counter %u want %u", *g.at<uint32_t>(kData), kThreads * kRounds * kIncs);
        CHECK(bad == 0, "threads: %d wrong results", bad.load());
        printf("threads with %s exclusives done\n", lse ? "LSE" : "LDAXR/STLXR");
    }

    CHECK(purplish_jit_pool_usage(&live, &hw, &size), "no pool");
    printf("pool %zu MB, live after threads %zu KB, high water %zu KB\n", size >> 20, live >> 10, hw >> 10);

    {   // Pool full: far more distinct blocks than the pool holds.
        const uint32_t n = chain;
        build_chain(g, n);
        Dynarmic::A32::Jit j(cfg);
        set_table(j, g);
        j.Regs()[0] = 0;
        const unsigned low = run32(j, kAtChain);
        CHECK(j.Regs()[0] == n, "chain: %u want %u", j.Regs()[0], n);
        purplish_jit_pool_usage(&live, &hw, &size);
        CHECK(low > 0, "pool never filled (%zu KB live, high water %zu KB of %zu)", live >> 10, hw >> 10, size >> 10);
        printf("pool full: CodeMemoryLow %u times, chain result %u, high water %zu KB of %zu KB\n", low, j.Regs()[0], hw >> 10, size >> 10);
    }

    // Give back every free page, then run code on the same pages again. RssShmem is what the kernel holds for the
    // memfd (both views count, so a page written and run shows twice).
    auto shmem_kb = [] {
        long kb = -1;
        if (FILE* f = fopen("/proc/self/status", "r")) {
            char line[128];
            while (fgets(line, sizeof line, f)) if (sscanf(line, "RssShmem: %ld", &kb) == 1) break;
            fclose(f);
        }
        return kb;
    };
    for (int round = 0; round < 5; round++) {
        size_t res0 = 0, res1 = 0, lv = 0, sz = 0;
        long rss0 = 0;
        {
            Dynarmic::A32::Jit j(cfg);
            set_table(j, g);
            j.Regs()[0] = 0;
            build_chain(g, 20000);
            run32(j, kAtChain);
            CHECK(j.Regs()[0] == 20000, "reuse round %d: %u", round, j.Regs()[0]);
            j.Regs()[0] = 1000;
            run32(j, kAtArith);
            CHECK(j.Regs()[0] == ref_arith32(1000).r0, "reuse round %d arithmetic", round);
            purplish_jit_pool_mem(&lv, &res0, &sz);
            rss0 = shmem_kb();
        }
        purplish_jit_pool_trim();
        purplish_jit_pool_mem(&lv, &res1, &sz);
        const long rss1 = shmem_kb();
        CHECK(res1 < res0, "round %d: nothing given back (%zu -> %zu KB)", round, res0 >> 10, res1 >> 10);
        CHECK(rss1 < rss0, "round %d: kernel kept the pages (RssShmem %ld -> %ld KB)", round, rss0, rss1);
        printf("live %zu KB ", lv >> 10);
        printf("give-back: pool resident %zu -> %zu KB, RssShmem %ld -> %ld KB\n", res0 >> 10, res1 >> 10, rss0, rss1);
    }
    {   // Churn: Jits created and destroyed on several threads at once, with trims in between.
        std::atomic<int> bad{0};
        std::atomic<bool> done{false};
        std::thread trimmer([&] { while (!done) { purplish_jit_pool_trim(); std::this_thread::sleep_for(std::chrono::milliseconds(2)); } });
        std::vector<std::thread> ts;
        for (int t = 0; t < 4; t++) ts.emplace_back([&, t] {
            t_slot = (size_t)t + 1;
            auto own = cfg;
            own.processor_id = t_slot;
            for (int k = 0; k < 150; k++) {
                Dynarmic::A32::Jit j(own);
                set_table(j, g);
                j.Regs()[0] = 500 + k;
                run32(j, kAtArith);
                if (j.Regs()[0] != ref_arith32(500 + k).r0) bad++;
            }
        });
        for (auto& t : ts) t.join();
        done = true;
        trimmer.join();
        CHECK(bad == 0, "churn: %d wrong results", bad.load());
    }
}

std::atomic<int> g_pressure{0}, g_kill[3];
int on_pressure(const char*) { g_pressure++; return 0; }
bool on_kill(int mode, uint64_t) { g_kill[mode % 3]++; return mode == 1; }

void governor() {
    purplish_jit_governor_hooks(on_pressure, on_kill);
    std::this_thread::sleep_for(std::chrono::milliseconds(1800));
    printf("governor on a 100 MB budget: pressure calls %d, kill calls mode1 %d mode2 %d\n", g_pressure.load(), g_kill[1].load(), g_kill[2].load());
    CHECK(g_pressure > 0 && g_kill[1] > 0, "governor did not act");
}
#endif
}  // namespace

int main(int argc, char** argv) {
    setvbuf(stdout, nullptr, _IOLBF, 0);
    const char* mode = argc > 1 ? argv[1] : "basic";
#ifdef _WIN32
    if (!strcmp(mode, "stress") || !strcmp(mode, "governor")) { puts("jit_test: no code pool on Windows"); return 2; }
#endif
    const bool gov = !strcmp(mode, "governor"), str = !strcmp(mode, "stress");
#ifdef __APPLE__
    if (gov || str) { puts("jit_test: stress and governor run in the Linux VM only"); return 2; }
#endif
    setenv("IOSUSER_JIT_POOL_MB", str ? "8" : "64", 0);
    if (str) setenv("IOSUSER_JIT_POOL_RELEASE_SECS", "0", 0);
    if (gov) setenv("IOSUSER_JIT_BUDGET_MB", "100", 1);
    else setenv("IOSUSER_JIT_GOVERNOR", "0", 0);

    Guest g;
    load_code(g);
    // The pool's own check first: it sets the pool up, as main.cpp does.
    {
        Cb32 cb(g);
        Dynarmic::A32::Jit j(config32(g, cb));
        set_table(j, g);
        j.Regs()[0] = 3;
        run32(j, kAtArith);
        CHECK(j.Regs()[0] == 14, "first run: %u", j.Regs()[0]);
    }
#ifndef _WIN32
    CHECK(purplish_jit_pool_verify(false), "pool verify");
#endif
    printf("jit mode: %s\n", purplish_jit_mode());

    if (!strcmp(mode, "threads")) threads(g);
#ifndef _WIN32
    else if (gov) governor();
    else if (str) stress(g, argc > 2 ? (uint32_t)atol(argv[2]) : 400000);
#endif
    else if (!strcmp(mode, "speed")) speed(g);
    else basic(g);

    printf("jit_test %s: %d checks, %d failed\n", mode, g_checks, g_fail);
    return g_fail ? 1 : 0;
}
#endif
