// audio/out_aaudio.cpp and audio/in_aaudio.cpp on a real AAudio (Android only; elsewhere it does nothing). The
// modes check samples and times, not only that a stream opened.
//   aaudio_test ring <dir> [seconds]   a counting signal through host_out: every frame read once, in order
//   aaudio_test timing [seconds]       the due times out::Render gets: rising, at the rate, not too far ahead
//   aaudio_test cycle                  stop and start: no render after stop, sound soon after start
//   aaudio_test lost                   AAudio's "stream is gone" callback, playing, paused and recording
//   aaudio_test front                  the app leaves the front and comes back, playing and recording
//   aaudio_test server [seconds]       plays while someone restarts the audio server
//   aaudio_test idle                   plays, stops the guest's side, reports the CPU used once paused
//   aaudio_test mic [seconds] [rate]   records through host_in (without permission: silence, no crash)
// "nostamp" after any of them: AAudioStream_getTimestamp always fails, as on a route without timestamps.
// Run without arguments: ring (10 s), timing (10 s), cycle, front.
#include <cstdio>

#ifndef __ANDROID__
int main() {
    puts("aaudio_test: Android only");
    return 0;
}
#else
#include <aaudio/AAudio.h>
#include <sys/resource.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <cstdlib>
#include <cstring>
#include <string>
#include <thread>
#include <vector>

#include "audio/app_audio.h"
#include "audio/host_out.h"
#include "audio/in_device.h"
#include "audio/out_aaudio.h"
#include "audio/out_device.h"
#include "plat/clock.h"

// The error callback each stream was built with (aaudio_test.cmake wraps the builder's setter), so that "lost" can
// say a stream is gone the way AAudio does. An emulator with one speaker has no route change of its own.
namespace {
struct Lost {
    AAudioStream_errorCallback call;
    void* user;
};
std::vector<Lost> g_lost;
bool g_no_stamp = false;
std::atomic<bool> g_wanted_mic{false};
}
// app.cpp's, which is not linked here: in_aaudio.cpp says through it that the guest records.
namespace purplish_app {
void set_wanted(int bit, bool on) {
    if (bit == 4) g_wanted_mic = on;
}
}
extern "C" aaudio_result_t __real_AAudioStream_getTimestamp(AAudioStream*, clockid_t, int64_t*, int64_t*);
extern "C" aaudio_result_t __wrap_AAudioStream_getTimestamp(AAudioStream* s, clockid_t c, int64_t* frame, int64_t* ns) {
    return g_no_stamp ? AAUDIO_ERROR_INVALID_STATE : __real_AAudioStream_getTimestamp(s, c, frame, ns);
}
extern "C" void __real_AAudioStreamBuilder_setErrorCallback(AAudioStreamBuilder*, AAudioStream_errorCallback, void*);
extern "C" void __wrap_AAudioStreamBuilder_setErrorCallback(AAudioStreamBuilder* b, AAudioStream_errorCallback call, void* user) {
    g_lost.push_back({call, user});
    __real_AAudioStreamBuilder_setErrorCallback(b, call, user);
}

