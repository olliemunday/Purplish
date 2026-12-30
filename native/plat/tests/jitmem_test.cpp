// plat/jitmem.h: the two views, the flush, the near hint, give-back and clear failure. Off Apple only
// (Apple keeps cpu/dual_map.cpp). Run in the Linux VM, never on a Mac.
#include <cstdio>
#ifdef __APPLE__
int main() { puts("jitmem_test: skipped on Apple"); return 0; }
#else
#include <csignal>
#include <cstdint>
#include <cstring>
#include <sys/resource.h>
#include <sys/wait.h>
#include <unistd.h>

#include <cerrno>

#include "plat/jitmem.h"
#include "plat/platform.h"

namespace {
int g_fail = 0, g_checks = 0;
#define CHECK(cond, ...) do { g_checks++; if (!(cond)) { g_fail++; printf("FAIL line %d: %s: ", __LINE__, #cond); printf(__VA_ARGS__); puts(""); } } while (0)

// mov w0, #k; ret
int call(plat::JitRegion& r, size_t off, int k, bool write = true) {
    const uint32_t code[2] = {0x52800000u | ((uint32_t)k << 5), 0xd65f03c0u};
    if (write) {
        memcpy((char*)r.rw + off, code, sizeof code);
        plat::jit_flush((char*)r.rx + off, sizeof code);
    }
    return reinterpret_cast<int (*)()>((char*)r.rx + off)();
}
bool all(const void* p, size_t n, unsigned char v) {
    const auto* c = (const unsigned char*)p;
    for (size_t i = 0; i < n; i++) if (c[i] != v) return false;
    return true;
}
// The signal that ends a child doing `f` (0 = it returned).
template<class F> int child_signal(F f) {
    const pid_t pid = fork();
    if (pid == 0) { signal(SIGSEGV, SIG_DFL); signal(SIGBUS, SIG_DFL); f(); _exit(0); }
    int st = 0;
    waitpid(pid, &st, 0);
    return WIFSIGNALED(st) ? WTERMSIG(st) : 0;
}
}  // namespace

int main() {
    const size_t ps = plat::page_size(), size = 4u << 20;
    plat::JitRegion r;
    CHECK(plat::jit_map(size, nullptr, &r), "map: %s", strerror(errno));
    CHECK(r.rx && r.rw && r.rx != r.rw && r.size == size, "views %p %p %zu", r.rx, r.rw, r.size);

    for (int k = 1; k < 1000; k++) CHECK(call(r, (size_t)(k % 64) * 64, k & 0xffff) == (k & 0xffff), "rewrite %d", k);   // same addresses again: flush works
    CHECK(call(r, size - 8, 11) == 11, "last words");
    CHECK(!memcmp(r.rx, r.rw, 4096), "the views differ");

    // The RX view refuses writes, the RW view refuses execution.
    CHECK(child_signal([&] { *(volatile char*)r.rx = 1; }) == SIGSEGV, "rx is writable");
    CHECK(child_signal([&] { reinterpret_cast<void (*)()>(r.rw)(); }) == SIGSEGV, "rw is executable");

    // Give-back: whole pages in the middle, partial pages at both ends, neighbours untouched.
    memset(r.rw, 0xa5, 16 * ps);
    const size_t off = ps / 2, len = 4 * ps;
    CHECK(plat::jit_discard(r, off, len), "discard: %s", strerror(errno));
    CHECK(all((char*)r.rw + off, len, 0) && all((char*)r.rx + off, len, 0), "discarded range does not read zero");
    CHECK(all(r.rw, off, 0xa5) && all((char*)r.rx + off + len, 16 * ps - off - len, 0xa5), "a neighbour was wiped");
    CHECK(plat::jit_discard(r, 8 * ps + 16, 32) && all((char*)r.rw + 8 * ps + 16, 32, 0) && all((char*)r.rw + 8 * ps, 16, 0xa5)
              && all((char*)r.rw + 8 * ps + 48, ps - 48, 0xa5), "discard inside one page");
    CHECK(call(r, 2 * ps, 42) == 42, "code in a page given back");
    CHECK(!plat::jit_discard(r, size - ps, 2 * ps) && errno == EINVAL, "range past the end accepted");
    CHECK(!plat::jit_discard(r, SIZE_MAX - 1, 2) && errno == EINVAL, "wrapping range accepted");

    {   // near_hint: next to this program's code it can be met (nothing else lives there).
        plat::JitRegion n;
        CHECK(plat::jit_map(1u << 20, (const void*)&main, &n), "map near: %s", strerror(errno));
        const intptr_t d = (intptr_t)n.rx - (intptr_t)&main;
        printf("near hint: rx %+.1f MB from main\n", (double)d / 1048576.0);
        CHECK(call(n, 0, 5) == 5, "near region runs");
        plat::jit_unmap(n);
        CHECK(!n.rx && !n.rw && !n.size, "not zeroed");
    }

    void* old_rx = r.rx;
    plat::jit_unmap(r);
    CHECK(child_signal([&] { (void)*(volatile char*)old_rx; }) == SIGSEGV, "still mapped after unmap");
    for (int i = 0; i < 2000; i++) {   // no descriptor or mapping leak
        plat::JitRegion t;
        if (!plat::jit_map(1u << 20, nullptr, &t)) { CHECK(false, "map %d: %s", i, strerror(errno)); break; }
        plat::jit_unmap(t);
    }

    plat::JitRegion bad;
    CHECK(!plat::jit_map(0, nullptr, &bad) && errno == EINVAL && !bad.rx, "size 0");
    CHECK(!plat::jit_map(SIZE_MAX, nullptr, &bad) && !bad.rx, "size too big");
    {   // The system says no: false with an errno, nothing left mapped.
        struct rlimit old{}, rl{};
        getrlimit(RLIMIT_AS, &old);
        rl = old;
        rl.rlim_cur = 1;
        if (setrlimit(RLIMIT_AS, &rl) == 0) {
            errno = 0;
            const bool ok = plat::jit_map(64u << 20, nullptr, &bad);
            const int e = errno;
            setrlimit(RLIMIT_AS, &old);
            CHECK(!ok && e != 0 && !bad.rx && !bad.rw, "mapped under RLIMIT_AS (errno %d)", e);
            printf("refused map: %s\n", strerror(e));
        }
    }
    printf("jitmem_test: page %zu, %d checks, %d failed\n", ps, g_checks, g_fail);
    return g_fail ? 1 : 0;
}
#endif
