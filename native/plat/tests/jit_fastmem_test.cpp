// dynarmic fastmem on Linux: POSIX handler on the dual-mapped pool, next to a handler and alternate stack of
// the embedder's own. Faults on purpose: run in the Linux VM only.
#include <cstdio>
#if defined(__APPLE__) || !defined(OAKNUT_DUAL_MAP)
int main() { puts("jit_fastmem_test: skipped (Linux with IOS_USER_DUAL_MAP only)"); return 0; }
#else
#include <csetjmp>
#include <csignal>
#include <cstdlib>
#include <cstring>
#include <sys/mman.h>

#include <thread>

#include <dynarmic/interface/A32/a32.h>
#include <dynarmic/interface/A32/config.h>

extern "C" void ios_user_mem_line(char* buf, size_t n) { snprintf(buf, n, "mem: (test)"); }

namespace {
int g_fail = 0, g_checks = 0;
#define CHECK(cond, ...) do { g_checks++; if (!(cond)) { g_fail++; printf("FAIL line %d: %s: ", __LINE__, #cond); printf(__VA_ARGS__); puts(""); } } while (0)

constexpr uint32_t kCode = 0x10000, kData = 0x400000, kNone = 0x40000000, kRo = 0x600000;
uint8_t* g_mem;   // 4 GB window: guest address = offset

struct Cb final : Dynarmic::A32::UserCallbacks {
    Dynarmic::A32::Jit* jit = nullptr;
    int reads = 0, writes = 0;
    uint32_t last = 0;
    std::optional<std::uint32_t> MemoryReadCode(uint32_t a) override { uint32_t v; memcpy(&v, g_mem + a, 4); return v; }
    template<class T> T rd(uint32_t a) { reads++; last = a; T v{}; if (a != kNone && a != kNone + 4) memcpy(&v, g_mem + a, sizeof v); return v; }
    uint8_t MemoryRead8(uint32_t a) override { return rd<uint8_t>(a); }
    uint16_t MemoryRead16(uint32_t a) override { return rd<uint16_t>(a); }
    uint32_t MemoryRead32(uint32_t a) override { return rd<uint32_t>(a); }
    uint64_t MemoryRead64(uint32_t a) override { return rd<uint64_t>(a); }
    void MemoryWrite8(uint32_t a, uint8_t) override { writes++; last = a; }
    void MemoryWrite16(uint32_t a, uint16_t) override { writes++; last = a; }
    void MemoryWrite32(uint32_t a, uint32_t) override { writes++; last = a; }
    void MemoryWrite64(uint32_t a, uint64_t) override { writes++; last = a; }
    void InterpreterFallback(uint32_t, size_t) override { exit(2); }
    void CallSVC(uint32_t) override { jit->HaltExecution(); }
    void ExceptionRaised(uint32_t pc, Dynarmic::A32::Exception) override { printf("exception at %#x\n", pc); exit(2); }
    void AddTicks(uint64_t) override {}
    uint64_t GetTicksRemaining() override { return 1u << 30; }
};

sigjmp_buf g_jb;
volatile sig_atomic_t g_hits = 0;
void* g_fault_addr = nullptr;
void* g_handler_sp = nullptr;
void embedder_handler(int, siginfo_t* si, void*) {
    g_handler_sp = __builtin_frame_address(0);   // not the address of a local: ASan may move those off the stack
    g_fault_addr = si->si_addr;
    g_hits++;
    siglongjmp(g_jb, 1);
}

void run(Dynarmic::A32::Jit& j, uint32_t pc) {
    j.Regs()[15] = pc;
    j.SetCpsr(0x10);
    const auto hr = j.Run();
    j.ClearHalt(hr);
}

void guest_tests(Dynarmic::A32::Jit& j, Cb& cb, const char* where) {
    auto& r = j.Regs();
    uint32_t sum = 0;
    for (uint32_t i = 0; i < 2000; i++) { const uint32_t v = i * 7 + 1; memcpy(g_mem + kData + 4 * i, &v, 4); sum += v; }
    const int rd = cb.reads, wr = cb.writes;
    r[0] = kData; r[1] = kData + 0x10000; r[2] = 2000;
    run(j, kCode);
    CHECK(r[0] == sum && !memcmp(g_mem + kData, g_mem + kData + 0x10000, 8000), "%s: fastmem copy, sum %u want %u", where, r[0], sum);
    CHECK(cb.reads == rd && cb.writes == wr, "%s: mapped accesses went through callbacks (+%d +%d)", where, cb.reads - rd, cb.writes - wr);
    for (int k = 0; k < 3; k++) {   // unmapped load and store: fault, handler, callback; then recompiled without fastmem
        const int rd2 = cb.reads, wr2 = cb.writes;
        r[0] = kNone; r[1] = 0x55;
        run(j, kCode + 0x1000);
        CHECK(cb.reads == rd2 + 1 && cb.writes == wr2 + 1 && cb.last == kNone + 4 && r[1] == 0, "%s: fault %d: +%d +%d at %#x",
              where, k, cb.reads - rd2, cb.writes - wr2, cb.last);
    }
    const int wr3 = cb.writes;
    r[0] = kRo;
    run(j, kCode + 0x2000);   // same instructions elsewhere: a store to a read-only page faults too
    CHECK(cb.writes == wr3 + 1 && cb.last == kRo + 4, "%s: read-only store: +%d at %#x", where, cb.writes - wr3, cb.last);
}
}  // namespace

