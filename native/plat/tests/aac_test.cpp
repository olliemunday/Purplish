// Test for audio/aac_host.h. Streams are .aacp files: "AACP" u32 format-id, u32 rate, u32 channels,
// u32 frames per packet, u32 cookie size, cookie, then {u32 size, packet} to the end. Packets are fed one
// at a time, as audio/amc.cpp does.
//
//   aac_test <data dir>                  self test (plat/tests/data)
//   aac_test dump <in.aacp> <out> [s16|s32|fx824|f32] [channels] [rate] [reset-before-packet]
//                                        out: per packet i32 frames (-1 error), then the PCM
//   aac_test cmp <a.pcm> <b.pcm> <s16|s32|fx824|f32> <channels>
//   aac_test bench <in.aacp> [loops]
//   aac_test fuzz <iterations> <seed> <in.aacp>...     damaged input, not built on Apple
#include "audio/aac_host.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <random>
#include <string>

using Bytes = std::vector<uint8_t>;
using audio::aac::Format;

namespace {

constexpr uint32_t fourcc(const char (&s)[5]) { return (uint32_t)s[0] << 24 | (uint32_t)s[1] << 16 | (uint32_t)s[2] << 8 | (uint32_t)s[3]; }

int failures;
void expect(bool ok, const char* what) {
    if (!ok) { printf("FAIL: %s\n", what); failures++; }
}

Bytes read_file(const std::string& path) {
    FILE* f = fopen(path.c_str(), "rb");
    if (!f) { fprintf(stderr, "cannot open %s\n", path.c_str()); exit(2); }
    Bytes b;
    uint8_t buf[65536];
    for (size_t n; (n = fread(buf, 1, sizeof buf, f)) > 0;) b.insert(b.end(), buf, buf + n);
    fclose(f);
    return b;
}

struct Stream {
    Format in;
    Bytes cookie;
    std::vector<Bytes> packets;
};

Stream load(const std::string& path) {
    Bytes b = read_file(path);
    Stream s;
    size_t p = 4;
    auto u32 = [&] {
        if (p + 4 > b.size()) { fprintf(stderr, "%s: short file\n", path.c_str()); exit(2); }
        uint32_t v;
        memcpy(&v, &b[p], 4);
        p += 4;
        return v;
    };
    if (b.size() < 24 || memcmp(b.data(), "AACP", 4)) { fprintf(stderr, "%s: not a stream\n", path.c_str()); exit(2); }
    s.in.id = u32();
    s.in.rate = u32();
    s.in.channels = u32();
    s.in.frames_per_packet = u32();
    uint32_t c = u32();
    if (p + c > b.size()) exit(2);
    s.cookie.assign(b.begin() + p, b.begin() + p + c);
    p += c;
    while (p + 4 <= b.size()) {
        uint32_t n = u32();
        if (p + n > b.size()) break;
        s.packets.emplace_back(b.begin() + p, b.begin() + p + n);
        p += n;
    }
    return s;
}

Format pcm_format(const std::string& type, double rate, uint32_t channels) {
    Format f;
    f.rate = rate;
    f.id = fourcc("lpcm");
    f.channels = channels;
    f.frames_per_packet = 1;
    f.bits = type == "s16" ? 16 : 32;
    f.flags = type == "f32" ? 0x9 : type == "fx824" ? 0xc | 24 << 7 : 0xc;   // float / signed, packed
    f.bytes_per_frame = f.bytes_per_packet = channels * f.bits / 8;
    return f;
}

audio::aac::Decoder* open(const Stream& s, const Format& out) {
    return audio::aac::create(s.in, out, s.cookie.data(), s.cookie.size());
}

void dump(const std::string& path, const char* to, const std::string& type, uint32_t channels, double rate, long reset_at) {
    Stream s = load(path);
    Format out = pcm_format(type, rate ? rate : s.in.rate, channels ? channels : s.in.channels);
    auto* d = open(s, out);
    if (!d) { printf("%s: no decoder\n", path.c_str()); failures++; return; }
    FILE* o = fopen(to, "wb");
    if (!o) exit(2);
    long total = 0;
    std::string counts;
    for (size_t i = 0; i < s.packets.size(); i++) {
        if ((long)i == reset_at) audio::aac::reset(d);
        Bytes pcm;
        int32_t n = audio::aac::decode(d, s.packets[i].data(), (uint32_t)s.packets[i].size(), s.in.frames_per_packet, pcm);
        fwrite(&n, 4, 1, o);
        fwrite(pcm.data(), 1, pcm.size(), o);
        if (n > 0) total += n;
        if (i < 4 || i + 2 >= s.packets.size() || (reset_at >= 0 && (long)i >= reset_at && (long)i < reset_at + 3))
            counts += " " + std::to_string(i) + ":" + std::to_string(n);
        if (n >= 0 && pcm.size() != (size_t)n * out.bytes_per_frame) { printf("frame count does not match PCM size\n"); failures++; }
    }
    fclose(o);
    audio::aac::destroy(d);
    printf("%zu packets, %ld frames;%s\n", s.packets.size(), total, counts.c_str());
}

struct Pcm {
    std::vector<int> counts;
    std::vector<double> samples;   // scaled to 16-bit units
};

Pcm load_pcm(const char* path, const std::string& type, uint32_t channels) {
    Bytes b = read_file(path);
    Pcm r;
    size_t width = type == "s16" ? 2 : 4, p = 0;
    while (p + 4 <= b.size()) {
        int32_t n;
        memcpy(&n, &b[p], 4);
        p += 4;
        r.counts.push_back(n);
        for (long k = 0; k < (n > 0 ? (long)n * channels : 0) && p + width <= b.size(); k++, p += width) {
            if (type == "s16") { int16_t v; memcpy(&v, &b[p], 2); r.samples.push_back(v); }
            else if (type == "f32") { float v; memcpy(&v, &b[p], 4); r.samples.push_back(v * 32768.0); }
            else { int32_t v; memcpy(&v, &b[p], 4); r.samples.push_back(v / (type == "fx824" ? 512.0 : 65536.0)); }
        }
    }
    return r;
}

void cmp(const char* pa, const char* pb, const std::string& type, uint32_t ch) {
    Pcm a = load_pcm(pa, type, ch), b = load_pcm(pb, type, ch);
    bool same = a.counts == b.counts;
    size_t first_diff = 0;
    while (first_diff < std::min(a.counts.size(), b.counts.size()) && a.counts[first_diff] == b.counts[first_diff]) first_diff++;
    long fa = (long)(a.samples.size() / ch), fb = (long)(b.samples.size() / ch), best = 0;
    double best_err = 1e30;
    for (long off = -3000; off <= 3000; off++) {   // b delayed by `off` frames against a
        double e = 0, k = 0;
        for (long i = 4000; i < std::min(fa, fb) - 4000 && i < 16000; i++)
            if (i + off >= 0 && i + off < fb) { double d = a.samples[i * ch] - b.samples[(i + off) * ch]; e += d * d; k++; }
        if (k && e / k < best_err) best_err = e / k, best = off;
    }
    printf("frames %ld / %ld, per-packet counts %s", fa, fb, same ? "identical" : "DIFFER from packet ");
    if (!same) printf("%zu", first_diff);
    printf("; offset %ld; largest difference per channel:", best);
    for (uint32_t c = 0; c < ch; c++) {
        double m = 0, e = 0, s = 0;
        for (long i = 0; i < std::min(fa, fb); i++) {
            double d = a.samples[i * ch + c] - b.samples[i * ch + c];
            m = std::max(m, std::fabs(d));
            e += d * d;
            s += a.samples[i * ch + c] * a.samples[i * ch + c];
        }
        printf(" %.1f (SNR %.0f dB)", m, e ? 10 * log10(s / e) : 199);
    }
    printf("\n");
}

void bench(const std::string& path, int loops) {
    Stream s = load(path);
    Format out = pcm_format("s16", s.in.rate, s.in.channels);
    auto* d = open(s, out);
    if (!d) return;
    Bytes pcm;
    long frames = 0;
    auto t = std::chrono::steady_clock::now();
    for (int l = 0; l < loops; l++) {
        audio::aac::reset(d);
        for (const Bytes& p : s.packets) {
            pcm.clear();
            frames += std::max(0, audio::aac::decode(d, p.data(), (uint32_t)p.size(), s.in.frames_per_packet, pcm));
        }
    }
    double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t).count();
    audio::aac::destroy(d);
    printf("%s: %.1f us per packet, %.0f x real time\n", path.substr(path.find_last_of('/') + 1).c_str(),
           ms * 1000 / (loops * (double)s.packets.size()), frames / s.in.rate / (ms / 1000));
}

