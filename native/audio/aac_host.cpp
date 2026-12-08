// Host AudioToolbox side of the AMC transformer (see aac_host.h).
#include "audio/aac_host.h"

#ifdef __APPLE__
#include <AudioToolbox/AudioToolbox.h>
#include <cstdio>
#include <cstring>

namespace audio::aac {

struct Decoder {
    AudioConverterRef conv = nullptr;
    AudioStreamBasicDescription in{}, out{};
    // The packet the input proc hands out next (consumed once).
    const void* pkt = nullptr;
    uint32_t pkt_size = 0;
    AudioStreamPacketDescription desc{};
};

static AudioStreamBasicDescription asbd(const Format& f) {
    AudioStreamBasicDescription a{};
    a.mSampleRate = f.rate;
    a.mFormatID = f.id;
    a.mFormatFlags = f.flags;
    a.mBytesPerPacket = f.bytes_per_packet;
    a.mFramesPerPacket = f.frames_per_packet;
    a.mBytesPerFrame = f.bytes_per_frame;
    a.mChannelsPerFrame = f.channels;
    a.mBitsPerChannel = f.bits;
    return a;
}

static constexpr OSStatus kNoMoreInput = 'nmin';

static OSStatus input_proc(AudioConverterRef, UInt32* ioPackets, AudioBufferList* io, AudioStreamPacketDescription** descs,
                           void* user) {
    auto* d = (Decoder*)user;
    if (!d->pkt) { *ioPackets = 0; return kNoMoreInput; }
    io->mNumberBuffers = 1;
    io->mBuffers[0].mData = (void*)d->pkt;
    io->mBuffers[0].mDataByteSize = d->pkt_size;
    io->mBuffers[0].mNumberChannels = d->in.mChannelsPerFrame;
    d->desc.mStartOffset = 0;
    d->desc.mVariableFramesInPacket = 0;
    d->desc.mDataByteSize = d->pkt_size;
    if (descs) *descs = &d->desc;
    *ioPackets = 1;
    d->pkt = nullptr;
    return noErr;
}

Decoder* create(const Format& in, const Format& out, const void* cookie, size_t cookie_size) {
    auto* d = new Decoder;
    d->in = asbd(in);
    d->out = asbd(out);
    OSStatus st = AudioConverterNew(&d->in, &d->out, &d->conv);
    if (st != noErr) {
        fprintf(stderr, "[amc] AudioConverterNew('%.4s' %g Hz %u ch -> pcm) = %d\n", (const char*)&in.id, in.rate, in.channels, (int)st);
        delete d;
        return nullptr;
    }
    if (cookie && cookie_size) {
        st = AudioConverterSetProperty(d->conv, kAudioConverterDecompressionMagicCookie, (UInt32)cookie_size, cookie);
        if (st != noErr) fprintf(stderr, "[amc] magic cookie (%zu bytes) = %d\n", cookie_size, (int)st);
    }
    return d;
}

int decode(Decoder* d, const void* packet, uint32_t size, uint32_t frames_per_packet, std::vector<uint8_t>& pcm) {
    if (!d || !d->conv) return -1;
    uint32_t bpf = d->out.mBytesPerFrame ? d->out.mBytesPerFrame : 4;
    uint32_t want = frames_per_packet ? frames_per_packet : 1024;
    d->pkt = packet;
    d->pkt_size = size;
    int total = 0;
    // One packet decodes to at most frames_per_packet frames; ask for twice that so a decoder that
    // releases held-back frames late still drains.
    std::vector<uint8_t> buf((size_t)want * 2 * bpf);
    for (;;) {
        AudioBufferList bl;
        bl.mNumberBuffers = 1;
        bl.mBuffers[0].mNumberChannels = d->out.mChannelsPerFrame;
        bl.mBuffers[0].mDataByteSize = (UInt32)buf.size();
        bl.mBuffers[0].mData = buf.data();
        UInt32 frames = (UInt32)(buf.size() / bpf);
        OSStatus st = AudioConverterFillComplexBuffer(d->conv, input_proc, d, &frames, &bl, nullptr);
        if (frames) {
            pcm.insert(pcm.end(), buf.data(), buf.data() + (size_t)frames * bpf);
            total += (int)frames;
        }
        if (st == kNoMoreInput || frames == 0) break;
        if (st != noErr) {
            fprintf(stderr, "[amc] decode (%u bytes) = %d\n", size, (int)st);
            d->pkt = nullptr;
            return total ? total : -1;
        }
    }
    d->pkt = nullptr;
    return total;
}

void reset(Decoder* d) {
    if (d && d->conv) AudioConverterReset(d->conv);
}

void destroy(Decoder* d) {
    if (!d) return;
    if (d->conv) AudioConverterDispose(d->conv);
    delete d;
}

}  // namespace audio::aac

#else  // no AudioToolbox (web): no hardware decoder

namespace audio::aac {
Decoder* create(const Format&, const Format&, const void*, size_t) { return nullptr; }
int decode(Decoder*, const void*, uint32_t, uint32_t, std::vector<uint8_t>&) { return -1; }
void reset(Decoder*) {}
void destroy(Decoder*) {}
}  // namespace audio::aac

#endif