namespace {

constexpr uint32_t kRate = 44100, kRing = 16384, kDelay = 2048;   // as audio/audio.cpp
int g_failed = 0;
void check(bool ok, const char* what) {
    printf("  %s: %s\n", ok ? "ok" : "FAIL", what);
    if (!ok) g_failed++;
}

double ticks_per_frame() { return (double)plat::ns_to_ticks(1000000000) / kRate; }
double cpu_seconds() {
    rusage u{};
    getrusage(RUSAGE_SELF, &u);
    return u.ru_utime.tv_sec + u.ru_stime.tv_sec + (u.ru_utime.tv_usec + u.ru_stime.tv_usec) / 1e6;
}
void print_stats(const char* what) {
    const audio::out::AAudioStats s = audio::out::aaudio_stats();
    printf("  %s: %llu callbacks, %llu frames, %llu underruns, %llu late, %llu opened, %llu lost, %llu clock restarts, %llu unstamped, lead %.1f..%.1f ms%s\n", what,
           (unsigned long long)s.callbacks, (unsigned long long)s.frames, (unsigned long long)s.underruns,
           (unsigned long long)s.late, (unsigned long long)s.opens, (unsigned long long)s.lost,
           (unsigned long long)s.restarts, (unsigned long long)s.unstamped, s.lead_min_ns / 1e6,
           s.lead_max_ns / 1e6, s.low_latency ? ", low latency" : "");
}

// The guest HAL's side of the ring: each frame holds its own position (both halves never zero). The HAL writes a
// cycle at a time starting its safety offset (32 frames) ahead, so it is at least that far ahead of the clock;
// this one stays much further ahead, so that a late thread of its own is not taken for a fault of the reader's
// (how far ahead of the clock the reader gets is what `timing` checks).
constexpr int64_t kAhead = 4096;
struct Writer {
    std::vector<int16_t> ring = std::vector<int16_t>(kRing * 2);
    std::atomic<bool> run{true};
    uint64_t t0 = plat::ticks();
    std::atomic<int64_t> worst_late{0};   // frames the clock was past what had been written
    std::atomic<int> times_late{0};
    std::thread thread{[this] {
        int64_t next = 0;
        while (run) {
            const int64_t now = (int64_t)((double)(plat::ticks() - t0) / ticks_per_frame()) + kAhead;
            if (next && now - kAhead > next) {
                times_late++;
                if (now - kAhead - next > worst_late) worst_late = now - kAhead - next;
            }
            for (; next < now; next++) {
                int16_t* f = ring.data() + 2 * (next % kRing);
                f[0] = (int16_t)(next % 30000 + 1);
                f[1] = (int16_t)(next / 30000 + 1);
            }
            usleep(2000);
        }
    }};
    ~Writer() {
        run = false;
        thread.join();
    }
};

// What host_out read (IOSUSER_AUDIO_DUMP is what it hands the device, before gain).
void check_dump(const std::string& path, int seconds) {
    FILE* f = fopen(path.c_str(), "rb");
    if (!f) return check(false, "the dump was written");
    int64_t frames = 0, silent = 0, lead_in = 0, skips = 0, skipped = 0, repeats = 0, doubled = 0, last = -1;
    bool begun = false;
    int16_t s[2];
    std::vector<int> bad((size_t)seconds + 8);   // frames silent, skipped or repeated, by the second read
    auto note = [&](int64_t at) {
        const size_t sec = (size_t)(at / kRate);
        if (sec < bad.size()) bad[sec]++;
    };
    std::vector<int64_t> at;   // each frame's position, -1 when it was silent
    while (fread(s, 4, 1, f) == 1) at.push_back(s[0] || s[1] ? (int64_t)(s[1] - 1) * 30000 + s[0] - 1 : -1);
    for (size_t i = 0; i < at.size(); i++) {
        frames++;
        if (at[i] < 0) {
            if (begun) silent++, note(frames);
            else lead_in++;
            continue;
        }
        const int64_t p = at[i];
        // A stretched buffer mixes neighbouring frames, and the mix of the two around a change of the right
        // half is a position of neither: one frame off between two that follow on.
        if (begun && i + 1 < at.size() && (p - last < 0 || p - last > 2) && at[i + 1] - last >= 0 && at[i + 1] - last <= 4) continue;
        if (begun) {
            const int64_t d = p - last;
            if (d == 0 || d == 2) doubled++;   // the reader's small steps stretch a buffer by a frame or two
            else if (d > 2) skips++, skipped += d - 1, note(frames);
            else if (d < 0) repeats++, note(frames);
        }
        begun = true;
        last = p;
    }
    fclose(f);
    printf("  %lld frames (%.2f s), %lld silent before the first, %lld silent after, %lld skips (%lld frames), %lld repeats, %lld "
           "stretched, last position %lld\n",
           (long long)frames, frames / (double)kRate, (long long)lead_in, (long long)silent, (long long)skips, (long long)skipped,
           (long long)repeats, (long long)doubled, (long long)last);
    printf("  bad frames by second:");
    for (size_t i = 0; i < bad.size(); i++)
        if (bad[i]) printf(" %zu:%d", i, bad[i]);
    printf("\n");
    check(frames > (seconds - 1) * (int64_t)kRate, "as many frames as the time played");
    check(silent == 0, "no frame read before it was written");
    check(skips <= 2 && skipped < kRate / 10, "next to nothing skipped");
    check(repeats == 0, "nothing read twice");
    check(doubled < frames / 1000, "fewer than 0.1 % of frames stretched");
}

void ring_mode(const std::string& dir, int seconds) {
    printf("ring: %d s through host_out and AAudio\n", seconds);
    const std::string dump = dir + "/aaudio_ring.pcm";
    setenv("IOSUSER_AUDIO_DUMP", dump.c_str(), 1);
    {
        Writer w;
        audio::host::open(kRate);
        usleep(300000);
        audio::host::start(w.ring.data(), kRing, kRate, w.t0, ticks_per_frame(), kDelay);
        sleep((unsigned)seconds);
        print_stats("playing");
        printf("  the writer was behind the clock %d times, by %lld frames at most\n", w.times_late.load(),
               (long long)w.worst_late.load());
        audio::host::stop();
        usleep(100000);
    }
    fflush(nullptr);
    check_dump(dump, seconds);
    unlink(dump.c_str());
}

struct Chunk {
    uint64_t frame, time, now;
    uint32_t n;
    bool resync;
};
struct Recorder {
    std::vector<Chunk> chunks;
    std::atomic<size_t> used{0};
    std::atomic<uint64_t> calls{0};
    double phase = 0;
    static void render(void* self, int16_t* out, uint32_t n, const audio::out::Timing& t) {
        auto* r = static_cast<Recorder*>(self);
        for (uint32_t i = 0; i < n; i++) {   // a quiet 440 Hz tone
            out[2 * i] = out[2 * i + 1] = (int16_t)((t.frame + i) % 100 < 50 ? 1000 : -1000);
        }
        r->calls++;
        const size_t i = r->used.load();
        if (i < r->chunks.size()) {
            r->chunks[i] = {t.frame, t.time, plat::ticks(), n, t.resync};
            r->used.store(i + 1);
        }
    }
};

void timing_mode(int seconds) {
    printf("timing: %d s of due times\n", seconds);
    Recorder r;
    r.chunks.resize((size_t)seconds * 1000 + 1000);
    auto d = audio::out::open(kRate, &Recorder::render, &r);
    if (!d) return check(false, "a device opened");
    check(d->start(), "it started");
    sleep((unsigned)seconds);
    print_stats("playing");
    d->stop();
    const size_t n = r.used;
    if (n < 100) return check(false, "it asked for frames");
    size_t gaps = 0, back = 0, resyncs = 0;
    int64_t lead_min = INT64_MAX, lead_max = INT64_MIN, reach_max = INT64_MIN, jitter = 0;
    for (size_t i = 0; i < n; i++) {
        const Chunk& c = r.chunks[i];
        const int64_t lead = (int64_t)((double)((int64_t)c.time - (int64_t)c.now) / ticks_per_frame());
        lead_min = std::min(lead_min, lead), lead_max = std::max(lead_max, lead);
        reach_max = std::max(reach_max, lead + (int64_t)c.n);
        if (c.resync) resyncs++;
        if (!i) continue;
        const Chunk& p = r.chunks[i - 1];
        if (c.frame != p.frame + p.n) gaps++;
        if (c.time <= p.time && !c.resync) back++;
        const int64_t off = (int64_t)((double)(c.time - p.time) / ticks_per_frame()) - p.n;
        if (!c.resync) jitter = std::max(jitter, (int64_t)std::llabs(off));
    }
    if (getenv("AAUDIO_TEST_VERBOSE")) {   // the lead and the frames asked for, second by second
        int64_t lo = INT64_MAX, hi = INT64_MIN, frames = 0;
        uint64_t mark = r.chunks[0].now + plat::ns_to_ticks(1000000000);
        for (size_t i = 0; i < n; i++) {
            const Chunk& c = r.chunks[i];
            const int64_t lead = (int64_t)((double)((int64_t)c.time - (int64_t)c.now) / ticks_per_frame());
            lo = std::min(lo, lead), hi = std::max(hi, lead), frames += c.n;
            if (i < 12) printf("    chunk %zu: at %.1f ms, %u frames, lead %lld\n", i, plat::ticks_to_ns(c.now - r.chunks[0].now) / 1e6, c.n, (long long)lead);
            if (c.now >= mark) {
                printf("    lead %lld..%lld, %lld frames\n", (long long)lo, (long long)hi, (long long)frames);
                lo = INT64_MAX, hi = INT64_MIN, frames = 0, mark += plat::ns_to_ticks(1000000000);
            }
        }
    }
    // The rate, from the second second on: the first one settles the offset.
    size_t a = 0;
    while (a + 1 < n && r.chunks[a].time - r.chunks[0].time < plat::ns_to_ticks(1000000000)) a++;
    const Chunk &first = r.chunks[a], &last = r.chunks[n - 1];
    const double rate = (double)(last.frame - first.frame) / (plat::ticks_to_ns(last.time - first.time) / 1e9);
    printf("  %zu buffers, %llu frames, due times rise at %.2f frames/s, buffer to buffer off by at most %lld frames,\n"
           "  lead %lld..%lld frames, lead + buffer at most %lld, %zu resyncs\n",
           n, (unsigned long long)(last.frame + last.n), rate, (long long)jitter, (long long)lead_min, (long long)lead_max,
           (long long)reach_max, resyncs);
    check(gaps == 0, "frame counts follow on");
    check(back == 0, "due times rise, except at a resync");
    check(resyncs <= 6, "few resyncs (the start, and stalls of the device)");
    check(rate > kRate * 0.995 && rate < kRate * 1.005, "within 0.5 % of the rate");
    check(jitter <= 16, "a buffer's time is the last one's plus its length");
    check(reach_max <= kDelay, "never due past what host_out can have");
    check((uint64_t)(last.frame + last.n) > (uint64_t)(seconds - 1) * kRate, "as many frames as the time played");
}

void cycle_mode() {
    printf("cycle: 20 times stop and start\n");
    Recorder r;
    r.chunks.resize(100000);
    auto d = audio::out::open(kRate, &Recorder::render, &r);
    if (!d) return check(false, "a device opened");
    bool started = true, quiet = true, sounded = true;
    double worst = 0, sum = 0;
    for (int i = 0; i < 20; i++) {
        const uint64_t calls = r.calls, a = plat::monotonic_ns();
        started &= d->start();
        while (r.calls == calls && plat::monotonic_ns() - a < 1000000000u) usleep(500);
        const double ms = (plat::monotonic_ns() - a) / 1e6;
        sounded &= r.calls != calls;
        if (i) worst = std::max(worst, ms), sum += ms;   // the first start is the stream's own
        else printf("  first start to first render: %.1f ms\n", ms);
        usleep(200000);
        started &= d->stop();
        const uint64_t after = r.calls;
        usleep(100000);
        quiet &= r.calls == after;
    }
    printf("  restart to first render: %.1f ms mean, %.1f ms worst\n", sum / 19, worst);
    check(started, "every start and stop succeeded");
    check(sounded, "every start was followed by a render");
    check(quiet, "no render after stop returned");
    print_stats("in all");
    d.reset();
}

// As AAudio does it: on a thread of its own, about the stream opened last.
void lose() {
    const Lost l = g_lost.back();
    std::thread([l] { l.call(nullptr, l.user, AAUDIO_ERROR_DISCONNECTED); }).join();
}
bool renders(Recorder& r) {
    const uint64_t was = r.calls;
    usleep(400000);
    return r.calls > was + 3;
}

void lost_mode() {
    printf("lost: the stream is taken away\n");
    {
        Recorder r;
        r.chunks.resize(100);
        auto d = audio::out::open(kRate, &Recorder::render, &r);
        if (!d || !d->start()) return check(false, "a device opened and started");
        const uint64_t opens = audio::out::aaudio_stats().opens;
        check(renders(r), "playing");
        for (int i = 0; i < 3; i++) {
            lose();
            usleep(500000);
            check(renders(r), "lost while playing: another stream plays");
        }
        audio::out::AAudioStats s = audio::out::aaudio_stats();
        check(s.lost == 3 && s.opens == opens + 3, "one new stream for each");
        check(d->stop(), "it stopped");
        lose();
        usleep(500000);
        s = audio::out::aaudio_stats();
        check(s.lost == 4 && s.opens == opens + 3, "lost while paused: closed, not reopened");
        const uint64_t calls = r.calls;
        usleep(300000);
        check(r.calls == calls, "and nothing renders");
        check(d->start() && renders(r), "the next start opens another and plays");
        check(audio::out::aaudio_stats().opens == opens + 4, "one stream for that");
        lose();   // and at once gone again, while the device is closing
        d.reset();
        check(true, "closing right after a loss returns");
    }
    {
        std::atomic<uint64_t> frames{0};
        auto mic = audio::in::open(kRate, [](void* n, const int16_t*, uint32_t f) { *static_cast<std::atomic<uint64_t>*>(n) += f; }, &frames);
        usleep(600000);
        const uint64_t first = frames;
        if (!first) {   // no stream was opened, so none can be lost: the callback's object is gone
            puts("  (no permission to record: run as root to check the microphone)");
            return;
        }
        lose();
        usleep(1000000);
        const uint64_t then = frames;
        usleep(500000);
        printf("  recorded %llu frames, lost, %llu more in the last 0.5 s (uid %d)\n", (unsigned long long)first,
               (unsigned long long)(frames - then), (int)getuid());
        check(frames - then > kRate / 4, "recording again after the loss");
    }
}

void server_mode(int seconds) {
    printf("server: %d s of playing; restart the audio server now (pid %d)\n", seconds, (int)getpid());
    Recorder r;
    r.chunks.resize(100);
    auto d = audio::out::open(kRate, &Recorder::render, &r);
    if (!d || !d->start()) return check(false, "a device opened and started");
    uint64_t before = 0, stalled = 0;
    for (int i = 0; i < seconds; i++) {
        sleep(1);
        const uint64_t now = r.calls;
        printf("  t=%d s: %llu renders\n", i + 1, (unsigned long long)(now - before));
        if (now == before) stalled++;
        before = now;
    }
    print_stats("in all");
    check(stalled < (uint64_t)seconds / 2, "it played again");
    check(d->stop(), "it stopped");
}

void idle_mode() {
    printf("idle: pid %d\n", (int)getpid());
    Writer* w = new Writer;
    audio::host::start(w->ring.data(), kRing, kRate, w->t0, ticks_per_frame(), kDelay);
    double c = cpu_seconds();
    sleep(10);
    printf("  playing: %.1f ms of CPU a second (the ring's writer included)\n", (cpu_seconds() - c) * 100);
    audio::host::stop();
    delete w;
    printf("  stopped\n");
    fflush(stdout);
    sleep(40);   // past IOSUSER_AUDIO_IDLE_PAUSE_S (30) and its 5 s watch
    const uint64_t calls = audio::out::aaudio_stats().callbacks;
    c = cpu_seconds();
    printf("  paused now\n");
    fflush(stdout);
    sleep(20);
    printf("  paused: %.2f ms of CPU a second, %llu callbacks in 20 s\n", (cpu_seconds() - c) * 50,
           (unsigned long long)(audio::out::aaudio_stats().callbacks - calls));
    check(audio::out::aaudio_stats().callbacks == calls, "no callbacks while paused");
}

void mic_mode(int seconds, uint32_t rate) {
    printf("mic: %d s at %u Hz, uid %d\n", seconds, rate, (int)getuid());
    std::vector<int16_t> ring(kRing * 2);
    check(!g_wanted_mic, "not wanted before the start");
    const uint64_t t0 = plat::ticks();
    const double tpf = (double)plat::ns_to_ticks(1000000000) / rate;
    audio::host::capture_start(ring.data(), kRing, rate, t0, tpf);
    usleep(300000);
    check(g_wanted_mic, "wanted while capturing");
    const double c = cpu_seconds();
    sleep((unsigned)seconds);
    printf("  %.1f ms of CPU a second\n", (cpu_seconds() - c) * 1000 / seconds);
    size_t loud = 0;
    for (int16_t v : ring) loud += v != 0;
    printf("  %zu of %u samples in the ring are not zero\n", loud, kRing * 2);
    audio::host::capture_stop();   // logs frames, non-silent and resyncs
    usleep(500000);
    check(!g_wanted_mic, "not wanted after the stop");
}

// Frames a render or a sink got over `ms`, as a share of what the rate gives.
double share(const std::atomic<uint64_t>& frames, int ms) {
    const uint64_t was = frames, a = plat::monotonic_ns();
    usleep((useconds_t)ms * 1000);
    return (double)(frames - was) / ((plat::monotonic_ns() - a) / 1e9 * kRate);
}

struct Mic {
    std::atomic<uint64_t> frames{0}, loud{0};
    static void sink(void* self, const int16_t* f, uint32_t n) {
        auto* m = static_cast<Mic*>(self);
        for (uint32_t i = 0; i < n; i++) m->loud += f[i] != 0;
        m->frames += n;
    }
};

void front_mode() {
    printf("front: the app leaves and comes back (uid %d)\n", (int)getuid());
    struct Out {
        std::atomic<uint64_t> frames{0}, back{0}, last{0};
        static void render(void* self, int16_t* out, uint32_t n, const audio::out::Timing& t) {
            auto* o = static_cast<Out*>(self);
            memset(out, 0, (size_t)n * 4);
            if (t.time <= o->last && !t.resync) o->back++;
            o->last = t.time;
            o->frames += n;
        }
    } o;
    auto d = audio::out::open(kRate, &Out::render, &o);
    if (!d || !d->start()) return check(false, "a device opened and started");
    Mic m;
    auto mic = audio::in::open(kRate, &Mic::sink, &m);
    usleep(1000000);
    const uint64_t loud_first = m.loud, mic_first = m.frames;
    printf("  in front: %llu frames recorded, %llu not zero\n", (unsigned long long)mic_first, (unsigned long long)loud_first);

    const uint64_t a = plat::monotonic_ns();
    purplish_audio_set_active(false);
    printf("  set_active(false) took %.1f ms\n", (plat::monotonic_ns() - a) / 1e6);
    uint64_t callbacks = audio::out::aaudio_stats().callbacks, loud = m.loud;
    const double played = share(o.frames, 3000), recorded = share(m.frames, 3000);
    printf("  away: frames taken at %.3f of the rate, silence given at %.3f\n", played, recorded);
    check(played > 0.97 && played < 1.03, "away: the guest's frames are taken at the rate");
    check(recorded > 0.97 && recorded < 1.03, "away: the guest is given frames at the rate");
    check(audio::out::aaudio_stats().callbacks == callbacks, "away: the stream is paused");
    check(m.loud == loud, "away: and they are silence");

    purplish_audio_set_active(true);
    usleep(1000000);
    callbacks = audio::out::aaudio_stats().callbacks;
    const double after = share(o.frames, 2000);
    printf("  back: frames taken at %.3f of the rate; %llu recorded since, %llu not zero\n", after,
           (unsigned long long)(m.frames - mic_first), (unsigned long long)(m.loud - loud));
    check(audio::out::aaudio_stats().callbacks > callbacks, "back: the stream plays");
    check(after > 0.9 && after < 1.1, "back: at the rate");
    if (loud_first) check(m.loud > loud, "back: the microphone records again");
    else puts("  (no permission to record: run as root to see the microphone come back)");

    // Stopped and started while away: nothing is played until the app is back.
    check(d->stop(), "stopped");
    purplish_audio_set_active(false);
    callbacks = audio::out::aaudio_stats().callbacks;
    check(d->start(), "started while away");
    const double away = share(o.frames, 1000);
    check(away > 0.9 && away < 1.1, "away: its frames are taken");
    check(audio::out::aaudio_stats().callbacks == callbacks, "away: without the stream");
    check(d->stop(), "stopped while away");
    const uint64_t frames = o.frames;
    usleep(300000);
    check(o.frames == frames, "and nothing is taken then");
    check(d->start(), "started again while away");
    purplish_audio_set_active(true);
    usleep(500000);
    check(audio::out::aaudio_stats().callbacks > callbacks, "back: it plays");
    // A stream and a microphone opened while away stay quiet.
    purplish_audio_set_active(false);
    mic.reset();
    d.reset();
    loud = m.loud;
    mic = audio::in::open(kRate, &Mic::sink, &m);
    const double quiet = share(m.frames, 1000);
    check(quiet > 0.9 && quiet < 1.1 && m.loud == loud, "a microphone opened while away gives silence");
    mic.reset();
    purplish_audio_set_active(true);
    check(o.back == 0, "due times never went back, resyncs aside");
}

}  // namespace

