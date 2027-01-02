// Glue into the iokit server. Built only into the main ios-user target (needs kern/iokit/registry.cpp).
#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>

#include "gfx.h"
#include "gpu_frame.h"
#include "turn.h"
#include "host/perf.h"
#include "profile/profile.h"

namespace gfx {

namespace {
// PURPLISH_SCALER_FAST (Mac IOSUSER_SCALER_FAST): 1 (default) tiled rotate / fixed-size element copies,
// 0 = the original per-pixel memcpy loops, 2 = run both from a snapshot of the source and compare.
int scalerFast() {
    static const int v = [] {
        const char* e = getenv("PURPLISH_SCALER_FAST");
        if (!e) e = getenv("IOSUSER_SCALER_FAST");
        return e ? atoi(e) : 1;
    }();
    return v;
}

// Packed copy, original code: one memcpy per pixel (rotate) or per pixel / row (scale).
void packedSlow(const uint8_t* sp, uint32_t sw, uint32_t sh, uint32_t sbpr, uint8_t* dp, uint32_t dw, uint32_t dh, uint32_t dbpr,
                uint32_t sb, uint32_t db, bool rot) {
    if (rot) {
        for (uint32_t y = 0; y < dh; y++) {
            uint8_t* drow = dp + (size_t)y * dbpr;
            for (uint32_t x = 0; x < dw; x++) {
                uint32_t sr = sh - 1 - x, sc = y;
                memcpy(drow + (size_t)x * db, sp + (size_t)sr * sbpr + (size_t)sc * sb, db);
            }
        }
        return;
    }
    for (uint32_t y = 0; y < dh; y++) {
        uint32_t sy = (uint32_t)((uint64_t)y * sh / dh);
        const uint8_t* srow = sp + (size_t)sy * sbpr;
        uint8_t* drow = dp + (size_t)y * dbpr;
        if (sw == dw) memcpy(drow, srow, (size_t)dw * db);
        else
            for (uint32_t x = 0; x < dw; x++) memcpy(drow + (size_t)x * db, srow + (size_t)((uint64_t)x * sw / dw) * sb, db);
    }
}

template <size_t E>
void scaleFixed(const uint8_t* sp, uint32_t sw, uint32_t sh, uint32_t sbpr, uint8_t* dp, uint32_t dw, uint32_t dh, uint32_t dbpr) {
    for (uint32_t y = 0; y < dh; y++) {
        uint32_t sy = (uint32_t)((uint64_t)y * sh / dh);
        const uint8_t* srow = sp + (size_t)sy * sbpr;
        uint8_t* drow = dp + (size_t)y * dbpr;
        if (sw == dw) memcpy(drow, srow, (size_t)dw * E);
        else
            for (uint32_t x = 0; x < dw; x++) memcpy(drow + (size_t)x * E, srow + (size_t)((uint64_t)x * sw / dw) * E, E);
    }
}

// Same output as packedSlow; sb == db here (transfer() rejects a mismatch).
void packedFast(const uint8_t* sp, uint32_t sw, uint32_t sh, uint32_t sbpr, uint8_t* dp, uint32_t dw, uint32_t dh, uint32_t dbpr,
                uint32_t sb, uint32_t db, bool rot) {
    if (sb == db) {
        switch (db) {
        case 1: return rot ? turn::quarter<1>(sp, sbpr, dp, dw, dh, dbpr, true, false) : scaleFixed<1>(sp, sw, sh, sbpr, dp, dw, dh, dbpr);
        case 2: return rot ? turn::quarter<2>(sp, sbpr, dp, dw, dh, dbpr, true, false) : scaleFixed<2>(sp, sw, sh, sbpr, dp, dw, dh, dbpr);
        case 4: return rot ? turn::quarter<4>(sp, sbpr, dp, dw, dh, dbpr, true, false) : scaleFixed<4>(sp, sw, sh, sbpr, dp, dw, dh, dbpr);
        case 8: return rot ? turn::quarter<8>(sp, sbpr, dp, dw, dh, dbpr, true, false) : scaleFixed<8>(sp, sw, sh, sbpr, dp, dw, dh, dbpr);
        default: break;
        }
    }
    packedSlow(sp, sw, sh, sbpr, dp, dw, dh, dbpr, sb, db, rot);
}

// Mode 2: snapshot the source (the app may draw into it meanwhile), run both paths into scratch
// buffers, compare the d.width*db bytes of each row, copy the fast result out.
void packedVerify(const uint8_t* sp, uint32_t sw, uint32_t sh, uint32_t sbpr, uint8_t* dp, uint32_t dw, uint32_t dh, uint32_t dbpr,
                  uint32_t sb, uint32_t db, bool rot) {
    static std::atomic<uint64_t> transfers{0}, bytes{0}, bad{0};
    std::vector<uint8_t> snap(sp, sp + (size_t)sbpr * sh);
    std::vector<uint8_t> a(dp, dp + (size_t)dbpr * dh), b(a);
    packedSlow(snap.data(), sw, sh, sbpr, a.data(), dw, dh, dbpr, sb, db, rot);
    packedFast(snap.data(), sw, sh, sbpr, b.data(), dw, dh, dbpr, sb, db, rot);
    uint64_t nbad = 0;
    size_t rowBytes = (size_t)dw * db;
    for (uint32_t y = 0; y < dh; y++) {
        const uint8_t* ra = a.data() + (size_t)y * dbpr;
        const uint8_t* rb = b.data() + (size_t)y * dbpr;
        if (!memcmp(ra, rb, rowBytes)) continue;
        for (size_t i = 0; i < rowBytes; i++)
            if (ra[i] != rb[i]) {
                if (!nbad && bad.load() == 0)
                    fprintf(stderr, "[accel] verify: first mismatch row %u byte %zu (%ux%u rot %d bpe %u): old %02x new %02x\n", y, i, dw, dh, rot,
                            db, ra[i], rb[i]);
                nbad++;
            }
    }
    for (uint32_t y = 0; y < dh; y++) memcpy(dp + (size_t)y * dbpr, b.data() + (size_t)y * dbpr, rowBytes);
    uint64_t n = ++transfers;
    bytes += (uint64_t)rowBytes * dh;
    bad += nbad;
    static std::atomic<int> badLogs{0};
    if (n <= 4 || (n & 255) == 0 || (nbad && badLogs++ < 16))
        fprintf(stderr, "[accel] verify: %llu transfers, %llu bytes compared, %llu bytes differ\n", (unsigned long long)n,
                    (unsigned long long)bytes.load(), (unsigned long long)bad.load());
}

// Any turn and flips, from per-axis source tables (TransferSurface with a transform the tiled paths do not
// cover). Rotated: dst[y][x] = src[fromX[x]][fromY[y]]; otherwise dst[y][x] = src[fromY[y]][fromX[x]].
template <size_t E>
void mappedTiled(const uint8_t* sp, uint32_t sbpr, uint8_t* dp, uint32_t dw, uint32_t dh, uint32_t dbpr, bool rot,
                 const uint32_t* fromX, const uint32_t* fromY) {
    constexpr uint32_t T = 32;
    for (uint32_t y0 = 0; y0 < dh; y0 += T) {
        uint32_t y1 = y0 + T < dh ? y0 + T : dh;
        for (uint32_t x0 = 0; x0 < dw; x0 += T) {
            uint32_t x1 = x0 + T < dw ? x0 + T : dw;
            for (uint32_t y = y0; y < y1; y++) {
                uint8_t* drow = dp + (size_t)y * dbpr;
                for (uint32_t x = x0; x < x1; x++) {
                    size_t r = rot ? fromX[x] : fromY[y], c = rot ? fromY[y] : fromX[x];
                    memcpy(drow + (size_t)x * E, sp + r * sbpr + c * E, E);
                }
            }
        }
    }
}

void mappedCopy(const uint8_t* sp, uint32_t sbpr, uint8_t* dp, uint32_t dw, uint32_t dh, uint32_t dbpr, uint32_t e, bool rot,
                const uint32_t* fromX, const uint32_t* fromY) {
    // Turned at its own size, the tables are plain runs up or down.
    const bool bottom = fromX[0] > fromX[dw - 1], right = fromY[0] > fromY[dh - 1];
    if (scalerFast() && rot && dw > 1 && dh > 1 && (bottom ? fromX[0] - fromX[dw - 1] : fromX[dw - 1] - fromX[0]) == dw - 1 &&
        (right ? fromY[0] - fromY[dh - 1] : fromY[dh - 1] - fromY[0]) == dh - 1) {
        switch (e) {
        case 1: return turn::quarter<1>(sp, sbpr, dp, dw, dh, dbpr, bottom, right);
        case 2: return turn::quarter<2>(sp, sbpr, dp, dw, dh, dbpr, bottom, right);
        case 4: return turn::quarter<4>(sp, sbpr, dp, dw, dh, dbpr, bottom, right);
        case 8: return turn::quarter<8>(sp, sbpr, dp, dw, dh, dbpr, bottom, right);
        default: break;
        }
    }
    switch (e) {
    case 1: return mappedTiled<1>(sp, sbpr, dp, dw, dh, dbpr, rot, fromX, fromY);
    case 2: return mappedTiled<2>(sp, sbpr, dp, dw, dh, dbpr, rot, fromX, fromY);
    case 4: return mappedTiled<4>(sp, sbpr, dp, dw, dh, dbpr, rot, fromX, fromY);
    case 8: return mappedTiled<8>(sp, sbpr, dp, dw, dh, dbpr, rot, fromX, fromY);
    default: break;
    }
    for (uint32_t y = 0; y < dh; y++)
        for (uint32_t x = 0; x < dw; x++) {
            size_t r = rot ? fromX[x] : fromY[y], c = rot ? fromY[y] : fromX[x];
            memcpy(dp + (size_t)y * dbpr + (size_t)x * e, sp + r * sbpr + c * e, e);
        }
}

// Source tables for a whole-surface copy under an accelerator transform word (IOSurface "Transform" << 1, as in
// BlitSurface's w11): 2 flip H, 4 flip V, 8 turn 90 counter-clockwise, 0x10 turn 90 clockwise; a turn happens
// when the source and destination differ in orientation. The flips are of the source, before the turn.
void transformTables(uint32_t flags, bool rot, uint32_t sw, uint32_t sh, uint32_t dw, uint32_t dh, std::vector<uint32_t>& fromX,
                     std::vector<uint32_t>& fromY) {
    bool ccw = (flags & 0x18) == 0x08;
    bool flipX = flags & (rot ? 4 : 2), flipY = flags & (rot ? 2 : 4);
    uint32_t xspan = rot ? sh : sw, yspan = rot ? sw : sh;
    fromX.resize(dw);
    fromY.resize(dh);
    for (uint32_t x = 0; x < dw; x++) {
        uint32_t v = (uint32_t)((uint64_t)x * xspan / dw);
        if (rot && !ccw) v = xspan - 1 - v;
        if (flipX) v = xspan - 1 - v;
        fromX[x] = v;
    }
    for (uint32_t y = 0; y < dh; y++) {
        uint32_t v = (uint32_t)((uint64_t)y * yspan / dh);
        if (rot && ccw) v = yspan - 1 - v;
        if (flipY) v = yspan - 1 - v;
        fromY[y] = v;
    }
}

void packedCopy(const uint8_t* sp, uint32_t sw, uint32_t sh, uint32_t sbpr, uint8_t* dp, uint32_t dw, uint32_t dh, uint32_t dbpr,
                uint32_t sb, uint32_t db, bool rot) {
    switch (scalerFast()) {
    case 0: return packedSlow(sp, sw, sh, sbpr, dp, dw, dh, dbpr, sb, db, rot);
    case 2: return packedVerify(sp, sw, sh, sbpr, dp, dw, dh, dbpr, sb, db, rot);
    default: return packedFast(sp, sw, sh, sbpr, dp, dw, dh, dbpr, sb, db, rot);
    }
}

// IOSurfaceAccelerator (AppleM2ScalerCSCDriver): backboardd opens it per frame once an app surface
// that CA cannot sample directly shows up. Probe stage: log every call.
struct AccelClient : UserClient {
    std::shared_ptr<Gfx> g;
    int notifSet = -1;
    void setNotificationPort(uint32_t type, uint32_t ref) override {
        notifSet = (int)type;
    }
    explicit AccelClient(std::shared_ptr<Gfx> gg) : g(std::move(gg)) {}
    // Selector 6: no input, one scalar out = accelerator id. Selector 0: TransferSurface, 56-byte
    // struct: w0 accelerator id, w6 source surface id, w7 destination surface id, w9 sequence, w11 transform
    // (as BlitSurface's: 0x11 movie frames turned clockwise, 0x17 a landscape-left app's GL surface).
    // Whole-surface copy (no rects seen), scaled nearest-neighbour when the sizes differ.
    // Bi-planar 4:2:0 ('420v'/'420f': luma bytes, then interleaved CbCr pairs): each plane on its own,
    // turned and flipped by the transform word like the packed path, or scaled nearest-neighbour.
    bool transferPlanar(const Surface& s, const Surface& d, uint32_t dstId, uint32_t flags) {
        for (int p = 0; p < 2; p++) {
            const auto& S = s.planes[p];
            const auto& D = d.planes[p];
            uint32_t e = p ? 2 : 1;
            if (!S.width || !S.height || !D.width || !D.height || S.width * e > S.bytesPerRow || D.width * e > D.bytesPerRow) return false;
            if ((uint64_t)S.offset + (uint64_t)S.bytesPerRow * S.height > s.stateOff ||
                (uint64_t)D.offset + (uint64_t)D.bytesPerRow * D.height > d.stateOff)
                return false;
            const uint8_t* sp = s.hostBase() + S.offset;
            uint8_t* dp = d.hostBase() + D.offset;
            bool rot = D.width == S.height && D.height == S.width && S.width != S.height;
            std::vector<uint32_t> fx, fy;
            transformTables(flags, rot, S.width, S.height, D.width, D.height, fx, fy);
            mappedCopy(sp, S.bytesPerRow, dp, D.width, D.height, D.bytesPerRow, e, rot, fx.data(), fy.data());
        }
        std::lock_guard<std::mutex> lk(g->mu);
        if (auto pd = g->find(dstId)) { pd->seed++; g->writeState(*pd); }
        return true;
    }
    // Colour conversion ("CSC"): bi-planar 4:2:0 ('420v' video range / '420f' full range) into a 32-bit 'BGRA' or
    // 'ARGB' surface, BT.601, rotated or scaled like the copies. iPhone OS 3 mediaserverd sends every movie frame
    // through it (the H.264 output to a BGRA surface).
    bool transferCsc(const Surface& s, const Surface& d, uint32_t dstId, uint32_t flags) {
        const auto& Y = s.planes[0];
        const auto& C = s.planes[1];
        bool full = s.pixelFormat == 0x34323066, argb = d.pixelFormat == 0x41524742;
        if (!Y.width || !Y.height || Y.width > Y.bytesPerRow || C.bytesPerRow < (Y.width + 1) / 2 * 2 || !d.width || !d.height ||
            d.width * 4 > d.bytesPerRow)
            return false;
        if ((uint64_t)Y.offset + (uint64_t)Y.bytesPerRow * Y.height > s.stateOff ||
            (uint64_t)C.offset + (uint64_t)C.bytesPerRow * ((Y.height + 1) / 2) > s.stateOff ||
            (uint64_t)d.offset + (uint64_t)d.bytesPerRow * d.height > d.stateOff)
            return false;
        const uint8_t* yp = s.hostBase() + Y.offset;
        const uint8_t* cp = s.hostBase() + C.offset;
        uint8_t* dp = d.hostBase() + d.offset;
        bool rot = d.width == Y.height && d.height == Y.width && Y.width != Y.height;
        std::vector<uint32_t> fx, fy;
        transformTables(flags, rot, Y.width, Y.height, d.width, d.height, fx, fy);
        g->transferBegin(dstId);
        for (uint32_t y = 0; y < d.height; y++) {
            uint8_t* drow = dp + (size_t)y * d.bytesPerRow;
            for (uint32_t x = 0; x < d.width; x++) {
                uint32_t sr = rot ? fx[x] : fy[y], sc = rot ? fy[y] : fx[x];
                const uint8_t* c = cp + (size_t)(sr / 2) * C.bytesPerRow + (size_t)(sc & ~1u);
                int Cb = c[0] - 128, Cr = c[1] - 128, v = yp[(size_t)sr * Y.bytesPerRow + sc];
                int l = full ? v * 256 : (v - 16) * 298, r, gg, b;
                if (full) { r = l + 359 * Cr; gg = l - 88 * Cb - 183 * Cr; b = l + 454 * Cb; }
                else { r = l + 409 * Cr; gg = l - 100 * Cb - 208 * Cr; b = l + 516 * Cb; }
                uint8_t R8 = (uint8_t)std::clamp((r + 128) >> 8, 0, 255), G8 = (uint8_t)std::clamp((gg + 128) >> 8, 0, 255),
                        B8 = (uint8_t)std::clamp((b + 128) >> 8, 0, 255);
                uint8_t* o = drow + (size_t)x * 4;
                if (argb) { o[0] = 255; o[1] = R8; o[2] = G8; o[3] = B8; }
                else { o[0] = B8; o[1] = G8; o[2] = R8; o[3] = 255; }
            }
        }
        g->transferEnd(dstId);
        std::lock_guard<std::mutex> lk(g->mu);
        if (auto pd = g->find(dstId)) { pd->seed++; g->writeState(*pd); }
        return true;
    }
    // A game's frame that is still on the GPU (gpu_frame.h) becomes the destination's there, turned: no pixel is copied.
    bool moveFrame(const Surface& s, const Surface& d, uint32_t dstId, uint32_t flags) {
        if (!gles_frame_copy || s.pixelFormat != 0x42475241u || d.pixelFormat != 0x42475241u || s.bytesPerElement != 4 ||
            d.bytesPerElement != 4 || !s.planes.empty() || !d.planes.empty())
            return false;
        const bool rot = d.width == s.height && d.height == s.width && s.width != s.height;
        if (!rot && (d.width != s.width || d.height != s.height || (flags & 6))) return false;
        if ((uint64_t)s.offset + (uint64_t)s.bytesPerRow * s.height > s.stateOff ||
            (uint64_t)d.offset + (uint64_t)d.bytesPerRow * d.height > d.stateOff)
            return false;
        // transformTables, for a turn at the same size.
        const bool ccw = (flags & 0x18) == 0x08;
        const bool bottom = rot && ccw == !!(flags & 4), right = rot && ccw != !!(flags & 2);
#ifdef IOS_USER_SOFT_MMU
        std::shared_ptr<void> hold = d.memObj;
#else
        std::shared_ptr<void> hold = d.hostMem;
#endif
        if (!gles_frame_copy(s.hostBase() + s.offset, s.bytesPerRow, d.hostBase() + d.offset, d.bytesPerRow, d.width, d.height, rot,
                             bottom, right, std::move(hold)))
            return false;
        g->transferBegin(dstId);   // a deferred scanout of dstId waits for this one
        g->transferEnd(dstId);
        return true;
    }
    bool transfer(uint32_t srcId, uint32_t dstId, uint32_t flags) {
        Surface s, d;
        {
            std::lock_guard<std::mutex> lk(g->mu);
            auto ps = g->find(srcId);
            auto pd = g->find(dstId);
            if (!ps || !pd) return false;
            s = *ps;
            d = *pd;
        }
        if (!s.hasHost() || !d.hasHost()) return false;
        const bool moved = moveFrame(s, d, dstId, flags);
        if (!moved) settle_presents();
        uint32_t sb = s.bytesPerElement ? s.bytesPerElement : 4, db = d.bytesPerElement ? d.bytesPerElement : 4;
        static int logged = 0;
        if (logged++ < 8)
            fprintf(stderr, "[accel] transfer %u (%ux%u fmt %08x bpe %u bpr %u) -> %u (%ux%u fmt %08x bpe %u bpr %u) transform %x\n", srcId,
                    s.width, s.height, s.pixelFormat, sb, s.bytesPerRow, dstId, d.width, d.height, d.pixelFormat, db, d.bytesPerRow, flags);
        if (moved) {
            std::lock_guard<std::mutex> lk(g->mu);
            if (auto pd = g->find(dstId)) { pd->seed++; g->writeState(*pd); }
            return true;
        }
        if (s.pixelFormat != d.pixelFormat) {
            // iPhone OS 1-3, and the iOS 6 camera (the thumbnail of a still); other releases never asked for it here.
            bool nv12 = (s.pixelFormat == 0x34323076 || s.pixelFormat == 0x34323066) && s.planes.size() >= 2;
            bool rgb32 = (d.pixelFormat == 0x42475241 || d.pixelFormat == 0x41524742) && db == 4 && d.planes.size() < 2;
            if (nv12 && rgb32 && (profile::vt_plugins() || profile::camera_plugin())) return transferCsc(s, d, dstId, flags);
            return false;
        }
        if (s.planes.size() >= 2 && d.planes.size() >= 2) return transferPlanar(s, d, dstId, flags);
        if (sb != db) return false;
        if ((uint64_t)s.offset + (uint64_t)s.bytesPerRow * s.height > s.stateOff || s.width * sb > s.bytesPerRow ||
            (uint64_t)d.offset + (uint64_t)d.bytesPerRow * d.height > d.stateOff || d.width * db > d.bytesPerRow)
            return false;  // geometry does not fit the backing store
        const uint8_t* sp = s.hostBase() + s.offset;
        uint8_t* dp = d.hostBase() + d.offset;
        // Rotate: 90 degrees clockwise unless the transform says otherwise (below).
        // Otherwise scaled nearest-neighbour. Surfaces are contiguous host memory (hostBase()).
        bool rot = d.width == s.height && d.height == s.width && s.width != s.height;
        uint64_t paceT0 = perf::on ? perf::now_ns() : 0;
        g->transferBegin(dstId);   // P1: a deferred scanout of dstId waits for this copy
        // The transform word (w11): a counter-clockwise turn or any flip goes through the source tables. A
        // landscape-left GL app comes as clockwise + both flips (0x17); drawn clockwise it showed upside down
        // while UIKit placed its touches the right way up.
        if ((flags & 6) || (rot && (flags & 0x18) == 0x08)) {
            std::vector<uint32_t> fx, fy;
            transformTables(flags, rot, s.width, s.height, d.width, d.height, fx, fy);
            mappedCopy(sp, s.bytesPerRow, dp, d.width, d.height, d.bytesPerRow, db, rot, fx.data(), fy.data());
        } else {
            packedCopy(sp, s.width, s.height, s.bytesPerRow, dp, d.width, d.height, d.bytesPerRow, sb, db, rot);
        }
        if (perf::on) {   // [pace]: the destination now holds whatever game frame the source held
            uint32_t ser = paceSerial(s);
            perf::pace_tag(dstId, ser);
            perf::pace_note(1, srcId << 12 | (dstId & 0xfff));
            if (ser) perf::pace_latch_slow(ser, paceT0);
        }
        g->transferEnd(dstId);
        std::lock_guard<std::mutex> lk(g->mu);
        if (auto pd = g->find(dstId)) { pd->seed++; g->writeState(*pd); }
        return true;
    }
    // Selector 4, BlitSurface (asked for by the iOS 6 camera preview; other builds keep the plain success). 104-byte
    // struct: w0 completion callout, w2 its refcon, w4 per-blit argument, w6/w7 source/destination ids, w11 flags
    // (IOSurface's "Transform" << 1), w12-15 source rect, w16-19 destination rect (x, y, width, height).
    // 4:2:0 source into 4:2:0 or 32-bit; turned 90 degrees when the two rects differ in orientation.
    bool biplanar(uint32_t id) {   // only camera pictures are blitted here
        std::lock_guard<std::mutex> lk(g->mu);
        auto s = g->find(id);
        return s && s->planes.size() >= 2;
    }
    bool blit(const uint32_t* w) {
        Surface s, d;
        {
            std::lock_guard<std::mutex> lk(g->mu);
            auto ps = g->find(w[6]);
            auto pd = g->find(w[7]);
            if (!ps || !pd) return false;
            s = *ps;
            d = *pd;
        }
        if (!s.hasHost() || !d.hasHost() || s.planes.size() < 2) return false;
        bool planar = d.planes.size() >= 2;
        bool argb = d.pixelFormat == 0x41524742;
        if (!planar && !argb && d.pixelFormat != 0x42475241) return false;
        uint32_t flags = w[11];
        uint32_t sx = w[12], sy = w[13], sw = w[14], sh = w[15], dx = w[16], dy = w[17], dw = w[18], dh = w[19];
        const auto& Y = s.planes[0];
        const auto& C = s.planes[1];
        if (!sw || !sh) { sx = sy = 0; sw = Y.width; sh = Y.height; }
        if (!dw || !dh) { dx = dy = 0; dw = d.width; dh = d.height; }
        if ((uint64_t)sx + sw > Y.width || (uint64_t)sy + sh > Y.height || (uint64_t)dx + dw > d.width || (uint64_t)dy + dh > d.height ||
            Y.width > Y.bytesPerRow || C.bytesPerRow < (Y.width + 1) / 2 * 2 ||
            (uint64_t)Y.offset + (uint64_t)Y.bytesPerRow * Y.height > s.stateOff ||
            (uint64_t)C.offset + (uint64_t)C.bytesPerRow * ((Y.height + 1) / 2) > s.stateOff)
            return false;
        if (planar) {
            const auto& D = d.planes[0];
            const auto& E = d.planes[1];
            if (d.width > D.bytesPerRow || E.bytesPerRow < (d.width + 1) / 2 * 2 ||
                (uint64_t)D.offset + (uint64_t)D.bytesPerRow * d.height > d.stateOff ||
                (uint64_t)E.offset + (uint64_t)E.bytesPerRow * ((d.height + 1) / 2) > d.stateOff)
                return false;
        } else if (d.width * 4 > d.bytesPerRow || (uint64_t)d.offset + (uint64_t)d.bytesPerRow * d.height > d.stateOff) {
            return false;
        }
        bool rot = (sw > sh) != (dw > dh), ccw = (flags & 0x18) == 0x08;
        // The flips are of the source (before the turn); put them on the destination axis that reads it.
        bool flipX = flags & (rot ? 4 : 2), flipY = flags & (rot ? 2 : 4);
        // Source column/row for each destination column and row (a turn swaps which one drives which).
        std::vector<uint32_t> fromX(dw), fromY(dh);
        uint32_t xspan = rot ? sh : sw, yspan = rot ? sw : sh;
        for (uint32_t x = 0; x < dw; x++) {
            uint32_t v = (uint32_t)((uint64_t)x * xspan / dw);
            if (rot && !ccw) v = xspan - 1 - v;
            if (flipX) v = xspan - 1 - v;
            fromX[x] = v + (rot ? sy : sx);
        }
        for (uint32_t y = 0; y < dh; y++) {
            uint32_t v = (uint32_t)((uint64_t)y * yspan / dh);
            if (rot && ccw) v = yspan - 1 - v;
            if (flipY) v = yspan - 1 - v;
            fromY[y] = v + (rot ? sx : sy);
        }
        const uint8_t* yp = s.hostBase() + Y.offset;
        const uint8_t* cp = s.hostBase() + C.offset;
        bool full = s.pixelFormat == 0x34323066;
        g->transferBegin(w[7]);
        for (uint32_t y = 0; y < dh; y++) {
            for (uint32_t x = 0; x < dw; x++) {
                uint32_t sc = rot ? fromY[y] : fromX[x], sr = rot ? fromX[x] : fromY[y];
                const uint8_t* c = cp + (size_t)(sr / 2) * C.bytesPerRow + (size_t)(sc & ~1u);
                int v = yp[(size_t)sr * Y.bytesPerRow + sc];
                uint32_t X = dx + x, Yd = dy + y;
                if (planar) {
                    const auto& D = d.planes[0];
                    const auto& E = d.planes[1];
                    d.hostBase()[D.offset + (size_t)Yd * D.bytesPerRow + X] = (uint8_t)v;
                    if (!(X & 1) && !(Yd & 1)) memcpy(d.hostBase() + E.offset + (size_t)(Yd / 2) * E.bytesPerRow + X, c, 2);
                    continue;
                }
                int Cb = c[0] - 128, Cr = c[1] - 128, l = full ? v * 256 : (v - 16) * 298, r, gg, b;
                if (full) { r = l + 359 * Cr; gg = l - 88 * Cb - 183 * Cr; b = l + 454 * Cb; }
                else { r = l + 409 * Cr; gg = l - 100 * Cb - 208 * Cr; b = l + 516 * Cb; }
                uint8_t R8 = (uint8_t)std::clamp((r + 128) >> 8, 0, 255), G8 = (uint8_t)std::clamp((gg + 128) >> 8, 0, 255),
                        B8 = (uint8_t)std::clamp((b + 128) >> 8, 0, 255);
                uint8_t* o = d.hostBase() + d.offset + (size_t)Yd * d.bytesPerRow + (size_t)X * 4;
                if (argb) { o[0] = 255; o[1] = R8; o[2] = G8; o[3] = B8; }
                else { o[0] = B8; o[1] = G8; o[2] = R8; o[3] = 255; }
            }
        }
        g->transferEnd(w[7]);
        std::lock_guard<std::mutex> lk(g->mu);
        if (auto pd = g->find(w[7])) { pd->seed++; g->writeState(*pd); }
        return true;
    }
    // The completion the guest waits for: msgh_id 53, {content size, type 150 (async completion), reference[8]
    // with [1] = callout and [2] = refcon, result, one argument}.
    void blitDone(const uint32_t* w, int result) {
        if (!w[0] || notifSet < 0 || !host || !host->send_async) return;
        uint32_t b[12] = {8, 150, 0, w[0], w[2], 0, 0, 0, 0, 0, (uint32_t)result, w[4]};
        host->send_async((uint32_t)notifSet, 53, b, sizeof b);
    }
    int externalMethod(uint32_t sel, const uint64_t* in, uint32_t nin, const void* sin, size_t sinSize, uint64_t* out, uint32_t* nout,
                       void* sout, size_t* soutSize) override {
        if (sel != 0 && !(sel == 1 && sinSize == 96)) settle_presents();   // those two: in transfer()
        int rc = kIOReturnSuccess;
        if (sel == 6 && *nout >= 1) { out[0] = 1; *nout = 1; }
        else *nout = 0;
        if (sel == 0 && sin && sinSize >= 32) {
            const uint32_t* w = (const uint32_t*)sin;
            if (!transfer(w[6], w[7], sinSize >= 48 ? w[11] : 0)) rc = kIOReturnError;
        }
        // 64-bit QuartzCore's IOSurfaceAcceleratorTransformSurface (8.0 12A365): selector 1, a 96-byte struct {w0
        // source id, w1 destination id, w2-3 completion callout, w8-9 framebuffer and swap ids, w11 flags as in
        // transformTables, rects from w12 (all zero seen: whole surfaces)}. On an iPhone 6 it turns a landscape 4"
        // app's frame into the buffer the display scales; left undone that buffer stayed black (Minecraft PE).
        if (sel == 1 && sin && sinSize == 96 && profile::ios8plus()) {
            const uint32_t* t = (const uint32_t*)sin;
            // 0x08 is a clockwise turn in this request (a 4|3 word drawn counter-clockwise came out upside down
            // under the touches), and clockwise is what transfer() does without it. A pair it cannot copy stays the
            // plain success it always was.
            transfer(t[0], t[1], t[11] & ~8u);
        }
        // iOS 9 (camera_plugin9): BlitSurface is selector 1, a 200-byte struct {w0 source id, w1 destination id,
        // w8 transform flags, w14/w16 source size in 16.16, w24/w25 destination size}. The camera preview turns each
        // 4:2:0 picture to portrait with it; no completion callout is asked for.
        if (sel == 1 && sin && sinSize >= 104 && profile::camera_plugin9() && biplanar(((const uint32_t*)sin)[0])) {
            const uint32_t* b = (const uint32_t*)sin;
            uint32_t v[20] = {0};
            v[6] = b[0]; v[7] = b[1]; v[11] = 0;   // the turn is picked from the two sizes; w8's bits are not decoded yet
            bool ok = blit(v);
            static uint32_t lastFlags;
            if (b[8] != lastFlags) { lastFlags = b[8]; fprintf(stderr, "[accel] blit9 %u -> %u flags %x: %s\n", b[0], b[1], b[8], ok ? "ok" : "failed"); }
        }
        // The same request with a 32-bit pair: a full-screen landscape app's frame, turned into the portrait buffer
        // the display scans out. Left undone that buffer stayed black (Smash Hit). w8 holds the IOSurface transform
        // unshifted (1 flip H, 2 flip V, 4 turn 90 clockwise; 0x3004 seen), where transfer() wants the flips one bit
        // up and turns clockwise by itself.
        if (sel == 1 && sin && sinSize == 200 && !biplanar(((const uint32_t*)sin)[0])) {
            const uint32_t* b = (const uint32_t*)sin;
            bool ok = transfer(b[0], b[1], (b[8] & 3u) << 1);
            static uint32_t lastFlags = ~0u;
            if (b[8] != lastFlags) {
                lastFlags = b[8];
                fprintf(stderr, "[accel] turn9 %u -> %u flags %x: %s\n", b[0], b[1], b[8], ok ? "ok" : "failed");
            }
        }
        if (sel == 4 && sin && sinSize >= 80 && profile::camera_plugin() && biplanar(((const uint32_t*)sin)[6])) {
            const uint32_t* w = (const uint32_t*)sin;
            bool ok = blit(w);
            static int logged;
            if (logged++ < 4) fprintf(stderr, "[accel] blit %u -> %u flags %x %ux%u -> %ux%u: %s\n", w[6], w[7], w[11], w[14], w[15], w[18], w[19], ok ? "ok" : "failed");
            blitDone(w, ok ? kIOReturnSuccess : kIOReturnError);
        }
        if (soutSize) *soutSize = 0;
        return rc;
    }
};
}  // namespace

void registerUserClients(std::shared_ptr<Gfx> g) {
    using kern::iokit::register_user_client;
    register_user_client("AppleCLCD", [g](const std::string&, uint32_t) { return makeClcdClient(g); });
    register_user_client("IOCoreSurfaceRoot", [g](const std::string&, uint32_t type) { return makeCoreSurfaceClient(g, type); });
    kern::iokit::register_service("AppleM2ScalerCSCDriver", {"AppleM2ScalerCSCDriver"}, "<dict></dict>");
    register_user_client("AppleM2ScalerCSCDriver", [g](const std::string&, uint32_t) { return std::make_unique<AccelClient>(g); });
}

}  // namespace gfx
