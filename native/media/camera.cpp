// AppleH1CamIn: the host side of media/guest/purplishcam.c, the iOS 6 camera capture plugin. Struct methods:
//   sel 0 start in {'PCM1', front (0/1), width, height}. out {status (0 = ok)}.
//   sel 1 frame in {pixel format ('420v'), then per plane (2) {base, bytes per row, width, height}}: writes the
//               newest picture into the guest's planes. out {status (0 = written), frame number}.
//   sel 2 stop
//   sel 3 log   in: text from the plugin (unhandled properties).
//   sel 4 board out {5 = iPhone 5, 41 = iPhone 4S, 78 = iPod touch 5G, else 4}: which cameras to describe.
#include "media/camera.h"

#include "gfx/gfx.h"
#include "kern/iokit/user_client.h"
#include "profile/profile.h"

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <vector>

namespace media {

// Moving colour bars: the picture when the host has no camera (headless runs, permission refused).
void testPattern(int w, int h, uint32_t n, bool front, std::vector<uint8_t>& y, std::vector<uint8_t>& uv) {
    static const uint8_t bars[8][3] = {{235, 128, 128}, {210, 16, 146}, {170, 166, 16}, {145, 54, 34},
                                       {106, 202, 222}, {81, 90, 240}, {41, 240, 110}, {16, 128, 128}};
    y.resize((size_t)w * h);
    uv.resize((size_t)w * ((h + 1) / 2));
    for (int r = 0; r < h; r++)
        for (int x = 0; x < w; x++) y[(size_t)r * w + x] = bars[(x * 8 / w + (front ? 4 : 0)) & 7][0];
    for (int r = 0; r < (h + 1) / 2; r++)
        for (int x = 0; x + 1 < w; x += 2) {
            const uint8_t* b = bars[(x * 8 / w + (front ? 4 : 0)) & 7];
            uv[(size_t)r * w + x] = b[1];
            uv[(size_t)r * w + x + 1] = b[2];
        }
    for (int r = 0; r < h / 6; r++) memset(&y[(size_t)r * w], 16, w / 10);   // a dark block at the sensor's top left
    int top = (int)(n * 8 % (uint32_t)h);   // a white line that moves, to show frames arrive
    for (int r = top; r < std::min(h, top + 8); r++) memset(&y[(size_t)r * w], 235, w);
}

namespace {
using namespace kern::iokit;

struct CameraClient : UserClient {
    int width = 0, height = 0;
    bool front = false, host_cam = false;
    uint32_t frames = 0;
    std::vector<uint8_t> y, uv;

    ~CameraClient() override { stop(); }
    void stop() {
        if (host_cam) camera::stop();
        host_cam = false;
        if (frames) fprintf(stderr, "[camera] %s stopped after %u frames\n", front ? "front" : "back", frames);
        frames = 0;
    }

