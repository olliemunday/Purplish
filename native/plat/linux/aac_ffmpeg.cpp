// audio/aac_host.h on FFmpeg's libavcodec, for hosts without AudioToolbox. The guest counts samples, so
// this gives what AudioToolbox gives (measured on macOS with plat/tests/aac_test):
//   - AAC-LC: 1024 frames for every packet from the first; the encoder's priming is not trimmed.
//   - 'aac ' on an HE-AAC stream plays the AAC core only, at the core's rate and channel count.
//   - 'aach' adds SBR, 'aacp' SBR and parametric stereo. SBR streams start 962 frames short.
//   - channels come in the bitstream's order: centre first, LFE last (not libavcodec's order).
//   - mono to stereo copies the channel; stereo to mono is 0.7071 (L + R); 5.1 to stereo is
//     L + 0.7071 (C + Ls), likewise right, without the LFE. 3.0 and 5.0 to stereo keep L and R
//     only; 4.0 keeps the first two channels, C and L.
//   - a core stream asked for at twice its rate is interpolated and starts 32 frames short.
#include "audio/aac_host.h"

#if defined(__ANDROID__) && !__has_include(<libavcodec/avcodec.h>)
// The NDK compile check runs without FFmpeg.
#include <cstdio>
#include <mutex>
namespace audio::aac {
Decoder* create(const Format&, const Format&, const void*, size_t) {
    static std::once_flag said;
    std::call_once(said, [] { fprintf(stderr, "[android] stub: built without FFmpeg: no AAC decoding\n"); });
    return nullptr;
}
int decode(Decoder*, const void*, uint32_t, uint32_t, std::vector<uint8_t>&) { return -1; }
void reset(Decoder*) {}
void destroy(Decoder*) {}
}
#else

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavutil/channel_layout.h>
#include <libavutil/log.h>
#include <libavutil/mem.h>
}

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <memory>
#include <mutex>

namespace audio::aac {
namespace {

constexpr uint32_t fourcc(char a, char b, char c, char d) {
    return (uint32_t)(uint8_t)a << 24 | (uint32_t)(uint8_t)b << 16 | (uint32_t)(uint8_t)c << 8 | (uint8_t)d;
}
constexpr uint32_t kAac = fourcc('a', 'a', 'c', ' '), kAacHe = fourcc('a', 'a', 'c', 'h'), kAacHeV2 = fourcc('a', 'a', 'c', 'p');
constexpr uint32_t kLpcm = fourcc('l', 'p', 'c', 'm');
constexpr uint32_t kFloat = 1, kBigEndian = 2, kSigned = 4, kNonInterleaved = 32;
constexpr int kMaxChannels = 8;
constexpr int kSbrShort = 962;       // frames missing from the start of an SBR stream
constexpr float kHalfPower = 0.70710678f;
constexpr uint32_t kRates[] = {96000, 88200, 64000, 48000, 44100, 32000, 24000, 22050, 16000, 12000, 11025, 8000, 7350};

bool log_allowed() {
    static std::atomic<int> n{0};
    return n.load(std::memory_order_relaxed) < 32 && n.fetch_add(1) < 32;
}

// mix[o][i]: how much of libavcodec's channel i goes into channel o of the guest's. False when this
// pair of layouts has no rule.
bool build_mix(const AVChannelLayout& layout, int want, float (&mix)[kMaxChannels][kMaxChannels]) {
    const int have = layout.nb_channels;
    memset(mix, 0, sizeof mix);
    if (have < 1 || have > kMaxChannels) return false;
    if (have == 1 && want == 2) { mix[0][0] = mix[1][0] = 1; return true; }
    if (have == 2 && want == 1) { mix[0][0] = mix[0][1] = kHalfPower; return true; }
    if (have == want && have <= 2) {
        for (int i = 0; i < have; i++) mix[i][i] = 1;
        return true;
    }
    if (have == want) {
        static const AVChannel order[] = {AV_CHAN_FRONT_CENTER,          AV_CHAN_FRONT_LEFT,
                                          AV_CHAN_FRONT_RIGHT,           AV_CHAN_FRONT_LEFT_OF_CENTER,
                                          AV_CHAN_FRONT_RIGHT_OF_CENTER, AV_CHAN_SIDE_LEFT,
                                          AV_CHAN_SIDE_RIGHT,            AV_CHAN_BACK_LEFT,
                                          AV_CHAN_BACK_RIGHT,            AV_CHAN_BACK_CENTER,
                                          AV_CHAN_LOW_FREQUENCY};
        int o = 0;
        for (AVChannel ch : order) {
            int i = av_channel_layout_index_from_channel(&layout, ch);
            if (i >= 0 && i < have && o < want) mix[o++][i] = 1;
        }
        return o == want;
    }
    if (want != 2 || have < 3 || have > 6) return false;
    if (have < 6) {
        const int left = av_channel_layout_index_from_channel(&layout, have == 4 ? AV_CHAN_FRONT_CENTER : AV_CHAN_FRONT_LEFT);
        const int right = av_channel_layout_index_from_channel(&layout, have == 4 ? AV_CHAN_FRONT_LEFT : AV_CHAN_FRONT_RIGHT);
        if (left < 0 || right < 0) return false;
        mix[0][left] = mix[1][right] = 1;
        return true;
    }
    for (int i = 0; i < have; i++) {
        switch (av_channel_layout_channel_from_index(&layout, (unsigned)i)) {
        case AV_CHAN_FRONT_LEFT: mix[0][i] = 1; break;
        case AV_CHAN_FRONT_RIGHT: mix[1][i] = 1; break;
        case AV_CHAN_FRONT_CENTER: mix[0][i] = mix[1][i] = kHalfPower; break;
        case AV_CHAN_SIDE_LEFT: case AV_CHAN_BACK_LEFT: mix[0][i] = kHalfPower; break;
        case AV_CHAN_SIDE_RIGHT: case AV_CHAN_BACK_RIGHT: mix[1][i] = kHalfPower; break;
        case AV_CHAN_LOW_FREQUENCY: break;
        default: return false;
        }
    }
    return true;
}

// Twice the rate: every input sample, and between two of them a windowed sinc over kTaps on each side.
// Output lags input by kTaps frames, so the first block is that much (twice over) short.
struct Doubler {
    static constexpr int kTaps = 16;
    float tap[kTaps];
    std::vector<float> held;   // interleaved: kTaps - 1 frames of history, then what is not yet out
    int channels = 0;

