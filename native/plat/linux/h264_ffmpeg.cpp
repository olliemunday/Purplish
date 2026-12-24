// media/h264_host.h on FFmpeg's libavcodec (H.264 and MPEG-4 Part 2), for hosts without VideoToolbox.
//
// The contract wants the picture of the access unit just given, in decode order. libavcodec hands
// pictures out in display order, and its low-delay flag drops the late ones, so the picture is taken
// where the decoder allocates it (get_buffer2) instead: without frame threads it is complete when
// avcodec_send_packet returns. Frames from avcodec_receive_frame are thrown away.
#include "media/h264_host.h"

#if defined(__ANDROID__) && !__has_include(<libavcodec/avcodec.h>)
// The NDK compile check runs without FFmpeg.
#include <cstdio>
#include <mutex>
namespace media::h264 {
namespace {
void stub() {
    static std::once_flag said;
    std::call_once(said, [] { fprintf(stderr, "[android] stub: built without FFmpeg: no video decoding\n"); });
}
}
std::unique_ptr<Decoder> create_h264(const std::vector<Nal>&, const std::vector<Nal>&, int) { stub(); return nullptr; }
std::unique_ptr<Decoder> create_mpeg4(const uint8_t*, size_t, uint32_t, uint32_t) { stub(); return nullptr; }
}
#else

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavutil/log.h>
#include <libavutil/mem.h>
#include <libavutil/pixdesc.h>
}

#include <atomic>
#include <cstdio>
#include <cstring>
#include <mutex>

namespace media::h264 {
namespace {

constexpr uint32_t kMaxSide = 4096;          // the iOS decoders stop well below this
constexpr size_t kMaxAccessUnit = 16u << 20;  // as vxd.cpp's own limit

bool log_allowed() {
    static std::atomic<int> n{0};
    return n.load(std::memory_order_relaxed) < 32 && n.fetch_add(1) < 32;
}

// --- The little of H.264's syntax that libavcodec does not tell us in time: picture size and cropping --

struct Bits {
    const uint8_t* p;
    size_t n, pos = 0;   // pos in bits
    bool bad = false;
    uint32_t u(int bits) {
        uint32_t v = 0;
        while (bits--) {
            if (pos >= n * 8) { bad = true; return 0; }
            v = v << 1 | ((p[pos >> 3] >> (7 - (pos & 7))) & 1);
            pos++;
        }
        return v;
    }
    uint32_t ue() {
        int zeros = 0;
        while (!u(1)) {
            if (bad || ++zeros > 31) { bad = true; return 0; }
        }
        return (uint32_t)((1ull << zeros) - 1 + u(zeros));
    }
    int32_t se() {
        uint32_t v = ue();
        return v & 1 ? (int32_t)(v / 2 + 1) : -(int32_t)(v / 2);
    }
};

// NAL payload without its header byte and emulation prevention bytes, at most `limit` bytes.
std::vector<uint8_t> rbsp(const uint8_t* nal, size_t n, size_t limit) {
    std::vector<uint8_t> o;
    o.reserve(n < limit ? n : limit);
    int zeros = 0;
    for (size_t i = 1; i < n && o.size() < limit; i++) {
        if (zeros >= 2 && nal[i] == 3) { zeros = 0; continue; }
        zeros = nal[i] ? 0 : zeros + 1;
        o.push_back(nal[i]);
    }
    return o;
}

struct SpsInfo {
    bool valid = false;
    uint32_t width = 0, height = 0, crop_left = 0, crop_top = 0;   // cropped size, offsets in luma samples
};

bool parse_sps(const uint8_t* nal, size_t n, uint32_t* id, SpsInfo* out) {
    std::vector<uint8_t> r = rbsp(nal, n, 4096);
    Bits b{r.data(), r.size()};
    uint32_t profile = b.u(8);
    b.u(16);   // constraint flags, level
    *id = b.ue();
    uint32_t chroma = 1;
    switch (profile) {
    case 100: case 110: case 122: case 244: case 44: case 83: case 86: case 118: case 128: case 138: case 139:
    case 134: case 135:
        chroma = b.ue();
        if (chroma == 3) b.u(1);
        b.ue(); b.ue(); b.u(1);
        if (b.u(1)) {   // scaling matrices
            for (int i = 0; i < (chroma != 3 ? 8 : 12) && !b.bad; i++) {
                if (!b.u(1)) continue;
                int last = 8, next = 8;
                for (int j = 0; j < (i < 6 ? 16 : 64) && !b.bad; j++) {
                    if (next) next = (int)((last + (int64_t)b.se() + 256) % 256);
                    if (next) last = next;
                }
            }
        }
        break;
    default: break;
    }
    b.ue();   // log2_max_frame_num
    uint32_t poc = b.ue();
    if (poc == 0) b.ue();
    else if (poc == 1) {
        b.u(1); b.se(); b.se();
        uint32_t cycle = b.ue();
        if (cycle > 255) return false;
        while (cycle-- && !b.bad) b.se();
    }
    b.ue(); b.u(1);   // max_num_ref_frames, gaps allowed
    uint64_t mbw = (uint64_t)b.ue() + 1, mbh = (uint64_t)b.ue() + 1;
    uint32_t frame_mbs_only = b.u(1);
    if (!frame_mbs_only) b.u(1);
    b.u(1);   // direct_8x8_inference
    uint64_t cl = 0, cr = 0, ct = 0, cbot = 0;
    if (b.u(1)) { cl = b.ue(); cr = b.ue(); ct = b.ue(); cbot = b.ue(); }
    if (b.bad || *id >= 32 || chroma > 3 || mbw > kMaxSide / 16 || mbh > kMaxSide / 16) return false;
    uint64_t w = mbw * 16, h = mbh * 16 * (2 - frame_mbs_only);
    uint64_t ux = chroma == 1 || chroma == 2 ? 2 : 1, uy = (chroma == 1 ? 2 : 1) * (2 - frame_mbs_only);
    if (ux * (cl + cr) >= w || uy * (ct + cbot) >= h) return false;
    out->valid = true;
    out->width = (uint32_t)(w - ux * (cl + cr));
    out->height = (uint32_t)(h - uy * (ct + cbot));
    out->crop_left = (uint32_t)(ux * cl);
    out->crop_top = (uint32_t)(uy * ct);
    return true;
}

// --- Decoder ---------------------------------------------------------------------------------------

struct FfDecoder final : Decoder {
    AVCodecContext* ctx = nullptr;
    AVPacket* pkt = nullptr;
    AVFrame* scratch = nullptr;   // the display-order output nobody uses
    AVFrame* cur = nullptr;       // our reference to the picture being returned
    bool h264 = false;
    int nal_len = 4;
    int allocations = 0;          // pictures allocated by the access unit in hand
    bool have_picture = false;
    uint32_t w = 0, h = 0;
    uint32_t crop_left = 0, crop_top = 0;
    SpsInfo sps[32];
    uint8_t pps_sps[256] = {};
    std::vector<uint8_t> in, luma, chroma;
    unsigned failed = 0;

