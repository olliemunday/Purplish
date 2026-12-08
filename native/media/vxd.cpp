// AppleVXD375 (iPhone 4 / A4 video decoder, Imagination VXD) user client. The real kext parses
// H.264 on the VXD's MTX firmware; here the host decodes with VideoToolbox and writes '420v'
// pixels straight into the guest's output IOSurfaces. VXD-NOTES.md has the reply contract.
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
// Ours first: the Apple headers below #define kIOReturn* as macros (same values).
#include "gfx/gfx.h"
#include "kern/iokit/user_client.h"
#include "profile/profile.h"

#include <CoreMedia/CoreMedia.h>
#include <CoreVideo/CoreVideo.h>
#include <VideoToolbox/VideoToolbox.h>

#include <TargetConditionals.h>
#if TARGET_OS_IPHONE
// No IOKit headers on iOS: use ours.
using gfx::kIOReturnSuccess;
using gfx::kIOReturnUnsupported;
#endif

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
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
    uint32_t slots[64] = {};  // slot -> IOSurface id
    CMVideoFormatDescriptionRef fmt = nullptr;
    VTDecompressionSessionRef session = nullptr;
    std::mutex outMu;
    CVImageBufferRef lastImage = nullptr;  // set by the VT output callback
    OSStatus lastStatus = 0;
    uint64_t decoded = 0, failed = 0;

    VxdClient(std::shared_ptr<gfx::Gfx> gg, bool is390) : g(std::move(gg)), v390(is390) {}
    ~VxdClient() override {
        if (decoded || failed) fprintf(stderr, "[vxd] close after %llu decoded frames (%llu failed)\n", (unsigned long long)decoded, (unsigned long long)failed);
        closeSession();
    }

    void closeSession() {
        if (session) {
            VTDecompressionSessionWaitForAsynchronousFrames(session);
            VTDecompressionSessionInvalidate(session);
            CFRelease(session);
            session = nullptr;
        }
        if (fmt) { CFRelease(fmt); fmt = nullptr; }
        std::lock_guard<std::mutex> lk(outMu);
        if (lastImage) { CVPixelBufferRelease(lastImage); lastImage = nullptr; }
    }

    static void outputCallback(void* refcon, void*, OSStatus status, VTDecodeInfoFlags, CVImageBufferRef image, CMTime, CMTime) {
        auto* self = (VxdClient*)refcon;
        std::lock_guard<std::mutex> lk(self->outMu);
        self->lastStatus = status;
        if (self->lastImage) CVPixelBufferRelease(self->lastImage);
        self->lastImage = image ? CVPixelBufferRetain(image) : nullptr;
    }

    // Config = `nal`-byte (4, or 2 on VXD390 streams) big-endian length + NAL, repeated (SPS type 7, PPS type 8).
    // Frames use the same length size.
    bool openH264(const std::vector<uint8_t>& cfg, int nal = 4) {
        closeSession();
        std::vector<const uint8_t*> sps, pps;
        std::vector<size_t> spsN, ppsN;
        for (size_t p = 0; p + nal <= cfg.size();) {
            uint32_t n = nal == 2 ? (uint32_t)cfg[p] << 8 | cfg[p + 1]
                                  : (uint32_t)cfg[p] << 24 | cfg[p + 1] << 16 | cfg[p + 2] << 8 | cfg[p + 3];
            p += nal;
            if (!n || p + n > cfg.size()) break;
            uint8_t t = cfg[p] & 0x1f;
            if (t == 7) { sps.push_back(&cfg[p]); spsN.push_back(n); }
            if (t == 8) { pps.push_back(&cfg[p]); ppsN.push_back(n); }
            p += n;
        }
        if (sps.empty() || pps.empty()) {
            fprintf(stderr, "[vxd] config has no SPS/PPS (%zu bytes)\n", cfg.size());
            return false;
        }
        std::vector<const uint8_t*> ps(sps);
        std::vector<size_t> sizes(spsN);
        ps.insert(ps.end(), pps.begin(), pps.end());
        sizes.insert(sizes.end(), ppsN.begin(), ppsN.end());
        OSStatus st = CMVideoFormatDescriptionCreateFromH264ParameterSets(kCFAllocatorDefault, ps.size(), ps.data(), sizes.data(), nal, &fmt);
        if (st) { fprintf(stderr, "[vxd] CMVideoFormatDescriptionCreateFromH264ParameterSets: %d\n", (int)st); fmt = nullptr; return false; }
        if (!createSession()) return false;
        CMVideoDimensions d = CMVideoFormatDescriptionGetDimensions(fmt);
        fprintf(stderr, "[vxd] H.264 session %dx%d (sps %zu pps %zu)%s\n", d.width, d.height, sps.size(), pps.size(),
                nal == 4 ? "" : " NAL length 2");
        return true;
    }

    // MPEG-4 Part 2 (codec 1). MP4VH2.videodecoder sends no config with sel 0: the first frame carries the
    // VOS/VO/VOL headers (copied from the esds) in front of the first VOP. Wrap them in an esds atom
    // (ES_Descriptor > DecoderConfigDescriptor (object type 0x20, visual) > DecoderSpecificInfo) for VT.
    bool openMP4V(const uint8_t* cfg, size_t n) {
        closeSession();
        auto desc = [](std::vector<uint8_t>& o, uint8_t tag, const std::vector<uint8_t>& body) {
            size_t len = body.size();
            o.push_back(tag);
            o.push_back(0x80 | ((len >> 21) & 0x7f)); o.push_back(0x80 | ((len >> 14) & 0x7f));
            o.push_back(0x80 | ((len >> 7) & 0x7f)); o.push_back(len & 0x7f);
            o.insert(o.end(), body.begin(), body.end());
        };
        std::vector<uint8_t> dsi(cfg, cfg + n), dcd = {0x20, 0x11, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0}, es = {0, 1, 0};
        desc(dcd, 5, dsi);
        desc(es, 4, dcd);
        desc(es, 6, std::vector<uint8_t>{2});
        std::vector<uint8_t> esds = {0, 0, 0, 0};  // version + flags
        desc(esds, 3, es);
        CFDataRef data = CFDataCreate(nullptr, esds.data(), (CFIndex)esds.size());
        const void* ak[] = {CFSTR("esds")};
        const void* av[] = {data};
        CFDictionaryRef atoms = CFDictionaryCreate(nullptr, ak, av, 1, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
        CFRelease(data);
        const void* ek[] = {kCMFormatDescriptionExtension_SampleDescriptionExtensionAtoms};
        const void* ev[] = {atoms};
        CFDictionaryRef ext = CFDictionaryCreate(nullptr, ek, ev, 1, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
        CFRelease(atoms);
        OSStatus st = CMVideoFormatDescriptionCreate(kCFAllocatorDefault, kCMVideoCodecType_MPEG4Video, (int32_t)width, (int32_t)height, ext, &fmt);
        CFRelease(ext);
        if (st) { fprintf(stderr, "[vxd] CMVideoFormatDescriptionCreate(mp4v): %d\n", (int)st); fmt = nullptr; return false; }
        if (!createSession()) return false;
        fprintf(stderr, "[vxd] MPEG-4 session %ux%u (config %zu bytes)\n", width, height, n);
        return true;
    }

    // Offset of the first VOP start code (00 00 01 B6) in an MPEG-4 frame, or n.
    static size_t findVop(const uint8_t* p, size_t n) {
        for (size_t i = 0; i + 4 <= n; i++)
            if (p[i] == 0 && p[i + 1] == 0 && p[i + 2] == 1 && p[i + 3] == 0xb6) return i;
        return n;
    }

    bool createSession() {
        int32_t pf = kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange;
        CFNumberRef pfn = CFNumberCreate(nullptr, kCFNumberSInt32Type, &pf);
        const void* k[] = {kCVPixelBufferPixelFormatTypeKey};
        const void* v[] = {pfn};
        CFDictionaryRef attrs = CFDictionaryCreate(nullptr, k, v, 1, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
        CFRelease(pfn);
        VTDecompressionOutputCallbackRecord cb = {outputCallback, this};
        OSStatus st = VTDecompressionSessionCreate(kCFAllocatorDefault, fmt, nullptr, attrs, &cb, &session);
        CFRelease(attrs);
        if (st) { fprintf(stderr, "[vxd] VTDecompressionSessionCreate: %d\n", (int)st); session = nullptr; return false; }
        return true;
    }

    // Decode one access unit synchronously (decode order, no reordering); returns the image (retained) or null.
    CVImageBufferRef decode(const std::vector<uint8_t>& au) {
        if (!session || au.empty()) return nullptr;
        CMBlockBufferRef bb = nullptr;
        OSStatus st = CMBlockBufferCreateWithMemoryBlock(kCFAllocatorDefault, nullptr, au.size(), kCFAllocatorDefault, nullptr, 0,
                                                         au.size(), kCMBlockBufferAssureMemoryNowFlag, &bb);
        if (st) return nullptr;
        CMBlockBufferReplaceDataBytes(au.data(), bb, 0, au.size());
        CMSampleBufferRef sb = nullptr;
        size_t sz = au.size();
        st = CMSampleBufferCreateReady(kCFAllocatorDefault, bb, fmt, 1, 0, nullptr, 1, &sz, &sb);
        CFRelease(bb);
        if (st) return nullptr;
        {
            std::lock_guard<std::mutex> lk(outMu);
            if (lastImage) { CVPixelBufferRelease(lastImage); lastImage = nullptr; }
            lastStatus = 0;
        }
        VTDecodeInfoFlags info = 0;
        st = VTDecompressionSessionDecodeFrame(session, sb, 0, nullptr, &info);
        VTDecompressionSessionWaitForAsynchronousFrames(session);
        CFRelease(sb);
        std::lock_guard<std::mutex> lk(outMu);
        CVImageBufferRef img = lastImage;
        lastImage = nullptr;
        if ((st || !img) && failed++ < 8) fprintf(stderr, "[vxd] decode failed: %d / %d\n", (int)st, (int)lastStatus);
        return img;
    }

    // Copy a 420v CVPixelBuffer into the IOSurface bound to `slot` (NV12 planes per its plane info).
    void writeSlot(uint32_t slot, CVImageBufferRef img) {
        if (!g || slot >= 64 || !slots[slot]) return;
        std::lock_guard<std::mutex> lk(g->mu);
        auto s = g->find(slots[slot]);
        if (!s || !s->hasHost() || s->planes.size() < 2) {
            static int warned;
            if (warned++ < 4) fprintf(stderr, "[vxd] slot %u surface %u not writable (planes %zu)\n", slot, slots[slot], s ? s->planes.size() : (size_t)0);
            return;
        }
        CVPixelBufferLockBaseAddress(img, kCVPixelBufferLock_ReadOnly);
        uint8_t* base = s->hostBase();
        uint32_t limit = s->stateOff;  // the pixel area ends where the state page starts
        for (int pl = 0; pl < 2; pl++) {
            const auto& P = s->planes[pl];
            const uint8_t* src = (const uint8_t*)CVPixelBufferGetBaseAddressOfPlane(img, pl);
            if (!src) continue;
            size_t srcBpr = CVPixelBufferGetBytesPerRowOfPlane(img, pl);
            size_t rows = std::min<size_t>(CVPixelBufferGetHeightOfPlane(img, pl), P.height);
            size_t rowBytes = std::min<size_t>({srcBpr, (size_t)P.bytesPerRow, CVPixelBufferGetWidthOfPlane(img, pl) * (size_t)(pl ? 2 : 1)});
            for (size_t y = 0; y < rows; y++) {
                size_t off = (size_t)P.offset + y * P.bytesPerRow;
                if (off + rowBytes > limit) break;
                memcpy(base + off, src + y * srcBpr, rowBytes);
            }
        }
        CVPixelBufferUnlockBaseAddress(img, kCVPixelBufferLock_ReadOnly);
        s->seed++;
        g->writeState(*s);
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
                if (sinSize >= 8 && w[0] < 64) slots[w[0]] = w[1];
                if (o && outMax >= 4) { o[0] = 0; *soutSize = 4; }
                return kIOReturnSuccess;
            case 4:
                if (sinSize >= 4 && w[0] < 64) slots[w[0]] = 0;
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
                if (codec == 2 && readGuest(w[0], au, w[1])) {
                    if (CVImageBufferRef img = decode(au)) {
                        writeSlot(slot, img);
                        CVPixelBufferRelease(img);
                        decoded++;
                    }
                } else if (codec == 1 && readGuest(w[0], au, w[1])) {
                    // [VOS/VO/VOL headers] VOP 00 00 01 AF (the wrapper's end marker). VT gets the VOP alone.
                    size_t n = au.size();
                    if (n >= 4 && au[n - 4] == 0 && au[n - 3] == 0 && au[n - 2] == 1 && au[n - 1] == 0xaf) n -= 4;
                    size_t vop = findVop(au.data(), n);
                    if (!session && vop > 0 && vop < n) openMP4V(au.data(), vop);
                    if (session && vop < n) {
                        std::vector<uint8_t> frame(au.begin() + vop, au.begin() + n);
                        if (CVImageBufferRef img = decode(frame)) {
                            writeSlot(slot, img);
                            CVPixelBufferRelease(img);
                            decoded++;
                        }
                    }
                }
                // VT keeps its own reference frames, so the slot is free once the framework hands it on.
                o[1] = 1;
                o[2] = slot;
                *soutSize = outSize;
                return kIOReturnSuccess;
            }
            case 1:
                if (session) VTDecompressionSessionWaitForAsynchronousFrames(session);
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
    bool writePlanes(CVImageBufferRef img, uint32_t fmt, const uint32_t* pl, uint32_t np) {
        if (!host || !host->write) return false;
        CVPixelBufferLockBaseAddress(img, kCVPixelBufferLock_ReadOnly);
        const uint8_t* y = (const uint8_t*)CVPixelBufferGetBaseAddressOfPlane(img, 0);
        const uint8_t* uv = (const uint8_t*)CVPixelBufferGetBaseAddressOfPlane(img, 1);
        size_t ybpr = CVPixelBufferGetBytesPerRowOfPlane(img, 0), uvbpr = CVPixelBufferGetBytesPerRowOfPlane(img, 1);
        size_t yw = CVPixelBufferGetWidthOfPlane(img, 0), yh = CVPixelBufferGetHeightOfPlane(img, 0);
        size_t cw = CVPixelBufferGetWidthOfPlane(img, 1), ch = CVPixelBufferGetHeightOfPlane(img, 1);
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
        CVPixelBufferUnlockBaseAddress(img, kCVPixelBufferLock_ReadOnly);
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
            CVImageBufferRef img = decode(au);
            if (!img) return kIOReturnSuccess;
            if (writePlanes(img, w[2], w + 4, std::min<uint32_t>(w[3], 3))) { o[0] = 0; o[1] = 1; decoded++; }
            CVPixelBufferRelease(img);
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
    bool is390 = !strcmp(cls, "AppleVXD390");     // otherwise AppleVXD375
    kern::iokit::register_service(cls, {cls}, "<dict></dict>");
    kern::iokit::register_user_client(cls, [g, is390](const std::string&, uint32_t type) {
        fprintf(stderr, "[vxd] open type %u\n", type);
        return std::make_unique<VxdClient>(g, is390);
    });
}

}  // namespace media
