// A presented frame that is still only on the GPU, in the host's own copy of it, on its way to a display that can draw
// it from there. gles/src/egl_present.cpp makes them (an EGL host only); host/display_android.cpp draws them.
//
// Without this every frame of a landscape game was copied four times: read back into the drawable's memory, turned
// into the framebuffer's by the display scaler, copied for the display and uploaded again. Nobody looks at those
// pixels in between: about 10 ms of CPU a frame on a phone.
//
// The memory of a surface whose frame was not read back is stale. Whoever is about to read or write surface memory
// calls settle_presents() (gfx.h), which reads all such frames back and forgets them. When that happens to every frame
// (iOS composites the game's picture with something), frames are read back when they are presented again, as that
// overlaps with the game; once a second one is kept, to see whether it still happens.
#pragma once
#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>

namespace gfx {

struct GpuFrame {
    void* image = nullptr;              // EGLImageKHR of a GL_RGBA8 texture, the picture's top row first
    void* sync = nullptr;               // EGLSyncKHR: signalled when the picture is complete; owned
    uint32_t tex_width = 0, tex_height = 0;
    uint32_t width = 0, height = 0;     // as shown, after the turn
    // As gfx/turn.h: shown[y][x] = picture[X(x)][Y(y)] when turned, else picture[y][x].
    bool turned = false, from_bottom = false, from_right = false;
    std::shared_ptr<void> keep;         // the texture is not drawn into again while this lives: until the GPU has drawn it
    std::shared_ptr<std::atomic<bool>> done;   // set by the display when it knows that the GPU is done with the picture
    // The shown pixels, B,G,R,A, width * 4 bytes a row. Waits for the GPU; any thread, no locks of gfx or gles held.
    std::function<bool(uint32_t* out)> read;
};

}  // namespace gfx

#ifndef __APPLE__
// All weak: absent without the EGL bridge.
// The display takes frames now (it is shown, and has the extensions). Only then are they left on the GPU.
extern "C" void gles_frames_wanted(bool on) __attribute__((weak));
// No frame ever stays: every swap reads the surfaces itself (Config::sync_surface).
extern "C" void gles_frames_never(void) __attribute__((weak));
// The scaler's copy of a whole surface, src -> dst, both 32-bit: true when src's pixels are a frame still on the GPU,
// which now is dst's too. False: nothing done.
bool gles_frame_copy(const uint8_t* src, uint32_t src_stride, uint8_t* dst, uint32_t dst_stride, uint32_t dst_width,
                     uint32_t dst_height, bool turned, bool from_bottom, bool from_right, std::shared_ptr<void> dst_hold)
    __attribute__((weak));
// The frame that belongs in the memory at `pixels`, if it is still on the GPU.
std::shared_ptr<gfx::GpuFrame> gles_frame_at(const uint8_t* pixels, uint32_t width, uint32_t height) __attribute__((weak));
#else
static constexpr void (*gles_frames_never)() = nullptr;
static constexpr bool (*gles_frame_copy)(const uint8_t*, uint32_t, uint8_t*, uint32_t, uint32_t, uint32_t, bool, bool, bool,
                                         std::shared_ptr<void>) = nullptr;
static constexpr std::shared_ptr<gfx::GpuFrame> (*gles_frame_at)(const uint8_t*, uint32_t, uint32_t) = nullptr;
#endif