    ~FfDecoder() override {
        avcodec_free_context(&ctx);
        av_packet_free(&pkt);
        av_frame_free(&scratch);
        av_frame_free(&cur);
    }

    uint32_t width() const override { return w; }
    uint32_t height() const override { return h; }

    static int get_buffer(AVCodecContext* c, AVFrame* f, int flags) {
        int r = avcodec_default_get_buffer2(c, f, flags);
        if (r < 0) return r;
        auto* self = (FfDecoder*)c->opaque;
        // H.264 allocates stand-ins for a frame_num gap before the real picture; MPEG-4 allocates
        // stand-ins for missing references after it.
        if (self->h264 || !self->allocations) {
            av_frame_unref(self->cur);
            self->have_picture = false;
            r = av_frame_ref(self->cur, f);
            if (r < 0) return r;
        }
        self->allocations++;
        return 0;
    }

    bool open(AVCodecID id, const std::vector<uint8_t>& extradata) {
        static std::once_flag quiet;
        std::call_once(quiet, [] { av_log_set_level(AV_LOG_FATAL); });
        const char* name = id == AV_CODEC_ID_H264 ? "h264" : "mpeg4";   // by name: never a wrapper decoder
        const AVCodec* codec = avcodec_find_decoder_by_name(name);
        if (!codec) { fprintf(stderr, "[vxd] libavcodec has no %s decoder\n", name); return false; }
        ctx = avcodec_alloc_context3(codec);
        pkt = av_packet_alloc();
        scratch = av_frame_alloc();
        cur = av_frame_alloc();
        if (!ctx || !pkt || !scratch || !cur) return false;
        ctx->opaque = this;
        ctx->get_buffer2 = get_buffer;
        ctx->thread_count = 1;
        ctx->flags |= AV_CODEC_FLAG_LOW_DELAY;   // hold fewer pictures for an output order we ignore
        ctx->err_recognition = AV_EF_CRCCHECK | AV_EF_BITSTREAM | AV_EF_BUFFER | AV_EF_EXPLODE;
        ctx->max_pixels = (int64_t)kMaxSide * kMaxSide;
        if (!extradata.empty()) {
            ctx->extradata = (uint8_t*)av_mallocz(extradata.size() + AV_INPUT_BUFFER_PADDING_SIZE);
            if (!ctx->extradata) return false;
            memcpy(ctx->extradata, extradata.data(), extradata.size());
            ctx->extradata_size = (int)extradata.size();
        }
        if (id == AV_CODEC_ID_MPEG4) { ctx->width = (int)w; ctx->height = (int)h; }
        int e = avcodec_open2(ctx, codec, nullptr);
        if (e < 0) { fprintf(stderr, "[vxd] avcodec_open2(%s): %d\n", name, e); return false; }
        return true;
    }

