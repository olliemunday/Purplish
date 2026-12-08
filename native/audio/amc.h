// AppleAMCDriver: the iPhone OS 2.x / 3.x hardware audio decoder (IOAudio2Transformer) that movie
// playback needs for AAC. Decodes on the host. Protocol notes in amc.cpp.
#pragma once

namespace audio {

// Registers the transformer, its two streams and their user clients. Call before the registry loads.
void register_amc();

}  // namespace audio
