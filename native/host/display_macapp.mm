// AppKit implementation of host::Display for the Mac app build (apprt/mac, CMake IOS_USER_HOST_APP=ON).
// Like display_ios.mm: the app makes the screen view with purplish_make_screen_view() on the main thread and puts it
// in its SwiftUI window; Display::create() binds to it from the emulator thread. run() blocks the emulator thread
// (the app owns the AppKit loop). Mouse = one finger; Option-drag = two-finger pinch mirrored around the centre,
// Option+Shift-drag = two-finger pan (as display.mm). Headless mode never touches AppKit.
#import <AppKit/AppKit.h>
#import <ImageIO/ImageIO.h>
#import <Metal/Metal.h>
#import <QuartzCore/QuartzCore.h>
#import <UniformTypeIdentifiers/UniformTypeIdentifiers.h>

#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <cstring>
#include <mutex>
#include <vector>

#include "display.h"
#include "hid/gps.h"
#import "upscale.h"

namespace host { class DisplayImpl; }

@interface IUScreenView : NSView
@end

static IUScreenView* g_view = nil;
static PUUpscaler* g_up = nil;   // Metal upscaler over the view (nil: layer.contents path)
extern "C" __attribute__((weak)) void purplish_on_first_frame(void);   // app hook (apprt/mac), optional

extern "C" NSView* purplish_make_screen_view(void) {
    if (!g_view) {
        g_view = [[IUScreenView alloc] initWithFrame:NSMakeRect(0, 0, 320, 480)];
        g_view.wantsLayer = YES;
        g_view.layer.backgroundColor = NSColor.blackColor.CGColor;
        g_view.layer.contentsGravity = kCAGravityResizeAspect;
        g_view.layer.magnificationFilter = kCAFilterLinear;
        g_view.layer.minificationFilter = kCAFilterTrilinear;
        if ((g_up = [PUUpscaler make])) [g_view.layer addSublayer:g_up.layer];
    }
    return g_view;
}

// false while the 3D phone shows the screen (purplish_set_screen_shown): the hidden 2D view is not drawn, which keeps
// that work off the main thread (touch input). File scope: the UI may set it before the display exists.
static std::atomic<bool> g_screenShown{true};

namespace host {

class DisplayImpl final : public Display {
public:
    int w, h;
    DisplayCallbacks cb;
    bool headless;
    std::mutex mu;
    std::vector<uint32_t> frame;
    std::atomic<uint64_t> frames{0}, shown{0};
    std::atomic<bool> lit{false};   // a frame with any visible pixel has been presented (boot logo comes off)
    std::atomic<bool> updatePending{false};
    // Mouse -> touches (main thread only)
    bool mouseDown = false;
    int fingers = 1;
    bool pan = false;
    int panDx = 0, panDy = 0;

    DisplayImpl(int ww, int hh, DisplayCallbacks c, bool hl)
        : w(ww), h(hh), cb(std::move(c)), headless(hl), frame((size_t)ww * hh, 0xff000000u) {}

    // The 3D phone: the latest frame into a BGRA texture of the frame's size, only if newer than *serial.
    bool copyToTexture(id<MTLTexture> t, uint64_t* serial) {
        uint64_t f = frames.load(std::memory_order_acquire);
        if (f == *serial) return false;
        std::lock_guard<std::mutex> lk(mu);
        if ((int)t.width != w || (int)t.height != h) return false;
        [t replaceRegion:MTLRegionMake2D(0, 0, w, h) mipmapLevel:0 withBytes:frame.data() bytesPerRow:(NSUInteger)w * 4];
        *serial = f;
        return true;
    }

    CGImageRef makeImage() {
        std::lock_guard<std::mutex> lk(mu);
        CGColorSpaceRef cs = CGColorSpaceCreateWithName(kCGColorSpaceSRGB);
        CFDataRef data = CFDataCreate(nullptr, (const UInt8*)frame.data(), (CFIndex)frame.size() * 4);
        CGDataProviderRef dp = CGDataProviderCreateWithCFData(data);
        CGImageRef img = CGImageCreate(w, h, 8, 32, (size_t)w * 4, cs,
                                       kCGBitmapByteOrder32Little | kCGImageAlphaNoneSkipFirst, dp, nullptr, false,
                                       kCGRenderingIntentDefault);
        CGDataProviderRelease(dp);
        CFRelease(data);
        CGColorSpaceRelease(cs);
        return img;
    }