    bool note_sps(const uint8_t* nal, size_t n, SpsInfo* out) {
        uint32_t id;
        SpsInfo s;
        if (!parse_sps(nal, n, &id, &s)) return false;
        sps[id] = s;
        if (out) *out = s;
        return true;
    }

    void note_pps(const uint8_t* nal, size_t n) {
        std::vector<uint8_t> r = rbsp(nal, n, 16);
        Bits b{r.data(), r.size()};
        uint32_t pps = b.ue(), s = b.ue();
        if (!b.bad && pps < 256 && s < 32) pps_sps[pps] = (uint8_t)s;
    }

    // The crop of the SPS this slice refers to.
    void note_slice(const uint8_t* nal, size_t n) {
        std::vector<uint8_t> r = rbsp(nal, n, 32);
        Bits b{r.data(), r.size()};
        b.ue(); b.ue();
        uint32_t pps = b.ue();
        if (b.bad || pps >= 256) return;
        const SpsInfo& s = sps[pps_sps[pps]];
        if (s.valid) { crop_left = s.crop_left; crop_top = s.crop_top; }
    }

    static void start_code(std::vector<uint8_t>& o, const uint8_t* p, size_t n) {
        static const uint8_t sc[4] = {0, 0, 0, 1};
        o.insert(o.end(), sc, sc + 4);
        o.insert(o.end(), p, p + n);
    }

    // Length-prefixed NALs -> Annex B in `in`. False when a length runs past the end or nothing is left.
    bool to_annexb(const uint8_t* au, size_t n, bool* slices) {
        in.clear();
        *slices = false;
        for (size_t p = 0; p + (size_t)nal_len <= n;) {
            uint32_t len = 0;
            for (int i = 0; i < nal_len; i++) len = len << 8 | au[p + i];
            p += (size_t)nal_len;
            if (len > n - p) return false;
            if (!len) continue;
            const uint8_t* nal = au + p;
            switch (nal[0] & 0x1f) {
            case 1: case 5:
                *slices = true;
                note_slice(nal, len);
                break;
            case 7: note_sps(nal, len, nullptr); break;
            case 8: note_pps(nal, len); break;
            }
            start_code(in, nal, len);
            p += len;
        }
        return !in.empty();
    }

    bool fail(const char* what, int e) {
        failed++;
        if (log_allowed()) fprintf(stderr, "[vxd] decode failed: %s (%d), %u so far\n", what, e, failed);
        return false;
    }

    bool decode(const uint8_t* au, size_t n, Frame* out) override {
        *out = Frame{};
        if (!au || !n || n > kMaxAccessUnit) return fail("no or oversized access unit", 0);
        bool slices = true;
        if (h264) {
            if (!to_annexb(au, n, &slices)) return fail("bad NAL lengths", 0);
        } else {
            in.assign(au, au + n);
        }
        const size_t size = in.size();
        in.resize(size + AV_INPUT_BUFFER_PADDING_SIZE, 0);
        // No buffer reference on the packet, so libavcodec takes its own padded copy.
        pkt->data = in.data();
        pkt->size = (int)size;
        allocations = 0;
        int err = avcodec_send_packet(ctx, pkt);
        for (;;) {
            int r = avcodec_receive_frame(ctx, scratch);
            if (r < 0) {
                if (r != AVERROR(EAGAIN) && r != AVERROR_EOF && !err) err = r;
                break;
            }
            av_frame_unref(scratch);
        }
        if (err < 0) return fail("libavcodec", err);
        if (allocations) have_picture = true;
        // No new picture is right for the second field of a frame (H.264) and for a VOP that is
        // not coded (MPEG-4): the picture in hand is the answer.
        if (!allocations && !(have_picture && slices)) return fail("no picture", 0);
        return emit(out);
    }