    void start(int n) {
        channels = n;
        held.assign((size_t)(kTaps - 1) * n, 0.0f);
        float sum = 0;
        for (int k = 0; k < kTaps; k++) {
            const float x = 3.14159265f * (k + 0.5f);
            tap[k] = std::sin(x) / x * (0.54f + 0.46f * std::cos(x / kTaps));
            sum += 2 * tap[k];
        }
        for (float& t : tap) t /= sum;
    }

    void run(std::vector<float>& samples) {
        held.insert(held.end(), samples.begin(), samples.end());
        samples.clear();
        const size_t total = held.size() / channels;
        size_t n = kTaps - 1;
        for (; n + kTaps < total; n++) {
            for (int c = 0; c < channels; c++) samples.push_back(held[n * channels + c]);
            for (int c = 0; c < channels; c++) {
                float v = 0;
                for (int k = 0; k < kTaps; k++) v += tap[k] * (held[(n - k) * channels + c] + held[(n + 1 + k) * channels + c]);
                samples.push_back(v);
            }
        }
        held.erase(held.begin(), held.begin() + (long)((n - (kTaps - 1)) * channels));
    }
};

// The AudioSpecificConfig inside a magic cookie: an ES_Descriptor (what Apple's file parsers hand out),
// an esds box or its payload, or the AudioSpecificConfig itself.
std::vector<uint8_t> find_asc(const uint8_t* p, size_t n) {
    if (n >= 8 && !memcmp(p + 4, "esds", 4)) { p += 8; n -= 8; }
    if (n >= 5 && !p[0] && !p[1] && !p[2] && !p[3] && p[4] == 3) { p += 4; n -= 4; }
    if (!n) return {};
    if (p[0] != 3) return std::vector<uint8_t>(p, p + n);
    size_t at = 0;
    auto descriptor = [&](uint8_t tag, size_t* len) {
        if (at >= n || p[at++] != tag) return false;
        size_t v = 0;
        for (int i = 0; i < 4 && at < n; i++) {
            uint8_t b = p[at++];
            v = v << 7 | (b & 0x7f);
            if (!(b & 0x80)) break;
        }
        *len = v;
        return true;
    };
    size_t len;
    if (!descriptor(3, &len) || n - at < 3) return {};
    uint8_t flags = p[at + 2];
    at += 3;
    if (flags & 0x80) at += 2;                          // depends on another stream
    if (flags & 0x40) at += at < n ? 1 + p[at] : 1;     // URL
    if (flags & 0x20) at += 2;                          // clock stream
    if (!descriptor(4, &len) || at > n || n - at < 13) return {};
    at += 13;
    if (!descriptor(5, &len) || at > n || len > n - at) return {};
    return std::vector<uint8_t>(p + at, p + at + len);
}

struct Config {
    uint32_t object = 2, rate = 0, channel_config = 2;
    uint32_t frame_length_flag = 0, core_coder = 0, core_delay = 0;
};

struct BitReader {
    const std::vector<uint8_t>& v;
    size_t pos = 0;
    bool bad = false;
    uint32_t get(int bits) {
        uint32_t r = 0;
        while (bits--) {
            if (pos >= v.size() * 8) { bad = true; return 0; }
            r = r << 1 | ((v[pos >> 3] >> (7 - (pos & 7))) & 1);
            pos++;
        }
        return r;
    }
};

struct BitWriter {
    std::vector<uint8_t> v;
    size_t pos = 0;
    void put(uint32_t value, int bits) {
        while (bits--) {
            if (!(pos & 7)) v.push_back(0);
            v.back() |= (uint8_t)(((value >> bits) & 1) << (7 - (pos & 7)));
            pos++;
        }
    }
    void rate(uint32_t hz) {
        for (uint32_t i = 0; i < 13; i++)
            if (kRates[i] == hz) { put(i, 4); return; }
        put(15, 4);
        put(hz, 24);
    }
};

bool parse_asc(const std::vector<uint8_t>& asc, Config* c) {
    BitReader b{asc};
    auto object = [&] { uint32_t t = b.get(5); return t == 31 ? 32 + b.get(6) : t; };
    auto rate = [&] {
        uint32_t i = b.get(4);
        return i == 15 ? b.get(24) : i < 13 ? kRates[i] : 0;
    };
    c->object = object();
    c->rate = rate();
    c->channel_config = b.get(4);
    if (c->object == 5 || c->object == 29) {   // SBR signalled in front of the core
        rate();
        c->object = object();
    }
    c->frame_length_flag = b.get(1);
    c->core_coder = b.get(1);
    if (c->core_coder) c->core_delay = b.get(14);
    return !b.bad && c->rate >= 7350 && c->rate <= 96000;
}

// The config again with SBR and parametric stereo said outright: without that libavcodec turns them on
// whenever it meets their data, which changes the rate and channel count behind the guest's back.
std::vector<uint8_t> build_asc(const Config& c, bool sbr, bool ps) {
    BitWriter w;
    w.put(c.object, 5);
    w.rate(c.rate);
    w.put(c.channel_config, 4);
    w.put(c.frame_length_flag, 1);
    w.put(c.core_coder, 1);
    if (c.core_coder) w.put(c.core_delay, 14);
    w.put(0, 1);        // no extension
    w.put(0x2b7, 11);   // sync extension: SBR
    w.put(5, 5);
    w.put(sbr, 1);
    if (sbr) {
        w.rate(c.rate * 2);
        w.put(0x548, 11);   // sync extension: parametric stereo
        w.put(ps, 1);
    }
    return w.v;
}

}  // namespace

struct Decoder {
    AVCodecContext* ctx = nullptr;
    AVPacket* pkt = nullptr;
    AVFrame* frame = nullptr;
    std::vector<uint8_t> extra, in;
    Format out;
    uint32_t rate = 0;       // what libavcodec has to produce
    int in_channels = 0;     // and with how many channels
    int short_by = 0, skip = 0;   // frames dropped from the start of the stream
    bool double_rate = false;
    Doubler doubler;
    std::vector<float> samples;   // one frame in the guest's channels

