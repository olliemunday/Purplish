// AppleVXD375 (iPhone 4 / A4 video decoder, Imagination VXD) user client. The real kext parses
// H.264 on the VXD's MTX firmware; here the host decodes (media/h264_host.h: VideoToolbox on Apple) and writes
// '420v' pixels straight into the guest's output IOSurfaces. VXD-NOTES.md has the reply contract.
//
// AppleVXD375Framework (guest) usage, from its disassembly:
//   sel 0  open: in 88 B (84 on iOS 4.2.1: every word from [16] one lower) {w, h, codec(2 = H.264, 1 = MPEG-4 Part 2), ..., [16] bitstream surface id, [20] user address of
//          the config (length-prefixed SPS/PPS NALs), [21] & 0xffffff its length, [21] >> 24 the NAL length
//          size of config and frames (avcC lengthSize: 4, or 2 for some streams)}.
//          out 40 B: [0] DPB size (output pool = out[0] + 3 slots, max 18), [1..8] -> GetParameter(10),
//          [9] context handle.
//   sel 3  {slot, IOSurface id}: bind an output slot (slot 0x3f = the bitstream surface).
//   sel 4  {slot}: unbind.
//   sel 2  decode: in {user address of the frame, size, frame no, output slot, flags (bit 0 encrypted),
//          offset in the bitstream surface, ?}. The frame is length-prefixed NALs (size from sel 0). out 0x41c B (0x418 on iOS 4.3/5):
//          [1] count + [2..] slots the decoder no longer references (the framework drops one ref each),
//          [0x42] decode error, [0x43] decrypt error, [0x44..] frame info. The framework hands the slot it
//          passed in to VideoToolbox right after the call (decode order), so the pixels must be there.
//   sel 1  flush: out 264 B {[1] count, [2..] slots to release}.
//
// AppleVXD390 (iPhone 5 / A6, MSVDX; AppleVXD390Framework + H264H4/MP4VH4.videodecoder) speaks the same
// protocol with bigger structs: sel 0 in is 188 B with the config at [26] (user address: the bitstream
// surface base, where the framework copied it) and its length at [27] & 0xffffff; [27] >> 24 is the NAL
// length size of config and frames (the avcC lengthSize, 2 or 4). [22] = bitstream surface id. sel 2 in is
// 88 B, words 0..5 as above ([8] = a second output slot, only with a debug pref). The bitstream surface
// is bound as slot 0x80. Out structs are unchanged. iOS 5.0's AppleVXD390Framework passes a 172-byte sel 0
// struct instead: bitstream surface id [18], config address [22], length + NAL size [23]. VXD-NOTES.md has the details.
//
// AppleD5500 (iPhone 6s / A9, and its AppleD5500 decoder plugins H264H8/MP4VH8.videodecoder) works differently: frames and
// results both live in the bitstream surface and a frame is reported done by an async completion. See D5500Client.
#include "gfx/gfx.h"
#include "kern/iokit/user_client.h"
#include "media/h264_host.h"
#include "profile/profile.h"

using gfx::kIOReturnSuccess;
using gfx::kIOReturnUnsupported;

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <iterator>
#include <memory>
#include <mutex>
#include <vector>

namespace media {

namespace {
using kern::iokit::UserClient;

bool trace() {
    static int t = getenv("IOSUSER_VXD_TRACE") ? 1 : 0;
    return t;
}

struct VxdClient : UserClient {
    std::shared_ptr<gfx::Gfx> g;
    bool v390 = false;   // AppleVXD390 struct layout (see top)
    uint32_t codec = 0, width = 0, height = 0;
    uint32_t slots[0x81] = {};  // slot -> IOSurface id (VXD390 and D5500 bind the bitstream surface as 0x80)
    std::unique_ptr<h264::Decoder> dec;
    uint64_t decoded = 0, failed = 0;

