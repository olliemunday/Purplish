// R5b: raise-only host QoS for render-critical guest tasks. See kern/qos.h.
#include "plat/thread.h"
#include "kern/qos.h"

#include <sys/resource.h>

#include <chrono>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <thread>

#include "host/perf.h"
#include "kern/kernel.h"
#include "kern/task.h"
#include "kern/timerq.h"

#ifdef __APPLE__
#include <TargetConditionals.h>
#include <pthread.h>
#include <pthread/qos.h>
#endif

// GL present hook (native/gles/src/host.cpp defines and calls it on GLES_OP_PRESENT / _SURFACE from the
// presenting guest thread); weak here so builds without the GL host link.
extern "C" {
__attribute__((weak)) void (*gles_present_hook)(void) = nullptr;
}

namespace kern::qos {

std::atomic<uint32_t> g_epoch{0};

namespace {

std::atomic<bool> g_open{false};          // boot gate
std::atomic<bool> g_lower_open{false};    // R5c gate: the boot work has settled (lower_watch)
std::atomic<uint64_t> g_sb_ns{0};         // SpringBoard's exec (steady ns), 0 = not yet
std::atomic<uint32_t> g_lines{0};         // [qos-raise] / [qos-pick] lines printed (capped)

int env_int(const char* a, const char* b, int def) {
    const char* e = getenv(a);
    if (!e && b) e = getenv(b);
    return e ? atoi(e) : def;
}

uint64_t now_ns() { return kern::timerq::steady_ns(); }

const char* base(const std::string& exe) {
    size_t sl = exe.rfind('/');
    return exe.c_str() + (sl == std::string::npos ? 0 : sl + 1);
}

uint64_t gate_ns() {
    static const uint64_t g = (uint64_t)env_int("PURPLISH_QOS_GATE_S", "IOSUSER_QOS_GATE_S", 10) * 1000000000ull;
    return g;
}

void open_gate(const char* why) {
    if (g_open.exchange(true, std::memory_order_acq_rel)) return;
    fprintf(stderr, "[qos-gate] t=%.3f open (%s)\n", perf::t_s(), why);
    g_epoch.fetch_add(1, std::memory_order_release);
}

// Pick a task for user-interactive (once). Its threads apply it at their next svc after the gate opens.
bool pick(Task& t, const char* why) {
    if (t.qos_ui.load(std::memory_order_relaxed) || t.qos_ui.exchange(1, std::memory_order_acq_rel)) return false;
    fprintf(stderr, "[qos-pick] t=%.3f pid=%d exe=%s why=%s\n", perf::t_s(), t.pid, base(t.exe), why);
    g_epoch.fetch_add(1, std::memory_order_release);
    return true;
}

// R5c gate. Lowering daemons at the boot gate put iOS 9's boot work on the efficiency cores: data migration,
// installd, CommCenter and searchd run in daemons for minutes after SpringBoard starts (first boot of an erased
// iPhone 5 on a 16 Pro: Home after ~150 s, the phone cool). So daemons are lowered only once the whole process
// has used under PURPLISH_QOS_LOWER_IDLE_PCT of one core (default 60) for 5 s in a row after the boot gate, or
// PURPLISH_QOS_LOWER_MAX_S (default 300) after SpringBoard's exec at the latest.
double cpu_s() {
    struct rusage ru {};
    getrusage(RUSAGE_SELF, &ru);
    return ru.ru_utime.tv_sec + ru.ru_stime.tv_sec + (ru.ru_utime.tv_usec + ru.ru_stime.tv_usec) / 1e6;
}
void lower_watch() {
    std::thread([] {
        plat::set_thread_name("qos lower gate");
        const double idle = env_int("PURPLISH_QOS_LOWER_IDLE_PCT", "IOSUSER_QOS_LOWER_IDLE_PCT", 60) / 100.0;
        const uint64_t max_ns = (uint64_t)env_int("PURPLISH_QOS_LOWER_MAX_S", "IOSUSER_QOS_LOWER_MAX_S", 300) * 1000000000ull;
        int quiet = 0;
        double last = cpu_s();
        for (;;) {
            std::this_thread::sleep_for(std::chrono::seconds(1));
            const double c = cpu_s(), used = c - last;
            last = c;
            if (!g_open.load(std::memory_order_acquire)) { quiet = 0; continue; }
            quiet = used < idle ? quiet + 1 : 0;
            const uint64_t sb = g_sb_ns.load(std::memory_order_relaxed);
            const bool late = sb && now_ns() - sb >= max_ns;
            if (quiet >= 5 || late) {
                g_lower_open.store(true, std::memory_order_release);
                fprintf(stderr, "[qos-gate] t=%.3f daemons lowered (%s)\n", perf::t_s(), late ? "time limit" : "boot work settled");
                g_epoch.fetch_add(1, std::memory_order_release);
                return;
            }
        }
    }).detach();
}

void maybe_open() {
    if (g_open.load(std::memory_order_relaxed)) return;
    uint64_t sb = g_sb_ns.load(std::memory_order_relaxed);
    if (sb && now_ns() - sb >= gate_ns()) open_gate("SpringBoard exec + gate");
}

void on_gl_present() {
    Thread* th = Kernel::current();
    if (!th || !th->task) return;
    Task& t = *th->task;
    if (pick(t, "gl-present")) {
        const char* b = base(t.exe);
        // The first GL present by an app (not the compositor) opens the gate even before the SpringBoard clock.
        if (g_sb_ns.load(std::memory_order_relaxed) && strcmp(b, "SpringBoard") && strcmp(b, "backboardd")) open_gate("first app GL present");
    }
    maybe_open();
}

}  // namespace

bool raise_on() {
    static const bool on = [] {
#if defined(__APPLE__) && TARGET_OS_IPHONE
        const int def = 1;
#else
        const int def = 0;
#endif
#if defined(__APPLE__) && !defined(IOS_USER_COOPERATIVE)
        return env_int("PURPLISH_QOS_RAISE", "IOSUSER_QOS_RAISE", def) != 0;
#else
        (void)def;
        return false;
#endif
    }();
    return on;
}

bool switch_on() {
    static const bool on = [] {
#if defined(__APPLE__) && !defined(IOS_USER_COOPERATIVE)
        return env_int("PURPLISH_QOS_SWITCH", "IOSUSER_QOS_SWITCH", raise_on() ? 1 : 0) != 0;
#else
        return false;
#endif
    }();
    return on;
}

bool lower_on() {
    static const bool on = [] {
#if defined(__APPLE__) && !defined(IOS_USER_COOPERATIVE)
        return raise_on() && env_int("PURPLISH_QOS_LOWER", "IOSUSER_QOS_LOWER", 1) != 0;
#else
        return false;
#endif
    }();
    return on;
}

namespace {
// A system daemon (R5c): not an app, not the shell, not launchd.
bool is_daemon(const Task& t) {
    const std::string& e = t.exe;
    if (e.empty() || e.compare(0, 13, "/Applications") == 0 || e.compare(0, 5, "/var/") == 0 ||
        e.compare(0, 13, "/private/var/") == 0)
        return false;
    const char* b = base(e);
    return strcmp(b, "launchd") && strcmp(b, "SpringBoard") && strcmp(b, "backboardd") && strcmp(b, "mediaserverd");
}
}  // namespace

void init(Kernel&) {
    static bool done = false;
    if (done) return;
    done = true;
    fprintf(stderr, "[qos] raise=%d switch=%d lower=%d gate_s=%llu\n", raise_on() ? 1 : 0, switch_on() ? 1 : 0, lower_on() ? 1 : 0,
            (unsigned long long)(gate_ns() / 1000000000ull));
    if (raise_on()) gles_present_hook = on_gl_present;
    if (lower_on()) lower_watch();
}

void note_exe(Task& t) {
    if (!raise_on()) return;
    const char* b = base(t.exe);
    if (!strcmp(b, "SpringBoard")) {
        uint64_t z = 0;
        g_sb_ns.compare_exchange_strong(z, now_ns(), std::memory_order_relaxed);
    } else if (!strcmp(b, "backboardd") || !strcmp(b, "mediaserverd")) {
        pick(t, "name");
    }
}

void note_swap() {
#ifdef __ANDROID__
    static thread_local const bool raised = (host_thread_ui("compositor"), true);
    (void)raised;
#endif
    if (!raise_on()) return;
    Thread* th = Kernel::current();
    if (th && th->task) pick(*th->task, "swap");
    maybe_open();
}

void check(Thread& th) {
    th.qos_epoch = g_epoch.load(std::memory_order_acquire);
    if (!g_open.load(std::memory_order_acquire) || th.qos_raised || !th.task) return;
    if (!th.task->qos_ui.load(std::memory_order_relaxed)) {
#ifdef __APPLE__
        if (!th.qos_lowered && lower_on() && g_lower_open.load(std::memory_order_acquire) && is_daemon(*th.task)) {
            th.qos_lowered = true;
            int rc = pthread_set_qos_class_self_np(QOS_CLASS_UTILITY, 0);
            if (g_lines.fetch_add(1, std::memory_order_relaxed) < 400 || rc)
                fprintf(stderr, "[qos-lower] t=%.3f pid=%d exe=%s tid=%llu rc=%d\n", perf::t_s(), th.task->pid, base(th.task->exe),
                        (unsigned long long)th.tid, rc);
        }
#endif
        return;
    }
    th.qos_raised = true;
#ifdef __APPLE__
    int rc = pthread_set_qos_class_self_np(QOS_CLASS_USER_INTERACTIVE, 0);
    if (g_lines.fetch_add(1, std::memory_order_relaxed) < 400 || rc)
        fprintf(stderr, "[qos-raise] t=%.3f pid=%d exe=%s tid=%llu rc=%d\n", perf::t_s(), th.task->pid, base(th.task->exe),
                (unsigned long long)th.tid, rc);
#endif
}

void birth(Thread& th) {
#ifdef __APPLE__
    if (!raise_on()) return;
    th.qos_epoch = 0;   // check() at the first svc
    if (qos_class_self() == QOS_CLASS_UTILITY) {   // made by a lowered daemon's thread: own task decides (check())
        if (!(th.task && lower_on() && g_lower_open.load(std::memory_order_acquire) && is_daemon(*th.task))) pthread_set_qos_class_self_np(QOS_CLASS_DEFAULT, 0);
        return;
    }
    if (qos_class_self() != QOS_CLASS_USER_INTERACTIVE) return;
    // Created by a raised thread. Keep it only if its own task is raised (one class per task): a raised
    // thread spawning another task's thread must not hand it user-interactive.
    if (g_open.load(std::memory_order_acquire) && th.task && th.task->qos_ui.load(std::memory_order_relaxed)) { th.qos_raised = true; return; }
    int rc = pthread_set_qos_class_self_np(QOS_CLASS_DEFAULT, 0);
    static std::atomic<uint32_t> n{0};
    if (n.fetch_add(1, std::memory_order_relaxed) < 50 || rc)
        fprintf(stderr, "[qos-birth] t=%.3f pid=%d exe=%s tid=%llu inherited user-interactive -> default rc=%d\n", perf::t_s(),
                th.task ? th.task->pid : -1, th.task ? base(th.task->exe) : "?", (unsigned long long)th.tid, rc);
#elif defined(__ANDROID__)
    (void)th;
    // A thread inherits its maker's priority: only the raised one itself was meant.
    if (getpriority(PRIO_PROCESS, 0) < 0) setpriority(PRIO_PROCESS, 0, 0);
#else
    (void)th;
#endif
}

void host_thread_ui(const char* who) {
#ifdef __APPLE__
    if (!raise_on()) return;
    int rc = pthread_set_qos_class_self_np(QOS_CLASS_USER_INTERACTIVE, 0);
    fprintf(stderr, "[qos-raise] t=%.3f host thread %s rc=%d\n", perf::t_s(), who, rc);
#elif defined(__ANDROID__)
    // Short, late-sensitive work: what a tick of the screen starts. -8 is Android's own "urgent display".
    if (env_int("PURPLISH_QOS_RAISE", "IOSUSER_QOS_RAISE", 1) == 0) return;
    const int rc = setpriority(PRIO_PROCESS, 0, -8);
    fprintf(stderr, "[qos-raise] t=%.3f host thread %s rc=%d\n", perf::t_s(), who, rc);
#else
    (void)who;
#endif
}

void log_req(const char* fmt, ...) {
    static const bool on = raise_on() || env_int("PURPLISH_QOS_LOG", "IOSUSER_QOS_LOG", 0) != 0 || getenv("IOSUSER_PERF");
    if (!on) return;
    static std::atomic<uint32_t> n{0};
    uint32_t i = n.fetch_add(1, std::memory_order_relaxed);
    if (i >= 200 && i % 500) return;   // first 200, then every 500th
    char b[256];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(b, sizeof b, fmt, ap);
    va_end(ap);
    fprintf(stderr, "[qos-req] t=%.3f n=%u %s\n", perf::t_s(), i, b);
}

}  // namespace kern::qos
