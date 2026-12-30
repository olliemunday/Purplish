// audio/in_device.h on SDL3, which converts the default recording device to the rate asked for. Built without
// PURPLISH_SDL there is no device and the guest records silence. SDL_AUDIO_DRIVER=disk with
// SDL_AUDIO_DISK_INPUT_FILE=<raw samples> records a file (tests).
#include <cstdio>
#include <cstdlib>

#include "audio/in_device.h"

#ifdef PURPLISH_SDL
#define SDL_MAIN_HANDLED
#include <SDL3/SDL.h>
#include <SDL3/SDL_main.h>

#include <atomic>

namespace audio::in {
namespace {

void complain() {
    static std::atomic<bool> said{false};
    if (!said.exchange(true)) fprintf(stderr, "[audio] mic: no recording device: %s; the guest records silence\n", SDL_GetError());
}

// Held for the life of the process: SDL counts the output's own SDL_InitSubSystem separately.
bool sdl_ready() {
    static const bool ok = [] {
        SDL_SetMainReady();
        SDL_SetHint(SDL_HINT_NO_SIGNAL_HANDLERS, "1");
        if (SDL_InitSubSystem(SDL_INIT_AUDIO)) return true;
        complain();
        return false;
    }();
    return ok;
}

class SdlMic final : public Device {
public:
    SdlMic(Sink sink, void* ctx) : sink_(sink), ctx_(ctx) {}
    ~SdlMic() override {
        if (stream_) SDL_DestroyAudioStream(stream_);   // closes the device; waits for a running data()
    }

    bool init(uint32_t rate) {
        SDL_SetHint(SDL_HINT_AUDIO_DEVICE_SAMPLE_FRAMES, "512");   // an environment variable of this name wins
        const SDL_AudioSpec spec{SDL_AUDIO_S16, 1, (int)rate};
        // On Android this is also where SDL asks for the microphone permission; refused, the open fails.
        stream_ = SDL_OpenAudioDeviceStream(SDL_AUDIO_DEVICE_DEFAULT_RECORDING, &spec, &SdlMic::data, this);
        if (!stream_ || !SDL_ResumeAudioStreamDevice(stream_)) return false;
        if (getenv("IOSUSER_AUDIO_TRACE")) {
            SDL_AudioSpec dev{};
            int frames = 0;
            SDL_GetAudioDeviceFormat(SDL_GetAudioStreamDevice(stream_), &dev, &frames);
            fprintf(stderr, "[audio] mic: %s device format 0x%x, %d channels, %d Hz, %d frames\n",
                    SDL_GetCurrentAudioDriver(), (unsigned)dev.format, dev.channels, dev.freq, frames);
        }
        return true;
    }

private:
    // SDL's audio thread, with the stream locked: recorded data is ready.
    static void SDLCALL data(void* self, SDL_AudioStream* stream, int, int) {
        auto* d = static_cast<SdlMic*>(self);
        int16_t buf[1024];
        for (int got; (got = SDL_GetAudioStreamData(stream, buf, (int)sizeof buf)) > 1;)
            d->sink_(d->ctx_, buf, (uint32_t)got / 2);
    }

    Sink sink_;
    void* ctx_;
    SDL_AudioStream* stream_ = nullptr;
};

}  // namespace

void prepare() { sdl_ready(); }

std::unique_ptr<Device> open(uint32_t rate, Sink sink, void* ctx) {
    if (!rate || !sink || !sdl_ready()) return nullptr;
    auto d = std::make_unique<SdlMic>(sink, ctx);
    if (!d->init(rate)) {
        complain();
        return nullptr;
    }
    return d;
}

}  // namespace audio::in
#else
namespace audio::in {
void prepare() {}
std::unique_ptr<Device> open(uint32_t, Sink, void*) {
    static const bool said = fprintf(stderr, "[audio] mic: built without sound (PURPLISH_SDL=OFF); the guest records silence\n") > 0;
    (void)said;
    return nullptr;
}
}  // namespace audio::in
#endif
