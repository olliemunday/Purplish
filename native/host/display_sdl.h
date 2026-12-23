// What the SDL3 window (display_sdl.cpp) offers beyond host/display.h: for a host that owns the event loop
// itself, and for tests. Built only with PURPLISH_SDL.
#pragma once
#include <algorithm>

#include "host/display.h"

struct SDL_Window;

namespace host {

// Where a w x h picture sits in an out_w x out_h surface (pixels): as large as fits, centred.
struct Letterbox {
    double scale = 0, x = 0, y = 0;
    int w = 0, h = 0;
    static Letterbox fit(int out_w, int out_h, int w, int h) {
        Letterbox b;
        b.w = w, b.h = h;
        b.scale = std::min((double)out_w / w, (double)out_h / h);
        b.x = (out_w - w * b.scale) / 2, b.y = (out_h - h * b.scale) / 2;
        return b;
    }
    // Surface pixel -> picture pixel, clamped. False if the point is outside the picture.
    bool to_picture(double px, double py, int& gx, int& gy) const {
        if (scale <= 0) return gx = gy = 0, false;
        const double fx = (px - x) / scale, fy = (py - y) / scale;
        gx = (int)std::clamp(fx, 0.0, (double)w - 1);
        gy = (int)std::clamp(fy, 0.0, (double)h - 1);
        return fx >= 0 && fy >= 0 && fx < w && fy < h;
    }
};

// Display::create(..., headless=false) comes here. SDL thread only; nullptr (with a message) without a display.
std::unique_ptr<Display> create_sdl_display(int width, int height, const std::string& title, DisplayCallbacks cb);

// The rest take a Display made by create_sdl_display (anything else: false / nullptr). SDL thread only.

// One turn of the loop Display::run() makes: wait up to wait_ms for events, handle them, draw. False once the
// window is closed or quit() was called. For a host whose loop is not ours to block.
bool sdl_pump(Display& d, int wait_ms);
SDL_Window* sdl_window(Display& d);
// What closing the window does first: true = the host is shutting iOS down, so the window stays until the run
// ends (closing it again stops at once). Without one, or when it says false, closing ends the loop.
void sdl_set_close_request(Display& d, std::function<bool()> shutdown);
// What the window shows now (0xXXRRGGBB, w*h words at the surface's pixel size).
bool sdl_readback(Display& d, std::vector<uint32_t>& out, int& w, int& h);

}  // namespace host
