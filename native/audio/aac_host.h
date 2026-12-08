// Host decoder for the AMC transformer (audio/amc.cpp): one compressed packet in, PCM out, through
// AudioToolbox. Kept apart from amc.cpp so the AudioToolbox headers never meet the kern:: headers.
#pragma once
#include <cstddef>
#include <cstdint>
#include <vector>

namespace audio::aac {

// AudioStreamBasicDescription fields, as the guest's IOAudio2 format dictionaries carry them.
struct Format {
    double rate = 0;
    uint32_t id = 0, flags = 0, bytes_per_packet = 0, frames_per_packet = 0, bytes_per_frame = 0, channels = 0, bits = 0;
};

struct Decoder;

// in: the compressed format (e.g. 'aac '), out: linear PCM. cookie: the magic cookie (esds), may be empty.
// Null when the host has no decoder for it.
Decoder* create(const Format& in, const Format& out, const void* cookie, size_t cookie_size);
// Decodes one packet; appends the PCM to `pcm`. Returns the frames produced (the decoder may hold
// some back at the start), or -1 on a decode error.
int decode(Decoder* d, const void* packet, uint32_t size, uint32_t frames_per_packet, std::vector<uint8_t>& pcm);
void reset(Decoder* d);
void destroy(Decoder* d);

}  // namespace audio::aac
