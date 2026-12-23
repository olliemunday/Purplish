// audio/host_out.cpp against a device of our own (this file defines audio::out::open), so every buffer's due
// time is chosen by the test: where the guest ring is read, the erase head, gain, stop, the idle pause and
// open failures; and, with out::Clock making the times, a guest writing just ahead of its clock while the
// device asks irregularly and stalls. Takes about 8 s (the idle watch looks every 5 s).
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <thread>
#include <vector>

#include "audio/host_out.h"
#include "audio/out_device.h"

namespace {

int g_failed = 0, g_checks = 0;
#define CHECK(c, ...) \
    do { \
        g_checks++; \
        if (!(c)) g_failed++, printf("FAIL %s:%d: %s: ", __FILE__, __LINE__, #c), printf(__VA_ARGS__), printf("\n"); \
    } while (0)

struct Fake {
    audio::out::Render render = nullptr;
    void* ctx = nullptr;
    int opens = 0, sessions = 0, open_fails = 0, start_fails = 0;
    std::atomic<int> starts{0}, stops{0}, closed{0};
} g_fake;

class FakeDevice final : public audio::out::Device {
public:
    ~FakeDevice() override { g_fake.closed++; }
    bool start() override {
        g_fake.starts++;
        if (g_fake.start_fails) return g_fake.start_fails--, false;
        return true;
    }
    bool stop() override { return g_fake.stops++, true; }
};

constexpr uint32_t kRate = 44100, kRing = 16384, kDelay = 2048;
int16_t g_ring[kRing * 2];
const double kTpf = (double)plat::ns_to_ticks(1000000000) / kRate;
const uint64_t kT0 = 1000000000;

// The time a buffer must carry to start at guest frame `pos` of the clock (half a frame in: no rounding edge).
uint64_t at(double pos) { return kT0 + (uint64_t)((pos + 0.5) * kTpf); }
std::vector<int16_t> render(uint64_t time, uint32_t frames) {
    std::vector<int16_t> out(frames * 2, 0x1111);
    g_fake.render(g_fake.ctx, out.data(), frames, {0, time, false});
    return out;
}
// A frame carries its own position in the guest's stream (+1: never silent).
void put(int64_t pos) {
    const int64_t v = pos + 1;
    g_ring[2 * (pos % kRing)] = (int16_t)(v & 0x3fff);
    g_ring[2 * (pos % kRing) + 1] = (int16_t)(v >> 14);
}
int64_t get(const std::vector<int16_t>& out, size_t i) { return (((int64_t)out[2 * i + 1] << 14) | out[2 * i]) - 1; }
void start() { audio::host::start(g_ring, kRing, kRate, kT0, kTpf, kDelay); }

void check_opening() {
    g_fake.open_fails = 1;
    start();
    CHECK(g_fake.opens == 1 && g_fake.starts == 0, "no device: %d opens", g_fake.opens);
    g_fake.start_fails = 1;
    start();
    CHECK(g_fake.opens == 2 && g_fake.starts == 1 && g_fake.closed == 1, "start failed: closed %d", g_fake.closed.load());
    audio::host::open(kRate);
    audio::host::open(kRate);
    CHECK(g_fake.opens == 3 && g_fake.starts == 2 && g_fake.closed == 1, "%d opens, %d starts", g_fake.opens, g_fake.starts.load());
    CHECK(g_fake.sessions == 3, "prepare_session before each open: %d", g_fake.sessions);
    audio::host::stop();
}

void check_reading() {
    for (uint32_t i = 0; i < kRing; i++) put(i);
    start();
    // Due at clock frame 5000: reads 5000 - 2048 onwards and erases it.
    auto out = render(at(5000), 512);
    CHECK(get(out, 0) == 5000 - kDelay && get(out, 511) == 5000 - kDelay + 511, "read %lld", (long long)get(out, 0));
    CHECK(!g_ring[2 * (5000 - kDelay)] && !g_ring[2 * (5000 - kDelay + 511)] && g_ring[2 * (5000 - kDelay + 512)], "erase head");
    // The ring wraps.
    out = render(at(kRing + kDelay + 100), 16);
    CHECK(get(out, 0) == 100, "wrap: %lld", (long long)get(out, 0));
    // No time from the device, or before the clock starts: silence, ring untouched.
    for (uint64_t time : {(uint64_t)0, kT0, kT0 - 5}) {
        put(9000);
        out = render(time, 64);
        CHECK(std::all_of(out.begin(), out.end(), [](int16_t v) { return !v; }) && g_ring[2 * 9000], "time %llu", (unsigned long long)time);
    }
    // Before the read position reaches frame 0.
    put(0);
    out = render(at(kDelay - 4), 8);
    CHECK(!out[0] && !out[7] && get(out, 4) == 0, "start of stream");
    audio::host::set_gain(0.5f);
    g_ring[2 * 7000] = 1000, g_ring[2 * 7000 + 1] = -1000;
    out = render(at(7000 + kDelay), 1);
    CHECK(out[0] == 500 && out[1] == -500, "gain: %d %d", out[0], out[1]);
    audio::host::set_gain(1.0f);
    audio::host::stop();
    put(9000);
    out = render(at(9000 + kDelay), 4);
    CHECK(!out[0] && g_ring[2 * 9000] && g_fake.stops == 0, "after stop(): silent, device left running");
}

// The guest writes up to 512 frames past its clock; the device asks for 441 frames every 10 ms, late by up to
// jitter_ms, and stops asking for stall_ms half way.
void check_stream(const char* what, double jitter_ms, double stall_ms, double seconds) {
    std::memset(g_ring, 0, sizeof g_ring);
    start();
    audio::out::Clock clock(kRate);
    const uint32_t n = 441;
    const uint64_t t0_ns = plat::ticks_to_ns(kT0);
    double now = (double)t0_ns + 100e6;
    int64_t written = 0, next = -1, played = 0, silent = 0, skipped = 0, repeated = 0, jumps = 0, biggest = 0;
    uint32_t seed = 7;
    const int calls = (int)(seconds * 100);
    for (int c = 0; c < calls; c++, now += 1e7) {
        if (c == calls / 2) now += stall_ms * 1e6;
        seed = seed * 1103515245 + 12345;
        const uint64_t when = (uint64_t)(now + (seed >> 16 & 1023) / 1023.0 * jitter_ms * 1e6);
        const int64_t guest = (int64_t)((double)(plat::ns_to_ticks(when) - kT0) / kTpf);
        for (written = std::max(written, guest - kRing / 2); written < guest + 512; written++) put(written);
        const auto t = clock.next(when, 10000000, n);
        const auto out = render(t.time, n);
        for (uint32_t i = 0; i < n; i++) {
            if (!out[2 * i] && !out[2 * i + 1]) {
                silent++;
                continue;
            }
            const int64_t p = get(out, i);
            if (next >= 0 && p != next) {
                if (p < next) repeated += next - p;
                else if (p - next > 64) jumps++, biggest = std::max(biggest, p - next);
                else skipped += p - next;
            }
            next = p + 1, played++;
        }
    }
    audio::host::stop();
    const double total = (double)played + silent;
    printf("  %-28s %lld frames played, %lld silent, %lld skipped, %lld repeated, %lld jumps (%lld)\n", what,
           (long long)played, (long long)silent, (long long)skipped, (long long)repeated, (long long)jumps, (long long)biggest);
    CHECK(repeated == 0, "%s: went back %lld frames", what, (long long)repeated);
    CHECK(skipped < total / 1000 && silent < total / 1000, "%s: %lld skipped, %lld silent", what, (long long)skipped, (long long)silent);
    CHECK(jumps == (stall_ms >= 100), "%s: %lld jumps", what, (long long)jumps);
}

void check_idle() {
    start();
    audio::host::stop();
    const int stops = g_fake.stops, starts = g_fake.starts;
    for (int i = 0; i < 120 && g_fake.stops == stops; i++) std::this_thread::sleep_for(std::chrono::milliseconds(100));
    CHECK(g_fake.stops == stops + 1, "not paused when idle");
    start();
    CHECK(g_fake.starts == starts + 1, "not resumed");
    put(100);
    CHECK(get(render(at(100 + kDelay), 1), 0) == 100, "no sound after the resume");
    audio::host::stop();
}

}  // namespace

namespace audio::out {
std::unique_ptr<Device> open(uint32_t, Render render, void* ctx) {
    g_fake.opens++;
    if (g_fake.open_fails) return g_fake.open_fails--, nullptr;
    g_fake.render = render, g_fake.ctx = ctx;
    return std::make_unique<FakeDevice>();
}
}  // namespace audio::out
namespace audio::host {
void prepare_session() { g_fake.sessions++; }
}

int main() {
    setvbuf(stdout, nullptr, _IOLBF, 0);
    setenv("IOSUSER_AUDIO_IDLE_PAUSE_S", "1", 1);
    check_opening();
    check_reading();
    check_stream("steady", 0, 0, 60);
    check_stream("8 ms jitter", 8, 0, 60);
    check_stream("8 ms jitter, 500 ms stall", 8, 500, 60);
    check_idle();
    printf("%s: %d checks, %d failed\n", g_failed ? "FAIL" : "PASS", g_checks, g_failed);
    return g_failed ? 1 : 0;
}
