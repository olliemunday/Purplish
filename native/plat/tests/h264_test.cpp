// Test for media/h264_host.h. Clips are .vxt files (native/tests/vxdtest/mkclips.py, not tracked; small
// ones are in plat/tests/data). Frames are fed as vxd.cpp feeds them.
//
//   h264_test <data dir>                 self test: the clips of data/index.txt, then (not on Apple) the
//                                        error cases
//   h264_test check <clip.vxt>...        decode, compare with the references in the clip
//   h264_test dump <clip.vxt> <out>      decode to a raw file: per frame u32 w, u32 h, Y, CbCr
//   h264_test cmp <a.raw> <b.raw>        per-frame PSNR and largest difference of two dumps
//   h264_test bench <clip.vxt> [loops]   decode time per frame
//   h264_test fuzz <iterations> <seed> <clip.vxt>...   damaged input
// Damaged input never goes to Apple's decoder: the error cases and fuzz are compiled out there.
#include "media/h264_host.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <random>
#include <string>

#ifdef H264_TEST_NO_DECODER
namespace media::h264 {
std::unique_ptr<Decoder> create_h264(const std::vector<Nal>&, const std::vector<Nal>&, int) { return nullptr; }
std::unique_ptr<Decoder> create_mpeg4(const uint8_t*, size_t, uint32_t, uint32_t) { return nullptr; }
}
#endif

using namespace media::h264;
using Bytes = std::vector<uint8_t>;

