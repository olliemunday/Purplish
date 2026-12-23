// A host sound output device, the thin half of audio/host_out: AudioUnit (out_coreaudio.cpp) on Apple, SDL3
// (out_sdl.cpp) on Linux, AAudio on Android. Interleaved 16-bit stereo. One back end is linked in and defines
// open().
//
// The guest's ring is read by time, so every buffer comes with the host time it is due at. That time has to
// run smoothly: the next buffer's time is this one's plus frames/rate, give or take a slow correction, so a
// reader placing frames by time neither skips nor repeats them. A device with timestamps passes them on; one
// without runs them through Clock below.
#pragma once
#include <algorithm>
#include <cstdint>
#include <memory>

#include "plat/clock.h"

namespace audio::out {

// For back ends that make up their own times (Clock): the most frames one render call asks for, and the most
// a buffer's due time may lie ahead of the call that asks for it. Both matter to a reader of a ring that is
// written only a little ahead of the clock: host_out reads 2048 frames behind, so lead + frames pulled at once
// must stay well under that.
constexpr uint32_t kChunkFrames = 512;
constexpr uint32_t kMaxLeadFrames = 512;

struct Timing {
    uint64_t frame;   // stream position of out[0]: frames asked for since open(); no gaps, never back
    uint64_t time;    // plat::ticks() (mach_absolute_time units) when out[0] is due; 0 = the device gave none
    bool resync;      // `time` does not follow on: first buffer, first after start(), or after a stall
};

// Fill `frames` stereo frames. Runs on the device's audio thread; must not block or call the Device.
using Render = void (*)(void* ctx, int16_t* out, uint32_t frames, const Timing& t);

class Device {
public:
    virtual ~Device() = default;   // closes; no render call runs after it returns
    // Both from any thread, one at a time.
    virtual bool start() = 0;      // false (with a message the first time): not playing
    virtual bool stop() = 0;       // pause; no render call runs after it returns. False: still playing.
};

// Opened paused. nullptr (with a message) when there is no output. A back end keeps itself playing across
// route changes (headphones, Bluetooth).
std::unique_ptr<Device> open(uint32_t rate, Render render, void* ctx);

#if defined(PURPLISH_SDL) && !defined(__APPLE__)
// SDL reports a lost device, and moves the stream to another, from its event queue on the thread that set the
// queue up. A host with a window pumps it as it runs; one without calls these on its main thread.
void events_init();   // before anything else can open a device
void events_poll();   // about once a second; nothing while no device is open
#endif

// Turns the jittery times a device asks for data at into the smooth times its frames are due. Not thread safe.
class Clock {
public:
    static constexpr int64_t kStallNs = 100000000;   // further off than this: jump, do not creep
    static constexpr int64_t kDeadNs = 3000000;      // smoothed error left alone
    explicit Clock(uint32_t rate) : rate_(rate) {}

    // The next buffer does not follow the last one (pause, new route). The frame count carries on.
    void reset() { primed_ = false; }

    // `frames` are asked for at monotonic time now_ns and should be due about lead_ns later.
    Timing next(uint64_t now_ns, uint64_t lead_ns, uint32_t frames) {
        const int64_t seen = (int64_t)(now_ns + lead_ns);
        bool resync = false;
        if (!primed_) {
            anchor_ns_ = std::max(seen, end_ns_);   // end_ns_: never back
            anchor_frame_ = frame_;
            error_ns_ = 0;
            primed_ = resync = true;
        }
        const int64_t due = anchor_ns_ + span(frame_ - anchor_frame_);
        const int64_t off = seen - due;
        int64_t shift = 0;
        if (off > kStallNs) {   // the device stopped asking (underrun, suspend): that time is gone
            shift = off;
            error_ns_ = 0;
            resync = true;
        } else if (off < -kStallNs) {   // it took far more than real time: half speed until time catches up
            shift = -span(last_frames_) / 2;
            error_ns_ = 0;
        } else if (!resync) {
            error_ns_ += (off - error_ns_) / 32;
            if (error_ns_ > kDeadNs || error_ns_ < -kDeadNs) {
                const int64_t most = span(last_frames_) / 64;   // 1.5 %: faster than any crystal drifts
                shift = std::clamp(error_ns_ / 64, -most, most);
                error_ns_ -= shift;
            }
        }
        anchor_ns_ += shift;
        const int64_t t = due + shift;
        const Timing out{frame_, plat::ns_to_ticks((uint64_t)t), resync};
        frame_ += frames;
        last_frames_ = frames;
        end_ns_ = t + span(frames);
        return out;
    }

private:
    int64_t span(uint64_t frames) const { return (int64_t)((__uint128_t)frames * 1000000000u / rate_); }

    uint32_t rate_;
    bool primed_ = false;
    int64_t anchor_ns_ = 0, end_ns_ = 0, error_ns_ = 0;
    uint64_t anchor_frame_ = 0, frame_ = 0;
    uint32_t last_frames_ = 0;
};

}  // namespace audio::out
