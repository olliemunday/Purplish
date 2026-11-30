// perf: frame-time and jank logger (off by default).
//
// IOSUSER_PERF=1 turns it on (read once, at the first perf::init(): a static initializer of perf.cpp, or an
// explicit init() from the app before the emulator starts). IOSUSER_PERF_LOG=<path> (or set_log_path) picks
// the log file; default stderr. Off: every hook is one predictable branch on a plain bool. On: hooks only
// touch atomics and fixed rings; a writer thread samples every 20 ms and formats once a second:
//   [perf] ...   one line per second
//   [jank] ...   one line per swap interval > 25 ms while animating (>= 10 swaps in the 250 ms before it)
//   [perf-hist]  every 30 s and at exit (flush_exit): cumulative swap-interval histogram
// Apple hosts also get os_signpost intervals (compose, present) and events (vsync, jank) in subsystem
// com.olliemunday.purplish, category PointsOfInterest.
//
// All times are steady_clock nanoseconds (kern::timerq::steady_ns() base).
//
// Hitch diagnosis (same switch): JIT work in every code space (dynarmic hook, see dynarmic_perf_hook in
// external-sources/dynarmic .../address_space.cpp), and per guest thread where its time went: compiling,
// inside a host handler (syscall, Mach trap, MIG routine, IOKit external method, GL op), blocked in a
// wait, or running guest code. Extra lines:
//   [jank-thr]  per [jank]: that split for the presenting / swapping threads inside the jank window
//   [slowcall]  one non-blocking host handler over PURPLISH_SLOWCALL_MS (default 5 ms)
// Fields are documented in native/PERFORMANCE.md ("How to measure").
#pragma once
#include <cstddef>
#include <cstdint>

