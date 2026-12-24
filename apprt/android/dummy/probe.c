// The rest of plan task A1.1, run inside the app's :core process by the dummy core (--probe): limits,
// threads with 512 KB stacks next to 20 GB of reserved address space, and our own SIGSEGV, SIGILL,
// SIGTRAP and SIGUSR2 handlers. The handlers stay installed, so that CoreService's javacheck then
// shows what the Java runtime does with them in place. Faults that are not ours go to the old handler.
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <time.h>
#include <ucontext.h>
#include <unistd.h>

#define GB ((size_t)1 << 30)

static void show(const char *path, const char *const *keys) {
    FILE *f = fopen(path, "r");
    if (!f) {
        printf("probe: %s: %s\n", path, strerror(errno));
        return;
    }
    char line[512];
    while (fgets(line, sizeof line, f))
        for (const char *const *k = keys; k ? *k != NULL : 1; k++) {
            if (!k || !strncmp(line, *k, strlen(*k))) printf("probe: %s: %s", path, line);
            if (!k || !strncmp(line, *k, strlen(*k))) break;
        }
    fclose(f);
}

static long status_kb(const char *key) {
    FILE *f = fopen("/proc/self/status", "r");
    char line[256];
    long v = -1;
    while (f && fgets(line, sizeof line, f))
        if (!strncmp(line, key, strlen(key))) v = atol(line + strlen(key));
    if (f) fclose(f);
    return v;
}

static long maps_lines(void) {
    FILE *f = fopen("/proc/self/maps", "r");
    long n = 0;
    for (int c; f && (c = getc(f)) != EOF;) n += c == '\n';
    if (f) fclose(f);
    return n;
}

static void usage_line(const char *what) {
    printf("probe: %-34s VmSize %ld MB, VmRSS %ld MB, maps %ld, threads %ld\n", what,
           status_kb("VmSize:") >> 10, status_kb("VmRSS:") >> 10, maps_lines(), status_kb("Threads:"));
}

static void limits(void) {
    static const char *const status[] = {"SigBlk:", "SigIgn:", "SigCgt:", "Seccomp:", "Uid:", NULL};
    static const char *const lim[] = {"Max address space", "Max open files", "Max processes",
                                      "Max stack size", "Max locked memory", "Max data size", NULL};
    show("/proc/self/attr/current", NULL);
    printf("\n");
    show("/proc/self/status", status);
    show("/proc/self/limits", lim);
    static const char *const all[] = {"", NULL};
    show("/proc/self/oom_score_adj", all);
    struct rlimit r;
    getrlimit(RLIMIT_NOFILE, &r);
    printf("probe: RLIMIT_NOFILE soft %llu hard %llu\n", (unsigned long long)r.rlim_cur, (unsigned long long)r.rlim_max);
    r.rlim_cur = r.rlim_max;
    printf("probe: raise NOFILE soft to hard: %s\n", setrlimit(RLIMIT_NOFILE, &r) ? strerror(errno) : "ok");
    getrlimit(RLIMIT_AS, &r);
    printf("probe: RLIMIT_AS soft %llu hard %llu\n", (unsigned long long)r.rlim_cur, (unsigned long long)r.rlim_max);
    printf("probe: page size %ld\n", sysconf(_SC_PAGESIZE));
}

static pthread_mutex_t g_hold = PTHREAD_MUTEX_INITIALIZER;
static void *held(void *p) {
    volatile char touch[16384];
    touch[0] = 1;
    touch[sizeof touch - 1] = 1;
    pthread_mutex_lock(&g_hold);
    pthread_mutex_unlock(&g_hold);
    return p;
}

