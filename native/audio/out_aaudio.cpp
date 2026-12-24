// audio/out_device.h on AAudio: shared mode, low latency when the device gives it, at the guest's rate (AAudio
// converts and resamples where the device's differs).
//
// A buffer's due time follows AAudioStream_getTimestamp, run through out::Clock. host_out reads the guest's ring
// at that time, only 2048 frames behind the guest's clock, and the guest writes little more than a safety offset
// ahead of its clock. So a buffer may be due at most kMaxLeadFrames after it is asked for, and less when the
// callbacks are large. What the device's latency is above that is taken off: it cannot be made up for (it only
// delays the sound), and passing it on would make the reader overtake the writer. So the timestamp sets the pace
// and the callbacks' own times set the offset. Clock only creeps; should it be left far ahead even so, it starts
// again at the due time (a resync, and a short silence).
//
// A stream the device takes away (headphones, Bluetooth, the audio server restarting) is replaced on a thread of
// the device's own. While the app is not in front that thread also stands in for the stream, which is paused: it
// takes the guest's sound at the same rate and drops it, so that the ring is read and erased as always.
// IOSUSER_AUDIO_TRACE=1 logs the stream and, at each pause, what it counted.
#include <time.h>

#include <algorithm>
#include <climits>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>

#include "audio/aaudio_stream.h"
#include "audio/app_audio.h"
#include "audio/out_aaudio.h"
#include "audio/out_device.h"

namespace audio::out {
namespace {

constexpr int64_t kSecondNs = 1000000000;
constexpr int64_t kNoStampNs = 200000000;   // silence this long after a start while there is no timestamp
constexpr int64_t kWindowNs = kSecondNs;    // the offset is set again from the largest lead of this long
// In frames: a callback's last frame is aimed to be due this far ahead at most, and Clock starts again when it
// would be kSlackFrames further still (host_out has 2048).
constexpr int64_t kReachFrames = 1536, kSlackFrames = 384;

struct Counts {
    std::atomic<uint64_t> callbacks{0}, frames{0}, underruns{0}, late{0}, opens{0}, lost{0}, restarts{0}, unstamped{0};
    std::atomic<int64_t> lead_min{0}, lead_max{0};
    std::atomic<bool> low_latency{false};
} g_counts;

bool tracing() {
    static const bool on = getenv("IOSUSER_AUDIO_TRACE") != nullptr;
    return on;
}
// host_out tries again at every sound until a device opens: say what is wrong once, not every time.
std::atomic<bool> g_complained{false};
void complain(const char* what, aaudio_result_t r) {
    if (!g_complained.exchange(true) || tracing())
        fprintf(stderr, "[audio] host: no sound output: %s: %s\n", what, AAudio_convertResultToText(r));
}

int64_t monotonic() { return (int64_t)plat::monotonic_ns(); }   // CLOCK_MONOTONIC, as the timestamps

class AAudioDevice;
std::mutex g_devices_mu;
std::vector<AAudioDevice*> g_devices;   // the open ones, for aaudio_apply_active()

class AAudioDevice final : public Device {
public:
    AAudioDevice(uint32_t rate, Render render, void* ctx) : render_(render), ctx_(ctx), rate_(rate), clock_(rate) {}

    ~AAudioDevice() override {
        {
            std::lock_guard<std::mutex> g(g_devices_mu);
            std::erase(g_devices, this);
        }
        {
            std::lock_guard<std::mutex> g(lost_mu_);
            quit_ = true;
        }
        lost_cv_.notify_all();
        if (watcher_.joinable()) watcher_.join();
        std::lock_guard<std::mutex> g(mu_);
        close_locked();
    }

    bool init() {
        {
            std::lock_guard<std::mutex> g(mu_);
            if (!open_locked()) return false;
            watcher_ = std::thread([this] { watch(); });
        }
        std::lock_guard<std::mutex> g(g_devices_mu);
        g_devices.push_back(this);
        return true;
    }

    // The app left the front or is back.
    void apply_active() {
        std::lock_guard<std::mutex> g(mu_);
        if (aaudio::g_suspended) pause_locked();
        else if (wanted_ && !gate_.live && !run_locked()) close_locked();   // the watcher opens another
        poke();
    }