    VxdClient(std::shared_ptr<gfx::Gfx> gg, bool is390) : g(std::move(gg)), v390(is390) {}
    ~VxdClient() override {
        if (decoded || failed) fprintf(stderr, "[vxd] close after %llu decoded frames (%llu failed)\n", (unsigned long long)decoded, (unsigned long long)failed);
        closeSession();
    }

    void closeSession() { dec.reset(); }

    // Config = `nal`-byte (4, or 2 on VXD390 streams) big-endian length + NAL, repeated (SPS type 7, PPS type 8).
    // Frames use the same length size.
    bool openH264(const std::vector<uint8_t>& cfg, int nal = 4) {
        closeSession();
        std::vector<h264::Nal> sps, pps;
        for (size_t p = 0; p + nal <= cfg.size();) {
            uint32_t n = nal == 2 ? (uint32_t)cfg[p] << 8 | cfg[p + 1]
                                  : (uint32_t)cfg[p] << 24 | cfg[p + 1] << 16 | cfg[p + 2] << 8 | cfg[p + 3];
            p += nal;
            if (!n || p + n > cfg.size()) break;
            uint8_t t = cfg[p] & 0x1f;
            if (t == 7) sps.emplace_back(cfg.begin() + p, cfg.begin() + p + n);
            if (t == 8) pps.emplace_back(cfg.begin() + p, cfg.begin() + p + n);
            p += n;
        }
        if (sps.empty() || pps.empty()) {
            fprintf(stderr, "[vxd] config has no SPS/PPS (%zu bytes)\n", cfg.size());
            return false;
        }
        dec = h264::create_h264(sps, pps, nal);
        if (!dec) return false;
        fprintf(stderr, "[vxd] H.264 session %ux%u (sps %zu pps %zu)%s\n", dec->width(), dec->height(), sps.size(), pps.size(),
                nal == 4 ? "" : " NAL length 2");
        return true;
    }

    // MPEG-4 Part 2 (codec 1). MP4VH2.videodecoder sends no config with sel 0: the first frame carries the
    // VOS/VO/VOL headers (copied from the esds) in front of the first VOP.
    bool openMP4V(const uint8_t* cfg, size_t n) {
        closeSession();
        dec = h264::create_mpeg4(cfg, n, width, height);
        if (!dec) return false;
        fprintf(stderr, "[vxd] MPEG-4 session %ux%u (config %zu bytes)\n", width, height, n);
        return true;
    }

    // Offset of the first VOP start code (00 00 01 B6) in an MPEG-4 frame, or n.
    static size_t findVop(const uint8_t* p, size_t n) {
        for (size_t i = 0; i + 4 <= n; i++)
            if (p[i] == 0 && p[i + 1] == 0 && p[i + 2] == 1 && p[i + 3] == 0xb6) return i;
        return n;
    }

    // Decode one access unit (decode order, no reordering); the picture stays valid until the next call.
    bool decode(const std::vector<uint8_t>& au, h264::Frame* f) {
        if (!dec || au.empty()) return false;
        if (dec->decode(au.data(), au.size(), f)) return true;
        failed++;
        return false;
    }

    // Copy an NV12 picture into the IOSurface bound to `slot` (NV12 planes per its plane info).
    void writeSlot(uint32_t slot, const h264::Frame& f) {
        if (!g || slot >= std::size(slots) || !slots[slot]) return;
        std::lock_guard<std::mutex> lk(g->mu);
        auto s = g->find(slots[slot]);
        if (!s || !s->hasHost() || s->planes.size() < 2) {
            static int warned;
            if (warned++ < 4) fprintf(stderr, "[vxd] slot %u surface %u not writable (planes %zu)\n", slot, slots[slot], s ? s->planes.size() : (size_t)0);
            return;
        }
        uint8_t* base = s->hostBase();
        uint32_t limit = s->stateOff;  // the pixel area ends where the state page starts
        for (int pl = 0; pl < 2; pl++) {
            const auto& P = s->planes[pl];
            const uint8_t* src = f.plane[pl];
            if (!src) continue;
            size_t srcBpr = f.stride[pl];
            size_t rows = std::min<size_t>(pl ? (f.height + 1) / 2 : f.height, P.height);
            size_t rowBytes = std::min<size_t>({srcBpr, (size_t)P.bytesPerRow, pl ? (size_t)((f.width + 1) / 2) * 2 : (size_t)f.width});
            for (size_t y = 0; y < rows; y++) {
                size_t off = (size_t)P.offset + y * P.bytesPerRow;
                if (off + rowBytes > limit) break;
                memcpy(base + off, src + y * srcBpr, rowBytes);
            }
        }
        s->seed++;
        g->writeState(*s);
    }

