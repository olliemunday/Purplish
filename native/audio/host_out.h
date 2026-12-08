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

// Host microphone (audio/host_in.mm): write the default input device, mono at `rate`, into `ring`
// (interleaved 16-bit stereo, both channels the same) just ahead of the guest clock (same t0 /
// ticks_per_frame as start()), for the HAL to read as codec input. On iOS this switches the app's
// audio session to PlayAndRecord until capture_stop().
void capture_start(int16_t* ring, uint32_t ring_frames, uint32_t rate, uint64_t t0, double ticks_per_frame);
void capture_stop();
// A capture_start() is still being carried out (it runs on its own queue): starting the input reconfigures the
// host audio session, so output that starts meanwhile can lose its first sound.
bool capture_starting();
// iOS: the audio session in PlayAndRecord, set before the output unit opens and kept, so a later microphone start
// never reroutes running output (that lost Siri's listening chime). No-op elsewhere.
void prepare_session();
// The guest mic path the codec's input DataSource selects: true for the bottom mic alone ('imic', which the guest
// lifts by +20 dB, so the host feed is trimmed by that much), false for Siri's smic + fmic pair (no lift).
void capture_set_boosted_path(bool boosted);

}  // namespace audio::host
