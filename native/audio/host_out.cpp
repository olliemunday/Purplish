// Host playback (see host_out.h): the guest ring's side of it. The output device (audio/out_device.h: AudioUnit
// on Apple, SDL3 elsewhere) pulls frames from the guest's ring by host time, so the guest clock (audio.cpp) and
// the host stay in step.
#include "audio/host_out.h"

#include <atomic>
#include <chrono>
#include <thread>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <mutex>

#include "audio/out_device.h"
#include "plat/thread.h"

namespace audio::host {
namespace {

struct State {
    int16_t* ring = nullptr;
    uint32_t ring_frames = 0;
    uint64_t t0 = 0;
    double ticks_per_frame = 1;
    uint32_t delay = 0;
};

std::mutex g_mu;                 // start/stop
out::Device* g_dev = nullptr;    // opened once and never freed, as a codec is never taken out
State g_state;                   // read by the render callback while g_active
std::atomic<bool> g_active{false};
std::atomic<float> g_gain{1.0f};
std::atomic<bool> g_testmute{false};   // IOSUSER_AUDIO_TESTMUTE: render (and count) but output silence
// IOSUSER_AUDIO_DUMP=<file>: append every rendered frame while guest I/O runs (raw 16-bit stereo, 44.1 kHz,
// before the gain), for checking what the guest played.
// Opened by the first start(), not at load: the iPhone app sets its env (Documents/purplish.env) after that.
FILE* g_dump = nullptr;
// IOSUSER_AUDIO_TRACE: render counters, printed at stop.
std::atomic<uint64_t> g_calls{0}, g_frames{0}, g_loud{0};

void render(void*, int16_t* out, uint32_t frames, const out::Timing& t) {
    const State& s = g_state;
    float gain = g_gain.load(std::memory_order_relaxed);
    // t.time is 0 when the device gave no time for this buffer.
    bool live = g_active.load(std::memory_order_acquire) && s.ring && s.ring_frames && t.time > s.t0;
    int64_t pos = live ? (int64_t)((double)(t.time - s.t0) / s.ticks_per_frame) - s.delay : 0;
    g_calls++;
    g_frames += frames;
    for (uint32_t i = 0; i < frames; i++, pos++) {
        int16_t l = 0, r = 0;
        if (live && pos >= 0) {
            int16_t* f = s.ring + 2 * (pos % s.ring_frames);
            l = f[0], r = f[1];
            f[0] = f[1] = 0;   // erase head: the HAL may mix into the ring
            if (l || r) g_loud++;
        }
        if (g_dump && live) {
            int16_t fr[2] = {l, r};
            fwrite(fr, 4, 1, g_dump);
        }
        if (g_testmute) l = r = 0;
        out[2 * i] = (int16_t)std::lrintf(l * gain);
        out[2 * i + 1] = (int16_t)std::lrintf(r * gain);
    }
}

void report() {
    if (getenv("IOSUSER_AUDIO_TRACE"))
        fprintf(stderr, "[audio] host: %llu renders, %llu frames, %llu non-silent\n", (unsigned long long)g_calls.load(),
                (unsigned long long)g_frames.load(), (unsigned long long)g_loud.load());
    g_calls = g_frames = g_loud = 0;
}

// The output device is opened on the first start and then left running (silent while no guest I/O
// runs): opening one per sound lost short sounds (the lock click) while the device woke up,
// especially on Bluetooth outputs. After kIdlePause with no guest I/O it is paused (Device::stop: the
// render callback and the host's audio I/O thread stop, as an idle iPhone's audio hardware does) and started
// again by the next start(); it stays initialized, so a restart is quick. IOSUSER_AUDIO_IDLE_PAUSE_S=0 = never.
bool g_running = false;                          // (g_mu) Device::start done, not paused
std::chrono::steady_clock::time_point g_quiet{};  // (g_mu) when guest I/O last stopped
void idle_watch() {
    static const int secs = [] { const char* e = getenv("IOSUSER_AUDIO_IDLE_PAUSE_S"); return e ? atoi(e) : 30; }();
    if (secs <= 0) return;
    std::thread([] {
        plat::set_thread_name("audio idle");
        for (;;) {
            std::this_thread::sleep_for(std::chrono::seconds(5));
            std::lock_guard<std::mutex> g(g_mu);
            if (g_dev && g_running && !g_active.load() && std::chrono::steady_clock::now() - g_quiet >= std::chrono::seconds(secs)) {
                if (g_dev->stop()) {
                    g_running = false;
                    if (getenv("IOSUSER_AUDIO_TRACE")) fprintf(stderr, "[audio] host: output paused (no guest audio for %d s)\n", secs);
                }
            }
        }
    }).detach();
}
bool open_device_locked(uint32_t rate) {
    if (g_dev) return true;
    prepare_session();
    std::unique_ptr<out::Device> d = out::open(rate, render, nullptr);
    if (!d || !d->start()) return false;   // the back end says why
    g_dev = d.release();
    g_running = true;
    g_quiet = std::chrono::steady_clock::now();
    idle_watch();
    return true;
}

// A paused device (idle_watch) back on for guest I/O.
bool resume_locked() {
    if (g_running) return true;
    if (!g_dev->start()) return false;
    g_running = true;
    if (getenv("IOSUSER_AUDIO_TRACE")) fprintf(stderr, "[audio] host: output resumed\n");
    return true;
}

}  // namespace

void start(int16_t* ring, uint32_t ring_frames, uint32_t rate, uint64_t t0, double ticks_per_frame, uint32_t delay_frames) {
    std::lock_guard<std::mutex> g(g_mu);
    static bool env_read = false;
    if (!env_read) {
        env_read = true;
        g_testmute = getenv("IOSUSER_AUDIO_TESTMUTE") != nullptr;
        if (const char* d = getenv("IOSUSER_AUDIO_DUMP")) g_dump = fopen(d, "wb");
    }
    g_active.store(false, std::memory_order_release);
    g_state = State{ring, ring_frames, t0, ticks_per_frame, delay_frames};
    if (open_device_locked(rate) && resume_locked()) g_active.store(true, std::memory_order_release);
}

void open(uint32_t rate) {
    std::lock_guard<std::mutex> g(g_mu);
    open_device_locked(rate);
}

void stop() {
    std::lock_guard<std::mutex> g(g_mu);
    if (g_active.exchange(false)) report();
    g_quiet = std::chrono::steady_clock::now();
}

void set_gain(float g) { g_gain.store(g, std::memory_order_relaxed); }

}  // namespace audio::host