    // Decode one frame as the guest's decoder plugins pass it (H.264 or MPEG-4 Part 2) into `slot`'s surface.
    bool decodeTo(uint32_t slot, const std::vector<uint8_t>& au) {
        h264::Frame f;
        if (codec == 2) {
            if (!decode(au, &f)) return false;
        } else if (codec == 1) {
            // [VOS/VO/VOL headers] VOP 00 00 01 AF (the wrapper's end marker). The decoder gets the VOP alone.
            size_t n = au.size();
            if (n >= 4 && au[n - 4] == 0 && au[n - 3] == 0 && au[n - 2] == 1 && au[n - 1] == 0xaf) n -= 4;
            size_t vop = findVop(au.data(), n);
            if (!dec && vop > 0 && vop < n) openMP4V(au.data(), vop);
            if (!dec || vop >= n) return false;
            if (!decode(std::vector<uint8_t>(au.begin() + vop, au.begin() + n), &f)) return false;
        } else return false;
        writeSlot(slot, f);
        decoded++;
        return true;
    }

    bool readGuest(uint32_t a, std::vector<uint8_t>& out, uint32_t n) {
        out.resize(n);
        return n && host && host->read && host->read(a, out.data(), n);
    }

    int externalMethod(uint32_t sel, const uint64_t* in, uint32_t nin, const void* sin, size_t sinSize, uint64_t* out, uint32_t* nout,
                       void* sout, size_t* soutSize) override {
        const uint32_t* w = (const uint32_t*)sin;
        if (trace() || sel == 0 || sel == 1) {
            fprintf(stderr, "[vxd] selector %u struct=%zu soutMax=%zu |", sel, sinSize, soutSize ? *soutSize : 0);
            for (size_t i = 0; sin && i + 4 <= sinSize && i < (v390 ? 192u : 96u); i += 4) fprintf(stderr, " %x", w[i / 4]);
            fprintf(stderr, "\n");
        }
        if (nout) *nout = 0;
        size_t outMax = soutSize ? *soutSize : 0;
        if (soutSize) *soutSize = 0;
        uint32_t* o = (uint32_t*)sout;
        switch (sel) {
            case 0: {
                if (!o || outMax < 40 || sinSize < (v390 ? 112u : 84u)) return kIOReturnSuccess;
                memset(o, 0, 40);
                width = w[0];
                height = w[1];
                codec = w[2];
                std::vector<uint8_t> cfg;
                // Config address / length words: VXD375 [20]/[21] (88-byte struct), [19]/[20] (84 bytes, iOS 4.2.1 8C148);
                // VXD390 [26]/[27] (188 bytes, iOS 5.1+), [22]/[23] (172 bytes, iOS 5.0 9A334, bitstream surface id at [18]).
                int ci = !v390 ? (sinSize >= 88 ? 20 : 19) : sinSize >= 188 ? 26 : 22;
                uint32_t cfgAddr = w[ci], cfgLen = w[ci + 1];
                int nal = (cfgLen >> 24) == 2 ? 2 : 4;   // VXD375 [21] / VXD390 [27] top byte
                if (codec == 2 && readGuest(cfgAddr, cfg, cfgLen & 0xffffff)) openH264(cfg, nal);
                else if (codec == 1) closeSession();  // MPEG-4: config arrives with the first frame (sel 2)
                else fprintf(stderr, "[vxd] codec %u not decoded on the host\n", codec);
                o[0] = 4;   // DPB size: the framework keeps out[0] + 3 output slots
                o[9] = 1;   // context handle
                *soutSize = 40;
                return kIOReturnSuccess;
            }
            case 3:
                if (sinSize >= 8 && w[0] < std::size(slots)) slots[w[0]] = w[1];
                if (o && outMax >= 4) { o[0] = 0; *soutSize = 4; }
                return kIOReturnSuccess;
            case 4:
                if (sinSize >= 4 && w[0] < std::size(slots)) slots[w[0]] = 0;
                if (o && outMax >= 4) { o[0] = 0; *soutSize = 4; }
                return kIOReturnSuccess;
            case 2: {
                // iOS 6+ frameworks pass a 0x41c out struct, iOS 4.3 / 5.x 0x418 (the leading fields are the same).
                if (!o || outMax < 0x418 || sinSize < 28) return kIOReturnSuccess;
                size_t outSize = std::min<size_t>(outMax, 0x41c);
                memset(o, 0, outSize);
                uint32_t slot = w[3];
                if (v390 && sinSize >= 36 && w[8] != 0xffffffffu) {
                    static int warned;
                    if (warned++ < 4) fprintf(stderr, "[vxd] second output slot %u ignored\n", w[8]);
                }
                std::vector<uint8_t> au;
                if (readGuest(w[0], au, w[1])) decodeTo(slot, au);
                // The host decoder keeps its own reference frames, so the slot is free once the framework hands it on.
                o[1] = 1;
                o[2] = slot;
                *soutSize = outSize;
                return kIOReturnSuccess;
            }
            case 1:
                fprintf(stderr, "[vxd] flush after %llu decoded frames (%llu failed)\n", (unsigned long long)decoded, (unsigned long long)failed);
                decoded = failed = 0;   // counts are per flush (the close line reports the rest)
                if (o && outMax >= 8) { size_t n = std::min<size_t>(outMax, 264); memset(o, 0, n); *soutSize = n; }
                return kIOReturnSuccess;
            default:
                if (o && outMax >= 4) { memset(o, 0, 4); *soutSize = 4; }
                return kIOReturnSuccess;
        }
    }
    int mapMemory(uint32_t type, uint32_t*, uint32_t*) override {
        fprintf(stderr, "[vxd] mapMemory(type %u) -> unsupported\n", type);
        return kIOReturnUnsupported;
    }
    void setNotificationPort(uint32_t type, uint32_t ref) override { fprintf(stderr, "[vxd] setNotificationPort type=%u ref=%x\n", type, ref); }
};

// AppleD5500, from the disassembly of iOS 9.3.5's H264H8 / MP4VH8.videodecoder (all struct methods):
//   sel 8  async, at open: in {callback, context} (pointers). The driver puts them in the completion's reference.
//   sel 0  create: in 0xf8 B {[0] w, [1] h, [2] config length | NAL length size << 24, [3] NAL length size, byte 0x10 codec
//          (1 = MPEG-4 Part 2, 2 = H.264, 3 = HEVC), ..., [0x22] bitstream surface id}. The config (length-prefixed SPS/PPS)
//          is at the start of the bitstream surface. out 0x40 B: [0] DPB size (output pool = out[0] + 3 slots).
//   sel 3 / 4  bind {slot, surface id} / unbind {slot}, as VXD.
//   sel 2  decode: in 0x840 B {[0] size, [1] frame number, [2] output slot, [3] second output slot or -1, [4] offset of the frame
//          in the bitstream surface, [5] ring size, ..., byte 0x24 encrypted}. out 0x3d0 B: [0x22] decode, [0x23] decrypt error.
//   sel 1  destroy: out 0x84 B {u16 slots to display, u16 slots to release, ...}.
// The bitstream surface is [ring of frames, `ring size` bytes][result records, 0x3d0 bytes each]. A frame is done when the
// completion {frame number, error, record index} arrives; the guest then reads that record: u16 [3] count + u16 [4..] slots to
// release, word [0x25] slot to display, [0x27]/[0x28] offset and size of the frame, which it gives back to the ring (checked
// against the oldest one). It waits for every frame to come back before sel 1, so each sel 2 must be completed.
struct D5500Client : VxdClient {
    static constexpr uint32_t kRecord = 0x3d0, kRecords = 64;
    uint32_t bitstream = 0, records = 0;   // surface id; completions so far
    kern::iokit::AsyncReply done;