    int externalMethod(uint32_t sel, const uint64_t*, uint32_t, const void* sin, size_t sinSize, uint64_t*, uint32_t* nout,
                       void* sout, size_t* soutSize) override {
        const uint32_t* w = (const uint32_t*)sin;
        uint32_t* o = (uint32_t*)sout;
        if (nout) *nout = 0;
        size_t outMax = soutSize ? *soutSize : 0;
        if (soutSize) *soutSize = 0;
        if (sel == 3) {
            fprintf(stderr, "[camera] guest: %.*s\n", (int)std::min<size_t>(sinSize, 160), (const char*)sin);
            return kIOReturnSuccess;
        }
        if (sel == 2) { stop(); return kIOReturnSuccess; }
        if (sel == 4 && o && outMax >= 4) {
            const std::string id = profile::dev().id;   // board for the guest's format table (purplishcam.c)
            o[0] = id == "n41ap" ? 5 : id == "n94ap" ? 41 : id == "n78ap" ? 78 : id == "n81ap" ? 81 : id == "n71ap" ? 71 : 4;
            *soutSize = 4;
            return kIOReturnSuccess;
        }
        if (sel == 0 && sinSize >= 16 && o && outMax >= 4 && w[0] == 0x50434d31) {
            stop();
            front = w[1] != 0;
            width = (int)w[2];
            height = (int)w[3];
            bool ok = width > 0 && height > 0 && width <= 4096 && height <= 4096 && !(width & 1);
            if (ok) host_cam = camera::start(front, width, height);
            fprintf(stderr, "[camera] start %s %dx%d: %s\n", front ? "front" : "back", width, height,
                    !ok ? "bad size" : host_cam ? "host camera" : "test pattern");
            o[0] = ok ? 0 : 1;
            *soutSize = 4;
            return kIOReturnSuccess;
        }
        // sel 5 = sel 1 for a 64-bit guest: in {fmt, 0, per plane (2) {base lo, base hi, bytes per row, width, height, 0}}.
        if ((sel == 1 && sinSize >= 36 && o && outMax >= 8) || (sel == 5 && sinSize >= 56 && o && outMax >= 8)) {
            o[0] = 1;
            o[1] = frames;
            *soutSize = 8;
            if (!width || !host || !host->write) return kIOReturnSuccess;
            int fw = width, fh = height;   // the picture's size (a 64-bit guest's outputs have their own)
            if (!host_cam || !camera::frame(width, height, y, uv)) {
                if (host_cam) return kIOReturnSuccess;   // no picture yet
                {   // 64-bit guest (multi-stream outputs): the pattern at the size of the buffer it is written to
                    if (sel == 5 && w[5] > 0 && w[6] > 0 && w[5] <= 8192 && w[6] <= 8192 && !(w[5] & 1)) fw = (int)w[5], fh = (int)w[6];
                    testPattern(fw, fh, frames, front, y, uv);
                }
            }
            // Per plane i: base (guest address; a 64-bit va keeps the offset in its low 32 bits), bytes per row, rows.
            const uint32_t* pl = w + 1;
            auto field = [&](int i, int k) { return sel == 5 ? pl[1 + 6 * i + (k ? k + 1 : 0)] : pl[4 * i + k]; };
            auto plane = [&](int i, const std::vector<uint8_t>& src, size_t rowBytes, size_t rows) {
                uint32_t base = field(i, 0), bpr = field(i, 1);
                rows = std::min<size_t>(rows, field(i, 3));
                size_t n = std::min<size_t>(rowBytes, bpr);
                if (!base) return false;
                for (size_t r = 0; r < rows; r++)
                    if (!host->write(base + (uint32_t)(r * bpr), src.data() + r * rowBytes, n)) return false;
                return true;
            };
            if (plane(0, y, (size_t)fw, (size_t)fh) && plane(1, uv, (size_t)fw, (size_t)(fh + 1) / 2)) {
                o[0] = 0;
                o[1] = ++frames;
                if (frames == 1 || frames % 60 == 0) fprintf(stderr, "[camera] %u frames\n", frames);
            } else {
                static int warned;
                if (warned++ < 4) fprintf(stderr, "[camera] plane write failed (%x %u, %x %u)\n", pl[0], pl[1], pl[4], pl[5]);
            }
            return kIOReturnSuccess;
        }
        return kIOReturnUnsupported;
    }
};

// The JPEG hardware a still is written with (Celestial). Scalar 2 (no arguments), then struct 3: 88 bytes in
// {source id, source size, destination id, destination size, 0, width, height, level, ...}, 88 bytes out with the
// JPEG's length in w4; the file goes to the destination surface. Decode: see decode() below.
struct JpegClient : UserClient {
    std::shared_ptr<gfx::Gfx> g;
    explicit JpegClient(std::shared_ptr<gfx::Gfx> gg) : g(std::move(gg)) {}

