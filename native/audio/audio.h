// Audio (audio/): the iOS 6 IOAudio2 codec that mediaserverd's VirtualAudio HAL plug-in waits for
// (IOServiceFirstPublish on IOAudio2Device), with host playback (host_out.cpp). Protocol notes in
// audio.cpp. Gated by Os::audio_v6. Env: IOSUSER_AUDIO_HOST=0 = no host sound,
// IOSUSER_AUDIO_TRACE = log I/O.
#pragma once

namespace audio {

// Registers the IOAudio2Device service and its user client. Call before the registry loads.
void register_ios6();

}  // namespace audio