    bool start() override {
        std::lock_guard<std::mutex> g(mu_);
        if (aaudio::g_suspended) {   // the watcher takes the frames until the app is back
            if (!wanted_) {
                wanted_ = true;
                poke();
            }
            return true;
        }
        if (wanted_ && gate_.live) return true;
        wanted_ = true;
        if (run_locked()) return true;
        close_locked();   // lost while it was paused
        if (open_locked() && run_locked()) return true;
        close_locked();
        wanted_ = false;
        return false;
    }

    bool stop() override {
        std::lock_guard<std::mutex> g(mu_);
        wanted_ = false;
        pause_locked();
        return true;
    }

private:
    using Link = aaudio::Link<AAudioDevice>;

    void pause_locked() {
        const bool was = gate_.live;
        gate_.drain();   // from here on a callback plays silence
        // A paused stream has no callbacks and lets the audio server drop its wake lock. A stream that cannot be
        // paused is one that was never started or is gone: close it, so that nothing is left running.
        if (stream_) {
            const aaudio_result_t r = AAudioStream_requestPause(stream_);
            if (r == AAUDIO_OK) {
                aaudio::wait_for(stream_, AAUDIO_STREAM_STATE_PAUSED);
                if (AAudioStream_requestFlush(stream_) == AAUDIO_OK) aaudio::wait_for(stream_, AAUDIO_STREAM_STATE_FLUSHED);
            } else if (was) {
                close_locked();
            }
        }
        if (was && tracing()) {
            const AAudioStats s = aaudio_stats();
            fprintf(stderr, "[audio] host: aaudio paused: %llu callbacks, %llu frames, %llu underruns, %llu late, %llu clock restarts, %llu without a timestamp, lead %.1f to %.1f ms; %llu frames in the %.1f s since the start\n",
                    (unsigned long long)s.callbacks, (unsigned long long)s.frames, (unsigned long long)s.underruns,
                    (unsigned long long)s.late, (unsigned long long)s.restarts, (unsigned long long)s.unstamped, s.lead_min_ns / 1e6, s.lead_max_ns / 1e6,
                    (unsigned long long)(s.frames - frames_at_start_), (monotonic() - start_ns_) / 1e9);
        }
    }

    void poke() {
        {
            std::lock_guard<std::mutex> g(lost_mu_);
            poked_ = true;
        }
        lost_cv_.notify_all();
    }

    // Under mu_, with the stream paused: the frames due by now, dropped.
    void pump() {
        const int64_t now = monotonic();
        if (!pump_from_ || now - pump_from_ - pumped_ * kSecondNs / rate_ > kSecondNs / 2) pump_from_ = now, pumped_ = 0;
        const int64_t due = (int64_t)((__int128)(now - pump_from_) * rate_ / kSecondNs);
        int16_t scratch[2 * kChunkFrames];
        while (pumped_ < due) {
            const uint32_t m = (uint32_t)std::min<int64_t>(due - pumped_, kChunkFrames);
            const int64_t at = pump_from_ + (int64_t)((__int128)pumped_ * kSecondNs / rate_);
            render_(ctx_, scratch, m, Timing{frame_, plat::ns_to_ticks((uint64_t)at), pumped_ == 0});
            frame_ += m;
            pumped_ += m;
        }
    }