#ifndef __APPLE__
void fuzz(int iterations, unsigned seed, const std::vector<std::string>& paths) {
    std::vector<Stream> streams;
    for (const auto& p : paths) streams.push_back(load(p));
    std::mt19937 rng(seed);
    auto below = [&](size_t n) { return n ? (size_t)(rng() % n) : 0; };
    auto damage = [&](Bytes& b) {
        switch (below(6)) {
        case 0: b.resize(below(b.size() + 1)); break;
        case 1: for (size_t k = 1 + below(8); k && !b.empty(); k--) b[below(b.size())] ^= 1u << below(8); break;
        case 2: for (size_t k = 1 + below(64); k && !b.empty(); k--) b[below(b.size())] = (uint8_t)rng(); break;
        case 3: if (!b.empty()) b[below(std::min<size_t>(b.size(), 6))] = (uint8_t)rng(); break;
        case 4: b.insert(b.end(), 1 + below(32), (uint8_t)rng()); break;
        case 5: for (auto& v : b) v = (uint8_t)rng(); break;
        }
    };
    static const char* types[] = {"s16", "s32", "fx824", "f32"};
    long frames = 0, errors = 0, refused = 0;
    for (int it = 0; it < iterations; it++) {
        Stream s = streams[below(streams.size())];
        if (below(3) == 0) damage(s.cookie);
        if (below(6) == 0) s.in.channels = (uint32_t)below(10);
        if (below(6) == 0) s.in.rate = (double)below(200000);
        if (below(8) == 0) s.in.frames_per_packet = (uint32_t)below(5000);
        if (below(8) == 0) s.in.id = below(2) ? fourcc("aach") : fourcc("aacp");
        uint32_t ch = below(5) == 0 ? (uint32_t)below(10) : s.in.channels;
        double rate = below(5) == 0 ? s.in.rate * 2 : s.in.rate;
        auto* d = open(s, pcm_format(types[below(4)], rate, ch));
        if (!d) { refused++; continue; }
        size_t count = 2 + below(30);
        for (size_t k = 0; k < count; k++) {
            Bytes p = s.packets[below(s.packets.size())];
            if (below(3) == 0) damage(p);
            if (below(20) == 0) audio::aac::reset(d);
            Bytes pcm;
            int n = audio::aac::decode(d, p.data(), (uint32_t)p.size(), s.in.frames_per_packet, pcm);
            if (n < 0) errors++;
            else frames += n;
        }
        audio::aac::destroy(d);
    }
    printf("fuzz seed %u: %d streams, %ld frames, %ld packet errors, %ld configs refused\n", seed, iterations, frames, errors, refused);
}
#endif

