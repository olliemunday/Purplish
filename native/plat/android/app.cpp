// app.h: the running core's side of the app. The window, input, state and status here; drawing is
// host/display_android.cpp, motion and location host/sensors_android.cpp, installs app_install.cpp.
#include "cpu/jit_pcache.h"
#include "plat/android/app.h"

#include <android/native_window.h>
#include <unistd.h>

#include <atomic>
#include <chrono>
#include <cstdio>
#include <mutex>
#include <thread>
#include <vector>

#include "plat/android/screen.h"
#include "host/sensors_android.h"
#include "plat/android/screen_logic.h"

extern "C" bool ios_user_request_shutdown(void);       // main.cpp
extern "C" bool ios_user_request_reboot(int howto);    // main.cpp
#ifdef IOS_USER_GLES
extern "C" void gles_host_set_app_active(int active);   // gles/src/host.cpp: the guest's GL calls wait while 0
#endif
extern "C" int ios_user_memory_pressure(const char* why);   // main.cpp
// Sound out and the microphone (audio/, T71): pause while the app is not active, carry on after. Defined there.
extern "C" void purplish_audio_set_active(bool active) __attribute__((weak));
extern "C" bool purplish_jit_pool_usage(size_t* live, size_t* high_water, size_t* size) __attribute__((weak));
extern "C" uint64_t gles_present_frames __attribute__((weak));

namespace {

// g_life: window, active and the renderer's coming and going; held while the renderer is waited for.
// g_mu: everything read by input and status; never held across a call into the renderer that blocks.
std::mutex g_life, g_mu;
ANativeWindow* g_window;                  // g_life
bool g_active = true;                     // g_life
bool g_in_call = false;                   // g_life
bool g_sharp = true;                      // g_life
bool g_framegen = false;   // g_life
float g_stops = 0.2f;                     // g_life
std::atomic<bool> g_monitor{false};
bool g_stopping;                          // g_life: iOS is shutting down, its GL calls have to return
uint32_t g_actives;                       // g_life: counts set_active, to drop a late gate that is out of date
purplish_app::Renderer* g_renderer;       // written under both, read under either
host::DisplayCallbacks g_cb;              // g_mu
int g_width, g_height;                    // g_mu
bool g_attached;                          // g_mu
int g_ringer = -1;                        // g_mu; -1: the app never said
int g_percent = -1;                       // g_mu
bool g_charging, g_external;              // g_mu
bool g_ended;                             // g_mu: purplish_core_main returned
std::string g_error;                      // g_mu
std::atomic<uint32_t> g_wanted{0};

}  // namespace

namespace purplish_app {

void attach(Renderer* r, const host::DisplayCallbacks& cb, int width, int height) {
    std::lock_guard<std::mutex> life(g_life);
    int ringer, percent;
    bool charging, external;
    {
        std::lock_guard<std::mutex> lk(g_mu);
        g_renderer = r, g_cb = cb, g_width = width, g_height = height, g_attached = true;
        ringer = g_ringer, percent = g_percent, charging = g_charging, external = g_external;
    }
    r->set_active(g_active);
    r->set_upscale(g_sharp, g_stops);
    r->set_framegen(g_framegen);
    r->set_window(g_window);
    if (ringer >= 0 && cb.button) cb.button(host::Button::Ringer, ringer != 0);
    if (percent >= 0 && cb.battery) cb.battery(percent, charging, external);
}

void detach(Renderer* r) {
    std::lock_guard<std::mutex> life(g_life);
    std::lock_guard<std::mutex> lk(g_mu);
    if (g_renderer != r) return;
    g_renderer = nullptr, g_cb = {}, g_attached = false;
}

void resized(int width, int height) {
    std::lock_guard<std::mutex> lk(g_mu);
    g_width = width, g_height = height;
}

void motion(const host::MotionSample& m) {
    std::function<void(const host::MotionSample&)> f;
    {
        std::lock_guard<std::mutex> lk(g_mu);
        f = g_cb.motion;
    }
    if (f) f(m);
}

void set_wanted(int bit, bool on) {
    if (bit < 0 || bit > 31) return;
    if (on) g_wanted |= 1u << bit;
    else g_wanted &= ~(1u << bit);
}

void core_starting() {
    std::lock_guard<std::mutex> lk(g_mu);
    g_ended = false, g_error.clear();
}

void core_ended(int status) {
    std::lock_guard<std::mutex> lk(g_mu);
    g_ended = true;
    if (status) g_error = "the core could not start (exit " + std::to_string(status) + "); see its log";
}

}  // namespace purplish_app