int main() {
    setenv("IOSUSER_JIT_POOL_MB", "32", 0);
    setenv("IOSUSER_JIT_GOVERNOR", "0", 0);
    g_mem = (uint8_t*)mmap(nullptr, (1ull << 32) + 0x10000, PROT_NONE, MAP_PRIVATE | MAP_ANON | MAP_NORESERVE, -1, 0);
    if (g_mem == MAP_FAILED) { perror("window"); return 2; }
    for (auto [at, len] : {std::pair<uint32_t, uint32_t>{kCode, 0x10000}, {kData, 0x20000}, {kRo, 0x10000}})
        if (mprotect(g_mem + at, len, PROT_READ | PROT_WRITE)) { perror("mprotect"); return 2; }
    const uint32_t copy[] = {0xe3a03000, 0xe4904004, 0xe0833004, 0xe4814004, 0xe2522001, 0x1afffffa, 0xe1a00003, 0xef000000};
    const uint32_t poke[] = {0xe5901000, 0xe5801004, 0xef000000};   // ldr r1,[r0]; str r1,[r0,#4]
    memcpy(g_mem + kCode, copy, sizeof copy);
    memcpy(g_mem + kCode + 0x1000, poke, sizeof poke);
    memcpy(g_mem + kCode + 0x2000, poke, sizeof poke);
    mprotect(g_mem + kRo, 0x10000, PROT_READ);

    // The embedder's handler and alternate stack, installed first, as the emulator would.
    static char stack[256 * 1024];
    stack_t ss{};
    ss.ss_sp = stack;
    ss.ss_size = sizeof stack;
    sigaltstack(&ss, nullptr);
    struct sigaction sa{};
    sa.sa_sigaction = embedder_handler;
    sa.sa_flags = SA_SIGINFO | SA_ONSTACK;
    sigemptyset(&sa.sa_mask);
    sigaction(SIGSEGV, &sa, nullptr);
    sigaction(SIGBUS, &sa, nullptr);

    Cb cb;
    Dynarmic::A32::UserConfig cfg;
    cfg.arch_version = Dynarmic::A32::ArchVersion::v7;
    cfg.code_cache_size = 64u << 10;
    cfg.callbacks = &cb;
    cfg.fastmem_pointer = (uintptr_t)g_mem;
    cfg.recompile_on_fastmem_failure = true;
    cfg.enable_cycle_counting = false;
    Dynarmic::A32::Jit j(cfg);
    cb.jit = &j;

    stack_t now{};
    sigaltstack(nullptr, &now);
    CHECK(now.ss_sp == stack, "dynarmic replaced the embedder's alternate stack");
    struct sigaction cur{};
    sigaction(SIGSEGV, nullptr, &cur);
    CHECK(cur.sa_sigaction != embedder_handler, "the POSIX handler is not the one linked (generic?)");

    guest_tests(j, cb, "main thread");
    CHECK(g_hits == 0, "a guest fault reached the embedder's handler");

    // A thread with no alternate stack of its own.
    std::thread([&] {
        Cb cb2;
        auto c2 = cfg;
        c2.callbacks = &cb2;
        mprotect(g_mem + kRo, 0x10000, PROT_READ);
        Dynarmic::A32::Jit j2(c2);
        cb2.jit = &j2;
        guest_tests(j2, cb2, "second thread");
    }).join();

    // A host fault (not in emitted code) still reaches the embedder's handler, on its stack; twice.
    for (int i = 0; i < 2; i++) {
        if (sigsetjmp(g_jb, 1) == 0) { *(volatile uint32_t*)(g_mem + kNone) = 1; CHECK(false, "no fault"); }
        CHECK(g_hits == i + 1 && g_fault_addr == g_mem + kNone, "chain %d: hits %d at %p", i, (int)g_hits, g_fault_addr);
        CHECK((char*)g_handler_sp > stack && (char*)g_handler_sp < stack + sizeof stack, "not on the alternate stack");
    }
    printf("jit_fastmem_test: %d checks, %d failed\n", g_checks, g_fail);
    return g_fail ? 1 : 0;
}
#endif