// data/aac-lc-stereo-44100.aacp: Apple's encoder, 440 Hz left, 1000 Hz right, 2112 priming frames.
void self_test(const std::string& dir) {
    Stream s = load(dir + "/aac-lc-stereo-44100.aacp");
    Format out = pcm_format("s16", 44100, 2);
    auto* d = open(s, out);
    expect(d, "a decoder is created");
    if (!d) return;
    Bytes pcm, first;
    std::vector<int> counts;
    for (const Bytes& p : s.packets)
        counts.push_back(audio::aac::decode(d, p.data(), (uint32_t)p.size(), s.in.frames_per_packet, pcm));
    // AudioToolbox gives the whole first packet, priming included, and holds nothing back.
    expect(std::all_of(counts.begin(), counts.end(), [](int n) { return n == 1024; }), "every packet gives 1024 frames");
    double err = 0, sig = 0;
    const size_t frames = pcm.size() / 4;
    for (size_t i = 2112 + 2048; i + 2048 < frames; i++)
        for (int c = 0; c < 2; c++) {
            int16_t v;
            memcpy(&v, &pcm[(2 * i + c) * 2], 2);
            double want = 10000 * sin(2 * M_PI * (c ? 1000 : 440) * (double)(i - 2112) / 44100);
            err += (v - want) * (v - want);
            sig += want * want;
        }
    expect(sig > 0 && 10 * log10(sig / err) > 30, "the two tones come out in place, left and right");
    printf("tones: SNR %.0f dB over %zu frames\n", 10 * log10(sig / err), frames);
    audio::aac::reset(d);
    for (size_t i = 0; i < 3 && i < s.packets.size(); i++)
        audio::aac::decode(d, s.packets[i].data(), (uint32_t)s.packets[i].size(), s.in.frames_per_packet, first);
    expect(first.size() == 3 * 4096 && !memcmp(first.data(), pcm.data(), first.size()), "reset gives the same start again");
#ifndef __APPLE__
    Bytes none;
    const Bytes junk(100, 0xff);
    expect(audio::aac::decode(d, junk.data(), (uint32_t)junk.size(), 1024, none) == -1 && none.empty(), "junk is an error");
    expect(audio::aac::decode(d, junk.data(), 0, 1024, none) == 0, "an empty packet gives nothing");
    expect(audio::aac::decode(nullptr, junk.data(), 4, 1024, none) == -1, "no decoder is an error");
    Format bad = s.in;
    bad.id = fourcc("alac");
    expect(!audio::aac::create(bad, out, nullptr, 0), "another codec is refused");
    expect(!audio::aac::create(s.in, pcm_format("s16", 8000, 2), s.cookie.data(), s.cookie.size()), "resampling is refused");
    auto* again = audio::aac::create(s.in, out, nullptr, 0);
    expect(again != nullptr, "no cookie: the format is enough");
    audio::aac::destroy(again);
#endif
    audio::aac::destroy(d);
}

}  // namespace

