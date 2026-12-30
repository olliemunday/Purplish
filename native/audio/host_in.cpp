// Host microphone into the guest codec's input ring, off Apple (see host_out.h; Apple: host_in.mm, whose
// behaviour this follows). Frames from the recording device (audio/in_device.h) are written, duplicated to
// stereo, at a write cursor kept kLead frames ahead of the guest clock, so the HAL (which reads input a little
// behind its clock) always finds fresh frames. The cursor follows the buffers it writes and is re-anchored when
// it drifts too far from the clock. No device, or no permission to use it, leaves the ring silent.
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <thread>
#include <vector>

#include "audio/host_out.h"
#include "audio/in_device.h"
#include "plat/clock.h"

namespace audio::host {
namespace {

constexpr uint32_t kBufFrames = 512;
constexpr int64_t kLead = 1024, kResync = 4096;   // frames

struct Ring {
    int16_t* data = nullptr;   // stereo; null when no capture runs
    uint32_t frames = 0;
    uint64_t t0 = 0;
    double ticks_per_frame = 1;
    int64_t cursor = -1;   // next ring position to write; -1 = anchor on the next buffer
    uint64_t written = 0, loud = 0, resyncs = 0;
};

// What feeds the ring: the recording device, or the test signals below. Only the worker thread touches it.
struct Source {
    std::unique_ptr<in::Device> device;
    std::thread thread;                // IOSUSER_AUDIO_MIC_TONE / _WAV
    std::atomic<bool> run{false};
    std::vector<int16_t> wav;
    uint64_t gen = 0;                  // the capture it writes for
};

// Never destroyed: threads may still be running when the process exits.
struct State {
    std::mutex mu;                     // ring, gen
    Ring ring;
    uint64_t gen = 0;                  // bumped by every start and stop: a source writes only for its own
    std::atomic<int> starting{0};      // capture_start()s queued and not yet done

    std::mutex jobs_mu;
    std::condition_variable jobs_cv;
    std::deque<std::function<void()>> jobs;
    bool worker = false;