static void address_space(void) {
    usage_line("before");
    void *big = mmap(NULL, 20 * GB, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
    printf("probe: reserve 20 GB: %s\n", big == MAP_FAILED ? strerror(errno) : "ok");
    usage_line("with 20 GB reserved");

    static pthread_t t[1000];
    pthread_attr_t a;
    pthread_attr_init(&a);
    pthread_attr_setstacksize(&a, 512 << 10);
    pthread_mutex_lock(&g_hold);
    int n = 0, err = 0;
    for (; n < 1000; n++) {
        if ((err = pthread_create(&t[n], &a, held, NULL))) break;
        if (n + 1 == 300) usage_line("20 GB + 300 threads of 512 KB");
    }
    printf("probe: started %d of 1000 threads%s%s\n", n, err ? ": " : "", err ? strerror(err) : "");
    usage_line("20 GB + 1000 threads of 512 KB");

    // How much more address space there is, with all of that alive.
    static void *more[1024];
    int m = 0;
    for (; m < 1024; m++) {
        more[m] = mmap(NULL, 4 * GB, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
        if (more[m] == MAP_FAILED) break;
    }
    printf("probe: %d further 4 GB reservations (%d GB), then %s\n", m, m * 4,
           m < 1024 ? strerror(errno) : "stopped asking");
    while (m--) munmap(more[m], 4 * GB);

    pthread_mutex_unlock(&g_hold);
    while (n--) pthread_join(t[n], NULL);
    if (big != MAP_FAILED) munmap(big, 20 * GB);
    pthread_attr_destroy(&a);
    usage_line("after joining and unmapping");
}

static struct sigaction g_old[NSIG];
static volatile sig_atomic_t g_hits[NSIG], g_other[NSIG], g_expect[NSIG];
static volatile char *g_page;

static void handler(int sig, siginfo_t *si, void *ucp) {
    ucontext_t *uc = ucp;
    const int mine = sig == SIGUSR2 ? 1 : sig == SIGSEGV ? (char *)si->si_addr == (char *)g_page && g_expect[sig]
                                                        : g_expect[sig];
    if (mine) {
        g_hits[sig]++;
        g_expect[sig] = 0;
        if (sig != SIGUSR2) uc->uc_mcontext.pc += 4;   // step over the faulting instruction
        return;
    }
    g_other[sig]++;
    const struct sigaction *o = &g_old[sig];
    if ((o->sa_flags & SA_SIGINFO) && o->sa_sigaction) o->sa_sigaction(sig, si, ucp);
    else if (o->sa_handler != SIG_DFL && o->sa_handler != SIG_IGN) o->sa_handler(sig);
    else sigaction(sig, o, NULL);
}

static void *fault(void *p) {
    for (int i = 0; i < 1000; i++) {
        g_expect[SIGSEGV] = 1;
        __asm__ volatile("strb wzr, [%0]" ::"r"(g_page) : "memory");
    }
    g_expect[SIGILL] = 1;
    __asm__ volatile(".inst 0x00000000");   // udf #0
    g_expect[SIGTRAP] = 1;
    __asm__ volatile("brk #0");
    return p;
}

void purplish_probe_signals(void) {
    static const int sigs[] = {SIGSEGV, SIGILL, SIGTRAP, SIGUSR2};
    g_page = mmap(NULL, (size_t)sysconf(_SC_PAGESIZE), PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    for (int i = 0; i < 4; i++) {
        struct sigaction sa;
        memset(&sa, 0, sizeof sa);
        sa.sa_sigaction = handler;
        sa.sa_flags = SA_SIGINFO | SA_ONSTACK;
        sigemptyset(&sa.sa_mask);
        const int r = sigaction(sigs[i], &sa, &g_old[sigs[i]]);
        printf("probe: sigaction(%d): %s, previous handler %p\n", sigs[i], r ? strerror(errno) : "ok",
               (void *)g_old[sigs[i]].sa_sigaction);
    }
    pthread_t t;
    if (pthread_create(&t, NULL, fault, NULL)) return;
    pthread_join(t, NULL);
    pthread_kill(pthread_self(), SIGUSR2);
    printf("probe: handled SIGSEGV %d/1000, SIGILL %d/1, SIGTRAP %d/1, SIGUSR2 %d/1\n", (int)g_hits[SIGSEGV],
           (int)g_hits[SIGILL], (int)g_hits[SIGTRAP], (int)g_hits[SIGUSR2]);
}

void purplish_probe_report(void) {
    printf("probe: signals that were not the probe's own: SIGSEGV %d, SIGILL %d, SIGTRAP %d, SIGUSR2 %d\n",
           (int)g_other[SIGSEGV], (int)g_other[SIGILL], (int)g_other[SIGTRAP], (int)g_other[SIGUSR2]);
}

void purplish_probe(const char *dir) {
    printf("probe: start (cwd %s)\n", dir);
    limits();
    address_space();
    purplish_probe_signals();
    printf("probe: done\n");
    fflush(stdout);
}
