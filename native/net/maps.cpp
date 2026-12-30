// Stand-in for the iOS 6 Maps manifest and tiles (see maps.h), off Apple hosts: the portable form of
// maps.mm, which documents the GEOResources protobuf and the tile URLs. Image work, which maps.mm does
// with ImageIO and CoreGraphics, uses libavcodec (PNG/JPEG decode, JPEG encode) and its own scaler.
#include "net/maps.h"
#include "net/net_util.h"
// An Android build without FFmpeg (the NDK check) serves tiles as fetched: no overzoom, no hybrid.
#if defined(__ANDROID__) && !__has_include(<libavcodec/avcodec.h>)
#define PURPLISH_NO_FFMPEG 1
#else
extern "C" {
#include <libavcodec/avcodec.h>
}
#endif
#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <list>
#include <map>
#include <mutex>
#include <set>
#include <string>
#include <thread>
#include <vector>

namespace net::maps {
namespace {

bool log_on() {
    static const bool on = getenv("PURPLISH_WEATHER_LOG") || getenv("IOSUSER_WEATHER_LOG") ||
                           getenv("PURPLISH_NET_LOG") || getenv("IOSUSER_NET_LOG");
    return on;
}

constexpr int kStyles[] = {0, 6, 7};   // RASTER_STANDARD, RASTER_HYBRID, RASTER_SATELLITE
// Added to every tile set's version (the v= of each tile URL). geod keeps tiles on disk per version, so a
// change here drops tiles cached by an older stand-in. Keep equal to maps.mm's.
constexpr int kVersionBase = 100;

std::string manifest() {
    using util::pb_bytes;
    using util::pb_varint;
    std::string res, group;
    pb_varint(group, 1, 1);   // identifier
    // Index 0 is a placeholder (no style VectorKit asks for) so real sets have nonzero versions.
    std::string base = "http://gspa21.ls.apple.com/tile?";
    int idx = 0;
    auto add_set = [&](int style, int scale, int size, bool in_group) {
        std::string region, ver, set, ts;
        pb_varint(region, 1, 0); pb_varint(region, 2, 0);
        pb_varint(region, 3, (1u << 20) - 1); pb_varint(region, 4, (1u << 20) - 1);
        pb_varint(region, 5, 0); pb_varint(region, 6, 20);
        pb_varint(ver, 1, (uint64_t)(idx + kVersionBase));
        pb_bytes(ver, 2, region);
        pb_varint(ver, 3, 86400);
        pb_bytes(set, 1, base);
        pb_varint(set, 3, (uint64_t)style);
        pb_bytes(set, 5, ver);
        pb_varint(set, 6, (uint64_t)scale);
        pb_varint(set, 7, (uint64_t)size);
        pb_bytes(res, 2, set);
        if (in_group) {
            pb_varint(ts, 1, (uint64_t)idx);
            pb_varint(ts, 2, (uint64_t)(idx + kVersionBase));
            pb_bytes(group, 2, ts);
        }
        idx++;
    };
    add_set(26, 0, 0, false);
    for (int style : kStyles)
        for (int scale = 0; scale < 3; scale++)
            for (int size = 0; size < 3; size++) add_set(style, scale, size, true);
    std::string out;
    pb_bytes(out, 1, group);
    return out + res;
}

// --- tiles ---
const char* tmpl(int style) {
    const char* e = nullptr;
    const char* d = nullptr;
    switch (style) {
        case 0: e = getenv("PURPLISH_MAPS_STANDARD_URL"); d = "https://server.arcgisonline.com/ArcGIS/rest/services/World_Street_Map/MapServer/tile/{z}/{y}/{x}"; break;
        case 6: e = getenv("PURPLISH_MAPS_HYBRID_URL"); d = "https://server.arcgisonline.com/ArcGIS/rest/services/Reference/World_Boundaries_and_Places/MapServer/tile/{z}/{y}/{x}"; break;
        case 7: e = getenv("PURPLISH_MAPS_SATELLITE_URL"); d = "https://server.arcgisonline.com/ArcGIS/rest/services/World_Imagery/MapServer/tile/{z}/{y}/{x}"; break;
        default: return nullptr;
    }
    return e ? e : d;
}

// Tiles already fetched, in memory, newest first (maps.mm keeps an NSURLCache on disk too; geod has its own
// disk cache of what it is served).
class TileCache {
public:
    bool get(const std::string& u, Reply& r) {
        std::lock_guard<std::mutex> l(mu);
        auto it = map.find(u);
        if (it == map.end()) return false;
        order.splice(order.begin(), order, it->second);
        r = it->second->second;
        return true;
    }
    void put(const std::string& u, const Reply& r) {
        std::lock_guard<std::mutex> l(mu);
        if (map.count(u) || r.body.size() > kBytes / 8) return;
        order.emplace_front(u, r);
        map[u] = order.begin();
        bytes += r.body.size();
        while (bytes > kBytes && !order.empty()) {
            bytes -= order.back().second.body.size();
            map.erase(order.back().first);
            order.pop_back();
        }
    }
    void clear() {
        std::lock_guard<std::mutex> l(mu);
        order.clear(), map.clear(), bytes = 0;
    }
private:
    static constexpr size_t kBytes = 32u << 20;
    std::mutex mu;
    std::list<std::pair<std::string, Reply>> order;
    std::map<std::string, std::list<std::pair<std::string, Reply>>::iterator> map;
    size_t bytes = 0;
} g_tiles;

// One GET. status: 200 with the body, 404 when the server has no tile there (Esri, with blankTile=false,
// answers 404 instead of its "Map data not yet available" placeholder), 503 on a network error or other
// status (one retry first).
Reply fetch(const std::string& url) {
    Reply r;
    if (g_tiles.get(url, r)) return r;
    for (int attempt = 0;; attempt++) {
        util::Got g = util::get(url, "Purplish-Maps/1.0", 15, 20);
        if (g.status == 200 && !g.body.empty()) {
            r.status = 200;
            r.type = g.type.empty() ? "image/png" : g.type;
            r.body = std::move(g.body);
            g_tiles.put(url, r);
            return r;
        }
        if (g.status == 404) { r.status = 404; return r; }
        if (attempt == 0) continue;
        fprintf(stderr, "[maps] fetch %s failed: %s\n", url.c_str(), g.error.empty() ? "empty reply" : g.error.c_str());
        r.status = 503;
        return r;
    }
}

long qnum(const std::string& qs, const char* key, long dflt = -1) {
    std::string k = std::string(key) + "=";
    for (size_t i = 0; i < qs.size();) {
        size_t e = qs.find('&', i);
        if (e == std::string::npos) e = qs.size();
        if (qs.compare(i, k.size(), k) == 0) return strtol(qs.c_str() + i + k.size(), nullptr, 10);
        i = e + 1;
    }
    return dflt;
}

std::string url(const char* t, long z, long x, long y) {
    std::string u = t;
    auto sub = [&](const char* k, long v) {
        for (size_t p; (p = u.find(k)) != std::string::npos;) u.replace(p, strlen(k), std::to_string(v));
    };
    sub("{z}", z); sub("{x}", x); sub("{y}", y);
    // ArcGIS tile endpoints answer a missing tile with a placeholder image unless told not to.
    if (u.find("/MapServer/tile/") != std::string::npos && u.find("blankTile") == std::string::npos)
        u += u.find('?') == std::string::npos ? "?blankTile=false" : "&blankTile=false";
    return u;
}

// --- images: RGBA with premultiplied alpha, as the CoreGraphics bitmaps of maps.mm ---
struct Image {
    int w = 0, h = 0;
    std::vector<uint8_t> px;
    explicit operator bool() const { return !px.empty(); }
};

[[maybe_unused]] constexpr int kMaxSide = 4096;

int clamp8(int v) { return v < 0 ? 0 : v > 255 ? 255 : v; }

#ifdef PURPLISH_NO_FFMPEG
Image decode(const std::string&) {
    static std::once_flag said;
    std::call_once(said, [] { fprintf(stderr, "[android] stub: built without FFmpeg: no map overzoom or hybrid tiles\n"); });
    return {};
}
Reply encode_jpeg(const Image&) { Reply r; r.status = 503; return r; }
#else
// A decoded frame as RGBA. false for a pixel format a PNG or JPEG tile does not use.
bool to_rgba(const AVFrame* f, Image& out) {
    const int w = f->width, h = f->height;
    out.w = w, out.h = h;
    out.px.assign((size_t)w * h * 4, 255);
    const AVPixelFormat fmt = (AVPixelFormat)f->format;
    int sx = 0, sy = 0;   // chroma subsampling shifts of the planar YUV forms
    bool yuv = true, full = f->color_range == AVCOL_RANGE_JPEG;
    switch (fmt) {
        case AV_PIX_FMT_YUVJ420P: full = true; [[fallthrough]];
        case AV_PIX_FMT_YUV420P: sx = sy = 1; break;
        case AV_PIX_FMT_YUVJ422P: full = true; [[fallthrough]];
        case AV_PIX_FMT_YUV422P: sx = 1; break;
        case AV_PIX_FMT_YUVJ440P: full = true; [[fallthrough]];
        case AV_PIX_FMT_YUV440P: sy = 1; break;
        case AV_PIX_FMT_YUVJ444P: full = true; [[fallthrough]];
        case AV_PIX_FMT_YUV444P: break;
        default: yuv = false;
    }
    for (int y = 0; y < h; y++) {
        const uint8_t* s = f->data[0] + (ptrdiff_t)y * f->linesize[0];
        uint8_t* d = &out.px[(size_t)y * w * 4];
        for (int x = 0; x < w; x++, d += 4) {
            if (yuv) {   // JFIF (BT.601); chroma sited between the samples it covers
                auto chroma = [&](int plane) {
                    const int cw = (w + (1 << sx) - 1) >> sx, ch = (h + (1 << sy) - 1) >> sy;
                    float cx = sx ? std::max(0.f, (x - 0.5f) / 2) : (float)x, cy = sy ? std::max(0.f, (y - 0.5f) / 2) : (float)y;
                    int x0 = std::min((int)cx, cw - 1), y0 = std::min((int)cy, ch - 1), x1 = std::min(x0 + 1, cw - 1), y1 = std::min(y0 + 1, ch - 1);
                    float ax = cx - x0, ay = cy - y0;
                    const uint8_t* r0 = f->data[plane] + (ptrdiff_t)y0 * f->linesize[plane];
                    const uint8_t* r1 = f->data[plane] + (ptrdiff_t)y1 * f->linesize[plane];
                    return (r0[x0] * (1 - ax) + r0[x1] * ax) * (1 - ay) + (r1[x0] * (1 - ax) + r1[x1] * ax) * ay - 128;
                };
                float Y = s[x], cb = chroma(1), cr = chroma(2);
                if (!full) Y = (Y - 16) * 255 / 219, cb *= 255.f / 224, cr *= 255.f / 224;
                d[0] = (uint8_t)clamp8((int)lroundf(Y + 1.402f * cr));
                d[1] = (uint8_t)clamp8((int)lroundf(Y - 0.344136f * cb - 0.714136f * cr));
                d[2] = (uint8_t)clamp8((int)lroundf(Y + 1.772f * cb));
                continue;
            }
            switch (fmt) {
                case AV_PIX_FMT_RGB24: d[0] = s[x * 3], d[1] = s[x * 3 + 1], d[2] = s[x * 3 + 2]; break;
                case AV_PIX_FMT_RGBA: memcpy(d, s + x * 4, 4); break;
                case AV_PIX_FMT_RGB48BE: d[0] = s[x * 6], d[1] = s[x * 6 + 2], d[2] = s[x * 6 + 4]; break;
                case AV_PIX_FMT_RGBA64BE: d[0] = s[x * 8], d[1] = s[x * 8 + 2], d[2] = s[x * 8 + 4], d[3] = s[x * 8 + 6]; break;
                case AV_PIX_FMT_GRAY8: d[0] = d[1] = d[2] = s[x]; break;
                case AV_PIX_FMT_GRAY16BE: d[0] = d[1] = d[2] = s[x * 2]; break;
                case AV_PIX_FMT_YA8: d[0] = d[1] = d[2] = s[x * 2], d[3] = s[x * 2 + 1]; break;
                case AV_PIX_FMT_MONOBLACK: d[0] = d[1] = d[2] = (s[x / 8] >> (7 - x % 8) & 1) ? 255 : 0; break;
                case AV_PIX_FMT_PAL8: {   // native-endian ARGB words
                    uint32_t c;
                    memcpy(&c, f->data[1] + s[x] * 4, 4);
                    d[0] = (uint8_t)(c >> 16), d[1] = (uint8_t)(c >> 8), d[2] = (uint8_t)c, d[3] = (uint8_t)(c >> 24);
                    break;
                }
                default: return false;
            }
            if (d[3] != 255)
                for (int k = 0; k < 3; k++) d[k] = (uint8_t)((d[k] * d[3] + 127) / 255);
        }
    }
    return true;
}

Image decode(const std::string& b) {
    Image out;
    const uint8_t* p = (const uint8_t*)b.data();
    AVCodecID id = b.size() > 8 && p[0] == 0x89 && !memcmp(p + 1, "PNG", 3) ? AV_CODEC_ID_PNG
                 : b.size() > 3 && p[0] == 0xff && p[1] == 0xd8 ? AV_CODEC_ID_MJPEG : AV_CODEC_ID_NONE;
    const AVCodec* codec = id == AV_CODEC_ID_NONE ? nullptr : avcodec_find_decoder(id);
    if (!codec || b.size() > (8u << 20)) return out;
    AVCodecContext* c = avcodec_alloc_context3(codec);
    AVPacket* pkt = av_packet_alloc();
    AVFrame* f = av_frame_alloc();
    if (c && pkt && f) {
        c->max_pixels = (int64_t)kMaxSide * kMaxSide;
        c->thread_count = 1;
        if (avcodec_open2(c, codec, nullptr) == 0 && av_new_packet(pkt, (int)b.size()) == 0) {
            memcpy(pkt->data, b.data(), b.size());
            if (avcodec_send_packet(c, pkt) == 0 && avcodec_send_packet(c, nullptr) == 0 && avcodec_receive_frame(c, f) == 0 &&
                f->width > 0 && f->height > 0 && f->width <= kMaxSide && f->height <= kMaxSide && !to_rgba(f, out))
                out = Image();
        }
    }
    av_frame_free(&f);
    av_packet_free(&pkt);
    avcodec_free_context(&c);
    return out;
}

Reply encode_jpeg(const Image& img) {
    Reply r;
    r.status = 503;
    const AVCodec* codec = avcodec_find_encoder(AV_CODEC_ID_MJPEG);
    if (!codec || !img || (img.w & 1) || (img.h & 1)) return r;
    AVCodecContext* c = avcodec_alloc_context3(codec);
    AVPacket* pkt = av_packet_alloc();
    AVFrame* f = av_frame_alloc();
    if (c && pkt && f) {
        c->width = img.w, c->height = img.h;
        c->pix_fmt = AV_PIX_FMT_YUVJ420P;
        c->color_range = AVCOL_RANGE_JPEG;
        c->time_base = {1, 25};
        c->flags |= AV_CODEC_FLAG_QSCALE;
        c->global_quality = FF_QP2LAMBDA * 2;   // about maps.mm's quality 0.85
        c->thread_count = 1;
        f->format = c->pix_fmt, f->width = img.w, f->height = img.h;
        f->color_range = AVCOL_RANGE_JPEG;
        f->quality = c->global_quality;
        if (avcodec_open2(c, codec, nullptr) == 0 && av_frame_get_buffer(f, 0) == 0) {
            for (int y = 0; y < img.h; y += 2)
                for (int x = 0; x < img.w; x += 2) {
                    float cb = 0, cr = 0;
                    for (int dy = 0; dy < 2; dy++)
                        for (int dx = 0; dx < 2; dx++) {
                            const uint8_t* s = &img.px[((size_t)(y + dy) * img.w + x + dx) * 4];
                            float R = s[0], G = s[1], B = s[2];
                            f->data[0][(y + dy) * f->linesize[0] + x + dx] = (uint8_t)clamp8((int)lroundf(0.299f * R + 0.587f * G + 0.114f * B));
                            cb += -0.168736f * R - 0.331264f * G + 0.5f * B;
                            cr += 0.5f * R - 0.418688f * G - 0.081312f * B;
                        }
                    f->data[1][y / 2 * f->linesize[1] + x / 2] = (uint8_t)clamp8((int)lroundf(cb / 4 + 128));
                    f->data[2][y / 2 * f->linesize[2] + x / 2] = (uint8_t)clamp8((int)lroundf(cr / 4 + 128));
                }
            f->pts = 0;
            if (avcodec_send_frame(c, f) == 0 && avcodec_send_frame(c, nullptr) == 0 && avcodec_receive_packet(c, pkt) == 0) {
                r.status = 200;
                r.type = "image/jpeg";
                r.body.assign((const char*)pkt->data, (size_t)pkt->size);
            }
        }
    }
    av_frame_free(&f);
    av_packet_free(&pkt);
    avcodec_free_context(&c);
    return r;
}

#endif

constexpr int kTile = 256;          // Esri tile size; geod scales what it gets
constexpr int kMaxOverzoom = 8;     // levels to climb for a parent tile where the source has none

// The part [x0, x0+w) x [y0, y0+h) of `src` scaled to a kTile square (Catmull-Rom, edges held). The part is
// widened to whole pixels first, as CGImageCreateWithImageInRect does.
Image scale(const Image& src, double x0, double y0, double w, double h) {
    int l = std::max(0, (int)std::floor(x0)), t = std::max(0, (int)std::floor(y0));
    int rt = std::min(src.w, (int)std::ceil(x0 + w)), bt = std::min(src.h, (int)std::ceil(y0 + h));
    Image out;
    if (rt <= l || bt <= t) return out;
    out.w = out.h = kTile;
    out.px.resize((size_t)kTile * kTile * 4);
    auto weights = [](double frac, double* k) {
        double a = frac, a2 = a * a, a3 = a2 * a;
        k[0] = (-a3 + 2 * a2 - a) / 2, k[1] = (3 * a3 - 5 * a2 + 2) / 2, k[2] = (-3 * a3 + 4 * a2 + a) / 2, k[3] = (a3 - a2) / 2;
    };
    for (int y = 0; y < kTile; y++) {
        double sy = t + (y + 0.5) * (bt - t) / kTile - 0.5, wy[4];
        int iy = (int)std::floor(sy);
        weights(sy - iy, wy);
        for (int x = 0; x < kTile; x++) {
            double sx = l + (x + 0.5) * (rt - l) / kTile - 0.5, wx[4], sum[4] = {0, 0, 0, 0};
            int ix = (int)std::floor(sx);
            weights(sx - ix, wx);
            for (int j = 0; j < 4; j++) {
                int py = std::clamp(iy - 1 + j, t, bt - 1);
                for (int i = 0; i < 4; i++) {
                    const uint8_t* s = &src.px[((size_t)py * src.w + std::clamp(ix - 1 + i, l, rt - 1)) * 4];
                    for (int k = 0; k < 4; k++) sum[k] += wx[i] * wy[j] * s[k];
                }
            }
            uint8_t* d = &out.px[((size_t)y * kTile + x) * 4];
            d[3] = (uint8_t)clamp8((int)lround(sum[3]));
            for (int k = 0; k < 3; k++) d[k] = (uint8_t)std::min(clamp8((int)lround(sum[k])), (int)d[3]);
        }
    }
    return out;
}

// Draw premultiplied `top` over `base` (both kTile squares).
void over(Image& base, const Image& top) {
    for (size_t i = 0; i < base.px.size(); i += 4) {
        int keep = 255 - top.px[i + 3];
        for (int k = 0; k < 4; k++) base.px[i + k] = (uint8_t)clamp8(top.px[i + k] + (base.px[i + k] * keep + 127) / 255);
    }
}

// One layer of tile z/x/y as an image: the tile itself, or, where the source has none at that zoom (deep
// zoom in sparse areas), the matching part of the nearest ancestor scaled up. status as fetch().
struct Layer { int status = 404; Image img; std::string raw, type; };
// URLs the source answered 404 for (no tile there): asked again on every pan otherwise, and overzoom climbs
// through them. Bounded; cleared when full.
std::mutex g_miss_mu;
std::set<std::string> g_miss;
const bool g_registered = (util::on_reset([] {
    g_tiles.clear();
    std::lock_guard<std::mutex> l(g_miss_mu);
    g_miss.clear();
}), true);

Reply fetch_tile(const std::string& u) {
    {
        std::lock_guard<std::mutex> l(g_miss_mu);
        if (g_miss.count(u)) { Reply r; r.status = 404; return r; }
    }
    Reply r = fetch(u);
    if (r.status == 404) {
        std::lock_guard<std::mutex> l(g_miss_mu);
        if (g_miss.size() > 20000) g_miss.clear();
        g_miss.insert(u);
    }
    return r;
}

// overzoom = false (overlays: roads, labels): no tile at that zoom means nothing to draw there.
Layer layer(const char* t, long z, long x, long y, bool overzoom = true) {
    Layer L;
    for (int k = 0; k <= (overzoom ? kMaxOverzoom : 0) && k <= z; k++) {
        Reply r = fetch_tile(url(t, z - k, x >> k, y >> k));
        if (r.status == 503) { L.status = 503; return L; }
        if (r.status != 200) continue;
        if (k == 0) { L.status = 200; L.raw = std::move(r.body); L.type = r.type; return L; }
        Image p = decode(r.body);
        if (!p) continue;
        double w = (double)p.w / (1 << k), h = (double)p.h / (1 << k);
        L.img = scale(p, (x & ((1 << k) - 1)) * w, (y & ((1 << k) - 1)) * h, w, h);   // top-left origin
        if (!L.img) continue;
        L.status = 200;
        return L;
    }
    return L;
}
// The layer's picture at kTile size.
const Image& layer_image(Layer& L) {
    if (!L.img && !L.raw.empty()) {
        L.img = decode(L.raw);
        if (L.img && (L.img.w != kTile || L.img.h != kTile)) L.img = scale(L.img, 0, 0, L.img.w, L.img.h);
    }
    return L.img;
}

// RASTER_HYBRID is drawn alone (no satellite layer under it), so a hybrid tile is the satellite image
// with the road and label overlays drawn on top. The three layers are fetched in parallel.
Reply hybrid(long z, long x, long y) {
    const char* srcs[3] = {tmpl(7),
                           "https://server.arcgisonline.com/ArcGIS/rest/services/Reference/World_Transportation/MapServer/tile/{z}/{y}/{x}",
                           tmpl(6)};
    Layer L[3];
    std::thread t[2];
    for (int i = 1; i < 3; i++) {
        auto run = [&, i] {
            try { L[i] = layer(srcs[i], z, x, y, false); } catch (const std::exception&) {}
        };
        try { t[i - 1] = std::thread(run); } catch (const std::exception&) { run(); }   // no host thread (app cap)
    }
    try {
        L[0] = layer(srcs[0], z, x, y, true);
    } catch (...) {
        for (auto& th : t) if (th.joinable()) th.join();
        throw;
    }
    for (auto& th : t) if (th.joinable()) th.join();
    Reply r;
    if (L[0].status != 200 || !layer_image(L[0])) {
        r.status = L[0].status == 503 ? 503 : 404;
        return r;
    }
    Image canvas;
    canvas.w = canvas.h = kTile;
    canvas.px.assign((size_t)kTile * kTile * 4, 0);
    for (auto& l : L)
        if (l.status == 200 && layer_image(l)) over(canvas, l.img);
    return encode_jpeg(canvas);
}

Reply tile(const std::string& qs) {
    long style = qnum(qs, "style"), z = qnum(qs, "z"), x = qnum(qs, "x"), y = qnum(qs, "y");
    const char* t = tmpl((int)style);
    if (!t || z < 0 || x < 0 || y < 0 || z > 22 || x >= (1L << z) || y >= (1L << z)) return {};
    if (style == 6) return hybrid(z, x, y);
    Layer l = layer(t, z, x, y);
    Reply r;
    if (l.status != 200) { r.status = l.status; }
    else if (!l.img) { r.status = 200; r.body = std::move(l.raw); r.type = l.type; }
    else r = encode_jpeg(l.img);
    return r;
}

}  // namespace

Reply answer(const std::string& target, const std::string& body) {
    util::CLocale c_locale;
    std::string path = target.substr(0, target.find('?'));
    std::string qs = path.size() < target.size() ? target.substr(path.size() + 1) : "";
    Reply r;
    if (path.compare(0, 23, "/config/prod-resources-") == 0) {
        static const std::string m = manifest();
        r.status = 200;
        r.type = "application/octet-stream";
        r.body = m;
    } else if (path == "/tile") {
        r = tile(qs);
    } else if (path.size() > 5 && path.compare(path.size() - 5, 5, ".arpc") == 0) {
        if (const char* d = getenv("PURPLISH_MAPS_DUMP")) {
            std::string f = std::string(d) + path + "." + std::to_string(util::now()) + ".bin";
            if (FILE* o = fopen(f.c_str(), "wb")) { fwrite(body.data(), 1, body.size(), o); fclose(o); }
        }
        r = arpc(path, body);
        fprintf(stderr, "[maps] POST %s %zu bytes -> %zu bytes\n", path.c_str(), body.size(), r.body.size());
    }
    // Always logged, sparsely (the phone's run.log is the only way to see it there): the manifest, the
    // first tiles and every failure, then one line per 200 tiles.
    static std::atomic<unsigned> n_tiles{0}, n_fail{0};
    bool is_tile = path == "/tile";
    unsigned n = is_tile ? ++n_tiles : 0;
    if (is_tile && r.status != 200) n_fail++;
    if (log_on() || !is_tile || n <= 3 || r.status != 200 || n % 200 == 0)
        fprintf(stderr, "[maps] GET %s -> %d %zu bytes (tiles %u, failed %u)\n", target.c_str(), r.status, r.body.size(),
                n_tiles.load(), n_fail.load());
    return r;
}

}  // namespace net::maps