    bool encode(const uint32_t* w, uint32_t& length) {
        gfx::Surface s, d;
        {
            std::lock_guard<std::mutex> lk(g->mu);
            auto ps = g->find(w[0]);
            auto pd = g->find(w[2]);
            if (!ps || !pd) return false;
            s = *ps;
            d = *pd;
        }
        if (!s.hasHost() || !d.hasHost()) return false;
        // 4:2:2 'yuvs' / 'yuvf' (what Celestial converts a still to), or bi-planar 4:2:0.
        bool packed = s.pixelFormat == 0x79757673 || s.pixelFormat == 0x79757666;
        bool full = s.pixelFormat == 0x79757666 || s.pixelFormat == 0x34323066;
        uint32_t wd = w[5], ht = w[6];
        if (!wd || !ht || wd > 8192 || ht > 8192 || d.offset >= d.stateOff) return false;
        const uint8_t *y = nullptr, *uv = nullptr;
        size_t yRow = 0, uvRow = 0;
        if (packed) {
            if (wd > s.width || ht > s.height || (uint64_t)(wd + 1) / 2 * 4 > s.bytesPerRow ||
                (uint64_t)s.offset + (uint64_t)s.bytesPerRow * s.height > s.stateOff)
                return false;
            y = s.hostBase() + s.offset;
            yRow = s.bytesPerRow;
        } else {
            if (s.planes.size() < 2) return false;
            const auto& Y = s.planes[0];
            const auto& C = s.planes[1];
            if (wd > Y.width || ht > Y.height || Y.width > Y.bytesPerRow || C.bytesPerRow < (wd + 1) / 2 * 2 ||
                (uint64_t)Y.offset + (uint64_t)Y.bytesPerRow * Y.height > s.stateOff ||
                (uint64_t)C.offset + (uint64_t)C.bytesPerRow * ((Y.height + 1) / 2) > s.stateOff)
                return false;
            y = s.hostBase() + Y.offset;
            uv = s.hostBase() + C.offset;
            yRow = Y.bytesPerRow;
            uvRow = C.bytesPerRow;
        }
        std::vector<uint8_t> out;
        if (!camera::jpeg(y, yRow, uv, uvRow, (int)wd, (int)ht, full, 0.9f, out) || out.size() > d.stateOff - d.offset)
            return false;
        memcpy(d.hostBase() + d.offset, out.data(), out.size());
        length = (uint32_t)out.size();
        std::lock_guard<std::mutex> lk(g->mu);
        if (auto pd = g->find(w[2])) { pd->seed++; g->writeState(*pd); }
        return true;
    }

