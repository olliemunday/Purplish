// media/h264_host.h on VideoToolbox (Apple hosts). Moved out of media/vxd.cpp.
#include "media/h264_host.h"

#include <CoreMedia/CoreMedia.h>
#include <CoreVideo/CoreVideo.h>
#include <VideoToolbox/VideoToolbox.h>

#include <cstdio>
#include <mutex>

namespace media::h264 {
namespace {

struct VtDecoder final : Decoder {
    CMVideoFormatDescriptionRef fmt = nullptr;
    VTDecompressionSessionRef session = nullptr;
    std::mutex outMu;
    CVImageBufferRef lastImage = nullptr;  // set by the VT output callback
    OSStatus lastStatus = 0;
    CVImageBufferRef held = nullptr;   // the picture the caller's Frame points into (locked for reading)
    uint32_t w = 0, h = 0;
    unsigned failed = 0;

    ~VtDecoder() override {
        releaseHeld();
        if (session) {
            VTDecompressionSessionWaitForAsynchronousFrames(session);
            VTDecompressionSessionInvalidate(session);
            CFRelease(session);
        }
        if (fmt) CFRelease(fmt);
        std::lock_guard<std::mutex> lk(outMu);
        if (lastImage) CVPixelBufferRelease(lastImage);
    }

    uint32_t width() const override { return w; }
    uint32_t height() const override { return h; }

    void releaseHeld() {
        if (!held) return;
        CVPixelBufferUnlockBaseAddress(held, kCVPixelBufferLock_ReadOnly);
        CVPixelBufferRelease(held);
        held = nullptr;
    }

    static void outputCallback(void* refcon, void*, OSStatus status, VTDecodeInfoFlags, CVImageBufferRef image, CMTime, CMTime) {
        auto* self = (VtDecoder*)refcon;
        std::lock_guard<std::mutex> lk(self->outMu);
        self->lastStatus = status;
        if (self->lastImage) CVPixelBufferRelease(self->lastImage);
        self->lastImage = image ? CVPixelBufferRetain(image) : nullptr;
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
    CVImageBufferRef decodeImage(const uint8_t* au, size_t n) {
        CMBlockBufferRef bb = nullptr;
        OSStatus st = CMBlockBufferCreateWithMemoryBlock(kCFAllocatorDefault, nullptr, n, kCFAllocatorDefault, nullptr, 0,
                                                         n, kCMBlockBufferAssureMemoryNowFlag, &bb);
        if (st) return nullptr;
        CMBlockBufferReplaceDataBytes(au, bb, 0, n);
        CMSampleBufferRef sb = nullptr;
        size_t sz = n;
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

    bool decode(const uint8_t* au, size_t n, Frame* out) override {
        releaseHeld();
        CVImageBufferRef img = n ? decodeImage(au, n) : nullptr;
        if (!img) return false;
        CVPixelBufferLockBaseAddress(img, kCVPixelBufferLock_ReadOnly);
        held = img;
        for (int pl = 0; pl < 2; pl++) {
            out->plane[pl] = (const uint8_t*)CVPixelBufferGetBaseAddressOfPlane(img, pl);
            out->stride[pl] = CVPixelBufferGetBytesPerRowOfPlane(img, pl);
        }
        out->width = (uint32_t)CVPixelBufferGetWidthOfPlane(img, 0);
        out->height = (uint32_t)CVPixelBufferGetHeightOfPlane(img, 0);
        return true;
    }
};

}  // namespace

std::unique_ptr<Decoder> create_h264(const std::vector<Nal>& sps, const std::vector<Nal>& pps, int nal_length_size) {
    std::vector<const uint8_t*> ps;
    std::vector<size_t> sizes;
    for (const auto* set : {&sps, &pps})
        for (const Nal& nal : *set) { ps.push_back(nal.data()); sizes.push_back(nal.size()); }
    auto d = std::make_unique<VtDecoder>();
    OSStatus st = CMVideoFormatDescriptionCreateFromH264ParameterSets(kCFAllocatorDefault, ps.size(), ps.data(), sizes.data(),
                                                                      nal_length_size, &d->fmt);
    if (st) { fprintf(stderr, "[vxd] CMVideoFormatDescriptionCreateFromH264ParameterSets: %d\n", (int)st); d->fmt = nullptr; return nullptr; }
    if (!d->createSession()) return nullptr;
    CMVideoDimensions dim = CMVideoFormatDescriptionGetDimensions(d->fmt);
    d->w = (uint32_t)dim.width;
    d->h = (uint32_t)dim.height;
    return d;
}

// VideoToolbox takes the MPEG-4 headers as an esds atom (ES_Descriptor > DecoderConfigDescriptor (object type
// 0x20, visual) > DecoderSpecificInfo).
std::unique_ptr<Decoder> create_mpeg4(const uint8_t* vol, size_t n, uint32_t width, uint32_t height) {
    auto desc = [](std::vector<uint8_t>& o, uint8_t tag, const std::vector<uint8_t>& body) {
        size_t len = body.size();
        o.push_back(tag);
        o.push_back(0x80 | ((len >> 21) & 0x7f)); o.push_back(0x80 | ((len >> 14) & 0x7f));
        o.push_back(0x80 | ((len >> 7) & 0x7f)); o.push_back(len & 0x7f);
        o.insert(o.end(), body.begin(), body.end());
    };
    std::vector<uint8_t> dsi(vol, vol + n), dcd = {0x20, 0x11, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0}, es = {0, 1, 0};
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
    auto d = std::make_unique<VtDecoder>();
    OSStatus st = CMVideoFormatDescriptionCreate(kCFAllocatorDefault, kCMVideoCodecType_MPEG4Video, (int32_t)width, (int32_t)height, ext, &d->fmt);
    CFRelease(ext);
    if (st) { fprintf(stderr, "[vxd] CMVideoFormatDescriptionCreate(mp4v): %d\n", (int)st); d->fmt = nullptr; return nullptr; }
    if (!d->createSession()) return nullptr;
    d->w = width;
    d->h = height;
    return d;
}

}  // namespace media::h264