namespace {

int failures;
[[maybe_unused]] void expect(bool ok, const char* what) {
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

uint32_t crc32_of(const Bytes& b) {
    uint32_t c = ~0u;
    for (uint8_t v : b) {
        c ^= v;
        for (int i = 0; i < 8; i++) c = c >> 1 ^ (0xedb88320u & (0u - (c & 1)));
    }
    return ~c;
}

struct Ref { uint32_t y, uv; Bytes grid; };

struct Clip {
    uint32_t codec = 0, w = 0, h = 0, n = 0, nal = 0, exact = 0;
    std::vector<Nal> sps, pps;
    Bytes dsi;
    std::vector<Bytes> au;
    std::vector<uint32_t> display;
    std::vector<Ref> ref;
};

// ES_Descriptor > DecoderConfigDescriptor > DecoderSpecificInfo, as vxd.cpp reads it.
Bytes esds_dsi(const Bytes& e) {
    size_t p = 4;
    auto desc = [&](int want, size_t skip) {
        if (p >= e.size() || e[p++] != want) return (size_t)0;
        size_t len = 0;
        for (int i = 0; i < 4 && p < e.size(); i++) {
            uint8_t b = e[p++];
            len = len << 7 | (b & 0x7f);
            if (!(b & 0x80)) break;
        }
        p += skip;
        return len;
    };
    desc(3, 3);
    desc(4, 13);
    size_t n = desc(5, 0);
    return p + n <= e.size() ? Bytes(e.begin() + p, e.begin() + p + n) : Bytes();
}

Clip load(const std::string& path) {
    Bytes b = read_file(path);
    Clip c;
    size_t p = 4;
    auto need = [&](size_t n) {
        if (p + n > b.size()) { fprintf(stderr, "%s: short file\n", path.c_str()); exit(2); }
    };
    auto u32 = [&] { need(4); uint32_t v; memcpy(&v, &b[p], 4); p += 4; return v; };
    auto bytes = [&](size_t n) { need(n); Bytes r(b.begin() + p, b.begin() + p + n); p += n; return r; };
    if (b.size() < 32 || memcmp(b.data(), "VXT1", 4)) { fprintf(stderr, "%s: not a clip\n", path.c_str()); exit(2); }
    c.codec = u32(); c.w = u32(); c.h = u32(); c.n = u32(); c.nal = u32(); c.exact = u32();
    Bytes cfg = bytes(u32());
    if (c.codec == 1) {
        size_t q = 5;
        for (int set = 0; set < 2; set++) {
            int count = set == 0 ? cfg.at(q) & 0x1f : cfg.at(q);
            q++;
            for (int i = 0; i < count; i++) {
                size_t len = (size_t)cfg.at(q) << 8 | cfg.at(q + 1);
                q += 2;
                (set ? c.pps : c.sps).emplace_back(cfg.begin() + q, cfg.begin() + q + len);
                q += len;
            }
        }
    } else {
        c.dsi = esds_dsi(cfg);
    }
    for (uint32_t i = 0; i < c.n; i++) {
        uint32_t size = u32();
        c.display.push_back(u32());
        c.au.push_back(bytes(size));
    }
    for (uint32_t i = 0; i < c.n && p < b.size(); i++) {
        Ref r;
        r.y = u32(); r.uv = u32();
        bytes(2);
        r.grid = bytes((size_t)((c.w + 15) / 16) * ((c.h + 15) / 16));
        c.ref.push_back(r);
    }
    return c;
}

// One clip as the guest drives it: MPEG-4's first buffer is headers + VOP, and only the VOP is decoded.
struct Player {
    const Clip& c;
    std::unique_ptr<Decoder> dec;
    explicit Player(const Clip& clip) : c(clip) {
        if (c.codec == 1) dec = create_h264(c.sps, c.pps, (int)c.nal);
    }
    bool decode(size_t i, const Bytes& au, Frame* f) {
        if (c.codec == 1) return dec && dec->decode(au.data(), au.size(), f);
        Bytes buf = i == 0 ? c.dsi : Bytes();
        buf.insert(buf.end(), au.begin(), au.end());
        size_t vop = 0;
        while (vop + 4 <= buf.size() && !(!buf[vop] && !buf[vop + 1] && buf[vop + 2] == 1 && buf[vop + 3] == 0xb6)) vop++;
        if (vop + 4 > buf.size()) return false;
        if (!dec && vop) dec = create_mpeg4(buf.data(), vop, c.w, c.h);
        return dec && dec->decode(buf.data() + vop, buf.size() - vop, f);
    }
};

// Tight NV12: luma w*h, then CbCr rows of 2 * ((w+1)/2).
void pack(const Frame& f, Bytes& y, Bytes& uv) {
    size_t cw = (f.width + 1) / 2, ch = (f.height + 1) / 2;
    y.clear();
    uv.clear();
    for (uint32_t r = 0; r < f.height; r++) y.insert(y.end(), f.plane[0] + r * f.stride[0], f.plane[0] + r * f.stride[0] + f.width);
    for (size_t r = 0; r < ch; r++) uv.insert(uv.end(), f.plane[1] + r * f.stride[1], f.plane[1] + r * f.stride[1] + 2 * cw);
}

void check(const std::string& path) {
    Clip c = load(path);
    Player p(c);
    size_t decoded = 0, y_exact = 0, uv_exact = 0;
    int grid_max = 0;
    Bytes y, uv;
    for (size_t i = 0; i < c.au.size(); i++) {
        Frame f;
        if (!p.decode(i, c.au[i], &f)) continue;
        decoded++;
        uint32_t d = c.display[i];
        if (d >= c.ref.size() || f.width != c.w || f.height != c.h) continue;
        pack(f, y, uv);
        y_exact += crc32_of(y) == c.ref[d].y;
        uv_exact += crc32_of(uv) == c.ref[d].uv;
        size_t gw = (c.w + 15) / 16, gh = (c.h + 15) / 16;
        for (size_t by = 0; by < gh; by++)
            for (size_t bx = 0; bx < gw; bx++) {
                unsigned sum = 0, count = 0;
                for (size_t r = by * 16; r < std::min<size_t>(c.h, by * 16 + 16); r++)
                    for (size_t x = bx * 16; x < std::min<size_t>(c.w, bx * 16 + 16); x++) sum += y[r * c.w + x], count++;
                int diff = (int)((sum + count / 2) / count) - c.ref[d].grid[by * gw + bx];
                grid_max = std::max(grid_max, std::abs(diff));
            }
    }
    bool ok = decoded == c.n && (c.ref.empty() || (c.exact ? y_exact == c.n && uv_exact == c.n : grid_max <= 3));
    printf("%s %s: %zu/%u frames", ok ? "ok  " : "FAIL", path.substr(path.find_last_of('/') + 1).c_str(), decoded, c.n);
    if (!c.ref.empty()) printf(", exact Y %zu UV %zu, 16x16 mean differs by at most %d", y_exact, uv_exact, grid_max);
    printf("\n");
    failures += !ok;
}

void dump(const std::string& path, const char* out) {
    Clip c = load(path);
    Player p(c);
    FILE* o = fopen(out, "wb");
    if (!o) exit(2);
    size_t decoded = 0;
    Bytes y, uv;
    for (size_t i = 0; i < c.au.size(); i++) {
        Frame f;
        uint32_t size[2] = {0, 0};
        if (p.decode(i, c.au[i], &f)) {
            size[0] = f.width; size[1] = f.height;
            pack(f, y, uv);
            decoded++;
        } else {
            y.clear();
            uv.clear();
        }
        fwrite(size, 4, 2, o);
        fwrite(y.data(), 1, y.size(), o);
        fwrite(uv.data(), 1, uv.size(), o);
    }
    fclose(o);
    printf("%s: %zu of %zu access units gave a picture\n", path.c_str(), decoded, c.au.size());
}

struct Stat {
    double sse = 0, count = 0, min_psnr = 99;
    int max = 0;
    void plane(const uint8_t* a, const uint8_t* b, size_t n, size_t step) {
        double s = 0, k = 0;
        for (size_t i = 0; i < n; i += step) {
            int d = (int)a[i] - b[i];
            s += (double)d * d;
            k++;
            max = std::max(max, std::abs(d));
        }
        sse += s; count += k;
        min_psnr = std::min(min_psnr, s ? 10 * log10(255.0 * 255.0 * k / s) : 99);
    }
};

void cmp(const char* pa, const char* pb) {
    Bytes a = read_file(pa), b = read_file(pb);
    size_t p = 0, q = 0, frames = 0, exact_y = 0, exact_c = 0;
    Stat y, cb, cr;
    while (p + 8 <= a.size() && q + 8 <= b.size()) {
        uint32_t w, h, w2, h2;
        memcpy(&w, &a[p], 4); memcpy(&h, &a[p + 4], 4); memcpy(&w2, &b[q], 4); memcpy(&h2, &b[q + 4], 4);
        p += 8; q += 8;
        if (w != w2 || h != h2) { printf("frame %zu: %ux%u against %ux%u\n", frames, w, h, w2, h2); failures++; return; }
        size_t ys = (size_t)w * h, cs = 2 * (size_t)((w + 1) / 2) * ((h + 1) / 2);
        if (p + ys + cs > a.size() || q + ys + cs > b.size()) break;
        if (ys) {
            exact_y += !memcmp(&a[p], &b[q], ys);
            exact_c += !memcmp(&a[p + ys], &b[q + ys], cs);
            y.plane(&a[p], &b[q], ys, 1);
            cb.plane(&a[p + ys], &b[q + ys], cs, 2);
            cr.plane(&a[p + ys + 1], &b[q + ys + 1], cs - 1, 2);
        }
        p += ys + cs; q += ys + cs;
        frames++;
    }
    bool same_count = p == a.size() && q == b.size();
    printf("%zu frames%s, exact Y %zu C %zu; PSNR min Y %.1f Cb %.1f Cr %.1f; max diff Y %d Cb %d Cr %d\n", frames,
           same_count ? "" : " (COUNTS DIFFER)", exact_y, exact_c, y.min_psnr, cb.min_psnr, cr.min_psnr, y.max, cb.max, cr.max);
    failures += !same_count;
}

void bench(const std::string& path, int loops) {
    Clip c = load(path);
    double ms = 0;
    size_t frames = 0;
    unsigned touch = 0;
    for (int l = 0; l < loops; l++) {
        Player p(c);
        auto t = std::chrono::steady_clock::now();
        for (size_t i = 0; i < c.au.size(); i++) {
            Frame f;
            if (p.decode(i, c.au[i], &f)) frames++, touch += f.plane[0][0] + f.plane[1][0];
        }
        ms += std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t).count();
    }
    printf("%s: %ux%u, %zu frames, %.2f ms per frame%s\n", path.substr(path.find_last_of('/') + 1).c_str(), c.w, c.h, frames,
           frames ? ms / (double)frames : 0, touch == 1 ? " " : "");
}

#ifndef __APPLE__
// Damaged clips: every picture that comes out is read through, so a bad plane or stride faults here.
void fuzz(int iterations, unsigned seed, const std::vector<std::string>& paths) {
    std::vector<Clip> clips;
    for (const auto& p : paths) clips.push_back(load(p));
    std::mt19937 rng(seed);
    auto below = [&](size_t n) { return n ? (size_t)(rng() % n) : 0; };
    auto damage = [&](Bytes& b) {
        if (b.empty()) return;
        switch (below(6)) {
        case 0: b.resize(below(b.size())); break;                                          // truncate
        case 1: for (size_t k = 1 + below(8); k; k--) b[below(b.size())] ^= 1u << below(8); break;
        case 2: for (size_t k = 1 + below(64); k; k--) b[below(b.size())] = (uint8_t)rng(); break;
        case 3: b[below(std::min<size_t>(b.size(), 12))] = (uint8_t)rng(); break;           // headers
        case 4: b.insert(b.end(), 1 + below(32), (uint8_t)rng()); break;
        case 5: { size_t at = below(b.size()); b.erase(b.begin() + at, b.begin() + at + below(b.size() - at)); break; }
        }
    };
    size_t pictures = 0, errors = 0, refused = 0;
    unsigned touch = 0;
    for (int it = 0; it < iterations; it++) {
        Clip c = clips[below(clips.size())];
        if (below(5) == 0) {
            if (c.codec == 1) { damage(c.sps[0]); if (below(2)) damage(c.pps[0]); }
            else damage(c.dsi);
        }
        if (below(8) == 0) c.w = (uint32_t)below(5000), c.h = (uint32_t)below(5000);
        Player p(c);
        if (c.codec == 1 && !p.dec) { refused++; continue; }
        size_t count = std::min<size_t>(c.au.size(), 2 + below(24));
        size_t start = below(6) == 0 ? below(c.au.size() - count + 1) : 0;   // or join in the middle
        for (size_t k = 0; k < count; k++) {
            size_t i = start + k;
            if (below(10) == 0) i = below(c.au.size());                      // out of order
            Bytes au = c.au[i];
            if (below(3) == 0) damage(au);
            Frame f;
            if (p.decode(k, au, &f)) {
                pictures++;
                size_t cw = (f.width + 1) / 2, ch = (f.height + 1) / 2;
                for (uint32_t r = 0; r < f.height; r++)
                    for (uint32_t x = 0; x < f.width; x++) touch += f.plane[0][r * f.stride[0] + x];
                for (size_t r = 0; r < ch; r++)
                    for (size_t x = 0; x < 2 * cw; x++) touch += f.plane[1][r * f.stride[1] + x];
            } else {
                errors++;
            }
        }
    }
    printf("fuzz seed %u: %d streams, %zu pictures, %zu errors, %zu configs refused (sum %u)\n", seed, iterations, pictures, errors,
           refused, touch & 1);
}

void error_cases(const std::string& h264) {
    Clip c = load(h264);
    expect(!create_h264({}, c.pps, 4), "no SPS is refused");
    expect(!create_h264(c.sps, c.pps, 9), "NAL length 9 is refused");
    expect(!create_h264({Nal{0x67, 0, 0, 0}}, c.pps, 4), "garbage SPS is refused");
    Player p(c);
    Frame f;
    expect(p.dec && p.dec->width() == c.w && p.dec->height() == c.h, "size is known before the first picture");
    Bytes bad = {0xff, 0xff, 0xff, 0xff, 1, 2, 3};
    expect(!p.decode(0, bad, &f), "a NAL length past the end is an error");
    Bytes sei = {0, 0, 0, 3, 0x06, 0x01, 0x80};
    expect(!p.decode(0, sei, &f), "an access unit without a picture is an error");
    expect(!p.decode(0, Bytes(), &f), "an empty access unit is an error");
    expect(p.decode(0, c.au[0], &f), "the decoder still works after errors");
    Bytes cut(c.au[1].begin(), c.au[1].begin() + c.au[1].size() / 2);
    expect(!p.decode(1, cut, &f), "a truncated access unit is an error");
}

// A VOP with vop_coded = 0 (P, time increment 1 of 30) is not an error: the picture stays.
void not_coded_case(const std::string& mp4v) {
    Clip c = load(mp4v);
    Player p(c);
    Frame f;
    Bytes y, uv, y2, uv2;
    if (!p.decode(0, c.au[0], &f)) { expect(false, "first MPEG-4 frame decodes"); return; }
    pack(f, y, uv);
    const Bytes skip = {0, 0, 1, 0xb6, 0x50, 0xcf};
    bool ok = p.dec->decode(skip.data(), skip.size(), &f);
    if (ok) pack(f, y2, uv2);
    expect(ok && y == y2 && uv == uv2, "a VOP that is not coded repeats the picture");
    expect(p.decode(1, c.au[1], &f), "decoding goes on after it");
    const Bytes junk(64, 0x5a);
    expect(!p.dec->decode(junk.data(), junk.size(), &f), "junk is an error");
}
#endif

}  // namespace

