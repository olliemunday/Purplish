// rulecheck: measures what the Linux kernel and the Android app sandbox allow, for the Purplish Linux/Android port.
// Plain C11, libc + pthread only; builds against glibc and bionic (API 30). Linux arm64 only (inline asm).
//
//   cc -std=c11 -O2 -Wall -Wextra -fsigned-char -pthread rulecheck.c -o rulecheck
//   ./rulecheck <dir> [threads]
//
// Output, one line per check: NAME PASS|FAIL|INFO detail
//   PASS  works the way the design needs
//   FAIL  does not
//   INFO  a fact, with no expectation attached
#define _GNU_SOURCE 1
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <poll.h>
#include <pthread.h>
#include <sched.h>
#include <setjmp.h>
#include <signal.h>
#include <stdarg.h>
#include <stdatomic.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/auxv.h>
#include <sys/epoll.h>
#include <sys/eventfd.h>
#include <sys/file.h>
#include <sys/inotify.h>
#include <sys/mman.h>
#include <sys/prctl.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/timerfd.h>
#include <sys/un.h>
#include <sys/utsname.h>
#include <sys/vfs.h>
#include <sys/xattr.h>
#include <time.h>
#include <unistd.h>
#ifdef __ANDROID__
#include <linux/memfd.h>
#endif
#include <linux/futex.h>

#include "rulecheck.h"

#ifndef MFD_CLOEXEC
#define MFD_CLOEXEC 1U
#endif
#ifndef MAP_FIXED_NOREPLACE
#define MAP_FIXED_NOREPLACE 0x100000
#endif
#ifndef MREMAP_MAYMOVE
#define MREMAP_MAYMOVE 1
#endif
#ifndef MREMAP_FIXED
#define MREMAP_FIXED 2
#endif
#ifndef FALLOC_FL_KEEP_SIZE
#define FALLOC_FL_KEEP_SIZE 1
#endif
#ifndef FALLOC_FL_PUNCH_HOLE
#define FALLOC_FL_PUNCH_HOLE 2
#endif
#ifndef PR_SET_TAGGED_ADDR_CTRL
#define PR_SET_TAGGED_ADDR_CTRL 55
#define PR_GET_TAGGED_ADDR_CTRL 56
#define PR_TAGGED_ADDR_ENABLE 1
#endif
#ifndef HWCAP2_MTE
#define HWCAP2_MTE (1 << 18)
#endif
#ifndef HWCAP_ATOMICS
#define HWCAP_ATOMICS (1 << 8)
#endif

// ---------------------------------------------------------------- reporting

static void (*g_out)(const char *line);
static int g_pass, g_fail;
static int g_nthreads = 1000;
static size_t PG;

void rulecheck_set_threads(int n) {
    if (n > 0) g_nthreads = n;
}

static void line(const char *name, const char *verdict, const char *fmt, va_list ap) {
    char detail[600], buf[720];
    vsnprintf(detail, sizeof detail, fmt, ap);
    snprintf(buf, sizeof buf, "%s %s %s", name, verdict, detail);
    if (g_out) g_out(buf);
}

__attribute__((format(printf, 2, 3))) static void info(const char *name, const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    line(name, "INFO", fmt, ap);
    va_end(ap);
}

__attribute__((format(printf, 3, 4))) static void check(const char *name, int ok, const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    if (ok) g_pass++;
    else g_fail++;
    line(name, ok ? "PASS" : "FAIL", fmt, ap);
    va_end(ap);
}

static const char *en(int e) {
    switch (e) {
    case 0: return "ok";
    case EPERM: return "EPERM";
    case ENOENT: return "ENOENT";
    case EINTR: return "EINTR";
    case EIO: return "EIO";
    case EBADF: return "EBADF";
    case EAGAIN: return "EAGAIN";
    case ENOMEM: return "ENOMEM";
    case EACCES: return "EACCES";
    case EFAULT: return "EFAULT";
    case EEXIST: return "EEXIST";
    case EXDEV: return "EXDEV";
    case ENODEV: return "ENODEV";
    case EINVAL: return "EINVAL";
    case EMFILE: return "EMFILE";
    case ENOSPC: return "ENOSPC";
    case ERANGE: return "ERANGE";
    case ENAMETOOLONG: return "ENAMETOOLONG";
    case ENOSYS: return "ENOSYS";
    case ENODATA: return "ENODATA";
    case EOPNOTSUPP: return "EOPNOTSUPP";
    case E2BIG: return "E2BIG";
    case EADDRINUSE: return "EADDRINUSE";
    case ECONNREFUSED: return "ECONNREFUSED";
    case EISDIR: return "EISDIR";
    default: break;
    }
    static __thread char b[24];
    snprintf(b, sizeof b, "errno%d", e);
    return b;
}

// errno of a call that returns -1 on failure, or 0.
static int err_of(long r) { return r == -1 ? errno : 0; }

static uint64_t now_ns(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (uint64_t)t.tv_sec * 1000000000ull + (uint64_t)t.tv_nsec;
}

static void msleep(int ms) {
    struct timespec t = {ms / 1000, (ms % 1000) * 1000000L};
    while (nanosleep(&t, &t) == -1 && errno == EINTR) {}
}

// ---------------------------------------------------------------- fault guard

static __thread sigjmp_buf g_jb;
static __thread volatile sig_atomic_t g_armed;
static __thread volatile sig_atomic_t g_sig;
static const int g_guarded[] = {SIGSEGV, SIGBUS, SIGILL, SIGSYS, SIGTRAP};
#define NGUARD 5
static struct sigaction g_old[NGUARD];

static void guard_handler(int sig, siginfo_t *si, void *uc) {
    (void)si;
    (void)uc;
    if (g_armed) {
        g_armed = 0;
        g_sig = sig;
        siglongjmp(g_jb, 1);
    }
    signal(sig, SIG_DFL);  // not ours: the fault repeats and takes the default action
}

static void guard_install(void) {
    struct sigaction sa;
    memset(&sa, 0, sizeof sa);
    sa.sa_sigaction = guard_handler;
    sa.sa_flags = SA_SIGINFO;
    sigemptyset(&sa.sa_mask);
    for (int i = 0; i < NGUARD; i++) sigaction(g_guarded[i], &sa, &g_old[i]);
}

static void guard_remove(void) {
    for (int i = 0; i < NGUARD; i++) sigaction(g_guarded[i], &g_old[i], NULL);
}

static const char *signame(int s) {
    return s == SIGSEGV ? "SIGSEGV" : s == SIGBUS ? "SIGBUS" : s == SIGILL ? "SIGILL" : s == SIGSYS ? "SIGSYS"
           : s == SIGTRAP ? "SIGTRAP" : "none";
}

// TRY { ... } CATCH { ... }  -- the CATCH block runs if the TRY block faulted; g_sig says how.
#define TRY              \
    g_sig = 0;           \
    if (sigsetjmp(g_jb, 1) == 0) { \
        g_armed = 1;
#define CATCH  \
    g_armed = 0; \
    }          \
    else

static int faults_on_write(volatile uint8_t *p) {
    volatile int faulted = 0;
    TRY { *p = 1; }
    CATCH { faulted = 1; }
    return faulted;
}

static int try_read(const volatile uint8_t *p, uint8_t *v) {
    volatile int ok = 0;
    TRY {
        *v = *p;
        ok = 1;
    }
    CATCH { ok = 0; }
    return ok;
}

// ---------------------------------------------------------------- /proc/self

static int read_file(const char *path, char *buf, size_t cap) {
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return -1;
    size_t n = 0;
    while (n + 1 < cap) {
        ssize_t r = read(fd, buf + n, cap - 1 - n);
        if (r <= 0) break;
        n += (size_t)r;
    }
    buf[n] = 0;
    close(fd);
    return (int)n;
}

static long maps_lines(void) {
    int fd = open("/proc/self/maps", O_RDONLY | O_CLOEXEC);
    if (fd < 0) return -1;
    char b[65536];
    long n = 0;
    ssize_t r;
    while ((r = read(fd, b, sizeof b)) > 0)
        for (ssize_t i = 0; i < r; i++)
            if (b[i] == '\n') n++;
    close(fd);
    return n;
}

static void statm(long *virt_kb, long *res_kb) {
    char b[256];
    long v = 0, r = 0;
    if (read_file("/proc/self/statm", b, sizeof b) > 0) sscanf(b, "%ld %ld", &v, &r);
    if (virt_kb) *virt_kb = v * (long)(PG / 1024);
    if (res_kb) *res_kb = r * (long)(PG / 1024);
}

static void rollup(long *rss_kb, long *pss_kb) {
    char b[4096];
    *rss_kb = *pss_kb = -1;
    if (read_file("/proc/self/smaps_rollup", b, sizeof b) <= 0) return;
    const char *p = strstr(b, "\nRss:");
    if (p) sscanf(p + 5, "%ld", rss_kb);
    p = strstr(b, "\nPss:");
    if (p) sscanf(p + 5, "%ld", pss_kb);
}

static int fd_count(void) {
    DIR *d = opendir("/proc/self/fd");
    if (!d) return -1;
    int n = 0;
    while (readdir(d)) n++;
    closedir(d);
    return n - 3;  // ".", "..", and the DIR's own fd
}

static int memfd_sized(size_t len) {
    int fd = memfd_create("rulecheck", MFD_CLOEXEC);
    if (fd < 0) return -1;
    if (ftruncate(fd, (off_t)len) != 0) {
        int e = errno;
        close(fd);
        errno = e;
        return -1;
    }
    return fd;
}

// ---------------------------------------------------------------- 1. env

// Value of "Key:" in /proc/self/status, without the leading blanks.
static void status_field(const char *st, const char *key, char *out, size_t cap) {
    snprintf(out, cap, "?");
    const char *p = strstr(st, key);
    if (!p) return;
    p += strlen(key);
    while (*p == ' ' || *p == '\t') p++;
    size_t n = strcspn(p, "\n");
    snprintf(out, cap, "%.*s", (int)n, p);
}

static void check_sandbox(void) {
    char ctx[256] = "", st[8192] = "", sec[32], nnp[32], uid[96];
    if (read_file("/proc/self/attr/current", ctx, sizeof ctx) <= 0) snprintf(ctx, sizeof ctx, "none");
    ctx[strcspn(ctx, "\n")] = 0;
    read_file("/proc/self/status", st, sizeof st);
    status_field(st, "\nSeccomp:", sec, sizeof sec);
    status_field(st, "\nNoNewPrivs:", nnp, sizeof nnp);
    status_field(st, "\nUid:", uid, sizeof uid);
    for (char *c = uid; *c; c++)
        if (*c == '\t') *c = ' ';
    info("env.sandbox", "selinux=%s uid=%s seccomp=%s (2 = filter) no_new_privs=%s", ctx, uid, sec, nnp);
}

