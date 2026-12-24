// audio/in_device.h on AAudio: the default recording device, 16-bit mono at the rate asked for, with the
// voice-recognition preset (no gain control or noise suppression to speak of).
//
// Without the RECORD_AUDIO permission the open fails. The app only asks for it once the guest records
// (purplish_app::set_wanted), so the device stays, silent, and tries again each second: the recording that made the app
// ask gets sound as soon as the permission is granted. The same thread replaces a stream that is taken away, and
// gives the guest silence at the same rate while the app is not in front, when the microphone is closed.
#include <algorithm>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <vector>

#include "audio/aaudio_stream.h"
#include "audio/in_device.h"
#include "plat/clock.h"

// plat/android/app.cpp; weak, so that the test can do without the app.
namespace purplish_app {
__attribute__((weak)) void set_wanted(int bit, bool on);
}

namespace audio::in {
namespace {

std::atomic<int> g_devices{0};

bool tracing() {
    static const bool on = getenv("IOSUSER_AUDIO_TRACE") != nullptr;
    return on;
}
std::atomic<bool> g_complained{false};

void tell_app() {
    if (purplish_app::set_wanted) purplish_app::set_wanted(4, g_devices > 0);   // bit 4: the microphone
}

class AAudioMic;
std::mutex g_mics_mu;
std::vector<AAudioMic*> g_mics;   // the open ones, for aaudio_apply_active()

class AAudioMic final : public Device {
public:
    AAudioMic(uint32_t rate, Sink sink, void* ctx) : rate_(rate), sink_(sink), ctx_(ctx) {
        g_devices++;
        tell_app();
        {
            std::lock_guard<std::mutex> g(stream_mu_);
            if (!aaudio::g_suspended) open_stream();
        }
        watcher_ = std::thread([this] { watch(); });
        std::lock_guard<std::mutex> g(g_mics_mu);
        g_mics.push_back(this);
    }
    ~AAudioMic() override {
        {
            std::lock_guard<std::mutex> g(g_mics_mu);
            std::erase(g_mics, this);
        }
        {
            std::lock_guard<std::mutex> g(mu_);
            quit_ = true;
        }
        cv_.notify_all();
        watcher_.join();
        close_stream();
        g_devices--;
        tell_app();
    }

    // The app left the front (close the microphone before returning) or is back (the watcher opens it).
    void apply_active() {
        if (aaudio::g_suspended) {
            std::lock_guard<std::mutex> g(stream_mu_);
            close_stream();
        }
        {
            std::lock_guard<std::mutex> g(mu_);
            poked_ = true;
        }
        cv_.notify_all();
    }

private:
    using Link = aaudio::Link<AAudioMic>;

    // Under stream_mu_ (the destructor, after the watcher, needs none).
    void open_stream() {
        const char* what = "open";
        aaudio_result_t r = AAUDIO_OK;
        for (const aaudio_performance_mode_t mode : {AAUDIO_PERFORMANCE_MODE_LOW_LATENCY, AAUDIO_PERFORMANCE_MODE_NONE}) {
            AAudioStreamBuilder* b = nullptr;
            what = "open";
            if ((r = AAudio_createStreamBuilder(&b)) != AAUDIO_OK) break;
            Link* link = new Link(this, ++gen_);
            AAudioStreamBuilder_setDirection(b, AAUDIO_DIRECTION_INPUT);
            AAudioStreamBuilder_setFormat(b, AAUDIO_FORMAT_PCM_I16);
            AAudioStreamBuilder_setChannelCount(b, 1);
            AAudioStreamBuilder_setSampleRate(b, (int32_t)rate_);
            AAudioStreamBuilder_setSharingMode(b, AAUDIO_SHARING_MODE_SHARED);
            AAudioStreamBuilder_setPerformanceMode(b, mode);
            AAudioStreamBuilder_setInputPreset(b, AAUDIO_INPUT_PRESET_VOICE_RECOGNITION);
            AAudioStreamBuilder_setDataCallback(b, &AAudioMic::data, link);
            AAudioStreamBuilder_setErrorCallback(b, &AAudioMic::error, link);
            AAudioStream* s = nullptr;
            r = AAudioStreamBuilder_openStream(b, &s);
            AAudioStreamBuilder_delete(b);
            if (r != AAUDIO_OK) {
                delete link;   // there is no stream to call back about
                continue;
            }
            if (AAudioStream_getFormat(s) != AAUDIO_FORMAT_PCM_I16 || AAudioStream_getChannelCount(s) != 1 ||
                AAudioStream_getSampleRate(s) != (int32_t)rate_) {
                what = "format";
                r = AAUDIO_ERROR_INVALID_FORMAT;
                link->dev = nullptr;
                AAudioStream_close(s);
                continue;
            }
            stream_ = s;
            link_ = link;
            gate_.live = true;
            if ((r = AAudioStream_requestStart(s)) != AAUDIO_OK) {
                what = "start";
                close_stream();
                continue;
            }
            if (tracing())
                fprintf(stderr, "[audio] mic: aaudio input, %d Hz, burst %d frames%s\n", AAudioStream_getSampleRate(s),
                        AAudioStream_getFramesPerBurst(s),
                        AAudioStream_getPerformanceMode(s) == AAUDIO_PERFORMANCE_MODE_LOW_LATENCY ? ", low latency" : "");
            g_complained = false;
            return;
        }
        if (!g_complained.exchange(true))
            fprintf(stderr, "[audio] mic: no recording (%s: %s; is RECORD_AUDIO granted?): the guest records silence\n", what,
                    AAudio_convertResultToText(r));
    }