int main(int argc, char** argv) {
#ifdef H264_TEST_NO_DECODER
    printf("h264_test: this tree has no decoder for this host\n");
    return 0;
#endif
    std::string mode = argc > 1 ? argv[1] : "";
    if (mode == "check") {
        for (int i = 2; i < argc; i++) check(argv[i]);
    } else if (mode == "dump" && argc == 4) {
        dump(argv[2], argv[3]);
    } else if (mode == "cmp" && argc == 4) {
        cmp(argv[2], argv[3]);
    } else if (mode == "bench" && argc >= 3) {
        bench(argv[2], argc > 3 ? atoi(argv[3]) : 10);
#ifndef __APPLE__
    } else if (mode == "fuzz" && argc >= 5) {
        fuzz(atoi(argv[2]), (unsigned)strtoul(argv[3], nullptr, 0), std::vector<std::string>(argv + 4, argv + argc));
#endif
    } else if (argc == 2) {
        Bytes index = read_file(mode + "/index.txt");
        std::string name, first_h264, first_mp4v;
        for (uint8_t ch : index) {
            if (ch != '\n') { name += (char)ch; continue; }
            std::string path = mode + "/" + name + ".vxt";
            check(path);
            (name.compare(0, 4, "h264") == 0 ? first_h264 : first_mp4v) = path;
            name.clear();
        }
#ifndef __APPLE__
        if (!first_h264.empty()) error_cases(first_h264);
        if (!first_mp4v.empty()) not_coded_case(first_mp4v);
#endif
        printf("%s\n", failures ? "h264_test: FAILED" : "h264_test: all pass");
    } else {
        fprintf(stderr, "usage: h264_test <data dir> | check|dump|cmp|bench|fuzz ...\n");
        return 2;
    }
    return failures ? 1 : 0;
}