// How many mappings the process may have: split a reservation with mprotect until the kernel says no.
static void probe_map_limit(void) {
    const size_t cap = 100000;  // splits, two mappings each
    uint8_t *r = mmap(NULL, 2 * cap * PG, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
    if (r == MAP_FAILED) {
        info("env.map_limit", "reserve failed %s", en(errno));
        return;
    }
    long base = maps_lines();
    size_t i = 0;
    int e = 0;
    for (; i < cap; i++)
        if (mprotect(r + (2 * i + 1) * PG, PG, PROT_READ) != 0) {
            e = errno;
            break;
        }
    munmap(r, 2 * cap * PG);
    if (e) info("env.map_limit", "about %ld mappings, then %s (%ld before the probe)", base + 2 * (long)i, en(e), base);
    else info("env.map_limit", "more than %ld mappings (no limit hit)", base + 2 * (long)cap);
}

static void check_env(void) {
    check_sandbox();
    info("env.page_size", "%zu bytes", PG);
    struct utsname u;
    if (uname(&u) == 0) info("env.kernel", "%s %s %s", u.sysname, u.release, u.machine);
    else info("env.kernel", "uname failed %s", en(errno));
    unsigned long hw = getauxval(AT_HWCAP), hw2 = getauxval(AT_HWCAP2);
    info("env.hwcap", "AT_HWCAP=0x%lx AT_HWCAP2=0x%lx LSE(atomics)=%s MTE=%s", hw, hw2, (hw & HWCAP_ATOMICS) ? "yes" : "no",
         (hw2 & HWCAP2_MTE) ? "yes" : "no");
#if defined(__aarch64__)
    uint64_t ctr;
    __asm__ volatile("mrs %0, ctr_el0" : "=r"(ctr));
    info("env.ctr_el0", "0x%llx IDC=%d DIC=%d (1 = that cache maintenance step is not needed on this CPU)",
         (unsigned long long)ctr, (int)((ctr >> 28) & 1), (int)((ctr >> 29) & 1));
#endif
    info("env.cpus", "%ld online", sysconf(_SC_NPROCESSORS_ONLN));
    struct rlimit nf, np;
    getrlimit(RLIMIT_NOFILE, &nf);
    getrlimit(RLIMIT_NPROC, &np);
    info("env.limits", "uid=%d open files soft=%llu hard=%llu, processes soft=%llu", (int)getuid(),
         (unsigned long long)nf.rlim_cur, (unsigned long long)nf.rlim_max, (unsigned long long)np.rlim_cur);
    char b[64];
    if (read_file("/proc/sys/vm/max_map_count", b, sizeof b) > 0) info("env.max_map_count", "%ld", atol(b));
    else info("env.max_map_count", "not readable (%s)", en(errno));
    probe_map_limit();

    int bits = 0;
    for (int n = 56; n >= 32; n--) {
        uint64_t a = (1ull << (n - 1)) + (1ull << (n - 2));
        void *p = mmap((void *)(uintptr_t)a, PG, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1, 0);
        if (p == MAP_FAILED) continue;
        int at = (uintptr_t)p == a;
        munmap(p, PG);
        if (at) {
            bits = n;
            break;
        }
    }
    void *any = mmap(NULL, PG, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    int local = 0;
    info("env.va_bits", "highest user address space: %d bits (%llu GiB); plain mmap gave %p, stack at %p", bits,
         bits > 30 ? 1ull << (bits - 30) : 0ull, any, (void *)&local);
    if (any != MAP_FAILED) munmap(any, PG);

    enum { MAXR = 4096 };
    static void *rp[MAXR];
    static size_t rl[MAXR];
    int nr = 0;
    uint64_t total = 0;
    for (size_t chunk = (size_t)1 << 46; chunk >= ((size_t)1 << 30) && nr < MAXR;) {
        void *p = mmap(NULL, chunk, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
        if (p == MAP_FAILED) {
            chunk >>= 1;
            continue;
        }
        rp[nr] = p;
        rl[nr++] = chunk;
        total += chunk;
    }
    for (int i = 0; i < nr; i++) munmap(rp[i], rl[i]);
    info("env.va_reservable", "%llu GiB reservable as PROT_NONE in %d mappings (1 GiB minimum chunk)",
         (unsigned long long)(total >> 30), nr);
}

// ---------------------------------------------------------------- 2. JIT

typedef uint32_t (*jitfn)(void);

// movz w0,#lo; movk w0,#hi,lsl 16; ret
static void emit(uint32_t *w, uint32_t v) {
    w[0] = 0x52800000u | ((v & 0xffffu) << 5);
    w[1] = 0x72a00000u | ((v >> 16) << 5);
    w[2] = 0xd65f03c0u;
}

static void jit_write(uint8_t *rw, uint8_t *rx, uint32_t v) {
    emit((uint32_t *)rw, v);
    __builtin___clear_cache((char *)rx, (char *)rx + 12);
}

static inline void isb(void) {
#if defined(__aarch64__)
    __asm__ volatile("isb" ::: "memory");
#endif
}

#define JIT_ROUNDS 10000
#define JIT_SLOT 256

typedef struct {
    uint8_t *rw, *rx;
    int idx;
    atomic_int *done, *bad, *started;
    atomic_ulong *calls;
} JitArg;

static void *jit_runner(void *p) {
    JitArg *a = p;
    volatile unsigned long n = 0;
    uint32_t want = 0x10000000u + (uint32_t)a->idx;
    jitfn f = (jitfn)(void *)(a->rx + (size_t)a->idx * JIT_SLOT);
    atomic_fetch_add(a->started, 1);
    TRY {
        while (!atomic_load(a->done) || n < JIT_ROUNDS) {
            if (f() != want) atomic_fetch_add(a->bad, 1);
            n++;
        }
    }
    CATCH { atomic_fetch_add(a->bad, 1000000); }
    atomic_fetch_add(a->calls, n);
    return NULL;
}

// One thread compiles, another runs what it published: what dynarmic does for shared code.
typedef struct {
    uint8_t *rw, *rx;
    atomic_uint seq, ack;
    atomic_int bad;
} Pub;

static void *jit_consumer(void *p) {
    Pub *q = p;
    TRY {
        for (unsigned s = 1; s <= JIT_ROUNDS; s++) {
            while (atomic_load_explicit(&q->seq, memory_order_acquire) != s) sched_yield();
            isb();  // the slot may have held other code before: resynchronise the instruction stream
            jitfn f = (jitfn)(void *)(q->rx + (s % 4) * JIT_SLOT);
            if (f() != 0x20000000u + s) atomic_fetch_add(&q->bad, 1);
            atomic_store_explicit(&q->ack, s, memory_order_release);
        }
    }
    CATCH {
        atomic_fetch_add(&q->bad, 1000000);
        atomic_store(&q->ack, ~0u);
    }
    return NULL;
}

static void check_jit(void) {
    size_t len = 16 * PG;
    int fd = memfd_sized(len);
    if (fd < 0) {
        check("jit.memfd_create", 0, "%s", en(errno));
    } else {
        check("jit.memfd_create", 1, "ok");
    }
    uint8_t *rw = MAP_FAILED, *rx = MAP_FAILED;
    if (fd >= 0) {
        rw = mmap(NULL, len, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
        int erw = rw == MAP_FAILED ? errno : 0;
        rx = mmap(NULL, len, PROT_READ | PROT_EXEC, MAP_SHARED, fd, 0);
        int erx = rx == MAP_FAILED ? errno : 0;
        check("jit.views", !erw && !erx, "RW view %s, RX view %s", en(erw), en(erx));
    }
    if (rw != MAP_FAILED && rx != MAP_FAILED) {
        volatile uint32_t a = 0, b = 0;
        TRY {
            jit_write(rw, rx, 0x11112222u);
            a = ((jitfn)(void *)rx)();
            jit_write(rw, rx, 0x33334444u);
            b = ((jitfn)(void *)rx)();
        }
        CATCH {}
        int ok = !g_sig && a == 0x11112222u && b == 0x33334444u;
        check("jit.write_run_patch", ok, "first 0x%x, patched 0x%x, fault %s", a, b, signame(g_sig));
        if (ok) {
            // 8 threads: this one patches and runs slot 0, 7 others run their own functions in the same page.
            atomic_int done = 0, bad = 0, started = 0;
            atomic_ulong calls = 0;
            JitArg args[7];
            pthread_t th[7];
            int nth = 0;
            for (int i = 0; i < 7; i++) {
                jit_write(rw + (size_t)(i + 1) * JIT_SLOT, rx + (size_t)(i + 1) * JIT_SLOT,
                          0x10000000u + (uint32_t)(i + 1));
                args[i] = (JitArg){rw, rx, i + 1, &done, &bad, &started, &calls};
                if (pthread_create(&th[i], NULL, jit_runner, &args[i]) != 0) break;
                nth++;
            }
            while (atomic_load(&started) < nth) sched_yield();
            volatile int patched_bad = 0;
            TRY {
                for (uint32_t i = 0; i < JIT_ROUNDS; i++) {
                    jit_write(rw, rx, 0x40000000u + i);
                    if (((jitfn)(void *)rx)() != 0x40000000u + i) patched_bad++;
                }
            }
            CATCH { patched_bad = 1000000; }
            atomic_store(&done, 1);
            for (int i = 0; i < nth; i++) pthread_join(th[i], NULL);
            check("jit.threads", nth == 7 && !patched_bad && !atomic_load(&bad),
                  "%d patches, %lu calls on %d other threads, wrong patched=%d others=%d", JIT_ROUNDS,
                  atomic_load(&calls), nth, patched_bad, atomic_load(&bad));

            static Pub q;
            q.rw = rw;
            q.rx = rx + 8 * PG;
            atomic_store(&q.seq, 0);
            atomic_store(&q.ack, 0);
            atomic_store(&q.bad, 0);
            pthread_t c;
            if (pthread_create(&c, NULL, jit_consumer, &q) == 0) {
                for (unsigned s = 1; s <= JIT_ROUNDS; s++) {
                    jit_write(rw + 8 * PG + (s % 4) * JIT_SLOT, q.rx + (s % 4) * JIT_SLOT, 0x20000000u + s);
                    atomic_store_explicit(&q.seq, s, memory_order_release);
                    unsigned k;
                    while ((k = atomic_load_explicit(&q.ack, memory_order_acquire)) != s && k != ~0u) sched_yield();
                    if (k == ~0u) break;
                }
                pthread_join(c, NULL);
                check("jit.cross_thread", !atomic_load(&q.bad),
                      "%d functions written here, run on another thread after ISB, wrong=%d", JIT_ROUNDS,
                      atomic_load(&q.bad));
            }

            const int N = 100000;
            volatile uint32_t sink = 0;
            uint64_t t0 = now_ns();
            for (int i = 0; i < N; i++) {
                jit_write(rw, rx, (uint32_t)i);
                sink += ((jitfn)(void *)rx)();
            }
            uint64_t t1 = now_ns();
            for (int i = 0; i < N; i++) sink += ((jitfn)(void *)rx)();
            uint64_t t2 = now_ns();
            info("jit.time", "write+flush+run %.1f ns, run alone %.1f ns (3 instructions, %d rounds)",
                 (double)(t1 - t0) / N, (double)(t2 - t1) / N, N);
        }
        TRY {
            int r = madvise(rw, len, MADV_REMOVE);
            int e = err_of(r);
            uint32_t w = *(volatile uint32_t *)rx;
            check("jit.give_back", !r && w == 0, "MADV_REMOVE on RW view %s, RX view then reads 0x%x", en(e), w);
        }
        CATCH { check("jit.give_back", 0, "fault %s", signame(g_sig)); }
    }
    if (rw != MAP_FAILED) munmap(rw, len);
    if (rx != MAP_FAILED) munmap(rx, len);
    if (fd >= 0) close(fd);

    // Other ways to get executable memory, for reference.
    uint8_t *p = mmap(NULL, PG, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (p != MAP_FAILED) {
        emit((uint32_t *)p, 7);
        int e = err_of(mprotect(p, PG, PROT_READ | PROT_EXEC));
        volatile uint32_t v = 0;
        if (!e) {
            __builtin___clear_cache((char *)p, (char *)p + 12);
            TRY { v = ((jitfn)(void *)p)(); }
            CATCH {}
        }
        info("jit.anon_mprotect_rx", "%s%s", en(e), !e && v == 7 ? ", runs" : "");
        munmap(p, PG);
    }
    p = mmap(NULL, PG, PROT_READ | PROT_WRITE | PROT_EXEC, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    info("jit.anon_rwx", "%s", p == MAP_FAILED ? en(errno) : "allowed");
    if (p != MAP_FAILED) munmap(p, PG);
}

// A second, executable view made with mremap(old_size = 0) + mprotect, of a shared mapping.
static void jit_alias_exec(const char *name, int fd) {
    size_t len = 4 * PG;
    uint8_t *w = mmap(NULL, len, PROT_READ | PROT_WRITE, MAP_SHARED | (fd < 0 ? MAP_ANONYMOUS : 0), fd, 0);
    if (w == MAP_FAILED) {
        check(name, 0, "mmap RW: %s", en(errno));
        return;
    }
    uint8_t *x = mremap(w, 0, len, MREMAP_MAYMOVE);
    if (x == MAP_FAILED) {
        check(name, 0, "mremap: %s", en(errno));
        munmap(w, len);
        return;
    }
    int e = err_of(mprotect(x, len, PROT_READ | PROT_EXEC));
    volatile uint32_t a = 0, b = 0;
    if (!e) {
        TRY {
            jit_write(w, x, 0x55556666u);
            a = ((jitfn)(void *)x)();
            jit_write(w, x, 0x77778888u);
            b = ((jitfn)(void *)x)();
        }
        CATCH {}
    }
    check(name, !e && a == 0x55556666u && b == 0x77778888u, "mprotect(alias, RX) %s; wrote via RW, ran via alias: 0x%x, 0x%x",
          en(e), a, b);
    munmap(x, len);
    munmap(w, len);
}

static void check_jit_alias(void) {
    jit_alias_exec("jit.anon_shared_alias_rx", -1);
    int fd = memfd_sized(4 * PG);
    if (fd >= 0) {
        jit_alias_exec("jit.memfd_alias_rx", fd);
        close(fd);
    }
}

// ---------------------------------------------------------------- 3. tagged pointers

#if defined(__aarch64__)
static uint32_t ldxr_add(volatile uint32_t *p, uint32_t add) {
    uint32_t v, fail;
    __asm__ volatile("1: ldaxr %w0, [%2]\n"
                     "   add   %w0, %w0, %w3\n"
                     "   stlxr %w1, %w0, [%2]\n"
                     "   cbnz  %w1, 1b\n"
                     : "=&r"(v), "=&r"(fail)
                     : "r"(p), "r"(add)
                     : "memory");
    return v;
}

static int lse_ops(volatile uint32_t *p) {
    uint32_t old, add = 5, swp = 100, nv = 200, cmp;
    *p = 1;
    __asm__ volatile(".arch_extension lse\n ldaddal %w1, %w0, [%2]" : "=r"(old) : "r"(add), "r"(p) : "memory");
    if (old != 1 || *p != 6) return 0;
    __asm__ volatile(".arch_extension lse\n swpal %w1, %w0, [%2]" : "=r"(old) : "r"(swp), "r"(p) : "memory");
    if (old != 6 || *p != 100) return 0;
    cmp = 100;
    __asm__ volatile(".arch_extension lse\n casal %w0, %w1, [%2]" : "+r"(cmp) : "r"(nv), "r"(p) : "memory");
    return cmp == 100 && *p == 200;
}
#endif

typedef struct {
    uint8_t *pg;
    uintptr_t tag;
    int enable;       // turn on the tagged address ABI for this thread first
    int before, set_err, werr, rerr;
} TagSys;

static void *tag_syscall(void *p) {
    TagSys *t = p;
    t->before = prctl(PR_GET_TAGGED_ADDR_CTRL, 0, 0, 0, 0);
    if (t->enable) t->set_err = err_of(prctl(PR_SET_TAGGED_ADDR_CTRL, PR_TAGGED_ADDR_ENABLE, 0, 0, 0));
    else if (t->before > 0) t->set_err = err_of(prctl(PR_SET_TAGGED_ADDR_CTRL, 0, 0, 0, 0));
    int fd[2];
    if (pipe(fd) != 0) return NULL;
    void *tp = (void *)((uintptr_t)t->pg | t->tag);
    t->werr = err_of(write(fd[1], tp, 4));
    if (write(fd[1], "abcd", 4) == 4) t->rerr = err_of(read(fd[0], tp, 4));
    close(fd[0]);
    close(fd[1]);
    return NULL;
}

// The C library's own pointer tags (Android tags heap pointers in the top byte).
static void check_heap_tags(void) {
    info("tag.this_thread", "PR_GET_TAGGED_ADDR_CTRL=%d on the calling thread (bit 0 = tagged system call arguments on)",
         prctl(PR_GET_TAGGED_ADDR_CTRL, 0, 0, 0, 0));
    void *m = malloc(64), *big = malloc((size_t)8 << 20), *mm = mmap(NULL, PG, PROT_READ, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (m && big && mm != MAP_FAILED)
        info("tag.heap", "top byte of malloc(64)=0x%02x, malloc(8 MiB)=0x%02x, mmap=0x%02x (%p, %p, %p)",
             (unsigned)((uintptr_t)m >> 56), (unsigned)((uintptr_t)big >> 56), (unsigned)((uintptr_t)mm >> 56), m, big, mm);
    if (m) {
        int fd[2];
        if (pipe(fd) == 0) {
            memset(m, 'h', 4);
            info("tag.heap_syscall", "write() of a malloc pointer: %s", en(err_of(write(fd[1], m, 4))));
            close(fd[0]);
            close(fd[1]);
        }
    }
    free(m);
    free(big);
    if (mm != MAP_FAILED) munmap(mm, PG);
}

static void check_tags(void) {
#if defined(__aarch64__)
    check_heap_tags();
    uint8_t *pg = mmap(NULL, PG, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (pg == MAP_FAILED) {
        check("tag.mmap", 0, "%s", en(errno));
        return;
    }
    const uintptr_t tags[3] = {(uintptr_t)1 << 63, (uintptr_t)1 << 62, (uintptr_t)3 << 62};
    const char *names[3] = {"bit63", "bit62", "bits63+62"};
    int lse = (getauxval(AT_HWCAP) & HWCAP_ATOMICS) != 0;
    for (int i = 0; i < 3; i++) {
        char name[48];
        volatile uint32_t *plain = (volatile uint32_t *)pg;
        volatile uint32_t *tg = (volatile uint32_t *)((uintptr_t)pg | tags[i]);
        volatile int ls = 0, ex = 0, at = -1;
        TRY {
            plain[1] = 0x5a5a1234u;
            uint32_t a = tg[1];
            tg[2] = 0x13572468u;
            ls = a == 0x5a5a1234u && plain[2] == 0x13572468u;
            plain[3] = 40;
            ex = ldxr_add(tg + 3, 2) == 42 && plain[3] == 42;
            if (lse) at = lse_ops(tg + 4) && plain[4] == 200;
        }
        CATCH {}
        snprintf(name, sizeof name, "tag.%s", names[i]);
        check(name, !g_sig && ls && ex && at != 0, "load/store %s, LDXR/STXR %s, LSE %s, fault %s", ls ? "ok" : "BAD",
              ex ? "ok" : "BAD", at < 0 ? "not present" : at ? "ok" : "BAD", signame(g_sig));
    }
    // Tagged pointers given to the kernel. The tagged address ABI is a per-thread switch, so use a fresh thread.
    for (int en_abi = 0; en_abi <= 1; en_abi++) {
        for (int i = 0; i < 3; i++) {
            TagSys t = {pg, tags[i], en_abi, -1, 0, 0, 0};
            pthread_t th;
            if (pthread_create(&th, NULL, tag_syscall, &t) != 0) continue;
            pthread_join(th, NULL);
            char name[64];
            snprintf(name, sizeof name, "tag.syscall_%s.%s", en_abi ? "abi_on" : "abi_off", names[i]);
            info(name, "write() %s, read() %s (inherited TAGGED_ADDR_CTRL=%d, prctl %s)", en(t.werr), en(t.rerr),
                 t.before, en(t.set_err));
        }
    }
    munmap(pg, PG);
#else
    info("tag", "not AArch64, skipped");
#endif
}

// ---------------------------------------------------------------- 4. page aliasing

enum { M_MEMFD, M_MREMAP };

typedef struct {
    int method, fd;
    size_t off;  // offset in fd
    uint8_t *p;
    size_t len;
} Region;

static int region_new(Region *r, int method, size_t len) {
    r->method = method;
    r->fd = -1;
    r->off = 0;
    r->len = len;
    if (method == M_MEMFD) {
        r->fd = memfd_sized(len);
        if (r->fd < 0) return 0;
        r->p = mmap(NULL, len, PROT_READ | PROT_WRITE, MAP_SHARED, r->fd, 0);
    } else {
        r->p = mmap(NULL, len, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    }
    if (r->p == MAP_FAILED) {
        int e = errno;
        if (r->fd >= 0) close(r->fd);
        r->fd = -1;
        errno = e;
        return 0;
    }
    return 1;
}

// Second view of [off, off+len) of the region, at `fixed` if not NULL.
static uint8_t *region_alias(const Region *r, size_t off, size_t len, void *fixed) {
    if (r->method == M_MEMFD)
        return mmap(fixed, len, PROT_READ | PROT_WRITE, MAP_SHARED | (fixed ? MAP_FIXED : 0), r->fd,
                    (off_t)(r->off + off));
    if (fixed) return mremap(r->p + off, 0, len, MREMAP_MAYMOVE | MREMAP_FIXED, fixed);
    return mremap(r->p + off, 0, len, MREMAP_MAYMOVE);
}

static void region_free(Region *r) {
    if (r->p && r->p != MAP_FAILED) munmap(r->p, r->len);
    if (r->fd >= 0) close(r->fd);
    r->p = NULL;
    r->fd = -1;
}

static void alias_semantics(int method, const char *m) {
    char n[64];
#define N(s) (snprintf(n, sizeof n, "alias.%s.%s", m, s), n)
    const size_t len = 16 * PG;
    Region r;
    if (!region_new(&r, method, len)) {
        check(N("region"), 0, "%s", en(errno));
        return;
    }
    for (size_t i = 0; i < len; i += PG) r.p[i] = (uint8_t)(i / PG + 1);
    uint8_t *a = region_alias(&r, 0, len, NULL);
    if (a == MAP_FAILED) {
        check(N("create"), 0, "%s", en(errno));
        region_free(&r);
        return;
    }
    {
        int ok = a != r.p && a[0] == 1 && a[5 * PG] == 6;
        a[1] = 0x77;
        r.p[2] = 0x88;
        ok = ok && r.p[1] == 0x77 && a[2] == 0x88;
        check(N("both_ways"), ok, "writes through either view seen by the other");
    }
    {
        uint8_t *a2 = region_alias(&r, 0, len, NULL);
        int ok = 0;
        if (a2 != MAP_FAILED) {
            munmap(a2, len);
            uint8_t v = 0;
            ok = try_read(r.p + 5 * PG, &v) && v == 6 && try_read(a + 5 * PG, &v) && v == 6;
        }
        check(N("unmap_alias"), ok, "unmapping one alias leaves source and other alias intact");
    }
    {
        uint8_t *s = region_alias(&r, 3 * PG, 3 * PG, NULL);
        int ok = s != MAP_FAILED && s[0] == 4 && s[2 * PG] == 6;
        if (ok) {
            s[PG + 7] = 0x5c;
            ok = r.p[4 * PG + 7] == 0x5c && a[4 * PG + 7] == 0x5c;
        }
        check(N("subrange"), ok, "3 pages at page offset 3%s%s", s == MAP_FAILED ? ": " : "",
              s == MAP_FAILED ? en(errno) : "");
        if (s != MAP_FAILED) munmap(s, 3 * PG);
    }
    {
        // MAP_FIXED over the middle of an existing private mapping (host_alias_at).
        uint8_t *dst = mmap(NULL, 8 * PG, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        int ok = 0, e = 0;
        if (dst != MAP_FAILED) {
            memset(dst, 0xaa, 8 * PG);
            uint8_t *got = region_alias(&r, PG, 4 * PG, dst + 2 * PG);
            e = got == MAP_FAILED ? errno : 0;
            if (got == dst + 2 * PG) {
                ok = got[0] == 2 && got[3 * PG] == 5 && dst[2 * PG - 1] == 0xaa && dst[6 * PG] == 0xaa;
                got[9] = 0x31;
                ok = ok && r.p[PG + 9] == 0x31;
            }
            munmap(dst, 8 * PG);
        }
        check(N("fixed_over"), ok, "alias placed over an existing mapping, neighbours untouched (%s)", en(e));
    }
    {
        // The double-mapped audio ring: the second half of one reservation aliases the first.
        Region h;
        int ok = 0;
        if (region_new(&h, method, 4 * PG)) {
            uint8_t *got = region_alias(&h, 0, 2 * PG, h.p + 2 * PG);
            if (got == h.p + 2 * PG) {
                h.p[5] = 0x12;
                got[PG + 6] = 0x34;
                ok = got[5] == 0x12 && h.p[PG + 6] == 0x34;
            }
            region_free(&h);
        }
        check(N("ring"), ok, "second half of a region re-pointed at its first half");
    }
    {
        int e = err_of(mprotect(a, len, PROT_READ));
        int ro = faults_on_write(a + 3);
        int src = !faults_on_write(r.p + 3);
        uint8_t v = 0;
        int seen = try_read(a + 3, &v) && v == 1;
        check(N("prot_one_view"), !e && ro && src && seen,
              "mprotect(alias, R) %s: alias write faults=%d, source writable=%d, alias sees source write=%d", en(e), ro,
              src, seen);
        mprotect(a, len, PROT_READ | PROT_WRITE);
    }
    {
        Region ar = r;
        ar.p = a;
        uint8_t *aa = region_alias(&ar, PG, PG, NULL);  // memfd: uses the same fd and offset
        int ok = aa != MAP_FAILED && aa[0] == 2;
        check(N("alias_of_alias"), ok, "%s", aa == MAP_FAILED ? en(errno) : "ok");
        if (aa != MAP_FAILED) munmap(aa, PG);
    }
    {
        // Source view made read-only, then aliased: what protection does the alias get?
        mprotect(r.p, len, PROT_READ);
        uint8_t *b = region_alias(&r, 0, len, NULL);
        if (b == MAP_FAILED) info(N("ro_source"), "alias failed %s", en(errno));
        else {
            int ro = faults_on_write(b + 4);
            int e = ro ? err_of(mprotect(b, len, PROT_READ | PROT_WRITE)) : 0;
            info(N("ro_source"), "alias of a read-only view is %s%s%s", ro ? "read-only; mprotect to RW: " : "writable",
                 ro ? en(e) : "", ro && !e && !faults_on_write(b + 4) ? ", then writable" : "");
            munmap(b, len);
        }
        mprotect(r.p, len, PROT_READ | PROT_WRITE);
    }
    {
        r.p[7 * PG] = 0x66;
        munmap(r.p, len);
        uint8_t v = 0;
        int ok = try_read(a + 7 * PG, &v) && v == 0x66;
        if (ok) {
            a[7 * PG] = 0x67;
            ok = a[7 * PG] == 0x67;
        }
        check(N("unmap_source"), ok, "source unmapped, alias still reads and writes");
        r.p = NULL;
    }
    munmap(a, len);
    region_free(&r);
#undef N
}

// Cases where mremap(old_size=0) does not do what Darwin's vm_remap does.
static void mremap_traps(void) {
    {
        uint8_t *p = mmap(NULL, 2 * PG, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        if (p != MAP_FAILED) {
            p[0] = 9;
            void *a = mremap(p, 0, 2 * PG, MREMAP_MAYMOVE);
            int e = a == MAP_FAILED ? errno : 0;
            info("alias.mremap.private_source", "mremap(0) of MAP_PRIVATE memory: %s", en(e));
            if (a != MAP_FAILED) munmap(a, 2 * PG);
            munmap(p, 2 * PG);
        }
    }
    {
        // Two separate shared objects side by side; alias one range spanning both.
        uint8_t *res = mmap(NULL, 4 * PG, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        if (res != MAP_FAILED) {
            uint8_t *x = mmap(res, 2 * PG, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS | MAP_FIXED, -1, 0);
            uint8_t *y = mmap(res + 2 * PG, 2 * PG, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS | MAP_FIXED, -1, 0);
            if (x != MAP_FAILED && y != MAP_FAILED) {
                x[0] = 1;
                y[0] = 2;
                uint8_t *a = mremap(x, 0, 4 * PG, MREMAP_MAYMOVE);
                if (a == MAP_FAILED) info("alias.mremap.two_objects", "range over two mappings: %s", en(errno));
                else {
                    uint8_t v = 0;
                    int ok = try_read(a + 2 * PG, &v);
                    info("alias.mremap.two_objects",
                         "range over two mappings: call succeeds, but the part from the second mapping %s",
                         !ok ? "faults (SIGBUS past the first object)" : v == 2 ? "is correct" : "reads wrong data");
                    munmap(a, 4 * PG);
                }
            }
            munmap(res, 4 * PG);
        }
    }
    {
        // A page of a shared object replaced by MAP_FIXED; alias the whole original range.
        uint8_t *x = mmap(NULL, 4 * PG, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
        if (x != MAP_FAILED) {
            x[2 * PG] = 1;
            uint8_t *y = mmap(x + 2 * PG, PG, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS | MAP_FIXED, -1, 0);
            if (y != MAP_FAILED) {
                y[0] = 2;
                uint8_t *a = mremap(x, 0, 4 * PG, MREMAP_MAYMOVE);
                if (a == MAP_FAILED) info("alias.mremap.replaced_page", "%s", en(errno));
                else {
                    info("alias.mremap.replaced_page",
                         "alias over a replaced page shows %s (vm_remap would show the new page)",
                         a[2 * PG] == 2 ? "the new page" : "the ORIGINAL object's page");
                    munmap(a, 4 * PG);
                }
            }
            munmap(x, 4 * PG);
        }
    }
}

#define ALIASES 5000

// layout 0: 5000 regions, each aliased once. layout 1: one region, 5000 aliases of consecutive slices.
// pool: memfd only, every region is a slice of one memfd.
static void alias_cost(int method, int layout, int pool) {
    char n[64];
    snprintf(n, sizeof n, "alias.%s%s.cost_%s", method == M_MEMFD ? "memfd" : "mremap", pool ? "_pool" : "",
             layout ? "one_region" : "many_regions");
    const size_t slice = 4 * PG;
    static Region regs[ALIASES];
    static uint8_t *al[ALIASES];
    Region big = {0};
    big.fd = -1;
    int made = 0, aliased = 0, e = 0, poolfd = -1;
    long m0 = maps_lines();
    int f0 = fd_count();
    uint64_t t0 = now_ns();
    if (layout == 1) {
        if (!region_new(&big, method, slice * ALIASES)) {
            check(n, 0, "region: %s", en(errno));
            return;
        }
        made = ALIASES;
    } else {
        if (pool && (poolfd = memfd_sized(slice * ALIASES)) < 0) {
            check(n, 0, "pool memfd: %s", en(errno));
            return;
        }
        for (; made < ALIASES; made++) {
            if (pool) {
                Region *r = &regs[made];
                r->method = M_MEMFD;
                r->fd = poolfd;
                r->off = (size_t)made * slice;
                r->len = slice;
                r->p = mmap(NULL, slice, PROT_READ | PROT_WRITE, MAP_SHARED, poolfd, (off_t)r->off);
                if (r->p == MAP_FAILED) {
                    e = errno;
                    break;
                }
            } else if (!region_new(&regs[made], method, slice)) {
                e = errno;
                break;
            }
        }
    }
    uint64_t t1 = now_ns();
    long m1 = maps_lines();
    int f1 = fd_count();
    uint64_t t2 = now_ns();
    for (; aliased < made; aliased++) {
        if (layout == 1) al[aliased] = region_alias(&big, (size_t)aliased * slice, slice, NULL);
        else al[aliased] = region_alias(&regs[aliased], 0, slice, NULL);
        if (al[aliased] == MAP_FAILED) {
            e = errno;
            break;
        }
    }
    uint64_t t3 = now_ns();
    long m2 = maps_lines();
    uint64_t t4 = now_ns();
    for (int i = 0; i < aliased; i++) munmap(al[i], slice);
    uint64_t t5 = now_ns();
    check(n, aliased == ALIASES,
          "%d aliases of %zu KiB: alias %.0f ns, unalias %.0f ns, region create %.0f ns; maps lines +%ld for sources, "
          "+%ld for aliases (total %ld); fds +%d%s%s",
          aliased, slice / 1024, aliased ? (double)(t3 - t2) / aliased : 0, aliased ? (double)(t5 - t4) / aliased : 0,
          layout ? 0 : made ? (double)(t1 - t0) / made : 0, m1 - m0, m2 - m1, m2, f1 - f0, e ? ", stopped: " : "",
          e ? en(e) : "");
    if (layout == 1) region_free(&big);
    else
        for (int i = 0; i < made; i++) {
            if (pool) munmap(regs[i].p, slice);
            else region_free(&regs[i]);
        }
    if (poolfd >= 0) close(poolfd);
}

static void check_alias(void) {
    alias_semantics(M_MEMFD, "memfd");
    alias_semantics(M_MREMAP, "mremap");
    mremap_traps();
    for (int layout = 0; layout <= 1; layout++) {
        alias_cost(M_MEMFD, layout, 0);
        if (layout == 0) alias_cost(M_MEMFD, 0, 1);
        alias_cost(M_MREMAP, layout, 0);
    }
}

// ---------------------------------------------------------------- 5. giving memory back

#define GIVE_LEN ((size_t)64 << 20)

static long resident_pages(uint8_t *p, size_t len) {
    static unsigned char vec[GIVE_LEN / 4096];
    if (mincore(p, len, vec) != 0) return -1;
    long n = 0;
    for (size_t i = 0; i < len / PG; i++) n += vec[i] & 1;
    return n;
}

static int all_zero(const uint8_t *p, size_t len) {
    for (size_t i = 0; i < len; i += PG)
        if (p[i] != 0 || p[i + PG - 1] != 0) return 0;
    return 1;
}

enum { G_REMOVE, G_PUNCH, G_DONTNEED };

// Fill 64 MiB, give it back with `how` through view a (or fd), and measure.
static void give_one(const char *name, uint8_t *a, uint8_t *b, int fd, int how, int verdict) {
    memset(a, 0x5a, GIVE_LEN);
    if (b)
        for (size_t i = 0; i < GIVE_LEN; i += PG)
            if (((volatile uint8_t *)b)[i] != 0x5a) break;
    long res0, res1, rss0, pss0, rss1, pss1;
    struct stat st0 = {0}, st1 = {0};
    statm(NULL, &res0);
    rollup(&rss0, &pss0);
    if (fd >= 0) fstat(fd, &st0);
    uint64_t t0 = now_ns();
    int e;
    if (how == G_REMOVE) e = err_of(madvise(a, GIVE_LEN, MADV_REMOVE));
    else if (how == G_PUNCH) e = err_of(fallocate(fd, FALLOC_FL_PUNCH_HOLE | FALLOC_FL_KEEP_SIZE, 0, (off_t)GIVE_LEN));
    else e = err_of(madvise(a, GIVE_LEN, MADV_DONTNEED));
    uint64_t t1 = now_ns();
    statm(NULL, &res1);
    rollup(&rss1, &pss1);
    if (fd >= 0) fstat(fd, &st1);
    long inmem = resident_pages(a, GIVE_LEN);  // before reading anything back
    int za = all_zero(a, GIVE_LEN);
    int zb = b ? all_zero(b, GIVE_LEN) : 1;
    long want = (long)(GIVE_LEN / 1024) * (b ? 2 : 1);
    int ok = !e && res0 - res1 >= want * 9 / 10 && za && zb;
    char blocks[64] = "";
    if (fd >= 0)
        snprintf(blocks, sizeof blocks, ", file KiB %lld->%lld", (long long)st0.st_blocks / 2, (long long)st1.st_blocks / 2);
    if (verdict)
        check(name, ok,
              "%s in %.1f ms: statm RSS -%ld KiB, smaps Rss -%ld Pss -%ld KiB (64 MiB, %d view%s), pages still cached=%ld, "
              "zero=%d%s%s%s",
              en(e), (double)(t1 - t0) / 1e6, res0 - res1, rss0 - rss1, pss0 - pss1, b ? 2 : 1, b ? "s" : "", inmem, za,
              b ? ", other view zero=" : "", b ? (zb ? "1" : "0") : "", blocks);
    else
        info(name, "%s: statm RSS -%ld KiB, pages still cached=%ld, data zeroed=%d%s", en(e), res0 - res1, inmem, za,
             blocks);
}

static void check_give_back(void) {
    Region r;
    if (region_new(&r, M_MREMAP, GIVE_LEN)) {
        uint8_t *b = region_alias(&r, 0, GIVE_LEN, NULL);
        if (b != MAP_FAILED) {
            TRY {
                give_one("give.anon_shared.MADV_REMOVE", r.p, b, -1, G_REMOVE, 1);
                give_one("give.anon_shared.MADV_DONTNEED", r.p, b, -1, G_DONTNEED, 0);
                give_one("give.anon_shared.via_alias", b, r.p, -1, G_REMOVE, 1);
            }
            CATCH { check("give.anon_shared", 0, "fault %s", signame(g_sig)); }
            mprotect(b, GIVE_LEN, PROT_READ);
            info("give.anon_shared.ro_view", "MADV_REMOVE through a read-only view: %s",
                 en(err_of(madvise(b, GIVE_LEN, MADV_REMOVE))));
            munmap(b, GIVE_LEN);
        } else check("give.anon_shared", 0, "alias %s", en(errno));
        region_free(&r);
    } else check("give.anon_shared", 0, "%s", en(errno));

    if (region_new(&r, M_MEMFD, GIVE_LEN)) {
        uint8_t *b = region_alias(&r, 0, GIVE_LEN, NULL);
        if (b != MAP_FAILED) {
            TRY {
                give_one("give.memfd.MADV_REMOVE", r.p, b, r.fd, G_REMOVE, 1);
                give_one("give.memfd.PUNCH_HOLE", r.p, b, r.fd, G_PUNCH, 1);
                give_one("give.memfd.MADV_DONTNEED", r.p, b, r.fd, G_DONTNEED, 0);
            }
            CATCH { check("give.memfd", 0, "fault %s", signame(g_sig)); }
            munmap(b, GIVE_LEN);
        } else check("give.memfd", 0, "alias %s", en(errno));
        region_free(&r);
    } else check("give.memfd", 0, "%s", en(errno));

    uint8_t *p = mmap(NULL, GIVE_LEN, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (p != MAP_FAILED) {
        TRY { give_one("give.private.MADV_DONTNEED", p, NULL, -1, G_DONTNEED, 1); }
        CATCH { check("give.private", 0, "fault %s", signame(g_sig)); }
        info("give.private.MADV_REMOVE", "%s", en(err_of(madvise(p, GIVE_LEN, MADV_REMOVE))));
        munmap(p, GIVE_LEN);
    } else check("give.private", 0, "%s", en(errno));
}

// ---------------------------------------------------------------- 6. placement

static void check_placement(void) {
    enum { N = 4000 };
    static void *p[N];
    static size_t l[N];
    const size_t sizes[5] = {PG, 16 * PG, (size_t)1 << 20, (size_t)16 << 20, (size_t)256 << 20};
    int fd = memfd_sized((size_t)256 << 20);
    int made = 0, low = 0;
    uintptr_t lo = UINTPTR_MAX, hi = 0;
    for (int i = 0; i < N; i++) {
        size_t sz = sizes[i % 97 == 0 ? 4 : i % 4];
        int kind = i % 3;
        int prot = sz >= ((size_t)256 << 20) ? PROT_NONE : PROT_READ | PROT_WRITE;
        void *m;
        if (kind == 2 && fd >= 0) m = mmap(NULL, sz, prot, MAP_SHARED, fd, 0);
        else m = mmap(NULL, sz, prot, (kind ? MAP_SHARED : MAP_PRIVATE) | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
        if (m == MAP_FAILED) break;
        p[made] = m;
        l[made++] = sz;
        if ((uintptr_t)m < 0x100000000ull) low++;
        if ((uintptr_t)m < lo) lo = (uintptr_t)m;
        if ((uintptr_t)m > hi) hi = (uintptr_t)m;
    }
    check("place.above_4g", made == N && low == 0, "%d mappings without a hint, %d below 4 GiB; range %p..%p", made, low,
          (void *)lo, (void *)hi);
    for (int i = 0; i < made; i++) munmap(p[i], l[i]);
    if (fd >= 0) close(fd);
    FILE *f = fopen("/proc/self/maps", "r");
    if (f) {
        char b[512];
        int n = 0;
        unsigned long long first = 0;
        while (fgets(b, sizeof b, f)) {
            unsigned long long s = strtoull(b, NULL, 16);
            if (s < 0x100000000ull) {
                if (!n) first = s;
                n++;
            }
        }
        fclose(f);
        info("place.existing_low", "%d mappings of this process already below 4 GiB (lowest 0x%llx)", n, first);
    }
}

// ---------------------------------------------------------------- 7. files

static int touch(const char *path, mode_t mode) {
    int fd = open(path, O_CREAT | O_WRONLY | O_TRUNC | O_CLOEXEC, mode);
    if (fd < 0) return errno;
    close(fd);
    return 0;
}

// set, get, list, remove of one user.* attribute (nofollow: the l* calls). Returns a description.
static int xattr_cycle(const char *path, int nofollow, char *why, size_t cap) {
    char buf[256];
    int e = err_of(nofollow ? lsetxattr(path, "user.rc", "hello", 5, 0) : setxattr(path, "user.rc", "hello", 5, 0));
    if (e) {
        snprintf(why, cap, "set %s", en(e));
        return 0;
    }
    ssize_t n = nofollow ? lgetxattr(path, "user.rc", buf, sizeof buf) : getxattr(path, "user.rc", buf, sizeof buf);
    int gok = n == 5 && !memcmp(buf, "hello", 5);
    n = nofollow ? llistxattr(path, buf, sizeof buf) : listxattr(path, buf, sizeof buf);
    int lok = 0;
    for (ssize_t i = 0; i < n; i += (ssize_t)strlen(buf + i) + 1)
        if (!strcmp(buf + i, "user.rc")) lok = 1;
    int rok = !(nofollow ? lremovexattr(path, "user.rc") : removexattr(path, "user.rc"));
    snprintf(why, cap, "set ok, get %s, list %s, remove %s", gok ? "ok" : "BAD", lok ? "ok" : "BAD", rok ? "ok" : "BAD");
    return gok && lok && rok;
}

static void rm_rf(const char *path) {
    struct stat st;
    if (lstat(path, &st) != 0) return;
    if (S_ISDIR(st.st_mode)) {
        chmod(path, 0700);
        DIR *d = opendir(path);
        if (d) {
            struct dirent *de;
            while ((de = readdir(d))) {
                if (!strcmp(de->d_name, ".") || !strcmp(de->d_name, "..")) continue;
                char sub[4096];
                snprintf(sub, sizeof sub, "%s/%s", path, de->d_name);
                rm_rf(sub);
            }
            closedir(d);
        }
        rmdir(path);
    } else unlink(path);
}

// Bind a listening socket at `path`, connect to it. Returns 0 or errno.
static int unix_try(const char *path) {
    struct sockaddr_un sa;
    size_t n = strlen(path);
    if (n > sizeof sa.sun_path) return ENAMETOOLONG;
    memset(&sa, 0, sizeof sa);
    sa.sun_family = AF_UNIX;
    memcpy(sa.sun_path, path, n);
    socklen_t sl = (socklen_t)(offsetof(struct sockaddr_un, sun_path) + n + (n < sizeof sa.sun_path));
    int s = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0), c = -1, e = 0;
    if (s < 0) return errno;
    if (bind(s, (struct sockaddr *)&sa, sl) != 0) e = errno;
    else {
        if (listen(s, 1) != 0) e = errno;
        else if ((c = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0)) < 0) e = errno;
        else if (connect(c, (struct sockaddr *)&sa, sl) != 0) e = errno;
        unlink(path);
    }
    if (c >= 0) close(c);
    close(s);
    return e;
}

// Read all queued inotify events into two masks (file watch, directory watch).
static void drain(int in, int wf, int wd, uint32_t *mf, uint32_t *md) {
    char b[4096] __attribute__((aligned(8)));
    *mf = *md = 0;
    msleep(20);
    ssize_t n;
    while ((n = read(in, b, sizeof b)) > 0)
        for (char *p = b; p < b + n;) {
            struct inotify_event *ev = (struct inotify_event *)p;
            if (ev->wd == wf) *mf |= ev->mask;
            if (ev->wd == wd) *md |= ev->mask;
            p += sizeof *ev + ev->len;
        }
}

static const char *inmask(uint32_t m, char *b, size_t cap) {
    static const struct {
        uint32_t bit;
        const char *n;
    } t[] = {{IN_MODIFY, "MODIFY"},       {IN_ATTRIB, "ATTRIB"},          {IN_CLOSE_WRITE, "CLOSE_WRITE"},
             {IN_OPEN, "OPEN"},           {IN_MOVED_FROM, "MOVED_FROM"},  {IN_MOVED_TO, "MOVED_TO"},
             {IN_CREATE, "CREATE"},       {IN_DELETE, "DELETE"},          {IN_DELETE_SELF, "DELETE_SELF"},
             {IN_MOVE_SELF, "MOVE_SELF"}, {IN_IGNORED, "IGNORED"}};
    b[0] = 0;
    for (size_t i = 0; i < sizeof t / sizeof *t; i++)
        if (m & t[i].bit) snprintf(b + strlen(b), cap - strlen(b), "%s%s", b[0] ? "|" : "", t[i].n);
    if (!b[0]) snprintf(b, cap, "nothing");
    return b;
}

static void files_xattr(void) {
    char why[128];
    touch("xf", 0600);
    mkdir("xd", 0700);
    int ok = xattr_cycle("xf", 0, why, sizeof why);
    check("file.xattr.file", ok, "%s", why);
    ok = xattr_cycle("xd", 0, why, sizeof why);
    check("file.xattr.dir", ok, "%s", why);
    if (symlink("xf", "xl") == 0) {
        ok = xattr_cycle("xl", 1, why, sizeof why);
        info("file.xattr.symlink", "lsetxattr: %s%s", why, ok ? "" : " (needs a sidecar)");
    } else info("file.xattr.symlink", "no symlink to test");
    if (mkfifo("xp", 0600) == 0) {
        ok = xattr_cycle("xp", 0, why, sizeof why);
        info("file.xattr.fifo", "%s%s", why, ok ? "" : " (needs a sidecar)");
    } else info("file.xattr.fifo", "no FIFO to test");
    {
        int s = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
        struct sockaddr_un sa = {0};
        sa.sun_family = AF_UNIX;
        strcpy(sa.sun_path, "xs");
        if (s >= 0 && bind(s, (struct sockaddr *)&sa, sizeof sa) == 0) {
            ok = xattr_cycle("xs", 0, why, sizeof why);
            info("file.xattr.socket", "%s%s", why, ok ? "" : " (needs a sidecar)");
        } else info("file.xattr.socket", "bind: %s", en(errno));
        if (s >= 0) close(s);
    }
    {
        // The guest's 0444 and 0000 files: user.* attributes follow the file's permission bits.
        touch("ro", 0600);
        int s0 = err_of(setxattr("ro", "user.a", "1", 1, 0));
        chmod("ro", 0444);
        int s1 = err_of(setxattr("ro", "user.b", "1", 1, 0));
        chmod("ro", 0000);
        char c;
        int g = err_of(getxattr("ro", "user.a", &c, 1));
        chmod("ro", 0600);
        if (s0) info("file.xattr.mode_bits", "xattr unavailable (%s)", en(s0));
        else
            info("file.xattr.mode_bits", "setxattr on a 0444 file: %s; getxattr on a 0000 file: %s", en(s1), en(g));
    }
    {
        char c;
        int e = err_of(getxattr("xf", "user.missing", &c, 1));
        check("file.xattr.missing", e == ENODATA, "getxattr of an absent name: %s (%d)", en(e), e);
    }
    {
        static char v[65536];
        memset(v, 'x', sizeof v);
        size_t lo = 0, hi = sizeof v;
        int lasterr = 0;
        while (lo < hi) {
            size_t mid = (lo + hi + 1) / 2;
            touch("xbig", 0600);
            if (setxattr("xbig", "user.big", v, mid, 0) == 0) lo = mid;
            else {
                lasterr = errno;
                hi = mid - 1;
            }
            unlink("xbig");
        }
        info("file.xattr.max_value", "largest single value %zu bytes%s%s", lo, lo < 65536 ? ", above that " : "",
             lo < 65536 ? en(lasterr) : " (kernel limit)");
        touch("xmany", 0600);
        int n = 0, e = 0;
        for (; n < 128; n++) {
            char name[32];
            snprintf(name, sizeof name, "user.n%03d", n);
            if (setxattr("xmany", name, v, 1024, 0) != 0) {
                e = errno;
                break;
            }
        }
        info("file.xattr.many", "%d attributes of 1024 bytes on one file%s%s", n, e ? ", then " : " (stopped at cap)",
             e ? en(e) : "");
    }
}

static void files_fs(void) {
    struct statfs fs;
    if (statfs(".", &fs) != 0) return;
    unsigned long t = (unsigned long)fs.f_type;
    info("file.fs", "filesystem type 0x%lx (%s), block %ld", t,
         t == 0xEF53 ? "ext4" : t == 0xF2F52010 ? "f2fs" : t == 0x9123683E ? "btrfs" : t == 0x6a656a63 ? "virtiofs/fuse"
                     : t == 0x65735546 ? "fuse" : "other",
         (long)fs.f_bsize);
}

static void files_names(const char *work) {
    {
        int e = err_of(mkfifo("fifo", 0600));
        struct stat st;
        check("file.mkfifo", !e && !lstat("fifo", &st) && S_ISFIFO(st.st_mode), "%s", en(e));
        touch("target", 0600);
        e = err_of(symlink("target", "sl"));
        char b[32];
        ssize_t n = e ? -1 : readlink("sl", b, sizeof b);
        check("file.symlink", n == 6, "%s", en(e));
        e = err_of(link("target", "hl"));
        info("file.hardlink", "link(): %s", e ? en(e) : "allowed (Android app domains refuse it)");
    }
    {
        static const int lens[3] = {200, 255, 256};
        for (int i = 0; i < 3; i++) {
            char name[300], n[48];
            memset(name, 'a' + i, (size_t)lens[i]);
            name[lens[i]] = 0;
            int e = touch(name, 0600);
            snprintf(n, sizeof n, "file.name_%d", lens[i]);
            if (lens[i] <= 255) check(n, !e, "create: %s", en(e));
            else check(n, e == ENAMETOOLONG, "create: %s", en(e));
            if (!e) unlink(name);
        }
        touch("CaseA", 0600);
        struct stat st;
        info("file.case", "names are case-%s", stat("casea", &st) == 0 ? "INSENSITIVE" : "sensitive");
    }
    {
        int e = unix_try("sock");
        check("file.unix.relative", !e, "bind+connect \"sock\" after chdir: %s", en(e));
        int best = 0, beste = 0;
        for (int len = 1; len <= 120; len++) {
            char name[130];
            memset(name, 's', (size_t)len);
            name[len] = 0;
            int r = unix_try(name);
            if (!r) best = len;
            else {
                beste = r;
                break;
            }
        }
        info("file.unix.max_path", "longest relative socket path %d bytes, then %s", best, en(beste));
        // A directory whose absolute path is far longer than sun_path.
        char comp[60];
        memset(comp, 'd', sizeof comp - 1);
        comp[sizeof comp - 1] = 0;
        int depth = 0;
        for (; depth < 4; depth++)
            if ((mkdir(comp, 0700) != 0 && errno != EEXIST) || chdir(comp) != 0) break;
        char cwd[2048] = "";
        if (!getcwd(cwd, sizeof cwd)) cwd[0] = 0;
        e = unix_try("sock");
        check("file.unix.deep_dir", depth == 4 && !e, "relative bind in a directory with a %zu-byte path: %s", strlen(cwd),
              en(e));
        int dfd = open(".", O_RDONLY | O_DIRECTORY | O_CLOEXEC);
        if (chdir(work) != 0) info("file.unix.back", "chdir back failed %s", en(errno));
        if (dfd >= 0) {
            char p[64];
            snprintf(p, sizeof p, "/proc/self/fd/%d/sock", dfd);
            e = unix_try(p);
            check("file.unix.procfd", !e, "bind+connect \"%s\" for that directory without chdir: %s", p, en(e));
            close(dfd);
        }
    }
    {
        touch("lock", 0600);
        int a = open("lock", O_RDWR | O_CLOEXEC), b = open("lock", O_RDWR | O_CLOEXEC);
        int e1 = err_of(flock(a, LOCK_EX));
        int e2 = err_of(flock(b, LOCK_EX | LOCK_NB));
        flock(a, LOCK_UN);
        int e3 = err_of(flock(b, LOCK_EX | LOCK_NB));
        check("file.flock", !e1 && e2 == EAGAIN && !e3, "lock %s, second open while held %s, after unlock %s", en(e1),
              en(e2), en(e3));
        close(a);
        close(b);
    }
    {
        int fd = open(".", O_TMPFILE | O_RDWR | O_CLOEXEC, 0600);
        int e = fd < 0 ? errno : 0;
        check("file.o_tmpfile", !e && write(fd, "abc", 3) == 3, "%s", en(e));
        if (fd >= 0) {
            char p[64];
            snprintf(p, sizeof p, "/proc/self/fd/%d", fd);
            int el = err_of(linkat(AT_FDCWD, p, AT_FDCWD, "linked", AT_SYMLINK_FOLLOW));
            info("file.o_tmpfile_link", "linkat() of an O_TMPFILE: %s", en(el));
            close(fd);
        }
    }
}

static void files_inotify(void) {
    int in = inotify_init1(IN_NONBLOCK | IN_CLOEXEC);
    if (in < 0) {
        check("file.inotify", 0, "init: %s", en(errno));
        return;
    }
    mkdir("in", 0700);
    touch("in/f", 0600);
    int fd = open("in/f", O_RDWR | O_CLOEXEC);
    int wf = inotify_add_watch(in, "in/f", IN_ALL_EVENTS);
    int wd = inotify_add_watch(in, "in", IN_ALL_EVENTS);
    uint32_t mf, md;
    char a[200], b[200];
    drain(in, wf, wd, &mf, &md);
    if (write(fd, "x", 1) != 1) info("file.inotify.io", "write %s", en(errno));
    drain(in, wf, wd, &mf, &md);
    check("file.inotify.write", mf & IN_MODIFY, "file watch: %s; dir watch: %s", inmask(mf, a, sizeof a),
          inmask(md, b, sizeof b));
    fchmod(fd, 0640);
    drain(in, wf, wd, &mf, &md);
    check("file.inotify.attrib", mf & IN_ATTRIB, "file watch: %s; dir watch: %s", inmask(mf, a, sizeof a),
          inmask(md, b, sizeof b));
    int e = err_of(rename("in/f", "in/g"));
    drain(in, wf, wd, &mf, &md);
    check("file.inotify.rename", !e && (mf & IN_MOVE_SELF), "file watch: %s; dir watch: %s", inmask(mf, a, sizeof a),
          inmask(md, b, sizeof b));
    e = err_of(unlink("in/g"));
    drain(in, wf, wd, &mf, &md);
    check("file.inotify.unlink_open", !e && (md & IN_DELETE) && (mf & (IN_ATTRIB | IN_DELETE_SELF)),
          "unlink while open: file watch: %s; dir watch: %s", inmask(mf, a, sizeof a), inmask(md, b, sizeof b));
    close(fd);
    drain(in, wf, wd, &mf, &md);
    info("file.inotify.last_close", "then close: file watch: %s", inmask(mf, a, sizeof a));
    close(in);
}

static void files_statx(void) {
    struct statx sx;
    memset(&sx, 0, sizeof sx);
    touch("bt", 0600);
    volatile int e = 0;
    TRY { e = err_of(statx(AT_FDCWD, "bt", 0, STATX_BTIME | STATX_BASIC_STATS, &sx)); }
    CATCH { e = ENOSYS; }
    if (e) check("file.statx_btime", 0, "statx: %s (fault %s)", en(e), signame(g_sig));
    else
        check("file.statx_btime", (sx.stx_mask & STATX_BTIME) != 0, "birth time %s (%lld.%09u)",
              (sx.stx_mask & STATX_BTIME) ? "reported" : "not reported", (long long)sx.stx_btime.tv_sec,
              sx.stx_btime.tv_nsec);
}

static void check_files(const char *dir) {
    char work[PATH_MAX + 32], old[PATH_MAX] = "/", abs[PATH_MAX];
    // absolute: the checks change the working directory and come back
    if (!realpath(dir, abs)) {
        check("file.dir", 0, "realpath %s: %s", dir, en(errno));
        return;
    }
    snprintf(work, sizeof work, "%s/rc.%d", abs, (int)getpid());
    rm_rf(work);
    if (mkdir(work, 0700) != 0) {
        check("file.dir", 0, "mkdir %s: %s", work, en(errno));
        return;
    }
    if (!getcwd(old, sizeof old)) strcpy(old, "/");
    if (chdir(work) != 0) {
        check("file.dir", 0, "chdir %s: %s", work, en(errno));
        return;
    }
    info("file.dir", "%s", work);
    files_fs();
    files_xattr();
    files_names(work);
    files_inotify();
    files_statx();
    if (chdir(old) != 0) info("file.cwd", "could not restore %s", old);
    rm_rf(work);
    struct stat st;
    if (stat(work, &st) == 0) info("file.cleanup", "left %s behind", work);
}

// ---------------------------------------------------------------- 8. threads

static pthread_mutex_t g_mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t g_cv = PTHREAD_COND_INITIALIZER;
static int g_release, g_parked;

static void *parked(void *arg) {
    (void)arg;
    pthread_mutex_lock(&g_mu);
    g_parked++;
    while (!g_release) pthread_cond_wait(&g_cv, &g_mu);
    pthread_mutex_unlock(&g_mu);
    return NULL;
}

static void check_threads(void) {
    int n = g_nthreads;
    pthread_t *th = calloc((size_t)n, sizeof *th);
    if (!th) {
        check("thread.start", 0, "calloc");
        return;
    }
    pthread_attr_t at;
    pthread_attr_init(&at);
    int se = pthread_attr_setstacksize(&at, 512 * 1024);
    long v0, r0, v1, r1, m0 = maps_lines(), m1;
    statm(&v0, &r0);
    g_release = g_parked = 0;
    int started = 0, e = 0;
    uint64_t t0 = now_ns();
    for (; started < n; started++)
        if ((e = pthread_create(&th[started], &at, parked, NULL)) != 0) break;
    uint64_t t1 = now_ns();
    for (;;) {
        pthread_mutex_lock(&g_mu);
        int p = g_parked;
        pthread_mutex_unlock(&g_mu);
        if (p >= started) break;
        msleep(5);
    }
    statm(&v1, &r1);
    m1 = maps_lines();
    check("thread.start", started == n && !se, "%d of %d threads with 512 KiB stacks started%s%s, %.0f us each", started, n,
          e ? ", then " : "", e ? en(e) : "", started ? (double)(t1 - t0) / 1e3 / started : 0);
    info("thread.cost", "maps lines %ld -> %ld, virtual %ld -> %ld MiB (%ld KiB per thread), resident +%ld KiB per thread",
         m0, m1, v0 / 1024, v1 / 1024, started ? (v1 - v0) / started : 0, started ? (r1 - r0) / started : 0);
    pthread_mutex_lock(&g_mu);
    g_release = 1;
    pthread_cond_broadcast(&g_cv);
    pthread_mutex_unlock(&g_mu);
    for (int i = 0; i < started; i++) pthread_join(th[i], NULL);
    pthread_attr_destroy(&at);
    free(th);
}

// ---------------------------------------------------------------- 9. signals

static atomic_int g_hits;
static void on_usr2(int s) {
    (void)s;
    atomic_fetch_add(&g_hits, 1);
}

enum { B_READ, B_POLL, B_EPOLL, B_FUTEX, B_COND, B_CONNECT };

typedef struct {
    int kind, fd, rd;
    struct sockaddr_un sa;
    atomic_int done;
    int ret, err;
    _Atomic uint32_t word;
    pthread_mutex_t mu;
    pthread_cond_t cv;
    int flag;
    atomic_int early;  // cond_wait returns before flag was set
} Blk;

static void *blocker(void *p) {
    Blk *b = p;
    long r = 0;
    char c;
    errno = 0;
    switch (b->kind) {
    case B_READ: r = read(b->rd, &c, 1); break;
    case B_POLL: {
        struct pollfd f = {b->rd, POLLIN, 0};
        r = poll(&f, 1, -1);
        break;
    }
    case B_EPOLL: {
        struct epoll_event ev;
        r = epoll_wait(b->fd, &ev, 1, -1);
        break;
    }
    case B_FUTEX: r = syscall(SYS_futex, (uint32_t *)&b->word, FUTEX_WAIT_PRIVATE, 0, NULL, NULL, 0); break;
    case B_CONNECT: r = connect(b->fd, (struct sockaddr *)&b->sa, sizeof b->sa); break;
    case B_COND:
        pthread_mutex_lock(&b->mu);
        while (!b->flag) {
            r = pthread_cond_wait(&b->cv, &b->mu);
            if (!b->flag) atomic_fetch_add(&b->early, 1);
        }
        pthread_mutex_unlock(&b->mu);
        break;
    }
    b->err = r == -1 ? errno : 0;
    b->ret = (int)r;
    atomic_store(&b->done, 1);
    return NULL;
}

static void signal_one(int kind, const char *name) {
    static Blk b;
    memset(&b, 0, sizeof b);
    b.kind = kind;
    b.fd = b.rd = -1;
    pthread_mutex_init(&b.mu, NULL);
    pthread_cond_init(&b.cv, NULL);
    int pf[2] = {-1, -1}, listener = -1, fill[8], nfill = 0, ev = -1;
    if (pipe(pf) != 0) return;
    b.rd = pf[0];
    if (kind == B_EPOLL) {
        b.fd = epoll_create1(EPOLL_CLOEXEC);
        ev = eventfd(0, EFD_CLOEXEC);
        struct epoll_event e = {.events = EPOLLIN};
        epoll_ctl(b.fd, EPOLL_CTL_ADD, ev, &e);
    } else if (kind == B_CONNECT) {
        // An abstract-namespace name: no file needed.
        b.sa.sun_family = AF_UNIX;
        snprintf(b.sa.sun_path + 1, sizeof b.sa.sun_path - 1, "rulecheck.%d", (int)getpid());
        listener = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
        if (bind(listener, (struct sockaddr *)&b.sa, sizeof b.sa) != 0 || listen(listener, 0) != 0) {
            check(name, 0, "listener: %s", en(errno));
            goto out;
        }
        while (nfill < 8) {  // fill the backlog so that a blocking connect has to wait
            int s = socket(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
            if (connect(s, (struct sockaddr *)&b.sa, sizeof b.sa) != 0) {
                close(s);
                break;
            }
            fill[nfill++] = s;
        }
        b.fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    }
    pthread_t th;
    atomic_store(&g_hits, 0);
    if (pthread_create(&th, NULL, blocker, &b) != 0) goto out;
    msleep(50);
    int early0 = atomic_load(&b.early);  // wakeups nobody asked for, before the signal
    pthread_kill(th, SIGUSR2);
    for (int i = 0; i < 40 && !atomic_load(&b.done); i++) msleep(5);
    int interrupted = atomic_load(&b.done);
    int hits = atomic_load(&g_hits);
    if (!interrupted) {  // wake it the normal way
        if (kind == B_READ || kind == B_POLL) {
            if (write(pf[1], "x", 1) != 1) info(name, "wake write failed");
        } else if (kind == B_EPOLL) {
            uint64_t one = 1;
            if (write(ev, &one, sizeof one) != sizeof one) info(name, "wake write failed");
        } else if (kind == B_FUTEX) {
            atomic_store(&b.word, 1);
            syscall(SYS_futex, (uint32_t *)&b.word, FUTEX_WAKE_PRIVATE, 1, NULL, NULL, 0);
        } else if (kind == B_COND) {
            pthread_mutex_lock(&b.mu);
            b.flag = 1;
            pthread_cond_signal(&b.cv);
            pthread_mutex_unlock(&b.mu);
        } else if (kind == B_CONNECT) {
            for (int i = 0; i <= nfill; i++) {
                int s = accept(listener, NULL, NULL);
                if (s >= 0) close(s);
                if (atomic_load(&b.done)) break;
            }
        }
    }
    pthread_join(th, NULL);
    if (kind == B_COND)
        check(name, hits == 1 && !interrupted && !atomic_load(&b.early),
              "handler ran %d time(s); pthread_cond_wait returned before its condition was set: %d time(s) before the "
              "signal, %d after",
              hits, early0, atomic_load(&b.early) - early0);
    else
        check(name, hits == 1 && interrupted && b.err == EINTR, "handler ran %d time(s), %s: ret=%d %s", hits,
              interrupted ? "interrupted" : "NOT interrupted", b.ret, en(b.err));
out:
    for (int i = 0; i < nfill; i++) close(fill[i]);
    if (listener >= 0) close(listener);
    if (b.fd >= 0) close(b.fd);
    if (ev >= 0) close(ev);
    close(pf[0]);
    close(pf[1]);
    pthread_mutex_destroy(&b.mu);
    pthread_cond_destroy(&b.cv);
}

// Handlers and mask found on entry (on Android: what the runtime installed before us).
static void signal_preexisting(void) {
    static const struct {
        int s;
        const char *n;
    } t[] = {{SIGSEGV, "SEGV"}, {SIGBUS, "BUS"},   {SIGILL, "ILL"},   {SIGTRAP, "TRAP"}, {SIGQUIT, "QUIT"},
             {SIGUSR1, "USR1"}, {SIGUSR2, "USR2"}, {SIGPIPE, "PIPE"}, {SIGSYS, "SYS"}};
    sigset_t cur;
    pthread_sigmask(SIG_BLOCK, NULL, &cur);
    char h[400] = "", b[200] = "";
    for (size_t i = 0; i < sizeof t / sizeof *t; i++) {
        struct sigaction sa;
        if (sigaction(t[i].s, NULL, &sa) != 0) continue;
        const char *kind = (sa.sa_flags & SA_SIGINFO) ? "handler"
                           : sa.sa_handler == SIG_DFL ? "default"
                           : sa.sa_handler == SIG_IGN ? "ignored"
                                                      : "handler";
        snprintf(h + strlen(h), sizeof h - strlen(h), " %s=%s", t[i].n, kind);
        if (sigismember(&cur, t[i].s)) snprintf(b + strlen(b), sizeof b - strlen(b), " %s", t[i].n);
    }
    info("signal.preexisting", "handlers:%s", h);
    info("signal.blocked", "blocked on the calling thread:%s", b[0] ? b : " none");
}

// Faults raised on purpose, caught by our handlers.
static void *fault_thread(void *arg) {
    int *ok = arg;
    uint8_t *p = mmap(NULL, PG, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (p == MAP_FAILED) return NULL;
    volatile int n = 0;
    TRY { *(volatile uint8_t *)p = 1; }
    CATCH { n += g_sig == SIGSEGV; }
#if defined(__aarch64__)
    TRY { __asm__ volatile("udf #0"); }
    CATCH { n += g_sig == SIGILL; }
    TRY { __asm__ volatile("brk #0"); }
    CATCH { n += g_sig == SIGTRAP; }
#endif
    munmap(p, PG);
    *ok = n;
    return NULL;
}

static void signal_faults(void) {
    int here = 0, there = 0;
    fault_thread(&here);
    pthread_t th;
    if (pthread_create(&th, NULL, fault_thread, &there) == 0) pthread_join(th, NULL);
    check("signal.faults", here == 3 && there == 3,
          "SIGSEGV, SIGILL, SIGTRAP caught by our handlers: %d of 3 on the calling thread, %d of 3 on a new thread", here,
          there);
}

static void check_signals(void) {
    signal_faults();
    struct sigaction sa, old;
    memset(&sa, 0, sizeof sa);
    sa.sa_handler = on_usr2;  // no SA_RESTART
    sigemptyset(&sa.sa_mask);
    if (sigaction(SIGUSR2, &sa, &old) != 0) {
        check("signal.install", 0, "%s", en(errno));
        return;
    }
    sigset_t set, oldset;
    sigemptyset(&set);
    sigaddset(&set, SIGUSR2);
    pthread_sigmask(SIG_UNBLOCK, &set, &oldset);
    atomic_store(&g_hits, 0);
    pthread_kill(pthread_self(), SIGUSR2);
    msleep(10);
    check("signal.self", atomic_load(&g_hits) == 1, "SIGUSR2 to the calling thread ran our handler %d time(s)",
          atomic_load(&g_hits));
    signal_one(B_READ, "signal.read");
    signal_one(B_POLL, "signal.poll");
    signal_one(B_EPOLL, "signal.epoll_wait");
    signal_one(B_FUTEX, "signal.futex_wait");
    signal_one(B_COND, "signal.cond_wait");
    signal_one(B_CONNECT, "signal.connect");
    pthread_sigmask(SIG_SETMASK, &oldset, NULL);
    sigaction(SIGUSR2, &old, NULL);
}

// ---------------------------------------------------------------- 10. epoll

static int ep_count(int ep, int ms) {
    struct epoll_event ev[4];
    return epoll_wait(ep, ev, 4, ms);
}

static void check_epoll(const char *dir) {
    int ep = epoll_create1(EPOLL_CLOEXEC), efd = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
    if (ep < 0 || efd < 0) {
        check("epoll.create", 0, "%s", en(errno));
        return;
    }
    struct epoll_event ev = {.events = EPOLLIN};
    epoll_ctl(ep, EPOLL_CTL_ADD, efd, &ev);
    uint64_t one = 1;
    struct pollfd pf = {ep, POLLIN, 0};
    int before = poll(&pf, 1, 0);
    if (write(efd, &one, 8) != 8) info("epoll.io", "write failed");
    int after = poll(&pf, 1, 100);
    check("epoll.pollable", before == 0 && after == 1 && (pf.revents & POLLIN), "poll(epfd): %d before, %d after an event",
          before, after);
    int outer = epoll_create1(EPOLL_CLOEXEC);
    int an = err_of(epoll_ctl(outer, EPOLL_CTL_ADD, ep, &ev));
    int ow = ep_count(outer, 100);
    check("epoll.nested", !an && ow == 1, "epfd inside another epoll: add %s, wait=%d", en(an), ow);
    close(outer);
    check("epoll.eventfd", ep_count(ep, 100) == 1, "eventfd write wakes epoll");
    uint64_t v;
    if (read(efd, &v, 8) != 8) info("epoll.io", "read failed");

    char path[1100];
    snprintf(path, sizeof path, "%s/rc-epoll.%d", dir, (int)getpid());
    int fd = open(path, O_CREAT | O_RDWR | O_CLOEXEC, 0600);
    if (fd >= 0) {
        int e = err_of(epoll_ctl(ep, EPOLL_CTL_ADD, fd, &ev));
        check("epoll.regular_file", e == EPERM, "epoll_ctl ADD on a regular file: %s", en(e));
        close(fd);
        unlink(path);
    } else check("epoll.regular_file", 0, "open: %s", en(errno));

    ev.events = EPOLLIN | EPOLLET;
    epoll_ctl(ep, EPOLL_CTL_MOD, efd, &ev);
    if (write(efd, &one, 8) != 8) info("epoll.io", "write failed");
    int a = ep_count(ep, 100), b = ep_count(ep, 20);
    if (write(efd, &one, 8) != 8) info("epoll.io", "write failed");
    int c = ep_count(ep, 100);
    check("epoll.edge", a == 1 && b == 0 && c == 1, "EPOLLET: %d, then %d unread, then %d after a new write", a, b, c);
    if (read(efd, &v, 8) != 8) info("epoll.io", "read failed");

    ev.events = EPOLLIN | EPOLLONESHOT;
    epoll_ctl(ep, EPOLL_CTL_MOD, efd, &ev);
    if (write(efd, &one, 8) != 8) info("epoll.io", "write failed");
    a = ep_count(ep, 100);
    if (write(efd, &one, 8) != 8) info("epoll.io", "write failed");
    b = ep_count(ep, 20);
    epoll_ctl(ep, EPOLL_CTL_MOD, efd, &ev);
    c = ep_count(ep, 100);
    check("epoll.oneshot", a == 1 && b == 0 && c == 1, "EPOLLONESHOT: %d, then %d, then %d after EPOLL_CTL_MOD", a, b, c);
    epoll_ctl(ep, EPOLL_CTL_DEL, efd, NULL);

    int tfd = timerfd_create(CLOCK_MONOTONIC, TFD_NONBLOCK | TFD_CLOEXEC);
    if (tfd >= 0) {
        struct itimerspec it = {{0, 0}, {0, 20 * 1000 * 1000}};
        ev.events = EPOLLIN;
        epoll_ctl(ep, EPOLL_CTL_ADD, tfd, &ev);
        uint64_t t0 = now_ns();
        timerfd_settime(tfd, 0, &it, NULL);
        a = ep_count(ep, 1000);
        uint64_t t1 = now_ns();
        check("epoll.timerfd", a == 1, "20 ms timer woke epoll after %.2f ms", (double)(t1 - t0) / 1e6);
        close(tfd);
    } else check("epoll.timerfd", 0, "%s", en(errno));
    close(efd);
    close(ep);
}

// ----------------------------------------------------------------

int rulecheck_run(const char *dir, void (*out)(const char *line)) {
    g_out = out;
    g_pass = g_fail = 0;
    long ps = sysconf(_SC_PAGESIZE);
    PG = ps > 0 ? (size_t)ps : 4096;
    signal_preexisting();  // before our own guard handlers go in
    guard_install();
    check_env();
    check_jit();
    check_jit_alias();
    check_tags();
    check_alias();
    check_give_back();
    check_placement();
    check_files(dir);
    check_threads();
    check_signals();
    check_epoll(dir);
    guard_remove();
    info("summary", "pass=%d fail=%d", g_pass, g_fail);
    if (g_out) g_out("rulecheck DONE");
    return g_fail;
}

#ifndef RULECHECK_NO_MAIN
static void print_line(const char *s) {
    puts(s);
    fflush(stdout);
}

int main(int argc, char **argv) {
    if (argc < 2) {
        fprintf(stderr, "usage: %s <dir> [threads]\n", argv[0]);
        return 2;
    }
    if (argc > 2) rulecheck_set_threads(atoi(argv[2]));
    return rulecheck_run(argv[1], print_line) ? 1 : 0;
}
#endif