    void close_stream() {
        gate_.drain();
        if (!stream_) return;
        {
            std::lock_guard<std::mutex> g(aaudio::g_link_mu);
            link_->dev = nullptr;
        }
        if (AAudioStream_requestStop(stream_) == AAUDIO_OK) aaudio::wait_for(stream_, AAUDIO_STREAM_STATE_STOPPED);
        AAudioStream_close(stream_);
        stream_ = nullptr;
        link_ = nullptr;
    }

    static aaudio_data_callback_result_t data(AAudioStream*, void* user, void* audio, int32_t n) {
        AAudioMic* d = static_cast<Link*>(user)->dev.load();
        if (!d) return AAUDIO_CALLBACK_RESULT_CONTINUE;
        if (d->gate_.enter()) d->sink_(d->ctx_, static_cast<const int16_t*>(audio), (uint32_t)n);
        d->gate_.leave();
        return AAUDIO_CALLBACK_RESULT_CONTINUE;
    }

    static void error(AAudioStream*, void* user, aaudio_result_t why) {
        Link* link = static_cast<Link*>(user);
        std::lock_guard<std::mutex> g(aaudio::g_link_mu);
        AAudioMic* d = link->dev.load();
        if (!d) return;
        if (tracing()) fprintf(stderr, "[audio] mic: stream lost: %s\n", AAudio_convertResultToText(why));
        {
            std::lock_guard<std::mutex> l(d->mu_);
            d->lost_gen_ = link->gen;
        }
        d->cv_.notify_all();
    }

    // Under stream_mu_, with no stream: the silent frames due by now.
    void silence() {
        const int64_t now = (int64_t)plat::monotonic_ns();
        if (!quiet_from_ || now - quiet_from_ - quiet_ * 1000000000 / rate_ > 500000000) quiet_from_ = now, quiet_ = 0;
        const int64_t due = (int64_t)((__int128)(now - quiet_from_) * rate_ / 1000000000);
        static const int16_t zeros[512] = {};
        while (quiet_ < due) {
            const uint32_t m = (uint32_t)std::min<int64_t>(due - quiet_, 512);
            sink_(ctx_, zeros, m);
            quiet_ += m;
        }
    }

    void watch() {
        bool away = aaudio::g_suspended, open = false;   // opened while away: silence from the start
        std::unique_lock<std::mutex> l(mu_);
        while (!quit_) {
            const auto due = [this] { return quit_ || lost_gen_ || poked_; };
            if (away) cv_.wait_for(l, std::chrono::milliseconds(10), due);
            else if (open) cv_.wait(l, due);
            else cv_.wait_for(l, std::chrono::seconds(1), due);
            if (quit_) break;
            const uint64_t gone = lost_gen_;
            lost_gen_ = 0;
            poked_ = false;
            l.unlock();
            {
                std::lock_guard<std::mutex> g(stream_mu_);
                if (gone && link_ && link_->gen == gone) close_stream();
                away = aaudio::g_suspended;
                if (away) {
                    close_stream();   // it may not have been yet, and the sink has one caller at a time
                    silence();
                } else {
                    quiet_from_ = 0;
                    if (!stream_) open_stream();
                }
                open = stream_ != nullptr;
            }
            l.lock();
        }
    }

    const uint32_t rate_;
    const Sink sink_;
    void* const ctx_;

    std::mutex stream_mu_;   // stream_, link_
    AAudioStream* stream_ = nullptr;
    Link* link_ = nullptr;
    uint64_t gen_ = 0;
    aaudio::Gate gate_;
    int64_t quiet_from_ = 0, quiet_ = 0;   // the watcher's

    std::mutex mu_;   // lost_gen_, quit_, poked_
    std::condition_variable cv_;
    uint64_t lost_gen_ = 0;
    bool quit_ = false, poked_ = false;
    std::thread watcher_;
};

}  // namespace

void aaudio_apply_active() {
    std::lock_guard<std::mutex> g(g_mics_mu);
    for (AAudioMic* m : g_mics) m->apply_active();
}

void prepare() {}

std::unique_ptr<Device> open(uint32_t rate, Sink sink, void* ctx) {
    if (!rate || !sink) return nullptr;
    return std::make_unique<AAudioMic>(rate, sink, ctx);
}

}  // namespace audio::in
