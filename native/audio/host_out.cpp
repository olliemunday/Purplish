// Host playback (see host_out.h): the guest ring's side of it. The output device (audio/out_device.h: AudioUnit
// on Apple, SDL3 elsewhere) pulls frames from the guest's ring by host time, so the guest clock (audio.cpp) and
// the host stay in step.
#include "audio/host_out.h"

#include <algorithm>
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
    uint64_t run = 0;   // counts start() calls: the reader's cursor belongs to one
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
std::atomic<uint64_t> g_calls{0}, g_frames{0}, g_loud{0}, g_steps{0}, g_jumps{0};

// Where the last buffer's read of the ring ended. The device's audio thread only.
struct Cursor {
    uint64_t run = 0;
    int64_t end = 0;
} g_cursor;
// A buffer's due time moves against the frame count when the device drifts (out::Clock, or the hardware's own
// times). Up to this many frames (or 1/32 of the buffer, if that is more) the ring is read on from where it was,
// without a gap or a second look, and resampled to end where it is due; further off is a jump.
constexpr int64_t kSmallStep = 16;
// Apple reads at the due time itself, as before: its hardware times rarely move, and at a jump the frames skipped
// there are played a ring later, which clearing them would take away.
#ifdef __APPLE__
constexpr bool kKeepCursor = false;
#else
constexpr bool kKeepCursor = true;
#endif

// Zero [from, to) of the stream in the ring.
void clear(const State& s, int64_t from, int64_t to) {
    for (int64_t p = std::max<int64_t>(from, 0); p < to; p++) {
        int16_t* f = s.ring + 2 * (p % s.ring_frames);
        f[0] = f[1] = 0;
    }
}

// Off Apple each frame of the ring leaves it once: `frames` frames of output take [cursor, position + frames).
// While the position keeps step with the frame count that is `frames` frames, read as they are.
void render(void*, int16_t* out, uint32_t frames, const out::Timing& t) {
    const State& s = g_state;
    float gain = g_gain.load(std::memory_order_relaxed);
    // t.time is 0 when the device gave no time for this buffer.
    bool live = g_active.load(std::memory_order_acquire) && s.ring && s.ring_frames && t.time > s.t0;
    int64_t from = 0, span = 0;   // the stream frames this buffer takes: [from, from + span)
    if (live) {
        const int64_t pos = (int64_t)((double)(t.time - s.t0) / s.ticks_per_frame) - s.delay;
        from = pos;
        int64_t to = pos + frames;
        if (kKeepCursor && g_cursor.run == s.run) {
            const int64_t step = pos - g_cursor.end;
            if (!t.resync && std::llabs(step) <= std::max<int64_t>(kSmallStep, frames / 32)) {
                from = g_cursor.end;
                // A frame either way is how the due time rounds, not drift: go on as before.
                if (std::llabs(step) <= 1) to = from + frames;
                else g_steps++;
            } else if (step) {
                // Skipped frames would stay, and the HAL would mix new sound into them a ring later. After a gap of
                // most of a ring some of their slots already hold frames ahead of pos (the guest's clock is about
                // s.delay past it, and it writes a little further): leave the slots of the next 2 * s.delay.
                clear(s, std::max<int64_t>(g_cursor.end, pos + 2 * (int64_t)s.delay - (int64_t)s.ring_frames), pos);
                g_jumps++;
            }
        }
        // A few frames asked for and a step back longer than that: hold one frame, the next buffer steps again.
        span = std::max<int64_t>(to - from, 1);
        g_cursor = {s.run, from + span};
    }
    g_calls++;
    g_frames += frames;
    auto at = [&](int64_t i, int ch) -> int32_t {
        const int64_t p = from + i;
        return p >= 0 ? s.ring[2 * (p % s.ring_frames) + ch] : 0;
    };
    for (uint32_t i = 0; i < frames; i++) {
        int16_t l = 0, r = 0;
        if (span) {   // linear between the two nearest; span == frames gives frame i itself
            const int64_t x = (int64_t)i * span, a = x / frames, b = std::min(a + 1, span - 1), w = x % frames;
            l = (int16_t)((at(a, 0) * (frames - w) + at(b, 0) * w) / frames);
            r = (int16_t)((at(a, 1) * (frames - w) + at(b, 1) * w) / frames);
        }
        if (l || r) g_loud++;
        if (g_dump && live) {
            int16_t fr[2] = {l, r};
            fwrite(fr, 4, 1, g_dump);
        }
        if (g_testmute) l = r = 0;
        out[2 * i] = (int16_t)std::lrintf(l * gain);
        out[2 * i + 1] = (int16_t)std::lrintf(r * gain);
    }
    if (span) clear(s, from, from + span);   // erase head: the HAL may mix into the ring
}

void report() {
    if (getenv("IOSUSER_AUDIO_TRACE"))
        fprintf(stderr, "[audio] host: %llu renders, %llu frames, %llu non-silent, %llu stepped, %llu jumped\n",
                (unsigned long long)g_calls.load(), (unsigned long long)g_frames.load(), (unsigned long long)g_loud.load(),
                (unsigned long long)g_steps.load(), (unsigned long long)g_jumps.load());
    g_calls = g_frames = g_loud = g_steps = g_jumps = 0;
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
    g_state = State{ring, ring_frames, t0, ticks_per_frame, delay_frames, g_state.run + 1};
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