    // Decode (scalar 0, then struct 1, same 88-byte layout as encode): the JPEG file in the source surface, decoded
    // and scaled to width x height into the destination surface in its own pixel format (Cover Flow: bi-planar 4:2:0,
    // 608x608 for a 600x600 cover). Celestial has no software fallback on this path (MPPipelineJPEGDecoder ->
    // FigCreateIOSurfaceFromJPEG), so a refusal left every Cover Flow cover a placeholder.
    bool decode(const uint32_t* w) {
        gfx::Surface s, d;
        {
            std::lock_guard<std::mutex> lk(g->mu);
            auto ps = g->find(w[0]);
            auto pd = g->find(w[2]);
            if (!ps || !pd) return false;
            s = *ps;
            d = *pd;
        }
        const uint8_t* file = nullptr;
        size_t len = 0;
        if (s.hasHost() && s.offset < s.stateOff) {
            file = s.hostBase() + s.offset;
            len = s.stateOff - s.offset;
        } else if (s.wrapAlias && s.wrapDelta < s.wrapAliasLen) {
            file = s.wrapAlias.get() + s.wrapDelta;
            len = s.wrapAliasLen - s.wrapDelta;
        }
        if (w[1]) len = std::min<size_t>(len, w[1]);
        int wd = (int)w[5], ht = (int)w[6];
        if (!file || !len || !d.hasHost() || wd <= 0 || ht <= 0 || wd > 8192 || ht > 8192) return false;
        uint8_t* base = d.hostBase();
        const uint32_t pf = d.pixelFormat;
        const bool full = pf == 0x34323066 || pf == 0x79757666;   // '420f' / 'yuvf'
        auto inside = [&](uint64_t off, uint64_t row, uint64_t rows) { return off + row * rows <= d.stateOff; };
        std::vector<uint8_t> rgb;
        auto yuv = [&](const uint8_t* p, int& Y, int& U, int& V) {   // BT.601
            int r = p[0], gg = p[1], b = p[2];
            if (full) {
                Y = (77 * r + 150 * gg + 29 * b + 128) >> 8;
                U = ((-43 * r - 85 * gg + 128 * b + 128) >> 8) + 128;
                V = ((128 * r - 107 * gg - 21 * b + 128) >> 8) + 128;
            } else {
                Y = ((66 * r + 129 * gg + 25 * b + 128) >> 8) + 16;
                U = ((-38 * r - 74 * gg + 112 * b + 128) >> 8) + 128;
                V = ((112 * r - 94 * gg - 18 * b + 128) >> 8) + 128;
            }
            Y = std::clamp(Y, 0, 255); U = std::clamp(U, 0, 255); V = std::clamp(V, 0, 255);
        };
        if (d.planes.size() >= 2) {   // bi-planar 4:2:0: Y, then interleaved CbCr at half size
            const auto& P = d.planes[0];
            const auto& C = d.planes[1];
            wd = std::min<int>(wd, (int)P.width); ht = std::min<int>(ht, (int)P.height);
            if (!inside(P.offset, P.bytesPerRow, ht) || !inside(C.offset, C.bytesPerRow, (ht + 1) / 2) ||
                P.bytesPerRow < (uint32_t)wd || C.bytesPerRow < (uint32_t)(wd + 1) / 2 * 2)
                return false;
            if (!camera::decode(file, len, wd, ht, rgb)) return false;
            for (int r = 0; r < ht; r++)
                for (int x = 0; x < wd; x++) {
                    int Y, U, V;
                    yuv(&rgb[((size_t)r * wd + x) * 4], Y, U, V);
                    base[P.offset + (size_t)r * P.bytesPerRow + x] = (uint8_t)Y;
                    if (!(r & 1) && !(x & 1)) {
                        uint8_t* c = base + C.offset + (size_t)(r / 2) * C.bytesPerRow + x;
                        c[0] = (uint8_t)U; c[1] = (uint8_t)V;
                    }
                }
        } else if (pf == 0x79757673 || pf == 0x79757666 || pf == 0x32767579) {   // 'yuvs' / 'yuvf' (Y Cb Y Cr), '2vuy' (Cb Y Cr Y)
            wd = std::min<int>(wd, (int)d.width); ht = std::min<int>(ht, (int)d.height);
            if (!inside(d.offset, d.bytesPerRow, ht) || d.bytesPerRow < (uint32_t)(wd + 1) / 2 * 4) return false;
            if (!camera::decode(file, len, wd, ht, rgb)) return false;
            const bool cbFirst = pf == 0x32767579;
            for (int r = 0; r < ht; r++)
                for (int x = 0; x < wd; x++) {
                    int Y, U, V;
                    yuv(&rgb[((size_t)r * wd + x) * 4], Y, U, V);
                    uint8_t* q = base + d.offset + (size_t)r * d.bytesPerRow + (size_t)(x & ~1) * 2;
                    q[cbFirst ? 1 + (x & 1) * 2 : (x & 1) * 2] = (uint8_t)Y;
                    if (!(x & 1)) { q[cbFirst ? 0 : 1] = (uint8_t)U; q[cbFirst ? 2 : 3] = (uint8_t)V; }
                }
        } else if (d.bytesPerElement == 4) {   // 32-bit: 'BGRA' (memory order B G R A) unless 'RGBA'
            wd = std::min<int>(wd, (int)d.width); ht = std::min<int>(ht, (int)d.height);
            if (!inside(d.offset, d.bytesPerRow, ht) || d.bytesPerRow < (uint32_t)wd * 4) return false;
            if (!camera::decode(file, len, wd, ht, rgb)) return false;
            const bool rgba = pf == 0x52474241;
            for (int r = 0; r < ht; r++)
                for (int x = 0; x < wd; x++) {
                    const uint8_t* p = &rgb[((size_t)r * wd + x) * 4];
                    uint8_t* q = base + d.offset + (size_t)r * d.bytesPerRow + (size_t)x * 4;
                    q[0] = rgba ? p[0] : p[2]; q[1] = p[1]; q[2] = rgba ? p[2] : p[0]; q[3] = 255;
                }
        } else {
            static int warned;
            if (warned++ < 4) fprintf(stderr, "[camera] jpeg decode: destination format 0x%08x not handled\n", pf);
            return false;
        }
        std::lock_guard<std::mutex> lk(g->mu);
        if (auto pd = g->find(w[2])) { pd->seed++; g->writeState(*pd); }
        return true;
    }