    explicit D5500Client(std::shared_ptr<gfx::Gfx> gg) : VxdClient(std::move(gg), false) {}

    // n bytes at `off` of the bitstream surface, or null. g->mu held.
    uint8_t* stream(uint32_t off, uint32_t n) {
        auto s = g ? g->find(bitstream) : nullptr;
        if (!s || !s->hasHost() || (uint64_t)off + n > s->stateOff) return nullptr;
        return s->hostBase() + off;
    }
    bool readStream(uint32_t off, uint32_t n, std::vector<uint8_t>& out) {
        if (!g || !n) return false;
        std::lock_guard<std::mutex> lk(g->mu);
        const uint8_t* p = stream(off, n);
        if (!p) return false;
        out.assign(p, p + n);
        return true;
    }

    void complete(const uint32_t* w, bool ok) {
        uint32_t index = records++ % kRecords;
        bool put = false;
        if (g) {
            std::lock_guard<std::mutex> lk(g->mu);
            if (uint8_t* r = (uint64_t)w[5] + kRecord * kRecords <= UINT32_MAX ? stream(w[5] + index * kRecord, kRecord) : nullptr) {
                memset(r, 0, kRecord);
                uint16_t* h = (uint16_t*)r;
                uint32_t* d = (uint32_t*)r;
                h[3] = 1;                    // the host decoder keeps its own references: release the slot at once
                h[4] = (uint16_t)w[2];
                d[0x25] = w[2];
                d[0x27] = w[4];
                d[0x28] = w[0];
                put = true;
            }
        }
        static int warned;
        if ((!put || !done) && warned++ < 4) fprintf(stderr, "[d5500] frame %u can't be completed (record %d, callback %d)\n", w[1], put, (bool)done);
        if (!put || !done) return;
        const uint64_t args[3] = {w[1], ok ? 0u : 1u, index};
        done.complete(kIOReturnSuccess, args, 3);
    }