    bool open_locked() {
        const char* what = "open";
        aaudio_result_t r = AAUDIO_OK;
        for (const aaudio_performance_mode_t mode : {AAUDIO_PERFORMANCE_MODE_LOW_LATENCY, AAUDIO_PERFORMANCE_MODE_NONE}) {
            AAudioStreamBuilder* b = nullptr;
            what = "open";
            if ((r = AAudio_createStreamBuilder(&b)) != AAUDIO_OK) break;
            Link* link = new Link(this, ++gen_);
            AAudioStreamBuilder_setDirection(b, AAUDIO_DIRECTION_OUTPUT);
            AAudioStreamBuilder_setFormat(b, AAUDIO_FORMAT_PCM_I16);
            AAudioStreamBuilder_setChannelCount(b, 2);
            AAudioStreamBuilder_setSampleRate(b, (int32_t)rate_);
            AAudioStreamBuilder_setSharingMode(b, AAUDIO_SHARING_MODE_SHARED);
            AAudioStreamBuilder_setPerformanceMode(b, mode);
            AAudioStreamBuilder_setUsage(b, AAUDIO_USAGE_MEDIA);
            AAudioStreamBuilder_setContentType(b, AAUDIO_CONTENT_TYPE_MUSIC);
            AAudioStreamBuilder_setDataCallback(b, &AAudioDevice::data, link);
            AAudioStreamBuilder_setErrorCallback(b, &AAudioDevice::error, link);
            AAudioStream* s = nullptr;
            r = AAudioStreamBuilder_openStream(b, &s);
            AAudioStreamBuilder_delete(b);
            if (r != AAUDIO_OK) {
                delete link;   // there is no stream to call back about
                continue;
            }
            if (AAudioStream_getFormat(s) != AAUDIO_FORMAT_PCM_I16 || AAudioStream_getChannelCount(s) != 2 ||
                AAudioStream_getSampleRate(s) != (int32_t)rate_) {
                what = "format";
                r = AAUDIO_ERROR_INVALID_FORMAT;
                link->dev = nullptr;
                AAudioStream_close(s);
                continue;
            }
            stream_ = s;
            link_ = link;
            burst_ = std::max(AAudioStream_getFramesPerBurst(s), 1);
            low_ = AAudioStream_getPerformanceMode(s) == AAUDIO_PERFORMANCE_MODE_LOW_LATENCY;
            // Two bursts, one more after each underrun. The other modes keep the buffer they come with.
            if (low_) AAudioStream_setBufferSizeInFrames(s, 2 * burst_);
            underruns_seen_ = 0;
            g_counts.opens++;
            g_counts.low_latency = low_;
            g_complained = false;
            if (tracing())
                fprintf(stderr, "[audio] host: aaudio output, %d Hz, burst %d, buffer %d of %d frames%s\n",
                        AAudioStream_getSampleRate(s), burst_, AAudioStream_getBufferSizeInFrames(s),
                        AAudioStream_getBufferCapacityInFrames(s), low_ ? ", low latency" : "");
            return true;
        }
        complain(what, r);
        return false;
    }

    void close_locked() {
        gate_.drain();
        if (!stream_) return;
        {
            std::lock_guard<std::mutex> g(aaudio::g_link_mu);
            link_->dev = nullptr;
        }
        AAudioStream_requestStop(stream_);
        AAudioStream_close(stream_);
        stream_ = nullptr;
        link_ = nullptr;
    }

    bool run_locked() {
        if (!stream_) return false;
        clock_.reset();
        paced_ = false;
        largest_ = burst_;
        start_ns_ = monotonic();
        last_ns_ = 0;
        first_lead_ = true;
        g_counts.lead_min = 0;
        g_counts.lead_max = 0;
        frames_at_start_ = g_counts.frames;
        gate_.live = true;
        const aaudio_result_t r = AAudioStream_requestStart(stream_);
        if (r == AAUDIO_OK) return true;
        gate_.drain();
        if (tracing()) complain("start", r);
        return false;
    }

    // AAudio's callback thread: no locks, no allocation.
    static aaudio_data_callback_result_t data(AAudioStream* s, void* user, void* audio, int32_t n) {
        AAudioDevice* d = static_cast<Link*>(user)->dev.load();
        if (!d) {
            memset(audio, 0, (size_t)n * 4);
            return AAUDIO_CALLBACK_RESULT_CONTINUE;
        }
        if (d->gate_.enter()) d->fill(s, static_cast<int16_t*>(audio), n);
        else memset(audio, 0, (size_t)n * 4);
        d->gate_.leave();
        return AAUDIO_CALLBACK_RESULT_CONTINUE;
    }

    // How much to take off a lead of at most `most`: nothing while it is within [0, target].
    static int64_t excess(int64_t most, int64_t target) { return most > target || most < std::min<int64_t>(0, target) ? most - target : 0; }