    int externalMethod(uint32_t sel, const uint64_t*, uint32_t, const void* sin, size_t sinSize, uint64_t*, uint32_t* nout,
                       void* sout, size_t* soutSize) override {
        if (nout) *nout = 0;
        size_t outMax = soutSize ? *soutSize : 0;
        if (soutSize) *soutSize = 0;
        if (sel == 2 || sel == 0) return kIOReturnSuccess;   // prepare: encode (2), decode (0)
        if (sel == 1 && sin && sinSize >= 32) {
            const uint32_t* w = (const uint32_t*)sin;
            bool ok = decode(w);
            static int logged;
            if (!ok || logged++ < 4)
                fprintf(stderr, "[camera] jpeg decode %ux%u into surface %u: %s\n", w[5], w[6], w[2], ok ? "ok" : "failed");
            if (!ok) return gfx::kIOReturnError;
            if (sout && outMax) {   // hand the request back (the guest reads nothing we know of)
                memset(sout, 0, outMax);
                memcpy(sout, sin, std::min(outMax, sinSize));
                *soutSize = outMax;
            }
            return kIOReturnSuccess;
        }
        if (sel == 3 && sin && sinSize >= 32 && sout && outMax >= 20) {
            const uint32_t* w = (const uint32_t*)sin;
            uint32_t length = 0;
            bool ok = encode(w, length);
            fprintf(stderr, "[camera] jpeg %ux%u: %s, %u bytes\n", w[5], w[6], ok ? "ok" : "failed", length);
            if (!ok) return gfx::kIOReturnError;
            memset(sout, 0, outMax);
            ((uint32_t*)sout)[4] = length;
            *soutSize = outMax;
            return kIOReturnSuccess;
        }
        return kIOReturnUnsupported;
    }
};
}  // namespace

void registerCamera(std::shared_ptr<gfx::Gfx> g) {
    if (!g) return;
    const char* v = profile::os().version;
    // The JPEG hardware is on every iOS 6 device, camera or not: without the service the Music app's Cover Flow
    // (MPPipelineJPEGDecoder) gives up on a cover before reading it (iPod touch 5G, iPad mini).
    const bool jpeg = profile::camera_plugin() || profile::camera_plugin9() || (v[0] == '6' && v[1] == '.');
    if (profile::camera_plugin9()) {
        kern::iokit::register_service("AppleH6CamIn", {"AppleH6CamIn"}, "<dict><key>FirmwareLoaded</key><true/></dict>");
        kern::iokit::register_user_client("AppleH6CamIn", [](const std::string&, uint32_t) { return std::make_unique<CameraClient>(); });
    }
    if (profile::camera_plugin()) {
        kern::iokit::register_service("AppleH1CamIn", {"AppleH1CamIn"}, "<dict></dict>");
        kern::iokit::register_user_client("AppleH1CamIn", [](const std::string&, uint32_t) { return std::make_unique<CameraClient>(); });
    }
    if (!jpeg) return;
    kern::iokit::register_service("AppleJPEGDriver", {"AppleJPEGDriver"}, "<dict></dict>");
    kern::iokit::register_user_client("AppleJPEGDriver", [g](const std::string&, uint32_t) { return std::make_unique<JpegClient>(g); });
}
}  // namespace media
