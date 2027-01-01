// Threads, signals, time and the odds and ends of the POSIX layer.
// Signals: only what the core uses them for. A kick (pthread_kill) ends a wait of this layer in the target thread with
// EINTR, or stays pending while blocked; handlers are kept for sigaction's sake and never run.
#include "plat/win/lx_int.h"

#include <pthread.h>
#include <stdarg.h>
#include <unordered_map>

namespace lx {
namespace {
struct Threads {
    Lock mu;
    std::unordered_map<uintptr_t, Thr*> by_pth;
};
Threads& threads() { static Threads* t = new Threads; return *t; }
struct ThrSlot {
    Thr t;
    ThrSlot() {
        t.pth = (uintptr_t)pthread_self();
        t.tid = GetCurrentThreadId();
        Hold g(threads().mu);
        threads().by_pth[t.pth] = &t;
    }
    ~ThrSlot() {
        Hold g(threads().mu);
        auto it = threads().by_pth.find(t.pth);
        if (it != threads().by_pth.end() && it->second == &t) threads().by_pth.erase(it);
    }
};
Lock g_sig_mu;
struct lx_sigaction g_act[65];
thread_local int t_nice = 0;

struct Period { Period() { timeBeginPeriod(1); } } g_period;   // Sleep and waits with a timeout: 1 ms steps, not 16
}  // namespace

Thr& me() {
    static thread_local ThrSlot s;
    return s.t;
}
int64_t now_ns(int clock) {
    timespec t;
    clock_gettime(clock, &t);   // the same clock the core reads
    return (int64_t)t.tv_sec * 1000000000 + t.tv_nsec;
}
void sleep_ns(int64_t ns) {
    if (ns <= 0) { SwitchToThread(); return; }
    struct Tick {
        HANDLE h = CreateWaitableTimerExW(nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
        ~Tick() { if (h) CloseHandle(h); }
    };
    static thread_local Tick t;
    LARGE_INTEGER d;
    d.QuadPart = -((ns + 99) / 100);
    if (t.h && SetWaitableTimer(t.h, &d, 0, nullptr, nullptr, FALSE)) WaitForSingleObject(t.h, INFINITE);
    else Sleep((DWORD)((ns + 999999) / 1000000));
}
}  // namespace lx

using namespace lx;
extern "C" {
// ---- signals ----
int lx_sigaction(int sig, const struct lx_sigaction* sa, struct lx_sigaction* old) {
    if (sig < 1 || sig > 64) return ret(-EINVAL);
    Hold g(g_sig_mu);
    if (old) *old = g_act[sig];
    if (sa) g_act[sig] = *sa;
    return 0;
}
// For a std::thread of this toolchain, whose native handle is Windows' own.
uintptr_t lx_pthread_of(void* handle) {
    const DWORD tid = GetThreadId(handle);
    HoldShared g(threads().mu);
    for (auto& [pth, t] : threads().by_pth) if (t->tid == tid) return pth;
    return 0;
}
int lx_pthread_kill(uintptr_t th, int sig) {
    HoldShared g(threads().mu);
    auto it = threads().by_pth.find(th);
    if (it == threads().by_pth.end()) return 0;   // never waited in this layer yet
    if (!sig) return 0;
    Thr& t = *it->second;
    const uint64_t bit = 1ull << (sig - 1);
    t.pending.fetch_or(bit);
    if (t.mask.load() & bit) return 0;
    t.pending.fetch_and(~bit);
    if (t.waiting.load()) { t.intr = 1; t.wake(); }
    return 0;
}
int lx_pthread_sigmask(int how, const lx_sigset_t* set, lx_sigset_t* old) {
    Thr& t = me();
    const uint64_t was = t.mask.load();
    if (old) *old = was;
    if (!set) return 0;
    const uint64_t now = how == SIG_BLOCK ? was | *set : how == SIG_UNBLOCK ? was & ~*set : *set;
    t.mask = now;
    t.pending &= now;   // delivered: no handler does anything
    return 0;
}
int lx_kill(int pid, int sig) {
    if (pid == (int)GetCurrentProcessId()) {
        if (sig) TerminateProcess(GetCurrentProcess(), 128 + sig);
        return 0;
    }
    HANDLE h = OpenProcess(sig ? PROCESS_TERMINATE : PROCESS_QUERY_LIMITED_INFORMATION | SYNCHRONIZE, FALSE, (DWORD)pid);
    if (!h) return ret(GetLastError() == ERROR_ACCESS_DENIED ? -EPERM : -ESRCH);
    const bool dead = !sig && WaitForSingleObject(h, 0) == WAIT_OBJECT_0;
    const bool ok = !sig || TerminateProcess(h, 128 + sig);
    CloseHandle(h);
    return dead ? ret(-ESRCH) : ok ? 0 : ret(-EPERM);
}

// ---- ids and processes ----
int lx_gettid(void) { return (int)GetCurrentThreadId(); }
int lx_getpid(void) { return (int)GetCurrentProcessId(); }
int lx_getppid(void) {
    ULONG_PTR b[6];   // PROCESS_BASIC_INFORMATION, the last is InheritedFromUniqueProcessId
    ULONG n;
    if (NtQueryInformationProcess(GetCurrentProcess(), ProcessBasicInformation, b, sizeof b, &n)) return 1;
    return (int)b[5];
}
uint32_t lx_getuid(void) { return 1000; }
uint32_t lx_geteuid(void) { return 1000; }
uint32_t lx_getgid(void) { return 1000; }
uint32_t lx_getegid(void) { return 1000; }
int lx_setpgid(int, int) { return 0; }
int lx_setsid(void) { return lx_getpid(); }
int lx_setpriority(int which, uint32_t who, int prio) {
    if (which != PRIO_PROCESS) return ret(-EINVAL);
    const int p = prio <= -15 ? THREAD_PRIORITY_HIGHEST : prio < 0 ? THREAD_PRIORITY_ABOVE_NORMAL : prio == 0 ? THREAD_PRIORITY_NORMAL
                : prio < 15 ? THREAD_PRIORITY_BELOW_NORMAL : THREAD_PRIORITY_LOWEST;
    if (who && who != GetCurrentThreadId()) {
        HANDLE h = OpenThread(THREAD_SET_LIMITED_INFORMATION, FALSE, who);
        if (!h) return ret(-ESRCH);
        SetThreadPriority(h, p);
        CloseHandle(h);
        return 0;
    }
    t_nice = prio;
    SetThreadPriority(GetCurrentThread(), p);
    return 0;
}
int lx_getpriority(int, uint32_t who) { return who && who != GetCurrentThreadId() ? 0 : t_nice; }
int lx_prctl(int op, ...) {
    va_list ap;
    va_start(ap, op);
    const char* s = va_arg(ap, const char*);
    va_end(ap);
    if (op == PR_SET_NAME) SetThreadDescription(GetCurrentThread(), wide(s, strlen(s)).c_str());
    return 0;
}
int lx_waitpid(int, int*, int) { return ret(-ECHILD); }
int lx_execv(const char* path, char* const argv[]) {
    // Windows cannot replace a process: run the new one, wait, and end as it ended.
    std::wstring cmd;
    for (int i = 0; argv[i]; i++) {
        if (i) cmd += L' ';
        cmd += L'"';
        size_t bs = 0;
        for (wchar_t c : wide(argv[i], strlen(argv[i]))) {
            if (c == L'\\') { bs++; continue; }
            cmd.append(c == L'"' ? bs * 2 + 1 : bs, L'\\');
            bs = 0;
            cmd += c;
        }
        cmd.append(bs * 2, L'\\');
        cmd += L'"';
    }
    STARTUPINFOW si{};
    si.cb = sizeof si;
    PROCESS_INFORMATION pi;
    if (!CreateProcessW(native(path).c_str(), cmd.data(), nullptr, nullptr, TRUE, 0, nullptr, nullptr, &si, &pi))
        return ret(-win_errno(GetLastError()));
    WaitForSingleObject(pi.hProcess, INFINITE);
    DWORD code = 1;
    GetExitCodeProcess(pi.hProcess, &code);
    ExitProcess(code);
}
int lx_getrlimit(int what, struct lx_rlimit* r) {
    r->rlim_cur = r->rlim_max = what == RLIMIT_NOFILE ? 65536 : what == RLIMIT_STACK ? 8 << 20 : RLIM_INFINITY;
    return 0;
}
int lx_setrlimit(int, const struct lx_rlimit*) { return 0; }
static int64_t ft_us(const FILETIME& f) { return (int64_t)(((uint64_t)f.dwHighDateTime << 32 | f.dwLowDateTime) / 10); }
int lx_getrusage(int who, struct lx_rusage* r) {
    memset(r, 0, sizeof *r);
    if (who == RUSAGE_CHILDREN) return 0;
    FILETIME a, b, k, u;
    if (who == RUSAGE_THREAD) GetThreadTimes(GetCurrentThread(), &a, &b, &k, &u);
    else GetProcessTimes(GetCurrentProcess(), &a, &b, &k, &u);
    r->ru_utime.tv_sec = (long)(ft_us(u) / 1000000); r->ru_utime.tv_usec = (long)(ft_us(u) % 1000000);
    r->ru_stime.tv_sec = (long)(ft_us(k) / 1000000); r->ru_stime.tv_usec = (long)(ft_us(k) % 1000000);
    PROCESS_MEMORY_COUNTERS m;
    if (GetProcessMemoryInfo(GetCurrentProcess(), &m, sizeof m)) {
        r->ru_maxrss = (int64_t)(m.PeakWorkingSetSize >> 10);
        r->ru_minflt = m.PageFaultCount;
    }
    return 0;
}
int lx_thread_times(uintptr_t th, uint64_t* user_us, uint64_t* sys_us) {
    HANDLE h = (HANDLE)pthread_gethandle((pthread_t)th);
    FILETIME a, b, k, u;
    if (!h || !GetThreadTimes(h, &a, &b, &k, &u)) return ret(-ESRCH);
    *user_us = (uint64_t)ft_us(u);
    *sys_us = (uint64_t)ft_us(k);
    return 0;
}
int lx_uname(struct lx_utsname* u) {
    memset(u, 0, sizeof *u);
    strcpy(u->sysname, "Windows");
    strcpy(u->release, "10");
    strcpy(u->version, "1");
    strcpy(u->machine, "x86_64");
    return lx_gethostname(u->nodename, sizeof u->nodename);
}
int lx_gethostname(char* out, size_t n) {
    DWORD c = (DWORD)n;
    if (!GetComputerNameExA(ComputerNameDnsHostname, out, &c)) return ret(-ENAMETOOLONG);
    return 0;
}
int64_t lx_sysconf(int name) {
    switch (name) {
    case _SC_CLK_TCK: return 100;
    case _SC_OPEN_MAX: return 65536;
    case _SC_PAGESIZE: return 4096;
    case _SC_NPROCESSORS_CONF: case _SC_NPROCESSORS_ONLN: return GetActiveProcessorCount(ALL_PROCESSOR_GROUPS);
    case _SC_PHYS_PAGES: case _SC_AVPHYS_PAGES: {
        MEMORYSTATUSEX m;
        m.dwLength = sizeof m;
        GlobalMemoryStatusEx(&m);
        return (int64_t)((name == _SC_PHYS_PAGES ? m.ullTotalPhys : m.ullAvailPhys) / 4096);
    }
    }
    return ret(-EINVAL);
}
int lx_getpagesize(void) { return 4096; }
int lx_usleep(unsigned us) { me(); sleep_ns((int64_t)us * 1000); return 0; }
unsigned lx_sleep(unsigned s) { sleep_ns((int64_t)s * 1000000000); return 0; }

// ---- terminals: none ----
int lx_tcgetattr(int fd, struct lx_termios*) { return ret(get(fd) ? -ENOTTY : -EBADF); }
int lx_tcsetattr(int fd, int, const struct lx_termios*) { return ret(get(fd) ? -ENOTTY : -EBADF); }
int lx_openpty(int*, int*, char*, const struct lx_termios*, const struct lx_winsize*) { return ret(-ENOSYS); }

// ---- dynamic libraries: none to open; dladdr names the module ----
static thread_local const char* t_dlerr = nullptr;
void* lx_dlopen(const char*, int) { t_dlerr = "not supported on Windows"; return nullptr; }
void* lx_dlsym(void*, const char*) { t_dlerr = "symbol not found"; return nullptr; }
int lx_dlclose(void*) { return 0; }
char* lx_dlerror(void) { return const_cast<char*>(std::exchange(t_dlerr, nullptr)); }
int lx_dladdr(const void* p, struct lx_dl_info* out) {
    static thread_local char name[1024];
    HMODULE m;
    if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, (LPCWSTR)p, &m)) return 0;
    wchar_t w[1024];
    const DWORD n = GetModuleFileNameW(m, w, 1024);
    const std::string s = utf8(w, n);
    snprintf(name, sizeof name, "%s", s.c_str());
    *out = {name, m, nullptr, nullptr};
    return 1;
}

