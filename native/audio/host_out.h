// Host playback of the guest codec's output ring (audio/host_out.cpp). Kept apart from audio.cpp
// so the macOS AudioToolbox / mach headers never meet the kern:: headers.
#pragma once
#include <cstdint>

namespace audio::host {

// Start playing `ring` (interleaved 16-bit stereo, `ring_frames` frames, written by the guest HAL
// at sample position (t - t0) / ticks_per_frame for host Mach time t) through the default output
// device at `rate`. Each frame is played `delay_frames` behind the clock (the HAL writes a little
// ahead of it) and zeroed after it is read, like a codec's erase head. The host output unit opens
// on the first start and stays open; stop() only silences it.
void start(int16_t* ring, uint32_t ring_frames, uint32_t rate, uint64_t t0, double ticks_per_frame, uint32_t delay_frames);
void open(uint32_t rate);   // open the output early (silent), so the first sound is not lost
void stop();
void set_gain(float g);   // linear, 0 = silent

}  // namespace audio::host