    bool emit(Frame* out) {
        const AVFrame* f = cur;
        const bool full = ctx->color_range == AVCOL_RANGE_JPEG || f->format == AV_PIX_FMT_YUVJ420P;
        const bool gray = f->format == AV_PIX_FMT_GRAY8;
        if (f->format != AV_PIX_FMT_YUV420P && f->format != AV_PIX_FMT_YUVJ420P && !gray) {
            const char* name = av_get_pix_fmt_name((AVPixelFormat)f->format);
            if (log_allowed()) fprintf(stderr, "[vxd] pixel format %s not supported\n", name ? name : "?");
            failed++;
            return false;
        }
        const uint32_t cl = h264 ? crop_left : 0, ct = h264 ? crop_top : 0;
        if (ctx->width <= 0 || ctx->height <= 0 || cl + (uint32_t)ctx->width > (uint32_t)f->width ||
            ct + (uint32_t)ctx->height > (uint32_t)f->height || !f->data[0] || (!gray && (!f->data[1] || !f->data[2])))
            return fail("picture size", 0);
        w = (uint32_t)ctx->width;
        h = (uint32_t)ctx->height;
        const size_t cw = (w + 1) / 2, ch = (h + 1) / 2;
        const uint8_t* y = f->data[0] + (size_t)ct * f->linesize[0] + cl;
        size_t ystride = (size_t)f->linesize[0];
        if (full) {   // the guest's surfaces are video range
            ystride = (w + 63) & ~(size_t)63;
            luma.resize(ystride * h);
            uint8_t lut[256];
            for (int i = 0; i < 256; i++) lut[i] = (uint8_t)(16 + (i * 219 + 127) / 255);
            for (size_t r = 0; r < h; r++) {
                const uint8_t* s = y + r * (size_t)f->linesize[0];
                uint8_t* d = luma.data() + r * ystride;
                for (size_t x = 0; x < w; x++) d[x] = lut[s[x]];
            }
            y = luma.data();
        }
        const size_t cstride = (cw * 2 + 63) & ~(size_t)63;
        chroma.resize(cstride * ch);
        if (gray) {
            memset(chroma.data(), 128, chroma.size());
        } else {
            uint8_t lut[256];
            if (full)
                for (int i = 0; i < 256; i++) lut[i] = (uint8_t)(128 + ((i - 128) * 224 + (i >= 128 ? 127 : -127)) / 255);
            for (size_t r = 0; r < ch; r++) {
                const uint8_t* u = f->data[1] + (ct / 2 + r) * (size_t)f->linesize[1] + cl / 2;
                const uint8_t* v = f->data[2] + (ct / 2 + r) * (size_t)f->linesize[2] + cl / 2;
                uint8_t* d = chroma.data() + r * cstride;
                if (full) {
                    for (size_t x = 0; x < cw; x++) { d[2 * x] = lut[u[x]]; d[2 * x + 1] = lut[v[x]]; }
                } else {
                    for (size_t x = 0; x < cw; x++) { d[2 * x] = u[x]; d[2 * x + 1] = v[x]; }
                }
            }
        }
        out->plane[0] = y;
        out->plane[1] = chroma.data();
        out->stride[0] = ystride;
        out->stride[1] = cstride;
        out->width = w;
        out->height = h;
        return true;
    }
};

}  // namespace

std::unique_ptr<Decoder> create_h264(const std::vector<Nal>& sps, const std::vector<Nal>& pps, int nal_length_size) {
    if (nal_length_size < 1 || nal_length_size > 4 || sps.empty() || pps.empty()) {
        fprintf(stderr, "[vxd] H.264 config: sps %zu pps %zu NAL length %d\n", sps.size(), pps.size(), nal_length_size);
        return nullptr;
    }
    auto d = std::make_unique<FfDecoder>();
    d->h264 = true;
    d->nal_len = nal_length_size;
    std::vector<uint8_t> extra;
    SpsInfo first;
    for (const Nal& n : sps) {
        if (n.size() < 4 || n.size() > 4096 || (n[0] & 0x1f) != 7 ||
            !d->note_sps(n.data(), n.size(), first.valid ? nullptr : &first)) {
            fprintf(stderr, "[vxd] H.264 config: bad SPS (%zu bytes)\n", n.size());
            return nullptr;
        }
        FfDecoder::start_code(extra, n.data(), n.size());
    }
    for (const Nal& n : pps) {
        if (n.size() < 2 || n.size() > 4096 || (n[0] & 0x1f) != 8) {
            fprintf(stderr, "[vxd] H.264 config: bad PPS (%zu bytes)\n", n.size());
            return nullptr;
        }
        d->note_pps(n.data(), n.size());
        FfDecoder::start_code(extra, n.data(), n.size());
    }
    d->w = first.width;
    d->h = first.height;
    d->crop_left = first.crop_left;
    d->crop_top = first.crop_top;
    if (!d->open(AV_CODEC_ID_H264, extra)) return nullptr;
    return d;
}

std::unique_ptr<Decoder> create_mpeg4(const uint8_t* vol, size_t n, uint32_t width, uint32_t height) {
    if (width > kMaxSide || height > kMaxSide || n > 65536 || (n && !vol)) {
        fprintf(stderr, "[vxd] MPEG-4 config: %ux%u, %zu bytes\n", width, height, n);
        return nullptr;
    }
    auto d = std::make_unique<FfDecoder>();
    d->w = width;
    d->h = height;
    std::vector<uint8_t> extra;
    if (n) extra.assign(vol, vol + n);
    if (!d->open(AV_CODEC_ID_MPEG4, extra)) return nullptr;
    return d;
}

}  // namespace media::h264
#endif