    void fill(AAudioStream* s, int16_t* out, int32_t n) {
        const int64_t now = monotonic();
        const int32_t buffer = AAudioStream_getBufferSizeInFrames(s);
        g_counts.callbacks++;
        g_counts.frames += (uint64_t)n;
        if (last_ns_ && now - last_ns_ > buffer * kSecondNs / rate_) g_counts.late++;
        last_ns_ = now;
        const int32_t underruns = AAudioStream_getXRunCount(s);
        if (underruns > underruns_seen_) {
            g_counts.underruns += (uint64_t)(underruns - underruns_seen_);
            underruns_seen_ = underruns;
            if (low_) AAudioStream_setBufferSizeInFrames(s, buffer + burst_);
        }

        largest_ = std::max(largest_, n);
        const int64_t target = std::min<int64_t>(kMaxLeadFrames, kReachFrames - largest_) * kSecondNs / rate_;
        const int64_t written = AAudioStream_getFramesWritten(s);   // the stream position of out[0]
        // Frame `position` plays (or played) at `at`, so out[0] plays `lead` from now.
        int64_t position = 0, at = 0;
        const bool stamped = AAudioStream_getTimestamp(s, CLOCK_MONOTONIC, &position, &at) == AAUDIO_OK && at >= start_ns_;
        if (!stamped) {
            if (!paced_ && now - start_ns_ < kNoStampNs) {
                // Not playing yet. Asking for frames now would put the clock ahead by all that fills the buffer.
                memset(out, 0, (size_t)n * 4);
                return;
            }
            // No timestamp: what the device has not taken yet plays first. That leaves out what is behind the
            // buffer, so it is later than a timestamp says.
            position = AAudioStream_getFramesRead(s);
            at = now;
            g_counts.unstamped++;
        }
        const int64_t lead = at + (written - position) * kSecondNs / rate_ - now;
        if (!paced_ || stamped != stamped_) {
            // At a start, on the safe side: as if the lead may yet grow by a whole buffer (a new stream's often
            // does), and the first window brings it up. The two sources of a lead differ by the device's latency,
            // so the offset is set again when one takes over from the other.
            excess_ = excess(lead + (paced_ ? 0 : (int64_t)buffer * kSecondNs / rate_), target);
            most_ = lead;
            window_end_ = now + kWindowNs;
            paced_ = true;
            stamped_ = stamped;
        }
        most_ = std::max(most_, lead);
        if (lead - excess_ > target) excess_ = lead - target;
        if (now >= window_end_) {   // the latency fell, or the device's crystal is fast
            excess_ = excess(most_, target);
            most_ = INT64_MIN;
            window_end_ = now + kWindowNs;
        }
        const int64_t seen = now + lead - excess_;

        const int64_t limit = now + (kReachFrames + kSlackFrames - n) * kSecondNs / rate_;   // for out[0]
        for (uint32_t done = 0; done < (uint32_t)n;) {
            const uint32_t m = std::min((uint32_t)n - done, kChunkFrames);
            const uint64_t at_ns = (uint64_t)(seen + (int64_t)done * kSecondNs / rate_);
            Clock ahead = clock_;
            Timing t = ahead.next(at_ns, 0, m);
            if (!done && (int64_t)plat::ticks_to_ns(t.time) > limit) {
                ahead = Clock(rate_);
                t = ahead.next(at_ns, 0, m);
                g_counts.restarts++;
            }
            clock_ = ahead;
            t.frame = frame_;
            frame_ += m;
            if (!done) {
                const int64_t l = (int64_t)plat::ticks_to_ns(t.time) - now;
                if (first_lead_ || l < g_counts.lead_min) g_counts.lead_min = l;
                if (first_lead_ || l > g_counts.lead_max) g_counts.lead_max = l;
                first_lead_ = false;
            }
            render_(ctx_, out + 2 * done, m, t);
            done += m;
        }
    }