    void present(const uint32_t* px, int stride) override {
        {
            std::lock_guard<std::mutex> lk(mu);
            for (int y = 0; y < h; y++) memcpy(&frame[(size_t)y * w], px + (size_t)y * stride, (size_t)w * 4);
            if (!lit.load(std::memory_order_relaxed))
                for (uint32_t p : frame)
                    if (p & 0x00f0f0f0u) { lit.store(true, std::memory_order_relaxed); break; }
        }
        if (frames++ == 0 && purplish_on_first_frame) purplish_on_first_frame();
        schedule();
    }

    // Draws `frame` on the 2D view on the main thread (coalesced: one pending update at a time).
    void schedule() {
        if (headless || !g_screenShown.load(std::memory_order_relaxed) || updatePending.exchange(true)) return;
        dispatch_async(dispatch_get_main_queue(), ^{
            updatePending = false;
            if (!g_view) return;
            if (g_up) {
                std::lock_guard<std::mutex> lk(mu);
                if (![g_up draw:frame.data() width:w height:h]) return;
            } else {
                CGImageRef img = makeImage();
                [CATransaction begin];
                [CATransaction setDisableActions:YES];
                g_view.layer.contents = (__bridge id)img;
                [CATransaction commit];
                CGImageRelease(img);
            }
            shown++;
        });
    }

    // Frame copy here; PNG encoding on a serial utility queue (the caller also drives script input).
    bool savePNG(const std::string& path) override {
        CGImageRef img = makeImage();
        static dispatch_queue_t q = dispatch_queue_create("com.olliemunday.purplish.png",
            dispatch_queue_attr_make_with_qos_class(DISPATCH_QUEUE_SERIAL, QOS_CLASS_UTILITY, 0));
        std::string p = path;
        dispatch_async(q, ^{
            CFURLRef url = CFURLCreateFromFileSystemRepresentation(nullptr, (const UInt8*)p.c_str(), (CFIndex)p.size(), false);
            CGImageDestinationRef d = CGImageDestinationCreateWithURL(url, (__bridge CFStringRef)UTTypePNG.identifier, 1, nullptr);
            if (d) {
                CGImageDestinationAddImage(d, img, nullptr);
                CGImageDestinationFinalize(d);
                CFRelease(d);
            }
            CFRelease(url);
            CGImageRelease(img);
        });
        return true;
    }

    // View point -> screen pixel, through the aspect-fit letterbox. False if outside the picture.
    bool toPixel(NSPoint p, int& x, int& y) {
        NSRect b = g_view.bounds;
        double s = std::min(b.size.width / w, b.size.height / h);
        double ox = (b.size.width - w * s) / 2, oy = (b.size.height - h * s) / 2;
        double fx = (p.x - ox) / s, fy = h - (p.y - oy) / s;   // AppKit y is up
        bool inside = fx >= 0 && fy >= 0 && fx < w && fy < h;
        x = (int)std::clamp(fx, 0.0, (double)w - 1);
        y = (int)std::clamp(fy, 0.0, (double)h - 1);
        return inside;
    }

    void mouse(NSEvent* e, TouchPhase ph) {
        int x, y;
        bool inside = toPixel([g_view convertPoint:e.locationInWindow fromView:nil], x, y);
        if (ph == TouchPhase::Began) {
            if (!inside) return;
            mouseDown = true;
            NSEventModifierFlags m = e.modifierFlags;
            fingers = (m & NSEventModifierFlagOption) ? 2 : 1;
            pan = fingers == 2 && (m & NSEventModifierFlagShift);
            panDx = std::clamp(w / 4, 1, w - 1);   // pan: second finger a quarter screen to the side
            if (x + panDx >= w) panDx = -panDx;
            panDy = 0;
        } else if (!mouseDown) {
            return;
        }
        if (ph == TouchPhase::Ended) mouseDown = false;
        std::vector<TouchPoint> pts{{0, ph, x, y}};
        if (fingers == 2) {
            int x1 = pan ? x + panDx : w - 1 - x, y1 = pan ? y + panDy : h - 1 - y;
            pts.push_back({1, ph, std::clamp(x1, 0, w - 1), std::clamp(y1, 0, h - 1)});
        }
        if (cb.touches) cb.touches(pts);
        else if (cb.touch) cb.touch(ph, x, y);
    }

