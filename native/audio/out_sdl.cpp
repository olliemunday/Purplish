// audio/out_device.h on SDL3. SDL has no device timestamps, so the due time of a buffer is when SDL asked for
// it plus one device buffer, smoothed by out::Clock. Built without PURPLISH_SDL there is no output (silent).
#include <cstdio>
#include <cstdlib>

#include "audio/out_device.h"

#ifdef PURPLISH_SDL
#define SDL_MAIN_HANDLED   // the program keeps its own main(); we only need SDL_SetMainReady()
#include <SDL3/SDL.h>
#include <SDL3/SDL_main.h>

#include <atomic>
#include <mutex>

namespace audio::out {
namespace {

// SDL_InitSubSystem is not thread safe and host_out opens from guest threads. A host with a window creates it
// first (on the main thread), which main.cpp does.
std::mutex g_init_mu;
// host_out tries again at every sound until a device opens: say what is wrong once, not every time.
std::atomic<bool> g_complained{false};

class SdlDevice final : public Device {
public:
    SdlDevice(uint32_t rate, Render render, void* ctx) : render_(render), ctx_(ctx), rate_(rate), clock_(rate) {}
    ~SdlDevice() override {
        if (stream_) SDL_DestroyAudioStream(stream_);   // closes the device with it
        if (inited_) {
            std::lock_guard<std::mutex> g(g_init_mu);
            SDL_QuitSubSystem(SDL_INIT_AUDIO);
        }
    }

    bool init() {
        std::lock_guard<std::mutex> g(g_init_mu);
        SDL_SetMainReady();
        SDL_SetHint(SDL_HINT_NO_SIGNAL_HANDLERS, "1");
        SDL_SetHint(SDL_HINT_AUDIO_DEVICE_SAMPLE_FRAMES, "512");   // an environment variable of this name wins
        if (!SDL_InitSubSystem(SDL_INIT_AUDIO)) return complain();
        inited_ = true;
        const SDL_AudioSpec spec{SDL_AUDIO_S16, 2, (int)rate_};
        stream_ = SDL_OpenAudioDeviceStream(SDL_AUDIO_DEVICE_DEFAULT_PLAYBACK, &spec, &SdlDevice::pull, this);
        if (!stream_) return complain();
        SDL_AudioSpec dev{};
        int frames = 0;
        uint64_t lead = kMaxLeadFrames;
        if (SDL_GetAudioDeviceFormat(SDL_GetAudioStreamDevice(stream_), &dev, &frames) && frames > 0 && dev.freq > 0)
            lead = std::min<uint64_t>(lead, (uint64_t)frames * rate_ / dev.freq);
        lead_ns_ = lead * 1000000000u / rate_;
        g_complained = false;
        if (getenv("IOSUSER_AUDIO_TRACE"))
            fprintf(stderr, "[audio] host: %s output, %d frames a buffer at %d Hz\n", SDL_GetCurrentAudioDriver(), frames, dev.freq);
        return true;
    }

    bool start() override {
        if (running_) return true;
        SDL_LockAudioStream(stream_);
        clock_.reset();
        SDL_UnlockAudioStream(stream_);
        running_ = SDL_ResumeAudioStreamDevice(stream_);
        return running_ || complain();
    }
    bool stop() override {
        if (!SDL_PauseAudioStreamDevice(stream_)) return false;   // takes the device lock: no pull runs after it
        SDL_ClearAudioStream(stream_);                           // nothing stale at the next start
        running_ = false;
        return true;
    }

private:
    static bool complain() {
        if (!g_complained.exchange(true) || getenv("IOSUSER_AUDIO_TRACE"))
            fprintf(stderr, "[audio] host: no sound output: %s\n", SDL_GetError());
        return false;
    }
    // SDL's audio thread, with the stream locked: `need` bytes are wanted now.
    static void SDLCALL pull(void* self, SDL_AudioStream* stream, int need, int) {
        auto* d = static_cast<SdlDevice*>(self);
        const uint64_t now = plat::monotonic_ns();
        int16_t buf[2 * kChunkFrames];
        uint64_t done = 0;
        for (uint32_t left = need > 0 ? (uint32_t)(need + 3) / 4 : 0; left;) {
            const uint32_t n = std::min(left, kChunkFrames);
            const Timing t = d->clock_.next(now, d->lead_ns_ + done * 1000000000u / d->rate_, n);
            d->render_(d->ctx_, buf, n, t);
            SDL_PutAudioStreamData(stream, buf, (int)(n * 4));
            left -= n, done += n;
        }
    }

    Render render_;
    void* ctx_;
    uint32_t rate_;
    Clock clock_;              // the stream lock
    uint64_t lead_ns_ = 0;
    SDL_AudioStream* stream_ = nullptr;
    bool inited_ = false, running_ = false;   // start()/stop(): the owner serialises them
};

}  // namespace

std::unique_ptr<Device> open(uint32_t rate, Render render, void* ctx) {
    if (!rate || !render) return nullptr;
    auto d = std::make_unique<SdlDevice>(rate, render, ctx);
    if (!d->init()) return nullptr;
    return d;
}

void events_init() {
    std::lock_guard<std::mutex> g(g_init_mu);
    SDL_SetMainReady();
    SDL_SetHint(SDL_HINT_NO_SIGNAL_HANDLERS, "1");   // Ctrl+C keeps ending the emulator
    if (!SDL_InitSubSystem(SDL_INIT_EVENTS)) fprintf(stderr, "[audio] host: no event queue: %s\n", SDL_GetError());
}

void events_poll() {
    std::lock_guard<std::mutex> g(g_init_mu);
    if (!SDL_WasInit(SDL_INIT_AUDIO)) return;
    static const bool trace = getenv("IOSUSER_AUDIO_TRACE") != nullptr;
    for (SDL_Event e; SDL_PollEvent(&e);)
        if (trace && (e.type == SDL_EVENT_AUDIO_DEVICE_ADDED || e.type == SDL_EVENT_AUDIO_DEVICE_REMOVED))
            fprintf(stderr, "[audio] host: sound device %u %s\n", (unsigned)e.adevice.which,
                    e.type == SDL_EVENT_AUDIO_DEVICE_ADDED ? "added" : "removed");
}

}  // namespace audio::out
#else
namespace audio::out {
std::unique_ptr<Device> open(uint32_t, Render, void*) {
    static const bool said = fprintf(stderr, "[audio] host: built without sound (PURPLISH_SDL=OFF)\n") > 0;
    (void)said;
    return nullptr;
}
}  // namespace audio::out
#endif
