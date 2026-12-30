// gles::Host: the qemu_call_t trap for ios-user. What qemu-ios's machine code does in
// ipad1_qemu_call for the three GL call numbers. GPL-2.0-or-later (vendor/COPYING).
#include "../../plat/frame_hint.h"
#include "egl_present.h"
#include "../gles_host.h"

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>

#include "gles_compat.h"
#include "gles_entry.h"

#ifdef GLES_HOST_EAGL2
#include <chrono>
#include <condition_variable>
#include <mutex>
#include <OpenGLES/ES2/gl.h>
#endif

// perf hook (native/host/perf.cpp sets it when IOSUSER_PERF=1; it also holds a weak copy so builds
// without this file link): host ns per GL trap after the app gate, present = the call was a present,
// slot = the call's first word (GL id or GLES_OP_*; 0 for ping / hello), for the per-thread split.
extern "C" {
void (*gles_perf_hook)(uint64_t ns, int present, uint32_t slot) = nullptr;
// R5b host QoS (native/kern/qos.cpp sets it when PURPLISH_QOS_RAISE is on; weak copy there): called on the
// presenting guest thread for GLES_OP_PRESENT / GLES_OP_PRESENT_SURFACE, perf on or off.
void (*gles_present_hook)(void) = nullptr;
// [pace] (native/host/perf.cpp sets it with the logger on; weak copy there): after a GLES_OP_PRESENT_SURFACE
// that succeeded, the destination surface's guest address and size, on the presenting thread.
void (*gles_pace_hook)(uint32_t base, uint32_t w, uint32_t h) = nullptr;
// Guest GL frames: every GLES_OP_PRESENT / GLES_OP_PRESENT_SURFACE that succeeded, perf on or off (one relaxed add
// per frame). The apps' Show FPS reads it (purplish_gl_frames, native/host/display_*.mm); weak copy in host/perf.cpp.
uint64_t gles_present_frames = 0;
// Around a present's wait for the GPU (1 before, 0 after): the thread sleeps there on the device, so guest yields must
// not count it as running (kern/yield.h; kern/mach.cpp sets it, weak copy there).
#ifdef GLES_HOST_EGL
enum : uint32_t {
#define GLES_FN(n, f, id, argc, fl) GLES_ID_##n = id,
#include "hw/arm/guest-services/gles-names.h"
#undef GLES_FN
};
#endif
void (*gles_wait_hook)(int begin) = nullptr;
}

