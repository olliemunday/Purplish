// The host side of the guest's camera off Apple (Apple: camera_host.mm). There is no host camera here, so the
// preview is camera.cpp's test pattern; stills and pictures (JPEG, PNG) go through libavcodec instead of ImageIO.
#include "media/camera.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>

#if defined(__ANDROID__) && !__has_include(<libavcodec/avcodec.h>)
#define PURPLISH_NO_FFMPEG 1
#else
extern "C" {
#include <libavcodec/avcodec.h>
#include <libavutil/pixdesc.h>
}
#endif

namespace media::camera {

bool start(bool, int, int) { return false; }
void stop() {}
bool frame(int, int, std::vector<uint8_t>&, std::vector<uint8_t>&) { return false; }

#ifdef PURPLISH_NO_FFMPEG

static void stub() {
    static int said;
    if (!__atomic_exchange_n(&said, 1, __ATOMIC_RELAXED))
        fprintf(stderr, "[android] stub: built without FFmpeg: no camera JPEG\n");
}
bool jpeg(const uint8_t*, size_t, const uint8_t*, size_t, int, int, bool, float, std::vector<uint8_t>&) { stub(); return false; }
bool decode(const uint8_t*, size_t, int, int, std::vector<uint8_t>&) { stub(); return false; }

#else

namespace {
constexpr int kMaxSide = 8192;
constexpr int64_t kMaxPixels = 40'000'000;   // a decoded picture is 4 bytes a pixel

struct Codec {
    AVCodecContext* c = nullptr;
    AVPacket* pkt = av_packet_alloc();
    AVFrame* f = av_frame_alloc();
    explicit Codec(const AVCodec* codec) : c(codec ? avcodec_alloc_context3(codec) : nullptr) {}
    ~Codec() {
        av_frame_free(&f);
        av_packet_free(&pkt);
        avcodec_free_context(&c);
    }
    bool ok() const { return c && pkt && f; }
};

// The weights that resample `from` samples to `to`: a tent as wide as one source step (bilinear going up,
// an average going down).
struct Taps {
    std::vector<int> first, count;
    std::vector<float> weight;
    size_t width = 0;
    Taps(int from, int to) : first(to), count(to) {
        const float step = (float)from / (float)to, radius = std::max(1.0f, step);
        width = (size_t)std::ceil(radius) * 2 + 1;
        weight.assign(width * (size_t)to, 0.0f);
        for (int i = 0; i < to; i++) {
            const float centre = ((float)i + 0.5f) * step - 0.5f;
            const int lo = std::max(0, (int)std::ceil(centre - radius)), hi = std::min(from - 1, (int)std::floor(centre + radius));
            float* w = &weight[width * (size_t)i];
            float sum = 0;
            int n = 0;
            for (int s = lo; s <= hi && (size_t)n < width; s++, n++) sum += w[n] = std::max(0.0f, 1.0f - std::fabs((float)s - centre) / radius);
            first[i] = lo;
            count[i] = n;
            if (sum > 0)
                for (int k = 0; k < n; k++) w[k] /= sum;
            else {   // past an edge: the nearest sample
                first[i] = std::clamp((int)std::lround(centre), 0, from - 1);
                count[i] = 1;
                w[0] = 1;
            }
        }
    }
};

// A decoded picture as R,G,B,X with transparency over black (what ImageIO draws into an opaque bitmap).
bool toRGBX(const AVFrame* f, std::vector<uint8_t>& out) {
    const AVPixelFormat fmt = (AVPixelFormat)f->format;
    const AVPixFmtDescriptor* d = av_pix_fmt_desc_get(fmt);
    if (!d || (d->flags & (AV_PIX_FMT_FLAG_HWACCEL | AV_PIX_FMT_FLAG_FLOAT | AV_PIX_FMT_FLAG_BAYER))) return false;
    const int w = f->width, h = f->height;
    const bool palette = d->flags & AV_PIX_FMT_FLAG_PAL;
    const bool rgb = !palette && (d->flags & AV_PIX_FMT_FLAG_RGB);
    const bool alpha = d->flags & AV_PIX_FMT_FLAG_ALPHA;
    const bool gray = !palette && !rgb && d->nb_components < 3;
    const bool full = f->color_range == AVCOL_RANGE_JPEG || fmt == AV_PIX_FMT_YUVJ420P || fmt == AV_PIX_FMT_YUVJ422P ||
                      fmt == AV_PIX_FMT_YUVJ444P || fmt == AV_PIX_FMT_YUVJ440P || fmt == AV_PIX_FMT_YUVJ411P;
    const int ncomp = palette ? 1 : std::min<int>(d->nb_components, 4);
    const uint8_t* data[4] = {f->data[0], f->data[1], f->data[2], f->data[3]};
    const int lines[4] = {f->linesize[0], f->linesize[1], f->linesize[2], f->linesize[3]};
    std::vector<uint16_t> row[4];
    for (auto& r : row) r.assign((size_t)w, 0);
    out.assign((size_t)w * h * 4, 255);
    for (int y = 0; y < h; y++) {
        for (int c = 0; c < ncomp; c++) {
            const bool chroma = !rgb && !gray && !palette && (c == 1 || c == 2);
            av_read_image_line2(row[c].data(), data, lines, d, 0, chroma ? y >> d->log2_chroma_h : y, c,
                                chroma ? -((-w) >> d->log2_chroma_w) : w, 0, 2);
        }
        auto value = [&](int c, int x) {   // 0..255
            const int depth = d->comp[c].depth;
            const float v = (float)row[c][(size_t)x];
            return depth == 8 ? v : v * 255.0f / (float)((1 << depth) - 1);
        };
        uint8_t* o = &out[(size_t)y * w * 4];
        for (int x = 0; x < w; x++, o += 4) {
            float r, g, b, a = 255;
            if (palette) {   // data[1]: 256 native-endian ARGB words
                uint32_t c;
                memcpy(&c, f->data[1] + 4 * (size_t)(row[0][(size_t)x] & 255), 4);
                a = (float)(c >> 24), r = (float)(c >> 16 & 255), g = (float)(c >> 8 & 255), b = (float)(c & 255);
            } else if (rgb) {
                r = value(0, x), g = value(1, x), b = value(2, x);
                if (alpha) a = value(3, x);
            } else if (gray) {
                r = value(0, x);
                if (fmt == AV_PIX_FMT_MONOWHITE) r = 255 - r;
                g = b = r;
                if (alpha) a = value(1, x);
            } else {   // JFIF: BT.601
                const int cx = x >> d->log2_chroma_w;
                float Y = value(0, x), cb = value(1, cx) - 128, cr = value(2, cx) - 128;
                if (!full) Y = (Y - 16) * 255 / 219, cb *= 255.f / 224, cr *= 255.f / 224;
                r = Y + 1.402f * cr, g = Y - 0.344136f * cb - 0.714136f * cr, b = Y + 1.772f * cb;
                if (alpha) a = value(3, x);
            }
            if (a < 255) r *= a / 255, g *= a / 255, b *= a / 255;
            o[0] = (uint8_t)std::clamp((int)std::lround(r), 0, 255);
            o[1] = (uint8_t)std::clamp((int)std::lround(g), 0, 255);
            o[2] = (uint8_t)std::clamp((int)std::lround(b), 0, 255);
        }
    }
    return true;
}

void resize(const std::vector<uint8_t>& in, int sw, int sh, int w, int h, std::vector<uint8_t>& out) {
    const Taps across(sw, w), down(sh, h);
    std::vector<float> mid((size_t)w * sh * 3);
    for (int y = 0; y < sh; y++)
        for (int x = 0; x < w; x++) {
            const float* k = &across.weight[across.width * (size_t)x];
            const uint8_t* p = &in[((size_t)y * sw + across.first[x]) * 4];
            float v[3] = {0, 0, 0};
            for (int i = 0; i < across.count[x]; i++, p += 4)
                for (int c = 0; c < 3; c++) v[c] += k[i] * p[c];
            memcpy(&mid[((size_t)y * w + x) * 3], v, sizeof v);
        }
    out.assign((size_t)w * h * 4, 255);
    for (int y = 0; y < h; y++) {
        const float* k = &down.weight[down.width * (size_t)y];
        for (int x = 0; x < w; x++) {
            float v[3] = {0, 0, 0};
            for (int i = 0; i < down.count[y]; i++)
                for (int c = 0; c < 3; c++) v[c] += k[i] * mid[((size_t)(down.first[y] + i) * w + x) * 3 + c];
            uint8_t* o = &out[((size_t)y * w + x) * 4];
            for (int c = 0; c < 3; c++) o[c] = (uint8_t)std::clamp((int)std::lround(v[c]), 0, 255);
        }
    }
}
}  // namespace

bool jpeg(const uint8_t* y, size_t yRow, const uint8_t* uv, size_t uvRow, int w, int h, bool fullRange, float quality,
          std::vector<uint8_t>& out) {
    if (!y || w <= 0 || h <= 0 || w > kMaxSide || h > kMaxSide) return false;
    const AVCodec* codec = avcodec_find_encoder(AV_CODEC_ID_MJPEG);
    Codec e(codec);
    if (!e.ok()) {
        static const bool said = fprintf(stderr, "[camera] no JPEG encoder in libavcodec\n") > 0;
        (void)said;
        return false;
    }
    const int q = std::clamp((int)std::lround((1.0f - quality) * 20), 1, 31);   // 0.9 -> quantiser 2
    e.c->width = w, e.c->height = h;
    e.c->pix_fmt = AV_PIX_FMT_YUVJ420P;                            // 4:2:0 from either source, as ImageIO writes
    e.c->color_range = AVCOL_RANGE_JPEG;
    e.c->time_base = {1, 25};
    e.c->sample_aspect_ratio = {1, 1};                             // writes the JFIF header
    e.c->flags |= AV_CODEC_FLAG_QSCALE | AV_CODEC_FLAG_BITEXACT;  // bit exact: no comment naming the library
    e.c->global_quality = FF_QP2LAMBDA * q;
    e.c->qmin = 1;
    e.c->thread_count = 1;
    e.f->format = e.c->pix_fmt, e.f->width = w, e.f->height = h;
    e.f->color_range = AVCOL_RANGE_JPEG;
    e.f->sample_aspect_ratio = {1, 1};
    e.f->quality = e.c->global_quality;
    if (avcodec_open2(e.c, codec, nullptr) < 0 || av_frame_get_buffer(e.f, 0) < 0) return false;

    // To the full range JPEG stores (BT.601, the reading camera_host.mm converts to RGB with).
    uint8_t luma[256], chroma[256];
    for (int v = 0; v < 256; v++) {
        luma[v] = (uint8_t)(fullRange ? v : std::clamp((int)std::lround((v - 16) * 255.0 / 219), 0, 255));
        chroma[v] = (uint8_t)(fullRange ? v : std::clamp((int)std::lround((v - 128) * 255.0 / 224) + 128, 0, 255));
    }
    const int cw = (w + 1) / 2, ch = (h + 1) / 2;
    if (uv) {
        for (int r = 0; r < h; r++) {
            uint8_t* o = e.f->data[0] + (size_t)r * e.f->linesize[0];
            for (int x = 0; x < w; x++) o[x] = luma[y[(size_t)r * yRow + x]];
        }
        for (int r = 0; r < ch; r++) {
            const uint8_t* s = uv + (size_t)r * uvRow;
            uint8_t* cb = e.f->data[1] + (size_t)r * e.f->linesize[1];
            uint8_t* cr = e.f->data[2] + (size_t)r * e.f->linesize[2];
            for (int x = 0; x < cw; x++) cb[x] = chroma[s[x * 2]], cr[x] = chroma[s[x * 2 + 1]];
        }
    } else {   // 'yuvs': Y Cb Y Cr, a chroma pair for every row
        for (int r = 0; r < h; r++) {
            const uint8_t* s = y + (size_t)r * yRow;
            uint8_t* o = e.f->data[0] + (size_t)r * e.f->linesize[0];
            for (int x = 0; x < w; x++) o[x] = luma[s[x * 2]];
        }
        for (int r = 0; r < ch; r++) {
            const uint8_t* a = y + (size_t)(2 * r) * yRow;
            const uint8_t* b = y + (size_t)std::min(2 * r + 1, h - 1) * yRow;
            uint8_t* cb = e.f->data[1] + (size_t)r * e.f->linesize[1];
            uint8_t* cr = e.f->data[2] + (size_t)r * e.f->linesize[2];
            for (int x = 0; x < cw; x++)
                cb[x] = chroma[(a[x * 4 + 1] + b[x * 4 + 1] + 1) / 2], cr[x] = chroma[(a[x * 4 + 3] + b[x * 4 + 3] + 1) / 2];
        }
    }
    e.f->pts = 0;
    if (avcodec_send_frame(e.c, e.f) < 0 || avcodec_send_frame(e.c, nullptr) < 0 || avcodec_receive_packet(e.c, e.pkt) < 0 ||
        e.pkt->size <= 0)
        return false;
    out.assign(e.pkt->data, e.pkt->data + e.pkt->size);
    return true;
}

bool decode(const uint8_t* file, size_t len, int w, int h, std::vector<uint8_t>& rgbx) {
    if (!file || len < 8 || w <= 0 || h <= 0 || w > kMaxSide || h > kMaxSide) return false;
    const AVCodecID id = !memcmp(file, "\x89PNG", 4)          ? AV_CODEC_ID_PNG
                         : file[0] == 0xff && file[1] == 0xd8 ? AV_CODEC_ID_MJPEG
                                                              : AV_CODEC_ID_NONE;
    const AVCodec* codec = id == AV_CODEC_ID_NONE ? nullptr : avcodec_find_decoder(id);
    Codec d(codec);
    if (!d.ok()) return false;
    d.c->max_pixels = kMaxPixels;
    d.c->thread_count = 1;
    len = std::min<size_t>(len, 32u << 20);   // the guest hands over the rest of a surface; the file ends before it
    if (avcodec_open2(d.c, codec, nullptr) < 0 || av_new_packet(d.pkt, (int)len) < 0) return false;   // padded
    memcpy(d.pkt->data, file, len);
    if (avcodec_send_packet(d.c, d.pkt) < 0 || avcodec_send_packet(d.c, nullptr) < 0 || avcodec_receive_frame(d.c, d.f) < 0)
        return false;
    if (d.f->width <= 0 || d.f->height <= 0 || (int64_t)d.f->width * d.f->height > kMaxPixels ||
        (int64_t)w * d.f->height > kMaxPixels)   // resize()'s working rows
        return false;
    std::vector<uint8_t> full;
    if (!toRGBX(d.f, full)) return false;
    if (d.f->width == w && d.f->height == h) rgbx.swap(full);
    else resize(full, d.f->width, d.f->height, w, h, rgbx);
    return true;
}

#endif
}  // namespace media::camera