    int asyncMethod(kern::iokit::AsyncReply reply, uint32_t sel, const uint64_t*, uint32_t, const void* sin, size_t sinSize, uint64_t*,
                    uint32_t* nout, void*, size_t* soutSize) override {
        if (nout) *nout = 0;
        if (soutSize) *soutSize = 0;
        if (sel != 8) return kIOReturnUnsupported;
        for (size_t i = 0, n = sinSize / 2; i < 2 && (n == 4 || n == 8); i++) memcpy(&reply.reference[1 + i], (const uint8_t*)sin + i * n, n);
        done = std::move(reply);
        return kIOReturnSuccess;
    }

    int externalMethod(uint32_t sel, const uint64_t* in, uint32_t nin, const void* sin, size_t sinSize, uint64_t* out, uint32_t* nout,
                       void* sout, size_t* soutSize) override {
        if (sel == 3 || sel == 4) return VxdClient::externalMethod(sel, in, nin, sin, sinSize, out, nout, sout, soutSize);
        const uint32_t* w = (const uint32_t*)sin;
        if (trace() || sel == 0) {
            fprintf(stderr, "[d5500] selector %u struct=%zu soutMax=%zu |", sel, sinSize, soutSize ? *soutSize : 0);
            for (size_t i = 0; sin && i + 4 <= sinSize && i < (sel == 0 ? 0x90u : 0x28u); i += 4) fprintf(stderr, " %x", w[i / 4]);
            fprintf(stderr, "\n");
        }
        if (nout) *nout = 0;
        size_t outMax = soutSize ? *soutSize : 0;
        size_t outSize = std::min<size_t>(outMax, sel == 0 ? 0x40 : sel == 1 ? 0x84 : sel == 2 ? 0x3d0 : 4);
        if (soutSize) *soutSize = outSize;
        uint32_t* o = (uint32_t*)sout;
        if (o) memset(o, 0, outSize);
        if (sel == 0) {
            if (sinSize < 0x8c || outSize < 4) return gfx::kIOReturnBadArgument;
            closeSession();
            width = w[0];
            height = w[1];
            codec = w[4] & 0xff;
            bitstream = w[0x22];
            std::vector<uint8_t> cfg;
            if (codec == 2) {
                if (!readStream(0, w[2] & 0xffffff, cfg) || !openH264(cfg, w[2] >> 24 == 2 ? 2 : 4)) return kIOReturnUnsupported;
            } else if (codec != 1) {       // MPEG-4: the config arrives with the first frame
                fprintf(stderr, "[d5500] codec %u not decoded on the host\n", codec);
                return kIOReturnUnsupported;
            }
            o[0] = 4;
        } else if (sel == 1) {
            fprintf(stderr, "[d5500] destroy after %llu decoded frames (%llu failed)\n", (unsigned long long)decoded, (unsigned long long)failed);
            decoded = failed = 0;
            closeSession();
        } else if (sel == 2) {
            if (sinSize < 0x28) return gfx::kIOReturnBadArgument;
            std::vector<uint8_t> au;
            complete(w, readStream(w[4], w[0], au) && decodeTo(w[2], au));
        }
        return kIOReturnSuccess;
    }
};

// PurplishVideoDecoder: the host side of media/guest/purplishvd.c, the VideoToolbox decoder plugin iPhone OS 1.x-3.x
// guests get instead of Apple's hardware-level ones (profile::vt_plugins; kern/seed.cpp installs it). Struct methods:
//   sel 0 open   in {'PVD1', codec ('avc1' | 'mp4v'), width, height, config address, config length}: the avcC / esds
//                atom payload. out {status (0 = ok)}.
//   sel 1 decode in {AU address, AU length, pixel format, plane count, then per plane (3 max) {base, bytes per row,
//                width, height}}: decodes the access unit (sample data as the stream stores it) and writes the picture
//                into the planes ('y420' 3-plane planar, or '420v' / '420f' 2-plane). out {status, 1 if written}.
struct PvdClient : VxdClient {
    int nal = 4;
    explicit PvdClient(std::shared_ptr<gfx::Gfx> gg) : VxdClient(std::move(gg), false) {}