namespace gles {

static std::atomic<bool> g_live{false};

#ifdef GLES_HOST_EGL
extern "C" void gles_host_thread_release(void);   // vendor/gles-host-eagl2.c.inc
#endif

#ifdef GLES_HOST_EAGL2
// App-lifecycle gate (iOS): a GL command submitted while the app is in the background makes iOS kill the
// app (gpus_ReturnNotPermittedKillClient). gles_host_set_app_active(0) (the app, from willResignActive /
// didEnterBackground) blocks new calls and waits for the ones in flight; each finishes its own context's
// work (glFinish) before leaving. gles_host_set_app_active(1) (didBecomeActive) releases the blocked
// guest threads. A blocked thread whose task is killed leaves without running its call
// (gles_host_wake_gate). Before the first call the app counts as active.
static std::mutex g_gate_mu;
static std::condition_variable g_gate_cv;
static bool g_app_active = true;
static int g_in_flight = 0;

extern "C" void gles_host_set_app_active(int active) {
    std::unique_lock<std::mutex> l(g_gate_mu);
    if (g_app_active == !!active) return;
    g_app_active = !!active;
    if (active) {
        g_gate_cv.notify_all();
        return;
    }
    // Drain: no GL may run after didEnterBackground returns. 2 s cap so a stuck call cannot trip the
    // background-transition watchdog (a call that outlives it will finish later and then block).
    if (!g_gate_cv.wait_for(l, std::chrono::seconds(2), [] { return g_in_flight == 0; }))
        fprintf(stderr, "[gles] app inactive: %d GL call(s) still running after 2 s\n", g_in_flight);
}

extern "C" void gles_host_wake_gate() {
    { std::lock_guard<std::mutex> l(g_gate_mu); }   // a waiter has read its task's flag or is in the wait
    g_gate_cv.notify_all();
}

struct GateCall {
    bool open = false;   // false: the task was killed while waiting, the call must not run
    explicit GateCall(const std::atomic<bool>* killed) {
        std::unique_lock<std::mutex> l(g_gate_mu);
        if (!g_app_active) {
            static std::atomic<uint64_t> blocked{0};
            uint64_t n = ++blocked;
            if (!(n & (n - 1))) fprintf(stderr, "[gles] app inactive: GL call blocked until active (%llu so far)\n",
                                        (unsigned long long)n);
#ifdef GLES_HOST_EGL
            gles_host_thread_release();   // not held while blocked (egl_ctx.cpp)
#endif
            g_gate_cv.wait(l, [killed] { return g_app_active || (killed && killed->load()); });
            if (killed && killed->load()) return;
        }
        open = true;
        g_in_flight++;
    }
    ~GateCall() {
        if (!open) return;
        std::unique_lock<std::mutex> l(g_gate_mu);
        if (!g_app_active) {
            glFinish();   // this thread's current context: submit + complete before backgrounding
#ifdef GLES_HOST_EGL
            gles_host_thread_release();
#endif
        }
        if (--g_in_flight == 0) g_gate_cv.notify_all();
    }
};
#else
extern "C" void gles_host_wake_gate() {}
#endif

Host::Host(Config cfg) {
    if (g_live.exchange(true)) {
        fprintf(stderr, "[gles] only one gles::Host per process\n");
        abort();
    }
    gles_ios_set_trace(cfg.trace || getenv("IOS_USER_GLES_TRACE"));
    gles_ios_set_assume_dirty(cfg.assume_all_dirty);
}

Host::~Host() {
    gles_ios_reset();
    g_live = false;
}

bool Host::handle_call(const GuestMemory& mem, uint32_t guest_call) {
    uint8_t q[kCallSize];
    if (!mem.rw || mem.rw(mem.opaque, guest_call, q, sizeof q, false) != 0) return false;
    uint32_t number;
    memcpy(&number, q, 4);
#ifdef GLES_HOST_EAGL2
    GateCall gate(mem.killed);   // blocks here while the app is not active (see gles_host_set_app_active)
    if (!gate.open) return false;
#endif
    auto* perf_hook = gles_perf_hook;
    auto perf_t0 = perf_hook ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
    int64_t retval = 0, error = 0;
    switch (number) {
    case kCallGles: {
#ifdef GLES_HOST_EGL
        // Another task's present may still be on its way into memory (egl_present.h). The render server makes these two
        // calls for every frame of a full-screen game, and they read no surface.
        uint32_t fn;
        memcpy(&fn, q + 4, 4);
        if (fn != GLES_ID_glFinish && fn != GLES_ID_glGetError) gles_ios_settle_for(mem.opaque);
#endif
        if (auto* ph = gles_present_hook) {
            uint32_t op;
            memcpy(&op, q + 4, 4);
            if (op == 0x1000 || op == 0x1001) ph();   // GLES_OP_PRESENT / GLES_OP_PRESENT_SURFACE
        }
        CPUState cpu{mem.opaque, mem.rw, mem.translate, mem.hold, mem.unhold};
#ifdef __ANDROID__
        uint32_t first;
        memcpy(&first, q + 4, 4);
        if (first == 0x1000 || first == 0x1001) {
            plat::FrameHint hint;
            retval = gles_ios_call(&cpu, q + 4);
            if (retval == 0) hint.done();
        } else
#endif
        retval = gles_ios_call(&cpu, q + 4);
        {
            uint32_t op;
            memcpy(&op, q + 4, 4);
            if ((op == 0x1000 || op == 0x1001) && retval == 0) __atomic_fetch_add(&gles_present_frames, 1, __ATOMIC_RELAXED);
        }
        if (auto* pc = gles_pace_hook) {
            uint32_t op, spill, a[4];
            memcpy(&op, q + 4, 4);
            memcpy(&spill, q + 16, 4);
            memcpy(a, q + 20, 16);
            // base, stride, w, h, format: 5 args, so they travel in the spill array (inline holds 4)
            if (op == 0x1001 && retval == 0 && (!spill || mem.rw(mem.opaque, spill, a, sizeof a, false) == 0)) pc(a[0], a[2], a[3]);
        }
        break;
    }
    case kCallPing:
        retval = kPingMagic;
        break;
    case kCallHello: {
        // args.ag: buffer(4) offset(4) length(4) token(8) -> offset = protocol, token = table CRC.
        uint32_t proto;
        uint64_t table;
        memcpy(&proto, q + 4 + 4, 4);
        memcpy(&table, q + 4 + 12, 8);
        retval = gles_ios_hello(proto, table);
        break;
    }
    default:
        return false;
    }
    if (perf_hook) {
        // Frame write-back into guest memory (the readback), by the args' first word (vendor/hw/arm/
        // guest-services/gles.h): GLES_OP_PRESENT / GLES_OP_PRESENT_SURFACE (0x1000/0x1001), and
        // GLES_SLOT_FINISH / GLES_SLOT_FLUSH (0x174/0x178), where the IOSurface path (iOS 6) writes the
        // rendered surface back (gles_surface_flush). A flush inside a GLES_OP_BATCH is not separable.
        uint32_t slot = 0;
        if (number == kCallGles) memcpy(&slot, q + 4, 4);
        perf_hook((uint64_t)std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - perf_t0).count(),
                  slot == 0x1000 || slot == 0x1001 || slot == 0x174 || slot == 0x178, slot);
    }
    memcpy(q + 36, &retval, 8);
    memcpy(q + 44, &error, 8);
    return mem.rw(mem.opaque, guest_call + 36, q + 36, 16, true) == 0;
}

void Host::mark_written(const void* host, size_t len) { gles_ios_mark_written(host, len); }
void Host::set_assume_all_dirty(bool on) { gles_ios_set_assume_dirty(on); }
void Host::set_lazy_flush(bool on) { gles_ios_set_lazy_flush(on); }
void Host::set_framebuffer_fetch(bool on) { gles_ios_set_framebuffer_fetch(on); }
int Host::writeback(const GuestMemory& mem, uint32_t base) {
#ifdef GLES_HOST_EAGL2
    GateCall gate(mem.killed);   // no GL while the app is not active
    if (!gate.open) return 0;
#endif
    CPUState cpu{mem.opaque, mem.rw, mem.translate, mem.hold, mem.unhold};
    return gles_ios_writeback(&cpu, base);
}
void Host::reset() { gles_ios_reset(); }
void Host::drop_owner(void* opaque) { gles_ios_drop_owner(opaque); }
void Host::dump_stats() { gles_ios_dump_stats(); }

}  // namespace gles