int main(int argc, char** argv) {
    std::string mode = argc > 1 ? argv[1] : "";
    if (mode == "dump" && argc >= 4) {
        dump(argv[2], argv[3], argc > 4 ? argv[4] : "s16", argc > 5 ? (uint32_t)atoi(argv[5]) : 0, argc > 6 ? atof(argv[6]) : 0,
             argc > 7 ? atol(argv[7]) : -1);
    } else if (mode == "cmp" && argc == 6) {
        cmp(argv[2], argv[3], argv[4], (uint32_t)atoi(argv[5]));
    } else if (mode == "bench" && argc >= 3) {
        bench(argv[2], argc > 3 ? atoi(argv[3]) : 20);
#ifndef __APPLE__
    } else if (mode == "fuzz" && argc >= 5) {
        fuzz(atoi(argv[2]), (unsigned)strtoul(argv[3], nullptr, 0), std::vector<std::string>(argv + 4, argv + argc));
#endif
    } else if (argc == 2) {
        self_test(mode);
        printf("%s\n", failures ? "aac_test: FAILED" : "aac_test: all pass");
    } else {
        fprintf(stderr, "usage: aac_test <data dir> | dump|cmp|bench|fuzz ...\n");
        return 2;
    }
    return failures ? 1 : 0;
}