    // avcC (ISO 14496-15 AVCDecoderConfigurationRecord) -> length-prefixed SPS/PPS as openH264 takes them.
    bool openAvcC(const std::vector<uint8_t>& c) {
        if (c.size() < 7 || c[0] != 1) { fprintf(stderr, "[pvd] bad avcC (%zu bytes)\n", c.size()); return false; }
        nal = (c[4] & 3) + 1;
        if (nal != 2 && nal != 4) { fprintf(stderr, "[pvd] avcC NAL length size %d not supported\n", nal); return false; }
        std::vector<uint8_t> cfg;
        size_t p = 5;
        for (int set = 0; set < 2; set++) {
            if (p >= c.size()) return false;
            int n = set == 0 ? (c[p] & 0x1f) : c[p];
            p++;
            for (int i = 0; i < n; i++) {
                if (p + 2 > c.size()) return false;
                size_t len = (size_t)c[p] << 8 | c[p + 1];
                p += 2;
                if (p + len > c.size()) return false;
                if (nal == 4) { cfg.push_back(len >> 24); cfg.push_back(len >> 16); }
                cfg.push_back(len >> 8); cfg.push_back(len);
                cfg.insert(cfg.end(), c.begin() + p, c.begin() + p + len);
                p += len;
            }
        }
        return openH264(cfg, nal);
    }