void purplish_app_set_window(ANativeWindow* window) {
    if (window) ANativeWindow_acquire(window);
    std::lock_guard<std::mutex> life(g_life);
    ANativeWindow* before = g_window;
    g_window = window;
    if (g_renderer) g_renderer->set_window(window);
    if (before) ANativeWindow_release(before);
}

void purplish_app_touches(const PurplishTouch* t, int n) {
    std::function<void(const std::vector<host::TouchPoint>&)> many;
    int w, h;
    {
        std::lock_guard<std::mutex> lk(g_mu);
        many = g_cb.touches, w = g_width, h = g_height;
    }
    if (!many || !t || n <= 0) return;
    std::vector<host::TouchPoint> pts;
    pts.reserve((size_t)n);
    for (int i = 0; i < n; i++) pts.push_back(purplish_app::touch_point(t[i], w, h));
    many(pts);
}

void purplish_app_button(int button, bool down) {
    if (button < 0 || button > (int)host::Button::HomePress) return;
    std::function<void(host::Button, bool)> f;
    {
        std::lock_guard<std::mutex> lk(g_mu);
        if (button == (int)host::Button::Ringer) g_ringer = down;
        f = g_cb.button;
    }
    if (f) f((host::Button)button, down);
}

void purplish_app_battery(int percent, bool charging, bool external) {
    percent = percent < 0 ? 0 : percent > 100 ? 100 : percent;
    std::function<void(int, bool, bool)> f;
    {
        std::lock_guard<std::mutex> lk(g_mu);
        g_percent = percent, g_charging = charging, g_external = external;
        f = g_cb.battery;
    }
    if (f) f(percent, charging, external);
}

uint32_t purplish_app_wanted(void) { return g_wanted | sensors_android::wanted(); }

#ifdef IOS_USER_GLES
// Android lets an app that is not in front use GL: the gate only keeps a busy guest off the processor. Closed at
// once, it also held up a restart or shutdown of iOS's own (launchd waits for jobs that sit in a GL call), so it
// closes after a grace, like the one iOS gives an app.
constexpr std::chrono::seconds kGlGrace{30};
static void close_gl_later(uint32_t actives) {
    std::thread([actives] {
        std::this_thread::sleep_for(kGlGrace);
        std::lock_guard<std::mutex> life(g_life);
        if (actives != g_actives || g_stopping) return;
        fprintf(stderr, "[gles] the app has been away %lld s: the guest's GL calls wait\n", (long long)kGlGrace.count());
        gles_host_set_app_active(0);
    }).detach();
}
#endif

void purplish_app_set_active(bool active) {
    sensors_android::app_active(active);
    std::lock_guard<std::mutex> life(g_life);
    g_active = active;
    g_actives++;
    if (!active) {
        // A recording of precompiled system code that has run for 2 minutes is kept from here on: Android may end the
        // app any time now. It sorts and writes some hundred MB.
        std::thread([] { cpu::jit_pcache_checkpoint(120); }).detach();
        if (g_renderer) g_renderer->set_active(false);
#ifdef IOS_USER_GLES
        close_gl_later(g_actives);
#endif
        if (purplish_audio_set_active) purplish_audio_set_active(false);
    } else {
#ifdef IOS_USER_GLES
        gles_host_set_app_active(1);
#endif
        if (g_renderer) g_renderer->set_active(true);
        if (purplish_audio_set_active) purplish_audio_set_active(!g_in_call);
    }
}

