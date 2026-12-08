// The host side of the guest's camera: pictures from AVFoundation (macOS app, iPhone app) and the JPEG encoder.
#include "media/camera.h"

#import <AVFoundation/AVFoundation.h>
#import <ImageIO/ImageIO.h>
#include <TargetConditionals.h>

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <mutex>

namespace {
std::mutex g_mu;
CVPixelBufferRef g_latest;   // newest picture from the host camera ('420v')
}  // namespace

@interface PurplishCameraSink : NSObject <AVCaptureVideoDataOutputSampleBufferDelegate>
@end
@implementation PurplishCameraSink
- (void)captureOutput:(AVCaptureOutput*)output didOutputSampleBuffer:(CMSampleBufferRef)sample fromConnection:(AVCaptureConnection*)c {
    CVPixelBufferRef pb = CMSampleBufferGetImageBuffer(sample);
    if (!pb) return;
    CVPixelBufferRetain(pb);
    std::lock_guard<std::mutex> lk(g_mu);
    if (g_latest) CVPixelBufferRelease(g_latest);
    g_latest = pb;
}
@end

namespace media::camera {
namespace {
// One session for the whole process, driven on its own queue (startRunning blocks).
AVCaptureSession* g_session;
PurplishCameraSink* g_sink;
dispatch_queue_t g_queue, g_frames;
int g_users;
bool g_front;

AVCaptureDevice* pick(bool front) {
#if TARGET_OS_IPHONE
    return [AVCaptureDevice defaultDeviceWithDeviceType:AVCaptureDeviceTypeBuiltInWideAngleCamera
                                              mediaType:AVMediaTypeVideo
                                               position:front ? AVCaptureDevicePositionFront : AVCaptureDevicePositionBack];
#else
    (void)front;
    return [AVCaptureDevice defaultDeviceWithMediaType:AVMediaTypeVideo];
#endif
}

void configure(bool front) {   // on g_queue
    if (!g_session) {
        g_session = [AVCaptureSession new];
        g_sink = [PurplishCameraSink new];
        g_frames = dispatch_queue_create("purplish.camera.frames", DISPATCH_QUEUE_SERIAL);
    }
    [g_session beginConfiguration];
    for (AVCaptureInput* in in [g_session.inputs copy]) [g_session removeInput:in];
    for (AVCaptureOutput* out in [g_session.outputs copy]) [g_session removeOutput:out];
    AVCaptureDevice* dev = pick(front);
    NSError* err = nil;
    AVCaptureDeviceInput* input = dev ? [AVCaptureDeviceInput deviceInputWithDevice:dev error:&err] : nil;
    if (input && [g_session canAddInput:input]) [g_session addInput:input];
    else fprintf(stderr, "[camera] host input failed: %s\n", err.localizedDescription.UTF8String ?: "no device");
    AVCaptureVideoDataOutput* out = [AVCaptureVideoDataOutput new];
    out.videoSettings = @{(id)kCVPixelBufferPixelFormatTypeKey : @(kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange)};
    out.alwaysDiscardsLateVideoFrames = YES;
    [out setSampleBufferDelegate:g_sink queue:g_frames];
    if ([g_session canAddOutput:out]) [g_session addOutput:out];
    if ([g_session canSetSessionPreset:AVCaptureSessionPreset1920x1080]) g_session.sessionPreset = AVCaptureSessionPreset1920x1080;
    [g_session commitConfiguration];
    [g_session startRunning];
}
}  // namespace

bool start(bool front, int, int) {
    // Only an app that says why it wants the camera may ask for it (the command line tool shows the test pattern).
    const char* env = getenv("PURPLISH_CAMERA");
    if ((env && !atoi(env)) || ![NSBundle.mainBundle objectForInfoDictionaryKey:@"NSCameraUsageDescription"]) return false;
    AVAuthorizationStatus auth = [AVCaptureDevice authorizationStatusForMediaType:AVMediaTypeVideo];
    if (auth == AVAuthorizationStatusDenied || auth == AVAuthorizationStatusRestricted || !pick(front)) return false;
    static std::once_flag once;
    std::call_once(once, [] { g_queue = dispatch_queue_create("purplish.camera", DISPATCH_QUEUE_SERIAL); });
    dispatch_async(g_queue, ^{
        bool change = !g_users || g_front != front;
        g_users++;
        g_front = front;
        if (!change) return;
        {
            std::lock_guard<std::mutex> lk(g_mu);
            if (g_latest) CVPixelBufferRelease(g_latest);
            g_latest = nullptr;
        }
        if (auth == AVAuthorizationStatusAuthorized) { configure(front); return; }
        dispatch_suspend(g_queue);
        [AVCaptureDevice requestAccessForMediaType:AVMediaTypeVideo completionHandler:^(BOOL ok) {
            dispatch_resume(g_queue);
            if (ok) dispatch_async(g_queue, ^{ if (g_users) configure(g_front); });
        }];
    });
    return true;
}

void stop() {
    if (!g_queue) return;
    dispatch_async(g_queue, ^{
        if (g_users && !--g_users) [g_session stopRunning];
    });
}

// The guest's sensor is mounted like an iPhone's: its landscape picture is turned a quarter clockwise to stand
// upright. An iPhone's own camera delivers the same thing; a Mac's delivers it upright, so it is turned back here.
bool frame(int w, int h, std::vector<uint8_t>& y, std::vector<uint8_t>& uv) {
    CVPixelBufferRef pb;
    {
        std::lock_guard<std::mutex> lk(g_mu);
        pb = g_latest ? CVPixelBufferRetain(g_latest) : nullptr;
    }
    if (!pb) return false;
#if TARGET_OS_IPHONE
    const bool turn = false;
#else
    const bool turn = true;
#endif
    CVPixelBufferLockBaseAddress(pb, kCVPixelBufferLock_ReadOnly);
    const uint8_t* sy = (const uint8_t*)CVPixelBufferGetBaseAddressOfPlane(pb, 0);
    const uint8_t* sc = (const uint8_t*)CVPixelBufferGetBaseAddressOfPlane(pb, 1);
    size_t syRow = CVPixelBufferGetBytesPerRowOfPlane(pb, 0), scRow = CVPixelBufferGetBytesPerRowOfPlane(pb, 1);
    int sw = (int)CVPixelBufferGetWidth(pb), sh = (int)CVPixelBufferGetHeight(pb);
    // The middle of the source with the shape the guest shows: w x h, or h x w when turned.
    int tw = turn ? h : w, th = turn ? w : h;
    int cw = sw, ch = (int)((int64_t)sw * th / tw);
    if (ch > sh) { ch = sh; cw = (int)((int64_t)sh * tw / th); }
    int cx = (sw - cw) / 2, cy = (sh - ch) / 2;
    std::vector<int> across(w), down(h);   // source coordinate driven by the destination column / row
    for (int x = 0; x < w; x++)
        across[x] = turn ? cy + (int)((int64_t)x * ch / w) : cx + (int)((int64_t)x * cw / w);
    for (int r = 0; r < h; r++)
        down[r] = turn ? cx + cw - 1 - (int)((int64_t)r * cw / h) : cy + (int)((int64_t)r * ch / h);
    y.resize((size_t)w * h);
    uv.resize((size_t)w * ((h + 1) / 2));
    for (int r = 0; r < h; r++)
        for (int x = 0; x < w; x++) {
            int u = turn ? down[r] : across[x], v = turn ? across[x] : down[r];
            y[(size_t)r * w + x] = sy[(size_t)v * syRow + u];
        }
    for (int r = 0; r < (h + 1) / 2; r++)
        for (int x = 0; x + 1 < w; x += 2) {
            int u = turn ? down[2 * r] : across[x], v = turn ? across[x] : down[2 * r];
            const uint8_t* c = sc + (size_t)(v / 2) * scRow + (u & ~1);
            uv[(size_t)r * w + x] = c[0];
            uv[(size_t)r * w + x + 1] = c[1];
        }
    CVPixelBufferUnlockBaseAddress(pb, kCVPixelBufferLock_ReadOnly);
    CVPixelBufferRelease(pb);
    return true;
}

bool jpeg(const uint8_t* y, size_t yRow, const uint8_t* uv, size_t uvRow, int w, int h, bool fullRange, float quality,
          std::vector<uint8_t>& out) {
    std::vector<uint8_t> rgb((size_t)w * h * 4);
    for (int r = 0; r < h; r++)
        for (int x = 0; x < w; x++) {
            int v, cb, cr;
            if (uv) {
                const uint8_t* c = uv + (size_t)(r / 2) * uvRow + (x & ~1);
                v = y[(size_t)r * yRow + x];
                cb = c[0] - 128;
                cr = c[1] - 128;
            } else {
                const uint8_t* p = y + (size_t)r * yRow + (size_t)(x & ~1) * 2;
                v = p[(x & 1) * 2];
                cb = p[1] - 128;
                cr = p[3] - 128;
            }
            int l = fullRange ? v * 256 : (v - 16) * 298, red, green, blue;
            if (fullRange) { red = l + 359 * cr; green = l - 88 * cb - 183 * cr; blue = l + 454 * cb; }
            else { red = l + 409 * cr; green = l - 100 * cb - 208 * cr; blue = l + 516 * cb; }
            uint8_t* o = &rgb[((size_t)r * w + x) * 4];
            o[0] = (uint8_t)std::clamp((red + 128) >> 8, 0, 255);
            o[1] = (uint8_t)std::clamp((green + 128) >> 8, 0, 255);
            o[2] = (uint8_t)std::clamp((blue + 128) >> 8, 0, 255);
        }
    bool ok = false;
    @autoreleasepool {
        CGColorSpaceRef cs = CGColorSpaceCreateWithName(kCGColorSpaceSRGB);
        CGContextRef ctx = CGBitmapContextCreate(rgb.data(), w, h, 8, (size_t)w * 4, cs, (CGBitmapInfo)kCGImageAlphaNoneSkipLast);
        CGImageRef img = ctx ? CGBitmapContextCreateImage(ctx) : nullptr;
        NSMutableData* data = [NSMutableData data];
        CGImageDestinationRef dst =
            img ? CGImageDestinationCreateWithData((__bridge CFMutableDataRef)data, CFSTR("public.jpeg"), 1, nullptr) : nullptr;
        if (dst) {
            CGImageDestinationAddImage(dst, img, (__bridge CFDictionaryRef)@{(id)kCGImageDestinationLossyCompressionQuality : @(quality)});
            if (CGImageDestinationFinalize(dst) && data.length) {
                const uint8_t* p = (const uint8_t*)data.bytes;
                out.assign(p, p + data.length);
                ok = true;
            }
            CFRelease(dst);
        }
        if (img) CGImageRelease(img);
        if (ctx) CGContextRelease(ctx);
        CGColorSpaceRelease(cs);
    }
    return ok;
}
}  // namespace media::camera