    // esds (version/flags, then ES_Descriptor > DecoderConfigDescriptor > DecoderSpecificInfo) -> the DSI bytes.
    static bool esdsDsi(const std::vector<uint8_t>& e, std::vector<uint8_t>& dsi) {
        size_t p = 4;
        auto desc = [&](uint8_t& tag, size_t& len) {
            if (p >= e.size()) return false;
            tag = e[p++];
            len = 0;
            for (int i = 0; i < 4 && p < e.size(); i++) {
                uint8_t b = e[p++];
                len = len << 7 | (b & 0x7f);
                if (!(b & 0x80)) break;
            }
            return p + len <= e.size();
        };
        uint8_t tag; size_t len;
        if (!desc(tag, len) || tag != 3) return false;
        uint8_t fl = e[p + 2];
        p += 3;
        if (fl & 0x80) p += 2;                           // dependsOn_ES_ID
        if (fl & 0x40) { if (p >= e.size()) return false; p += 1 + e[p]; }   // URL
        if (fl & 0x20) p += 2;                           // OCR_ES_Id
        if (!desc(tag, len) || tag != 4) return false;
        p += 13;
        if (!desc(tag, len) || tag != 5) return false;
        dsi.assign(e.begin() + p, e.begin() + p + len);
        return true;
    }

    // Copy the decoded 420v picture into the guest's planes.
    bool writePlanes(const h264::Frame& f, uint32_t fmt, const uint32_t* pl, uint32_t np) {
        if (!host || !host->write) return false;
        const uint8_t* y = f.plane[0];
        const uint8_t* uv = f.plane[1];
        size_t ybpr = f.stride[0], uvbpr = f.stride[1];
        size_t yw = f.width, yh = f.height;
        size_t cw = (f.width + 1) / 2, ch = (f.height + 1) / 2;
        bool ok = y && uv;
        auto P = [&](int i, int f) { return pl[4 * i + f]; };   // f: 0 base, 1 bpr, 2 width, 3 height
        std::vector<uint8_t> row;
        auto copy = [&](int i, const uint8_t* src, size_t sbpr, size_t w, size_t h) {
            size_t rows = std::min<size_t>(h, P(i, 3)), n = std::min<size_t>({w, (size_t)P(i, 1), sbpr});
            for (size_t r = 0; r < rows && ok; r++) ok = host->write(P(i, 0) + (uint32_t)(r * P(i, 1)), src + r * sbpr, n);
        };
        if (ok && fmt == 0x79343230 && np == 3) {           // 'y420': Y, Cb, Cr planes
            copy(0, y, ybpr, yw, yh);
            for (int c = 0; c < 2 && ok; c++) {
                size_t rows = std::min<size_t>(ch, P(1 + c, 3)), w = std::min<size_t>(cw, P(1 + c, 1));
                row.resize(w);
                for (size_t r = 0; r < rows && ok; r++) {
                    const uint8_t* s = uv + r * uvbpr + c;
                    for (size_t x = 0; x < w; x++) row[x] = s[2 * x];
                    ok = host->write(P(1 + c, 0) + (uint32_t)(r * P(1 + c, 1)), row.data(), w);
                }
            }
        } else if (ok && np == 2) {                          // '420v' / '420f': Y, CbCr
            copy(0, y, ybpr, yw, yh);
            copy(1, uv, uvbpr, cw * 2, ch);
        } else {
            static int warned;
            if (warned++ < 4) fprintf(stderr, "[pvd] output format %.4s with %u planes not supported\n", (const char*)&fmt, np);
            ok = false;
        }
        return ok;
    }