    bool open() {
        static std::once_flag quiet;
        std::call_once(quiet, [] { av_log_set_level(AV_LOG_FATAL); });
        avcodec_free_context(&ctx);
        const AVCodec* codec = avcodec_find_decoder_by_name("aac");
        if (!codec) return false;
        ctx = avcodec_alloc_context3(codec);
        if (!ctx) return false;
        ctx->thread_count = 1;
        ctx->sample_rate = (int)rate;
        av_channel_layout_default(&ctx->ch_layout, in_channels);
        if (!extra.empty()) {
            ctx->extradata = (uint8_t*)av_mallocz(extra.size() + AV_INPUT_BUFFER_PADDING_SIZE);
            if (!ctx->extradata) return false;
            memcpy(ctx->extradata, extra.data(), extra.size());
            ctx->extradata_size = (int)extra.size();
        }
        skip = short_by;
        if (double_rate) doubler.start((int)out.channels);
        return avcodec_open2(ctx, codec, nullptr) >= 0;
    }
    ~Decoder() {
        avcodec_free_context(&ctx);
        av_packet_free(&pkt);
        av_frame_free(&frame);
    }

    // Appends the frame in the guest's format, less what the start of the stream still owes.
    int convert(std::vector<uint8_t>& pcm) {
        const int want = (int)out.channels;
        float mix[kMaxChannels][kMaxChannels];
        if (frame->format != AV_SAMPLE_FMT_FLTP || (uint32_t)frame->sample_rate != rate || !build_mix(frame->ch_layout, want, mix))
            return -1;
        const int first = std::min(skip, frame->nb_samples);
        skip -= first;
        samples.assign((size_t)(frame->nb_samples - first) * (size_t)want, 0.0f);
        for (int c = 0; c < want; c++)
            for (int k = 0; k < frame->ch_layout.nb_channels; k++) {
                if (mix[c][k] == 0) continue;
                const float* from = (const float*)frame->extended_data[k];
                for (int i = first; i < frame->nb_samples; i++) samples[(size_t)(i - first) * want + c] += mix[c][k] * from[i];
            }
        if (double_rate) doubler.run(samples);
        if (samples.empty()) return 0;
        const size_t width = out.bits / 8;
        const bool is_float = out.flags & kFloat;
        const int fraction = (int)(out.flags >> 7 & 0x3f);   // 8.24 and the like; 0 = plain integers
        const double scale = fraction ? (double)(1ull << fraction) : out.bits == 16 ? 32768.0 : 2147483648.0;
        const double lo = out.bits == 16 ? -32768.0 : -2147483648.0, hi = out.bits == 16 ? 32767.0 : 2147483647.0;
        const size_t base = pcm.size();
        pcm.resize(base + samples.size() * width);
        uint8_t* o = pcm.data() + base;
        for (float v : samples) {
            if (!std::isfinite(v)) v = 0;
            if (is_float) {
                memcpy(o, &v, 4);
            } else {
                double x = std::min(hi, std::max(lo, std::nearbyint(v * scale)));
                if (width == 2) { int16_t y = (int16_t)x; memcpy(o, &y, 2); }
                else { int32_t y = (int32_t)x; memcpy(o, &y, 4); }
            }
            o += width;
        }
        return (int)(samples.size() / (size_t)want);
    }
};

Decoder* create(const Format& in, const Format& out, const void* cookie, size_t cookie_size) {
    auto refuse = [&](const char* why) -> Decoder* {
        fprintf(stderr, "[amc] no AAC decoder ('%c%c%c%c' %g Hz %u ch -> %g Hz %u ch %u bit flags 0x%x): %s\n", in.id >> 24 & 0xff,
                in.id >> 16 & 0xff, in.id >> 8 & 0xff, in.id & 0xff, in.rate, in.channels, out.rate, out.channels, out.bits,
                out.flags, why);
        return nullptr;
    };
    if (in.id != kAac && in.id != kAacHe && in.id != kAacHeV2) return refuse("not AAC");
    if (out.id != kLpcm || (out.flags & kBigEndian) || out.channels < 1 || out.channels > (uint32_t)kMaxChannels ||
        ((out.flags & kNonInterleaved) && out.channels > 1) ||
        ((out.flags & kFloat) ? out.bits != 32 : !(out.flags & kSigned) || (out.bits != 16 && out.bits != 32)) ||
        (out.bytes_per_frame && out.bytes_per_frame != out.channels * out.bits / 8) || (out.flags >> 7 & 0x3f) >= out.bits)
        return refuse("output format not supported");
    if (!(out.rate >= 7350 && out.rate <= 192000)) return refuse("output rate not supported");
    const uint32_t out_rate = (uint32_t)std::lrint(out.rate);

    std::vector<uint8_t> asc;
    if (cookie && cookie_size && cookie_size <= 4096) asc = find_asc((const uint8_t*)cookie, cookie_size);
    Config c;
    if (asc.empty()) {
        // From the format alone. For the HE ids it describes the output, twice the core's rate.
        if (!(in.rate >= 7350 && in.rate <= 96000) || in.channels < 1 || in.channels > (uint32_t)kMaxChannels || in.channels == 7)
            return refuse("no cookie and the format does not say enough");
        c.rate = (uint32_t)std::lrint(in.id == kAac ? in.rate : in.rate / 2);
        c.channel_config = in.id == kAacHeV2 ? 1 : in.channels == 8 ? 7 : in.channels;
    } else if (!parse_asc(asc, &c)) {
        return refuse("bad magic cookie");
    }
    if (c.object != 1 && c.object != 2 && c.object != 4) return refuse("object type not supported");
    if (c.channel_config > 7) return refuse("channel configuration not supported");

    bool sbr = in.id != kAac, ps = in.id == kAacHeV2;
    // AudioToolbox resamples the core here.
    const bool double_rate = !sbr && out_rate == 2 * c.rate;
    const uint32_t decoded_rate = sbr ? 2 * c.rate : c.rate;
    if (out_rate != (double_rate ? 2 * c.rate : decoded_rate)) return refuse("rate conversion not supported");

    auto d = std::make_unique<Decoder>();
    d->out = out;
    d->rate = decoded_rate;
    d->short_by = sbr ? kSbrShort : 0;
    d->double_rate = double_rate;
    if (c.channel_config) {
        d->in_channels = c.channel_config == 7 ? 8 : (int)c.channel_config;
        if (ps && d->in_channels == 1) d->in_channels = 2;
        d->extra = build_asc(c, sbr, ps);
    } else {   // the layout is in a program config element: pass the cookie's own config on
        if (in.channels < 1 || in.channels > (uint32_t)kMaxChannels) return refuse("no channel count");
        d->in_channels = (int)in.channels;
        d->extra = asc;
    }
    const bool downmix = out.channels == 2 && c.channel_config >= 3 && c.channel_config <= 6;   // 3.0 to 5.1
    if (d->in_channels != (int)out.channels && !(d->in_channels <= 2 && out.channels <= 2) && !downmix)
        return refuse("channel count not supported");
    d->pkt = av_packet_alloc();
    d->frame = av_frame_alloc();
    if (!d->pkt || !d->frame || !d->open()) return refuse("libavcodec will not open it");
    return d.release();
}

int decode(Decoder* d, const void* packet, uint32_t size, uint32_t, std::vector<uint8_t>& pcm) {
    if (!d || !d->ctx) return -1;
    if (!packet || !size) return 0;
    if (size > 1u << 20) return -1;
    d->in.assign((const uint8_t*)packet, (const uint8_t*)packet + size);
    d->in.resize((size_t)size + AV_INPUT_BUFFER_PADDING_SIZE, 0);
    d->pkt->data = d->in.data();
    d->pkt->size = (int)size;
    int err = avcodec_send_packet(d->ctx, d->pkt), total = 0;
    for (;;) {
        int r = avcodec_receive_frame(d->ctx, d->frame);
        if (r < 0) {
            if (r != AVERROR(EAGAIN) && r != AVERROR_EOF && !err) err = r;
            break;
        }
        int n = d->convert(pcm);
        if (n < 0 && !err) err = AVERROR_INVALIDDATA;
        else if (n > 0) total += n;
        av_frame_unref(d->frame);
    }
    if (err < 0) {
        if (log_allowed()) fprintf(stderr, "[amc] decode (%u bytes) = %d\n", size, err);
        return total ? total : -1;
    }
    return total;
}

// As a new decoder, which is what AudioConverterReset gives.
void reset(Decoder* d) {
    if (d && !d->open()) avcodec_free_context(&d->ctx);
}

void destroy(Decoder* d) { delete d; }

}  // namespace audio::aac
#endif