// ---- random, environment, strings ----
int lx_getentropy(void* b, size_t n) {
    if (n > 256) return ret(-EIO);
    lx_arc4random_buf(b, n);
    return 0;
}
ssize_t lx_getrandom(void* b, size_t n, unsigned) { lx_arc4random_buf(b, n); return (ssize_t)n; }
void lx_arc4random_buf(void* b, size_t n) { BCryptGenRandom(nullptr, (PUCHAR)b, (ULONG)n, BCRYPT_USE_SYSTEM_PREFERRED_RNG); }
uint32_t lx_arc4random(void) { uint32_t v; lx_arc4random_buf(&v, 4); return v; }
uint32_t lx_arc4random_uniform(uint32_t n) {
    if (n < 2) return 0;
    const uint32_t low = -n % n;
    for (;;) { const uint32_t v = lx_arc4random(); if (v >= low) return v % n; }
}
int lx_setenv(const char* k, const char* v, int over) {
    if (!over && getenv(k)) return 0;
    return _putenv_s(k, v) ? -1 : 0;
}
int lx_unsetenv(const char* k) { return _putenv_s(k, "") ? -1 : 0; }
void* lx_memmem(const void* h, size_t hn, const void* n, size_t nn) {
    if (!nn) return const_cast<void*>(h);
    const char *p = (const char*)h, *end = p + hn;
    while ((size_t)(end - p) >= nn && (p = (const char*)memchr(p, *(const char*)n, (size_t)(end - p) - nn + 1))) {
        if (!memcmp(p, n, nn)) return const_cast<char*>(p);
        p++;
    }
    return nullptr;
}
char* lx_strcasestr(const char* h, const char* n) {
    const size_t k = strlen(n);
    for (;; h++) {
        if (!_strnicmp(h, n, k)) return const_cast<char*>(h);
        if (!*h) return nullptr;
    }
}
char* lx_strsep(char** s, const char* delim) {
    char* a = *s;
    if (!a) return nullptr;
    char* e = a + strcspn(a, delim);
    *s = *e ? e + 1 : nullptr;
    *e = 0;
    return a;
}
char* lx_strndup(const char* s, size_t n) {
    const size_t k = strnlen(s, n);
    char* p = (char*)malloc(k + 1);
    if (p) { memcpy(p, s, k); p[k] = 0; }
    return p;
}
time_t lx_timegm(struct tm* t) { return _mkgmtime64(t); }
size_t lx_strlcpy(char* to, const char* from, size_t n) {
    const size_t k = strlen(from);
    if (n) { const size_t c = std::min(k, n - 1); memcpy(to, from, c); to[c] = 0; }
    return k;
}
size_t lx_strlcat(char* to, const char* from, size_t n) {
    const size_t k = strnlen(to, n);
    return k == n ? n + strlen(from) : k + lx_strlcpy(to + k, from, n - k);
}
int64_t lx_syscall(int nr, ...) {
    va_list ap;
    va_start(ap, nr);
    int64_t r = -1;
    if (nr == 186) r = lx_gettid();
    else if (nr == 316) {
        const int fd = va_arg(ap, int);
        const char* from = va_arg(ap, const char*);
        const int td = va_arg(ap, int);
        const char* to = va_arg(ap, const char*);
        r = lx_renameat2(fd, from, td, to, va_arg(ap, unsigned));
    } else errno = ENOSYS;
    va_end(ap);
    return r;
}
size_t lx_heap_bytes(void) {
    HEAP_SUMMARY s{};
    s.cb = sizeof s;
    return HeapSummary(GetProcessHeap(), 0, &s) ? s.cbAllocated : 0;
}
}