    // A thread of AAudio's: the stream is gone (no more data callbacks). It must not be closed from here.
    static void error(AAudioStream*, void* user, aaudio_result_t why) {
        Link* link = static_cast<Link*>(user);
        std::lock_guard<std::mutex> g(aaudio::g_link_mu);
        AAudioDevice* d = link->dev.load();
        if (!d) return;
        if (tracing()) fprintf(stderr, "[audio] host: stream lost: %s\n", AAudio_convertResultToText(why));
        {
            std::lock_guard<std::mutex> l(d->lost_mu_);
            d->lost_gen_ = link->gen;
        }
        d->lost_cv_.notify_all();
    }

    // Closes a lost stream and, while the guest plays, opens the next one, trying again each second. While the
    // app is away it takes the guest's frames instead.
    void watch() {
        bool again = false, pumping = false;
        std::unique_lock<std::mutex> l(lost_mu_);
        for (;;) {
            const auto due = [this] { return quit_ || lost_gen_ || poked_; };
            if (pumping) lost_cv_.wait_for(l, std::chrono::milliseconds(10), due);
            else if (again) lost_cv_.wait_for(l, std::chrono::seconds(1), due);
            else lost_cv_.wait(l, due);
            if (quit_) return;
            const uint64_t gone = lost_gen_;
            lost_gen_ = 0;
            poked_ = false;
            l.unlock();
            {
                std::lock_guard<std::mutex> g(mu_);
                if (gone && link_ && link_->gen == gone) {
                    close_locked();
                    g_counts.lost++;
                }
                again = false;
                pumping = wanted_ && aaudio::g_suspended && !gate_.live;   // never beside the callback
                if (pumping) {
                    pump();
                } else {
                    pump_from_ = 0;
                    if (wanted_ && !stream_ && (!open_locked() || !run_locked())) {
                        close_locked();
                        again = true;
                    }
                }
            }
            l.lock();
        }
    }

    Render render_;
    void* ctx_;
    uint32_t rate_;

    std::mutex mu_;   // stream_, link_, wanted_: start(), stop(), apply_active() and the watcher
    AAudioStream* stream_ = nullptr;
    Link* link_ = nullptr;
    uint64_t gen_ = 0;
    bool wanted_ = false, low_ = false;
    int32_t burst_ = 1;

    std::mutex lost_mu_;
    std::condition_variable lost_cv_;
    uint64_t lost_gen_ = 0;
    bool quit_ = false, poked_ = false;
    std::thread watcher_;
    int64_t pump_from_ = 0, pumped_ = 0;   // the watcher's, under mu_

    aaudio::Gate gate_;
    // The callback thread's while the gate is open; run_locked() sets them while it is shut.
    Clock clock_;
    uint64_t frame_ = 0;   // Timing::frame, over every stream and clock
    int32_t largest_ = 0;   // the largest callback since the start
    bool paced_ = false, stamped_ = false, first_lead_ = true;
    int64_t start_ns_ = 0, last_ns_ = 0, excess_ = 0, most_ = 0, window_end_ = 0;
    uint64_t frames_at_start_ = 0;
    int32_t underruns_seen_ = 0;
};

}  // namespace

AAudioStats aaudio_stats() {
    const Counts& c = g_counts;
    return {c.callbacks.load(), c.frames.load(), c.underruns.load(), c.late.load(), c.opens.load(), c.lost.load(),
            c.restarts.load(), c.unstamped.load(), c.lead_min.load(), c.lead_max.load(), c.low_latency.load()};
}

void aaudio_apply_active() {
    std::lock_guard<std::mutex> g(g_devices_mu);
    for (AAudioDevice* d : g_devices) d->apply_active();
}

std::unique_ptr<Device> open(uint32_t rate, Render render, void* ctx) {
    if (!rate || !render) return nullptr;
    auto d = std::make_unique<AAudioDevice>(rate, render, ctx);
    if (!d->init()) return nullptr;
    return d;
}

}  // namespace audio::out

namespace audio::app {
void set_active(bool active) {
    static std::mutex mu;
    std::lock_guard<std::mutex> g(mu);
    if (aaudio::g_suspended.exchange(!active) == !active) return;
    if (getenv("IOSUSER_AUDIO_TRACE")) fprintf(stderr, "[audio] app %s the front\n", active ? "is back in" : "left");
    out::aaudio_apply_active();
    in::aaudio_apply_active();
}
}  // namespace audio::app