    Source source;
};
State& state() {
    static State* s = new State;
    return *s;
}

bool trace() {
    static const bool on = getenv("IOSUSER_AUDIO_TRACE") != nullptr;
    return on;
}

// Host input level -> codec level. The guest's built-in-mic path adds a fixed +20 dB (measured on n41 Voice
// Memos), so a host mic, already at normal level, is attenuated by that much or speech clips.
// IOSUSER_AUDIO_MIC_GAIN_DB overrides (dB, default -20).
float mic_trim() {
    static const float t = [] {
        const char* e = getenv("IOSUSER_AUDIO_MIC_GAIN_DB");
        const float g = std::pow(10.0f, (e ? (float)atof(e) : -20.0f) / 20.0f);
        return std::isfinite(g) ? g : 0.1f;
    }();
    return t;
}
std::atomic<bool> g_boosted{true};

// One buffer of mono frames into the ring at the write cursor.
void write(void* ctx, const int16_t* src, uint32_t n) {
    State& st = state();
    const float gain = g_boosted.load(std::memory_order_relaxed) ? mic_trim() : 1.0f;
    std::lock_guard<std::mutex> g(st.mu);
    Ring& r = st.ring;
    if (!r.data || static_cast<Source*>(ctx)->gen != st.gen) return;
    const int64_t now = (int64_t)((double)(plat::ticks() - r.t0) / r.ticks_per_frame);
    if (r.cursor < 0 || r.cursor < now || r.cursor - now > kResync) {
        if (r.cursor >= 0) r.resyncs++;
        r.cursor = now + kLead;
    }
    for (uint32_t i = 0; i < n; i++, r.cursor++) {
        int16_t* f = r.data + 2 * (r.cursor % r.frames);
        f[0] = f[1] = (int16_t)std::max(-32768L, std::min(32767L, std::lrintf(src[i] * gain)));
        if (src[i]) r.loud++;
    }
    r.written += n;
}

// IOSUSER_AUDIO_MIC_WAV=<file>: a 16-bit PCM WAV (mono or the first channel; resampled by nearest frame), 3 s of
// silence before and after, repeated while capture runs (headless Siri / dictation tests).
bool load_wav(const char* path, uint32_t rate, std::vector<int16_t>& out) {
    FILE* f = fopen(path, "rb");
    if (!f) return false;
    std::vector<uint8_t> b;
    uint8_t tmp[65536];
    for (size_t n; b.size() < (64u << 20) && (n = fread(tmp, 1, sizeof tmp, f)) > 0;) b.insert(b.end(), tmp, tmp + n);
    fclose(f);
    auto u16 = [&](size_t o) { return (uint32_t)b[o] | (uint32_t)b[o + 1] << 8; };
    auto u32 = [&](size_t o) { return u16(o) | u16(o + 2) << 16; };
    if (b.size() < 12 || memcmp(b.data(), "RIFF", 4) || memcmp(b.data() + 8, "WAVE", 4)) return false;
    uint32_t ch = 1, src_rate = rate, bits = 16;
    out.clear();
    for (size_t o = 12; o + 8 <= b.size();) {
        const size_t len = u32(o + 4);
        if (!memcmp(b.data() + o, "fmt ", 4) && len >= 16 && o + 24 <= b.size())
            ch = std::max(1u, u16(o + 10)), src_rate = u32(o + 12), bits = u16(o + 22);
        if (!memcmp(b.data() + o, "data", 4) && bits == 16 && src_rate >= 4000 && src_rate <= 384000) {
            const size_t n = std::min(len, b.size() - o - 8) / (2 * (size_t)ch);
            const size_t count = (size_t)((double)n * rate / src_rate);
            for (size_t i = 0; i < count; i++) {
                const size_t k = std::min((size_t)((double)i * src_rate / rate), n - 1);
                out.push_back((int16_t)u16(o + 8 + k * 2 * ch));
            }
        }
        o += 8 + len + (len & 1);
    }
    return !out.empty();
}

// The test signals, paced by the clock like a capture device: the WAV, or a sine.
void generate(Source& s, double hz, double amp, uint32_t rate) {
    int16_t buf[kBufFrames];
    double ph = 0;
    const uint64_t pad = (uint64_t)rate * 3;
    const auto t0 = std::chrono::steady_clock::now();
    for (uint64_t made = 0; s.run; made += kBufFrames) {
        for (uint32_t i = 0; i < kBufFrames; i++, ph += 2 * M_PI * hz / rate) {
            if (s.wav.empty()) {
                buf[i] = (int16_t)(amp * std::sin(ph));
            } else {
                const uint64_t j = (made + i) % (pad + s.wav.size() + pad);   // repeats: the guest may listen late
                buf[i] = j >= pad && j - pad < s.wav.size() ? s.wav[j - pad] : 0;
            }
        }
        write(&s, buf, kBufFrames);
        std::this_thread::sleep_until(t0 + std::chrono::microseconds((made + kBufFrames) * 1000000 / rate));
    }
}

void close_source(Source& s) {
    s.run = false;
    if (s.thread.joinable()) s.thread.join();
    s.device.reset();
}

// Worker: open whatever should feed capture `gen`, unless it has been stopped or restarted meanwhile.
void start_source(uint64_t gen, uint32_t rate) {
    State& st = state();
    Source& s = st.source;
    close_source(s);
    {
        std::lock_guard<std::mutex> g(st.mu);
        if (gen != st.gen) return;
    }
    s.gen = gen;
    s.wav.clear();
    const char* wav = getenv("IOSUSER_AUDIO_MIC_WAV");
    const char* tone = getenv("IOSUSER_AUDIO_MIC_TONE");
    if (wav && load_wav(wav, rate, s.wav)) {
        s.run = true;
        s.thread = std::thread(generate, std::ref(s), 0.0, 0.0, rate);
        if (trace()) fprintf(stderr, "[audio] mic: %s, %zu frames\n", wav, s.wav.size());
    } else if (tone) {
        const char* c = strchr(tone, ':');
        const double hz = atof(tone) > 0 ? atof(tone) : 440.0;
        const double amp = c && atof(c + 1) > 0 ? std::min(atof(c + 1), 32767.0) : 8000.0;
        s.run = true;
        s.thread = std::thread(generate, std::ref(s), hz, amp, rate);
        if (trace()) fprintf(stderr, "[audio] mic: test tone %s Hz\n", tone);
    } else {
        s.device = in::open(rate, write, &s);   // null: silence
        if (s.device && trace()) fprintf(stderr, "[audio] mic: start at %u Hz\n", rate);
    }
}

// Start and stop run here, in order, off the caller's thread: the codec's start-I/O handler runs inside a guest
// IOKit call with the registry lock held, and opening a recording device can take long (on Android it waits for
// the permission question).
void post(std::function<void()> job) {
    State& st = state();
    std::lock_guard<std::mutex> g(st.jobs_mu);
    st.jobs.push_back(std::move(job));
    if (!st.worker) {
        st.worker = true;
        std::thread([&st] {
            for (;;) {
                std::function<void()> j;
                {
                    std::unique_lock<std::mutex> l(st.jobs_mu);
                    st.jobs_cv.wait(l, [&] { return !st.jobs.empty(); });
                    j = std::move(st.jobs.front());
                    st.jobs.pop_front();
                }
                j();
            }
        }).detach();
    }
    st.jobs_cv.notify_one();
}

}  // namespace

void capture_start(int16_t* ring, uint32_t ring_frames, uint32_t rate, uint64_t t0, double ticks_per_frame) {
    if (!ring || !ring_frames || !rate || !(ticks_per_frame > 0)) return;
    memset(ring, 0, (size_t)ring_frames * 4);   // silence until the first buffer
    State& st = state();
    uint64_t gen;
    {
        std::lock_guard<std::mutex> g(st.mu);
        st.ring = Ring{ring, ring_frames, t0, ticks_per_frame};
        gen = ++st.gen;
    }
    st.starting++;
    post([gen, rate] {
        const uint64_t a = plat::monotonic_ns();
        start_source(gen, rate);
        state().starting--;
        if (trace()) fprintf(stderr, "[audio] mic: host start took %.1f ms\n", (double)(plat::monotonic_ns() - a) / 1e6);
    });
}

void capture_stop() {
    State& st = state();
    Ring was;
    {
        std::lock_guard<std::mutex> g(st.mu);
        if (!st.ring.data) return;
        was = st.ring;
        st.ring = Ring{};   // nothing is written to the guest ring after this returns
        st.gen++;
    }
    post([was] {
        close_source(state().source);
        if (trace())
            fprintf(stderr, "[audio] mic: stop, %llu frames, %llu non-silent, %llu resyncs\n", (unsigned long long)was.written,
                    (unsigned long long)was.loud, (unsigned long long)was.resyncs);
    });
}

bool capture_starting() { return state().starting.load() > 0; }
void capture_set_boosted_path(bool boosted) { g_boosted = boosted; }
void prepare_session() { in::prepare(); }

}  // namespace audio::host
