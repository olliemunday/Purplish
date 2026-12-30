// The host's recording device for audio/host_in.cpp (off Apple; Apple: the AudioQueue in host_in.mm). One
// back end per build: audio/in_sdl.cpp.
#pragma once
#include <cstdint>
#include <memory>

namespace audio::in {

// Frames recorded, 16-bit mono at the rate open() was given. Runs on the device's own thread.
using Sink = void (*)(void* ctx, const int16_t* frames, uint32_t n);

class Device {
public:
    virtual ~Device() = default;   // stops: no sink call is running or will run after it
};

// Sets up the host's audio, once. host_out calls it (through host::prepare_session) before it opens the output,
// so the two never set it up at the same time.
void prepare();
// The default recording device, already recording; nullptr when there is none (it says why, once).
std::unique_ptr<Device> open(uint32_t rate, Sink sink, void* ctx);

}  // namespace audio::in