void purplish_app_in_call(bool call) {
    std::lock_guard<std::mutex> life(g_life);
    if (g_in_call == call) return;
    g_in_call = call;
    fprintf(stderr, "[audio] a phone call %s\n", call ? "began: sound and microphone wait" : "ended");
    if (g_active && purplish_audio_set_active) purplish_audio_set_active(!call);
}

// ComponentCallbacks2's levels: 10 and 15 are memory running low, 20 and up that the app is not on screen or the
// process is next in line. Off the caller's thread: it takes the kernel lock.
void purplish_app_trim_memory(int level) {
    static std::atomic<bool> busy{false};
    if (level < 10 || busy.exchange(true)) return;
    std::thread([] {
        ios_user_memory_pressure("the app's trim memory");
        busy = false;
    }).detach();
}

extern "C" void purplish_touch_id_known(bool known);   // bio/mesa.cpp
extern "C" void purplish_set_adaptive(bool on);         // main.cpp

void purplish_app_set_option(const char* name, const char* value) {
    const std::string n = name ? name : "", v = value ? value : "";
    if (n == "monitor") g_monitor = v == "1";
    if (n == "finger") purplish_touch_id_known(v != "0");
    if (n == "adaptive") purplish_set_adaptive(v == "1");   // iOS 6 High Resolution; the launcher says it before the boot
    std::lock_guard<std::mutex> life(g_life);
    if (n == "framegen") {
        g_framegen = v == "1";
        if (g_renderer) g_renderer->set_framegen(g_framegen);
    }
    if (n != "upscale") return;
    if (v == "smooth") g_sharp = false;
    else if (v == "low") g_sharp = true, g_stops = 1.0f;
    else if (v == "medium") g_sharp = true, g_stops = 0.2f;
    else if (v == "high") g_sharp = true, g_stops = 0.0f;
    else return;
    if (g_renderer) g_renderer->set_upscale(g_sharp, g_stops);
}

size_t purplish_app_status(char* buf, size_t n) {
    purplish_app::Status s;
    {
        std::lock_guard<std::mutex> lk(g_mu);
        s.width = g_width, s.height = g_height, s.error = g_error;
        // the renderer outlives this: detach takes g_mu before the display goes
        if (g_renderer) g_renderer->stats(s.lit, s.frames, s.presented);
        s.phase = g_ended ? "ended" : !g_attached ? "starting" : s.lit ? "running" : "booting";
    }
    s.wanted = purplish_app_wanted();
    if (&gles_present_frames) s.gl = __atomic_load_n(&gles_present_frames, __ATOMIC_RELAXED);
    if (g_monitor) {
        if (FILE* f = fopen("/proc/self/statm", "re")) {
            unsigned long long all = 0, here = 0;
            if (fscanf(f, "%llu %llu", &all, &here) == 2) s.memory = here * (unsigned long long)sysconf(_SC_PAGESIZE);
            fclose(f);
        }
        size_t live = 0, high = 0, size = 0;
        if (purplish_jit_pool_usage && purplish_jit_pool_usage(&live, &high, &size)) s.jit_used = live, s.jit_size = size;
    }
    return purplish_app::status_json(s, buf, n);
}

int purplish_app_shut_down(bool force) {
    // force: reboot(RB_HALT) from the host, without iOS's own shutdown
    if (force) return ios_user_request_reboot(8) ? 1 : 0;
    if (!ios_user_request_shutdown()) return 0;
#ifdef IOS_USER_GLES
    // The gate may be closed by now, and would turn the shutdown into a power off. Leaving it open cannot last:
    // the core powers iOS off itself if it has not stopped after 5 s (main.cpp).
    std::lock_guard<std::mutex> life(g_life);
    g_stopping = true;
    gles_host_set_app_active(1);
#endif
    return 1;
}