int main(int argc, char** argv) {
    setvbuf(stdout, nullptr, _IOLBF, 0);
    setenv("IOSUSER_AUDIO_TRACE", "1", 1);
    if (argc > 1 && !strcmp(argv[argc - 1], "nostamp")) g_no_stamp = true, argc--;
    const std::string mode = argc > 1 ? argv[1] : "";
    auto num = [&](int i, int or_else) { return argc > i && atoi(argv[i]) > 0 ? atoi(argv[i]) : or_else; };
    if (mode == "ring") ring_mode(argc > 2 ? argv[2] : ".", num(3, 60));
    else if (mode == "timing") timing_mode(num(2, 60));
    else if (mode == "cycle") cycle_mode();
    else if (mode == "lost") lost_mode();
    else if (mode == "front") front_mode();
    else if (mode == "server") server_mode(num(2, 20));
    else if (mode == "idle") idle_mode();
    else if (mode == "mic") mic_mode(num(2, 5), (uint32_t)num(3, kRate));
    else {
        const char* dir = getenv("TMPDIR");
        ring_mode(dir ? dir : ".", 10);
        timing_mode(10);
        cycle_mode();
        front_mode();
    }
    printf("%s\n", g_failed ? "FAIL" : "PASS");
    return g_failed ? 1 : 0;
}
#endif
