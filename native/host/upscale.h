// Metal screen upscaler for the app builds (display_ios.mm, display_macapp.mm): the 640x960 guest frame drawn to
// the screen view at its real pixel size. Enlarged: AMD FSR1 (EASU upscale + RCAS sharpen). 1:1, smaller, or Smooth
// mode: linear-light bilinear. Main thread only.
// PURPLISH_UPSCALE=0 (or no Metal) = +make returns nil and the caller keeps its layer.contents path.
// Settings > Graphics drives it live with purplish_set_upscale() (C, any time, before or after the view exists).
#pragma once
#import <QuartzCore/QuartzCore.h>
#include <cstdint>

@interface PUUpscaler : NSObject
+ (instancetype)make;
@property(nonatomic, readonly) CALayer* layer;   // add as a sublayer of the screen view's layer
/// View size in points and its pixels per point; redraws the last frame at the new size.
- (void)setSize:(CGSize)pts scale:(CGFloat)scale;
/// Upload a BGRX frame (alpha ignored) and draw it. False if it could not be shown.
- (BOOL)draw:(const uint32_t*)px width:(int)w height:(int)h;
@end

/// mode 0 = Smooth (linear-light bilinear at every size), 1 = Sharp (FSR1 when enlarged). stops = RCAS strength:
/// 0 sharpest, each +1 halves it. Main thread; redraws the last frame.
extern "C" void purplish_set_upscale(int mode, float stops);