    // The app owns the AppKit loop; run() parks the emulator thread until quit().
    std::mutex runMu;
    std::condition_variable runCv;
    bool quitting = false;
    void run() override {
        std::unique_lock<std::mutex> lk(runMu);
        runCv.wait(lk, [&] { return quitting; });
    }
    void quit() override {
        { std::lock_guard<std::mutex> lk(runMu); quitting = true; }
        runCv.notify_all();
    }
    uint64_t framesPresented() const override { return frames; }
    uint64_t framesShown() const override { return shown; }
};

static DisplayImpl* g_display = nullptr;

std::unique_ptr<Display> Display::create(int width, int height, const std::string&, DisplayCallbacks cb, bool headless) {
    auto d = std::make_unique<DisplayImpl>(width, height, std::move(cb), headless);
    if (!headless) g_display = d.get();
    if (!headless) gps::set_host_start(start_location);   // host CoreLocation for the guest's GPS (host/location.mm)
    return d;
}

}  // namespace host

@implementation IUScreenView
- (void)upscaleResize {
    if (g_up) [g_up setSize:self.bounds.size scale:self.window ? self.window.backingScaleFactor : 2.0];
}
- (void)layout { [super layout]; [self upscaleResize]; }
- (void)viewDidChangeBackingProperties { [super viewDidChangeBackingProperties]; [self upscaleResize]; }
- (BOOL)acceptsFirstResponder { return YES; }
- (BOOL)acceptsFirstMouse:(NSEvent*)e { return YES; }
- (BOOL)mouseDownCanMoveWindow { return NO; }
- (void)mouseDown:(NSEvent*)e { if (host::g_display) host::g_display->mouse(e, host::TouchPhase::Began); }
- (void)mouseDragged:(NSEvent*)e { if (host::g_display) host::g_display->mouse(e, host::TouchPhase::Moved); }
- (void)mouseUp:(NSEvent*)e { if (host::g_display) host::g_display->mouse(e, host::TouchPhase::Ended); }
@end

// Hardware buttons from the app's drawn phone and menus: 0 Home, 1 Power, 2 Volume up, 3 Volume down,
// 4 ring/silent switch (down = true: ring, false: silent).
extern "C" void purplish_button(int b, bool down) {
    if (host::g_display && host::g_display->cb.button) host::g_display->cb.button((host::Button)b, down);
}
extern "C" uint64_t purplish_frames_presented(void) { return host::g_display ? host::g_display->framesPresented() : 0; }
// Show FPS: guest GL frames presented (gles/src/host.cpp; 0 without the GL host).
extern "C" uint64_t gles_present_frames;
extern "C" uint64_t purplish_gl_frames(void) { return __atomic_load_n(&gles_present_frames, __ATOMIC_RELAXED); }
extern "C" void purplish_frame_unlit(void) {   // warm reboot: the boot logo covers the screen again until a lit frame
    if (host::g_display) host::g_display->lit.store(false, std::memory_order_relaxed);
}
extern "C" bool purplish_frame_lit(void) {
    return host::g_display && host::g_display->lit.load(std::memory_order_relaxed);
}
// Synthetic one-finger touch in screen pixels (tests / scripted UI checks from the app): phase 0 began, 1 moved, 2 ended.
extern "C" void purplish_touch(int phase, int x, int y) {
    if (!host::g_display) return;
    std::vector<host::TouchPoint> pts{{0, (host::TouchPhase)phase, x, y}};
    if (host::g_display->cb.touches) host::g_display->cb.touches(pts);
    else if (host::g_display->cb.touch) host::g_display->cb.touch((host::TouchPhase)phase, x, y);
}
// Screenshot of the latest frame (640x960 PNG, written on a utility queue). False when no display yet.
extern "C" bool purplish_save_png(const char* path) {
    return host::g_display && host::g_display->savePNG(path);
}
// Latest frame as a CGImage (+1, caller releases), or NULL before a display exists. The 3D phone (ui/Sources/Phone3D.swift)
// maps it onto the model's display.
extern "C" CGImageRef purplish_copy_frame_image(void) {
    return host::g_display ? host::g_display->makeImage() : nullptr;
}
// 3D phone, per rendered frame: copies the latest frame into `tex` (id<MTLTexture>, BGRA8, frame-sized) if it is
// newer than *serial; true if copied. No CGImage, no per-frame texture upload by SceneKit.
extern "C" bool purplish_frame_to_texture(void* tex, uint64_t* serial) {
    return host::g_display && tex && serial && host::g_display->copyToTexture((__bridge id<MTLTexture>)tex, serial);
}
extern "C" bool purplish_frame_size(int* w, int* h) {
    if (!host::g_display) return false;
    *w = host::g_display->w; *h = host::g_display->h;
    return true;
}
// false while the 3D phone covers the 2D screen view: skip drawing it. true draws the latest frame at once.
extern "C" void purplish_set_screen_shown(bool on) {
    g_screenShown.store(on, std::memory_order_relaxed);
    if (on && host::g_display) host::g_display->schedule();
}