namespace perf {

// Call keys for the per-thread split: kind << 24 | number. The kernel names them (set_call_namer).
enum : uint32_t {
    kKeyBsd = 1u << 24,      // BSD syscall number
    kKeyTrap = 2u << 24,     // Mach trap, positive number (31 = mach_msg_trap)
    kKeyMig = 3u << 24,      // kernel MIG routine, msgh_id
    kKeyGl = 4u << 24,       // GL trap, slot (first word of the call)
    kKeyWait = 5u << 24,     // a wait outside any syscall, by kern::ipc::WaitPoint
    kKeyIokit = 6u << 24,    // io_connect_method: intern(service name) << 8 | selector & 0xff
    kKeyLabel = 7u << 24,    // named waits below
    kKeyOther = 0xffffffffu, // a thread's table is full
};
constexpr uint32_t kLabelSuspended = 1, kLabelJitPool = 2, kLabelHostPoll = 3, kLabelHostKevent = 4;

#ifdef IOS_USER_COOPERATIVE
// ios-web: no logger (no host threads); every hook compiles away.
constexpr bool on = false;
inline void init() {}
inline void set_log_path(const char*) {}
inline void vsync_sent(uint64_t) {}
inline void vsync_stamp(const void*, const char*, uint64_t, uint64_t) {}
inline void swap_begin() {}
inline void swap_composed() {}
inline void swap_presented() {}
inline void present_copied(uint64_t) {}
inline void shown(uint64_t) {}
inline void host_tick() {}
inline void pace_present_slow(uint32_t, uint32_t, uint32_t) {}
inline uint32_t pace_lookup(uint32_t, uint32_t, uint32_t) { return 0; }
inline void pace_tag(uint32_t, uint32_t) {}
inline uint32_t pace_tag_get(uint32_t) { return 0; }
inline void pace_latch_slow(uint32_t, uint64_t) {}
inline void pace_swap_slow(uint32_t) {}
inline uint32_t pace_current() { return 0; }
inline void pace_shown_slow(uint32_t) {}
inline void pace_note(uint32_t, uint32_t) {}
inline void pace_scan(bool, bool, uint64_t) {}
inline void note(const char*) {}
inline void set_line_extra(void (*)(char*, size_t)) {}
inline uint64_t now_ns() { return 0; }
inline double t_s() { return 0; }
struct CallScope { explicit CallScope(uint32_t) {} };
inline void set_call_key(uint32_t) {}
inline uint32_t intern(const char*) { return 0; }
inline uint64_t wait_begin(uint32_t) { return 0; }
inline void wait_end(uint64_t) {}
struct WaitLabel { explicit WaitLabel(uint32_t) {} };
inline void set_call_namer(const char* (*)(uint32_t, char*, size_t)) {}
inline void jit_inval_request(uint32_t, int, bool) {}
inline uint64_t fault_begin() { return 0; }
inline void fault_end(uint64_t) {}
inline uint64_t io_begin() { return 0; }
inline void io_end(int, uint64_t) {}
inline void flush_exit() {}
#else
extern bool on;   // written once by init(), before guest threads start

void init();                         // idempotent; reads IOSUSER_PERF / IOSUSER_PERF_LOG
void set_log_path(const char* p);    // before init(), or before the first line is written
uint64_t now_ns();

// Hooks: call only under `if (perf::on)`.
void vsync_sent_slow(uint64_t deadline_ns);   // vsync thread, right before the send; deadline = when it was due
void swap_begin_slow();                       // Gfx::composeAndPresent entry
void swap_composed_slow();                    // compose done (before the host present)
void swap_presented_slow();                   // host present returned
void present_copied_slow(uint64_t copy_ns);   // host display: frame copied into its buffer
void shown_slow(uint64_t t_enqueued_ns);      // main thread: layer.contents set for a frame enqueued at t
void host_tick_slow();                        // host display link tick (60 Hz, main thread)
// Vsync message sent to one client (AppleCLCD connection `client`, `who` = its pid.exe): the timestamp it
// carries (guest mach time as ns) and send minus tick time. Per second, per client: `[vsync]` line.
void vsync_stamp_slow(const void* client, const char* who, uint64_t stamp_ns, uint64_t late_ns);

inline void vsync_sent(uint64_t deadline_ns) { if (on) vsync_sent_slow(deadline_ns); }
inline void swap_begin() { if (on) swap_begin_slow(); }
inline void swap_composed() { if (on) swap_composed_slow(); }
inline void swap_presented() { if (on) swap_presented_slow(); }
inline void present_copied(uint64_t copy_ns) { if (on) present_copied_slow(copy_ns); }
inline void shown(uint64_t t_enqueued_ns) { if (on) shown_slow(t_enqueued_ns); }
inline void host_tick() { if (on) host_tick_slow(); }
inline void vsync_stamp(const void* client, const char* who, uint64_t stamp_ns, uint64_t late_ns) {
    if (on) vsync_stamp_slow(client, who, stamp_ns, late_ns);
}

// [pace] (P1, PERFORMANCE.md): a serial per game frame, carried through the present chain. Under perf::on only.
void pace_present_slow(uint32_t va, uint32_t w, uint32_t h);  // game GL thread: frame copied into the surface at va
uint32_t pace_lookup(uint32_t va, uint32_t w, uint32_t h);    // newest serial presented into (va, w x h), 0 = none
void pace_tag(uint32_t surface_id, uint32_t serial);          // accel transfer: dst surface now holds that frame
uint32_t pace_tag_get(uint32_t surface_id);
void pace_latch_slow(uint32_t serial, uint64_t t_start);      // accel transfer of a game frame done (backboardd latch)
void pace_swap_slow(uint32_t serial);                         // SwapEnd: newest game frame in the composed screen
uint32_t pace_current();                                      // serial of the last SwapEnd (host display present)
void pace_shown_slow(uint32_t serial);                        // host main queue: frame with that serial on screen
void pace_scan(bool waited, bool timed_out, uint64_t ns);    // deferred scanout (PURPLISH_PACE): waited for a transfer
void pace_note(uint32_t kind, uint32_t v);                    // PACE_SEQ dump only: 1 transfer src<<12|dst, 2 swap layer id

// Rare one-off line (QoS, thermal change...): goes to the log in order with the per-second lines. Not for
// the frame path (takes a mutex).
void note(const char* line);
// App-supplied tail for each [perf] line (cpu=..% thermal=.. top=..), called on the writer thread.
void set_line_extra(void (*fn)(char* buf, size_t n));

// Seconds since the perf clock's origin (the t= of [perf]); valid with the logger off too. C callers
// (gles, the app) use purplish_perf_t() below.
double t_s();

// --- per-thread split ---
// Each host thread owns one record (lazily registered from a thread_local; never freed, recycled when the
// thread ends). Only the owner writes it; the perf writer reads it with relaxed atomics. A read can tear
// (e.g. a state and its start time from two different moments): small races in a diagnostic are
// accepted, partial values are clamped to the elapsed time.
uint64_t call_begin_slow(uint32_t key);
void call_end_slow(uint64_t t0);
// One syscall / trap (Kernel::on_svc): handler time = wall - waits inside it.
struct CallScope {
    uint64_t t0;
    explicit CallScope(uint32_t key) : t0(on ? call_begin_slow(key) : 0) {}
    ~CallScope() { if (t0) call_end_slow(t0); }
    CallScope(const CallScope&) = delete;
    CallScope& operator=(const CallScope&) = delete;
};
// Innermost label for the call in progress (MIG routine, IOKit selector). No call in progress: nothing.
void set_call_key_slow(uint32_t key);
inline void set_call_key(uint32_t key) { if (on) set_call_key_slow(key); }
// Small id (1..255) for a stable string (IOKit service names); 0 when the table is full.
uint32_t intern(const char* s);
// A blocking wait (WaitHub, host poll/kevent): wp = kern::ipc::WaitPoint, or kKeyLabel | label.
// Inside a call it is charged to that call's blocked time (or to the WaitLabel in force).
uint64_t wait_begin_slow(uint32_t wp);
void wait_end_slow(uint64_t t0);
inline uint64_t wait_begin(uint32_t wp) { return on ? wait_begin_slow(wp) : 0; }
inline void wait_end(uint64_t t0) { if (t0) wait_end_slow(t0); }
// Names the waits in its scope (suspend_point: "suspended") instead of the syscall in progress.
void push_wait_label(uint32_t key);
uint32_t pop_wait_label();
struct WaitLabel {
    bool set;
    explicit WaitLabel(uint32_t label) : set(on) { if (set) push_wait_label(kKeyLabel | label); }
    ~WaitLabel() { if (set) pop_wait_label(); }
};
// Kernel side: name a key (bsd / trap / MIG / WaitPoint); the writer thread and slow-call lines call it.
void set_call_namer(const char* (*fn)(uint32_t key, char* buf, size_t n));
// JIT invalidation requests at our boundary (Kernel::invalidate): count and bytes of the ranges
// queued on the Jits; by source (kern::Kernel::Inval order) requested vs queued (applied = some Jit
// of the task translated code in the range, or no filter).
void jit_inval_request_slow(uint32_t len, int src, bool applied);
inline void jit_inval_request(uint32_t len, int src, bool applied) { if (on) jit_inval_request_slow(len, src, applied); }
// Host-handled guest memory faults (softmem copy-on-write break, GuestMem::write_fault).
inline uint64_t fault_begin() { return on ? now_ns() : 0; }
void fault_end_slow(uint64_t t0);
inline void fault_end(uint64_t t0) { if (t0) fault_end_slow(t0); }
// Host IO that may block (read / recv / accept / connect, kern/hostio.h): over 1 ms on a non-regular
// file, re-charged from host-handler time to blocked time.
inline uint64_t io_begin() { return on ? now_ns() : 0; }
void io_end_slow(int fd, uint64_t t0);
inline void io_end(int fd, uint64_t t0) { if (t0) io_end_slow(fd, t0); }
// At emulator exit (main.cpp finish): last [perf] line, pending [jank]s, [perf-hist], flush.
void flush_exit();
#endif

}  // namespace perf

#ifndef IOS_USER_COOPERATIVE
extern "C" double purplish_perf_t(void);   // perf::t_s() for C code
#endif