    int externalMethod(uint32_t sel, const uint64_t*, uint32_t, const void* sin, size_t sinSize, uint64_t*, uint32_t* nout,
                       void* sout, size_t* soutSize) override {
        const uint32_t* w = (const uint32_t*)sin;
        if (nout) *nout = 0;
        size_t outMax = soutSize ? *soutSize : 0;
        if (soutSize) *soutSize = 0;
        uint32_t* o = (uint32_t*)sout;
        if (!o || outMax < 4) return kIOReturnSuccess;
        if (sel == 0 && sinSize >= 24 && w[0] == 0x50564431) {
            codec = w[1]; width = w[2]; height = w[3];
            std::vector<uint8_t> cfg;
            bool ok = readGuest(w[4], cfg, std::min<uint32_t>(w[5], 1u << 16));
            if (ok && codec == 0x61766331) ok = openAvcC(cfg);
            else if (ok && codec == 0x6d703476) {
                std::vector<uint8_t> dsi;
                ok = esdsDsi(cfg, dsi) && openMP4V(dsi.data(), dsi.size());
                if (!ok) fprintf(stderr, "[pvd] no MPEG-4 decoder config in the esds (%zu bytes)\n", cfg.size());
            } else if (ok) { fprintf(stderr, "[pvd] codec %.4s not supported\n", (const char*)&codec); ok = false; }
            fprintf(stderr, "[pvd] open %.4s %ux%u config %u bytes: %s\n", (const char*)&codec, width, height, w[5], ok ? "ok" : "failed");
            o[0] = ok ? 0 : 1;
            *soutSize = 4;
            return kIOReturnSuccess;
        }
        if (sel == 1 && sinSize >= 16 + 12 * 4 && outMax >= 8) {
            std::vector<uint8_t> au;
            o[0] = (uint32_t)-12909; o[1] = 0;   // kVTVideoDecoderBadDataErr
            *soutSize = 8;
            if (!readGuest(w[0], au, std::min<uint32_t>(w[1], 16u << 20))) return kIOReturnSuccess;
            h264::Frame f;
            if (!decode(au, &f)) return kIOReturnSuccess;
            if (writePlanes(f, w[2], w + 4, std::min<uint32_t>(w[3], 3))) { o[0] = 0; o[1] = 1; decoded++; }
            return kIOReturnSuccess;
        }
        return kIOReturnUnsupported;
    }
};
}  // namespace

void registerUserClients(std::shared_ptr<gfx::Gfx> g) {
    if (profile::vt_plugins()) {   // iPhone OS 1.x-3.x: the guest decoder plugin (media/guest) instead of the SoC's
        kern::iokit::register_service("PurplishVideoDecoder", {"PurplishVideoDecoder"}, "<dict></dict>");
        kern::iokit::register_user_client("PurplishVideoDecoder", [g](const std::string&, uint32_t type) {
            fprintf(stderr, "[pvd] open type %u\n", type);
            return std::make_unique<PvdClient>(g);
        });
        return;
    }
    const char* cls = profile::dev().vxd_class;   // nullptr: no video decoder service
    if (!cls) return;
    bool is390 = !strcmp(cls, "AppleVXD390"), d5500 = !strcmp(cls, "AppleD5500");   // otherwise AppleVXD375
    kern::iokit::register_service(cls, {cls}, "<dict></dict>");
    kern::iokit::register_user_client(cls, [g, is390, d5500](const std::string&, uint32_t type) -> std::unique_ptr<UserClient> {
        fprintf(stderr, "[vxd] open type %u\n", type);
        if (d5500) return std::make_unique<D5500Client>(g);
        return std::make_unique<VxdClient>(g, is390);
    });
}

}  // namespace media
