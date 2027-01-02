// host/display.h on SDL3: the window of the Linux front end (Android reuses it), matching the Mac CLI window
// (display.mm). The guest frame is letterboxed at the surface's real pixel size and shown with vsync.
// Left mouse = one finger; Alt- or Ctrl-drag = two fingers mirrored around the centre, with Shift = two-finger
// pan. The wheel pinches around the pointer: up spreads two fingers, down closes them.
// Real touch screens send their own fingers. Keys: h Home, p lock, + / - volume, m ringer switch,
// Ctrl+Left / Ctrl+Right turn the device a quarter (as the Mac app's Rotate), Ctrl+Q close.
// The accelerometer and gyroscope follow the turning, and a lean: right-drag or the arrow keys (springs back),
// Shift+right-drag to look around (stays), c to hold the device straight again.
//
// Under the picture is a bar of buttons for the same (host/panel_sdl.h): on by default on Windows, PURPLISH_PANEL=0/1
// elsewhere. With it the device also turns itself for the app in front (appInFront) until it is turned by hand.
//
// Test hook: PURPLISH_SDL_SCRIPT=<file> turns lines appended to that file into SDL events and window calls (see
// script_line), so a booted system can be driven through the same path as a person's input.
//
// Threading: every SDL call is made on the thread that called create() (SDL's main thread). present(),
// resize(), quit(), savePNG() and latestFrame() may come from any thread: they only touch our own copy of the
// frame and push one SDL user event to wake the loop (SDL_PushEvent is safe from any thread).
#define SDL_MAIN_HANDLED   // the program keeps its own main(); we only need SDL_SetMainReady()
#include <SDL3/SDL.h>
#include <SDL3/SDL_main.h>

#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <mutex>
#include <numbers>
#include <optional>
#include <sstream>
#include <vector>

#include "host/app_turns.h"
#include "host/display_sdl.h"
#include "host/motion_pose.h"
#include "host/panel_sdl.h"

namespace host {
namespace {

constexpr int kMaxFingers = 10;
constexpr int kIdleWaitMs = 200;   // also how soon a lost window is noticed
constexpr int kScriptWaitMs = 10;
constexpr uint64_t kTiltMs = 50, kTiltTailMs = 2000;   // gravity while turned (the Mac app's 20 Hz), and a moment after
constexpr uint64_t kForceCloseMs = 1000;
constexpr uint64_t kRetryMs = 500;
constexpr double kDragLean = 0.25 * std::numbers::pi / 180;    // right-drag: radians per window unit
constexpr double kKeyRoll = 35 * std::numbers::pi / 180, kKeyAway = 30 * std::numbers::pi / 180;
constexpr uint64_t kPinchMs = 16, kPinchHoldMs = 250;    // wheel: a step of the fingers, and how long they rest after
constexpr double kPinchNotch = 0.18;                     // the spread's growth (natural log) per notch
constexpr uint32_t kStreamUs = 100000;   // a guest that asks for readings this often follows them: send all

class SdlDisplay final : public Display {
public:
    SdlDisplay(int w, int h, const std::string& title, DisplayCallbacks cb)
        : cb_(std::move(cb)), title_(title), w_(w), h_(h), frame_((size_t)w * h, 0),
          png_(Display::create(w, h, title, {}, true)) {
#ifdef _WIN32
        panel_on_ = true;
#endif
        if (const char* e = getenv("PURPLISH_PANEL")) panel_on_ = atoi(e) != 0;
        auto_ = panel_on_;
    }

    ~SdlDisplay() override {
        quit_ = true;
        destroy_window();
        if (video_) SDL_QuitSubSystem(SDL_INIT_VIDEO);   // not SDL_Quit(): sound may still be running
    }

    bool open() {
        SDL_SetMainReady();
        SDL_SetHint(SDL_HINT_NO_SIGNAL_HANDLERS, "1");      // Ctrl+C keeps ending the emulator
        SDL_SetHint(SDL_HINT_TOUCH_MOUSE_EVENTS, "0");      // fingers arrive once, as fingers
        SDL_SetHint(SDL_HINT_MOUSE_TOUCH_EVENTS, "0");
        SDL_SetHint(SDL_HINT_VIDEO_ALLOW_SCREENSAVER, "1");   // as the Mac window: the host may sleep
        SDL_SetHint(SDL_HINT_QUIT_ON_LAST_WINDOW_CLOSE, "0");  // one close, one close event
        if (!SDL_InitSubSystem(SDL_INIT_VIDEO)) {
            const bool none = !getenv("DISPLAY") && !getenv("WAYLAND_DISPLAY");
            fprintf(stderr, "[display] no display: %s%s\n", SDL_GetError(),
                    none ? " (neither DISPLAY nor WAYLAND_DISPLAY is set)" : "");
            return false;
        }
        video_ = true;
        wake_type_ = SDL_RegisterEvents(1);
        if (!create_window()) {
            fprintf(stderr, "[display] cannot create a window: %s\n", SDL_GetError());
            return false;
        }
        if (!ensure_renderer()) {
            fprintf(stderr, "[display] cannot create a renderer: %s\n", SDL_GetError());
            return false;
        }
        render(true);   // black until the first frame
        if (const char* e = getenv("PURPLISH_SDL_SCRIPT")) script_ = e;
        fprintf(stderr, "[display] %s window; keys: h Home, p lock, +/- volume, m mute, Ctrl+Left/Right rotate, Ctrl+Q close\n",
                SDL_GetCurrentVideoDriver());
        return true;
    }

    // --- any thread -------------------------------------------------------------------------------------------
    void resize(int w, int h) override {
        if (w <= 0 || h <= 0) return;
        {
            std::lock_guard<std::mutex> lk(mu_);
            w_ = w, h_ = h;
            frame_.assign((size_t)w * h, 0);
            fresh_ = true, sized_ = true;
        }
        wake();
    }
    void present(const uint32_t* px, int stride) override {
        {
            std::lock_guard<std::mutex> lk(mu_);
            for (int y = 0; y < h_; y++) std::copy_n(px + (size_t)y * stride, w_, frame_.data() + (size_t)y * w_);
            fresh_ = true;
        }
        presented_++;
        wake();
    }
    void quit() override {   // sticky: also before run()
        quit_ = true;
        wake_pending_ = false;
        wake();
    }
    bool savePNG(const std::string& path) override {
        std::vector<uint32_t> copy;
        int w, h;
        snapshot(copy, w, h);
        std::lock_guard<std::mutex> lk(png_mu_);
        png_->resize(w, h);
        png_->present(copy.data(), w);
        return png_->savePNG(path);
    }
    bool latestFrame(std::vector<uint32_t>& out) override {
        int w, h;
        snapshot(out, w, h);
        return true;
    }
    void motionWanted(int sensor, uint32_t us) override {
        if (sensor >= 0 && sensor < 2 && wanted_[sensor].exchange(us) != us) {
            fprintf(stderr, "[display] guest wants %s every %u us\n", sensor ? "gyroscope" : "accelerometer", us);
            wake();
        }
    }
    void appInFront(const AppTurns& t) override {
        {
            std::lock_guard<std::mutex> lk(mu_);
            app_ = t;
        }
        wake();
    }
    uint64_t framesPresented() const override { return presented_; }
    uint64_t framesShown() const override { return shown_; }

    // --- SDL thread -------------------------------------------------------------------------------------------
    void run() override {
        while (pump(kIdleWaitMs)) {}
    }

    bool pump(int wait_ms) {
        if (quit_) return false;
        SDL_Event e;
        if (!script_.empty()) run_script(), wait_ms = std::min(wait_ms, kScriptWaitMs);
        if (const uint64_t ms = feed_ms()) wait_ms = std::min(wait_ms, (int)ms);
        if (pinching()) wait_ms = std::min(wait_ms, (int)kPinchMs / 2);
        const bool due = redraw_ && visible() && SDL_GetTicks() >= retry_at_;   // else waiting is no loss
        if (SDL_WaitEventTimeout(&e, due ? 0 : wait_ms)) {
            // Bounded, so a flood of input cannot hold back drawing.
            for (int n = 0;; n++) {
                handle(e);
                if (n == 255 || !SDL_PollEvent(&e)) break;   // never take an event we will not handle
            }
        }
        flush_touches();
        pinch_step();
        follow_app();
        feed_motion();
        if (quit_) return false;
        if (!window_ || !SDL_GetWindowFromID(window_id_)) recover_window();
        bool fresh;
        {
            std::lock_guard<std::mutex> lk(mu_);
            fresh = fresh_;
        }
        if ((fresh || redraw_) && visible()) render(true);
        return !quit_;
    }

    SDL_Window* window() { return window_; }
    void set_close_request(std::function<bool()> f) { close_request_ = std::move(f); }

    bool readback(std::vector<uint32_t>& out, int& w, int& h) {
        if (!render(false)) return false;
        SDL_Surface* s = SDL_RenderReadPixels(renderer_, nullptr);
        if (!s) return false;
        SDL_Surface* c = SDL_ConvertSurface(s, SDL_PIXELFORMAT_XRGB8888);
        SDL_DestroySurface(s);
        if (!c) return false;
        w = c->w, h = c->h;
        out.resize((size_t)w * h);
        for (int y = 0; y < h; y++)
            std::copy_n((const uint32_t*)((const uint8_t*)c->pixels + (size_t)y * c->pitch), w, out.data() + (size_t)y * w);
        SDL_DestroySurface(c);
        redraw_ = true;   // the back buffer was drawn but not presented
        return true;
    }

private:
    struct Finger {
        bool used = false;
        SDL_TouchID touch = 0;
        SDL_FingerID finger = 0;
        int x = 0, y = 0;
    };

    void snapshot(std::vector<uint32_t>& out, int& w, int& h) {
        std::lock_guard<std::mutex> lk(mu_);
        out = frame_, w = w_, h = h_;
    }
    void size(int& w, int& h) {
        std::lock_guard<std::mutex> lk(mu_);
        w = w_, h = h_;
    }
    void shown_size(int& w, int& h) {   // as it lies in the window
        size(w, h);
        if (turn_ & 1) std::swap(w, h);
    }
    int panel_height() {   // surface pixels
        return panel_on_ && window_ ? (int)std::lround(Panel::kHeight * std::max(1.0f, SDL_GetWindowDisplayScale(window_))) : 0;
    }
    bool visible() const { return !background_ && !hidden_; }
    void wake() {
        if (!wake_type_ || wake_pending_.exchange(true)) return;   // one pending wake at a time
        SDL_Event e{};
        e.type = wake_type_;
        if (!SDL_PushEvent(&e)) wake_pending_ = false;
    }

    // --- window and renderer ------------------------------------------------------------------------------------
    bool create_window() {
        int w, h;
        shown_size(w, h);
        // At most 1:1 in window units, and smaller if the screen is (as the Mac window).
        SDL_Rect vis{0, 0, 1280, 800};
        SDL_GetDisplayUsableBounds(SDL_GetPrimaryDisplay(), &vis);
        const int bar = panel_on_ ? Panel::kHeight : 0;
        const double s = std::max(0.1, std::min({1.0, (vis.h - (bar ? 40.0 : 60.0) - bar) / h, (vis.w - 40.0) / w}));
        window_ = SDL_CreateWindow(title_.c_str(), (int)(w * s), (int)(h * s) + bar,
                                   SDL_WINDOW_RESIZABLE | SDL_WINDOW_HIGH_PIXEL_DENSITY);
        if (!window_) return false;
        window_id_ = SDL_GetWindowID(window_);
        keep_shape(w, h);
        return true;
    }
    void keep_shape(int w, int h) {   // not with the bar: its height does not scale
        if (!panel_on_) SDL_SetWindowAspectRatio(window_, (float)w / h, (float)w / h);
    }
    void destroy_texture() {
        if (texture_) SDL_DestroyTexture(texture_);
        texture_ = nullptr;
    }
    void destroy_renderer() {
        destroy_texture();
        panel_.forget();
        if (renderer_) SDL_DestroyRenderer(renderer_);
        renderer_ = nullptr;
    }
    void destroy_window() {
        // A window somebody else destroyed took its renderer with it.
        if (window_ && SDL_GetWindowFromID(window_id_)) {
            destroy_renderer();
            SDL_DestroyWindow(window_);
        }
        window_ = nullptr, renderer_ = nullptr, texture_ = nullptr;
    }
    void recover_window() {
        if (SDL_GetTicks() < retry_at_) return;
        release_input();
        destroy_window();
        if (!create_window()) {
            fail("window");
            return;
        }
        redraw_ = true;
    }
    bool ensure_renderer() {
        if (renderer_) return true;
        if (!window_) return false;
        renderer_ = SDL_CreateRenderer(window_, nullptr);
        if (!renderer_) return false;
        SDL_SetRenderVSync(renderer_, 1);   // refused by some back ends: then present() paces us
        return true;
    }
    void fail(const char* what) {
        if (!complained_) fprintf(stderr, "[display] %s lost: %s (retrying)\n", what, SDL_GetError());
        complained_ = true;
        retry_at_ = SDL_GetTicks() + kRetryMs;
        redraw_ = true;   // also when no new frame will come
    }

    // Draw the latest frame letterboxed; `show` presents it (waits for vsync). No lock is held across that.
    bool render(bool show) {
        if (SDL_GetTicks() < retry_at_) return false;
        if (!ensure_renderer()) return fail("renderer"), false;
        int w, h, out_w = 0, out_h = 0;
        bool uploaded = false, sized = false;
        {
            std::lock_guard<std::mutex> lk(mu_);
            w = w_, h = h_;
            if (sized_) sized_ = false, sized = true;
            if (texture_ && (texture_->w != w || texture_->h != h)) destroy_texture();
            const bool made = !texture_;
            if (made) {
                texture_ = SDL_CreateTexture(renderer_, SDL_PIXELFORMAT_XRGB8888, SDL_TEXTUREACCESS_STREAMING, w, h);
                if (texture_) SDL_SetTextureScaleMode(texture_, SDL_SCALEMODE_LINEAR);
            }
            if (texture_ && (fresh_ || made)) {
                uploaded = fresh_;
                if (SDL_UpdateTexture(texture_, nullptr, frame_.data(), w * 4)) fresh_ = false;
            }
        }
        const int sw = turn_ & 1 ? h : w, sh = turn_ & 1 ? w : h;
        if (sized) keep_shape(sw, sh);
        if (!texture_ || !SDL_GetRenderOutputSize(renderer_, &out_w, &out_h)) {
            fail("renderer");
            destroy_renderer();
            return false;
        }
        const int bar = std::min(panel_height(), out_h - 1);
        const Letterbox box = Letterbox::fit(out_w, out_h - bar, sw, sh);
        // The texture's own rectangle, centred where the picture lies; SDL turns it about its middle.
        const double dw = w * box.scale, dh = h * box.scale;
        const SDL_FRect dst{(float)(box.x + (sw * box.scale - dw) / 2), (float)(box.y + (sh * box.scale - dh) / 2),
                            (float)dw, (float)dh};
        SDL_SetRenderDrawColor(renderer_, 0, 0, 0, 255);
        SDL_RenderClear(renderer_);
        if (turn_)   // + turns the top to the left: counterclockwise on screen
            SDL_RenderTextureRotated(renderer_, texture_, nullptr, &dst, -90.0 * turn_, nullptr, SDL_FLIP_NONE);
        else
            SDL_RenderTexture(renderer_, texture_, nullptr, &dst);
        if (bar > 0) {
            panel_.layout(out_w, out_h, bar);
            panel_.draw(renderer_, {auto_, silent_, pose_.roll() / MotionPose::kMaxLean, pose_.away() / MotionPose::kMaxLean});
        }
        if (!show) return true;
        if (!SDL_RenderPresent(renderer_)) {
            fail("renderer");
            destroy_renderer();
            return false;
        }
        redraw_ = false, complained_ = false;
        if (uploaded) shown_++;
        return true;
    }

    // --- input --------------------------------------------------------------------------------------------------
    Letterbox box(int& out_w, int& out_h) {
        int w, h;
        shown_size(w, h);
        out_w = out_h = 0;
        if (window_) SDL_GetWindowSizeInPixels(window_, &out_w, &out_h);
        return Letterbox::fit(out_w, std::max(1, out_h - panel_height()), w, h);
    }
    // A surface pixel -> picture pixel, clamped. False if the point is outside the picture.
    bool surface_to_picture(const Letterbox& b, double px, double py, int& gx, int& gy) {
        int u, v, w, h;
        const bool inside = b.to_picture(px, py, u, v);
        size(w, h);
        if (b.scale <= 0) gx = gy = 0;
        else if (turn_ == 2) gx = w - 1 - u, gy = h - 1 - v;
        else if (turn_ > 0) gx = w - 1 - v, gy = u;
        else if (turn_ < 0) gx = v, gy = h - 1 - u;
        else gx = u, gy = v;
        return inside;
    }
    // A mouse position (window units; a high-DPI surface has more pixels than that) -> picture pixel.
    bool mouse_to_picture(float x, float y, int& gx, int& gy) {
        int out_w, out_h, win_w = 0, win_h = 0;
        const Letterbox b = box(out_w, out_h);
        if (window_) SDL_GetWindowSize(window_, &win_w, &win_h);
        if (win_w <= 0 || win_h <= 0) return gx = gy = 0, false;
        return surface_to_picture(b, (double)x * out_w / win_w, (double)y * out_h / win_h, gx, gy);
    }

    void send(const std::vector<TouchPoint>& pts) {
        if (pts.empty()) return;
        if (cb_.touches) cb_.touches(pts);
        else if (cb_.touch) cb_.touch(pts[0].phase, pts[0].x, pts[0].y);
    }
    void flush_touches() {
        std::vector<TouchPoint> p;
        p.swap(batch_);
        send(p);
    }
    // Fingers that moved in the same turn go out in one call, each at most once.
    void queue_touch(uint64_t id, TouchPhase ph, int x, int y) {
        for (const TouchPoint& p : batch_)
            if (p.id == id || p.phase != ph) {
                flush_touches();
                break;
            }
        batch_.push_back({id, ph, x, y});
    }

    void mouse(TouchPhase ph, float wx, float wy) {
        int x, y, w, h;
        const bool inside = mouse_to_picture(wx, wy, x, y);
        size(w, h);
        if (ph == TouchPhase::Began) {
            if (!inside || mouse_down_) return;
            end_pinch();
            mouse_down_ = true;
            const SDL_Keymod m = SDL_GetModState();
            two_ = (m & (SDL_KMOD_ALT | SDL_KMOD_CTRL)) != 0;
            pan_ = two_ && (m & SDL_KMOD_SHIFT);
            pan_dx_ = std::clamp(w / 4, 1, std::max(1, w - 1));   // second finger a quarter screen to the side
            if (x + pan_dx_ >= w) pan_dx_ = -pan_dx_;
        } else if (!mouse_down_) {
            return;
        }
        if (ph == TouchPhase::Ended) mouse_down_ = false;
        mouse_x_ = x, mouse_y_ = y;
        std::vector<TouchPoint> pts{{0, ph, x, y}};
        if (two_) {
            const int x1 = pan_ ? x + pan_dx_ : w - 1 - x, y1 = pan_ ? y : h - 1 - y;
            pts.push_back({1, ph, std::clamp(x1, 0, w - 1), std::clamp(y1, 0, h - 1)});
        }
        flush_touches();
        send(pts);
    }

    // The wheel as a pinch: two fingers either side of the pointer that glide apart or together. At the end of their
    // room they lift and start over, so a long scroll is several pinches, as on a real screen.
    bool pinching() const { return pinch_down_ || pinch_left_ != 0; }
    void wheel(const SDL_MouseWheelEvent& e) {
        int x, y, w, h;
        if (mouse_down_ || e.y == 0 || !mouse_to_picture(e.mouse_x, e.mouse_y, x, y)) return;
        pinch_left_ = std::clamp(pinch_left_ + e.y * kPinchNotch, -3.0, 3.0);
        pinch_rest_at_ = SDL_GetTicks() + kPinchHoldMs;
        if (pinch_down_) return;
        // Along the axis with more room, away from the edges, where iOS has gestures of its own.
        size(w, h);
        const auto room = [](int at, int n) { return std::min(at, n - 1 - at) - n / 16; };
        pinch_flat_ = room(x, w) > room(y, h);
        const int n = pinch_flat_ ? w : h;
        int& at = pinch_flat_ ? x : y;
        at = std::clamp(at, n / 4, n - 1 - n / 4);
        pinch_x_ = x, pinch_y_ = y;
        pinch_room_ = std::min(room(at, n), std::min(w, h) / 2);
    }
    void send_pinch(TouchPhase ph) {
        int w, h;
        size(w, h);
        const int half = (int)std::lround(pinch_half_), dx = pinch_flat_ ? half : 0, dy = pinch_flat_ ? 0 : half;
        const auto point = [&](uint64_t id, int s) {
            return TouchPoint{id, ph, std::clamp(pinch_x_ + s * dx, 0, w - 1), std::clamp(pinch_y_ + s * dy, 0, h - 1)};
        };
        flush_touches();
        send({point(0, -1), point(1, 1)});
    }
    void lift_pinch() {
        if (pinch_down_) send_pinch(TouchPhase::Ended);
        pinch_down_ = false;
    }
    void end_pinch() { lift_pinch(), pinch_left_ = 0; }
    void pinch_step() {
        const uint64_t now = SDL_GetTicks();
        if (!pinching() || now < pinch_at_) return;
        pinch_at_ = now + kPinchMs;
        if (!pinch_down_) {
            pinch_half_ = pinch_room_ * (pinch_left_ > 0 ? 0.25 : 1.0);
            pinch_down_ = true;
            return send_pinch(TouchPhase::Began);
        }
        if (pinch_left_ == 0) {
            if (now >= pinch_rest_at_) lift_pinch();
            return;
        }
        const double by = std::abs(pinch_left_) < 0.01 ? pinch_left_ : pinch_left_ * 0.25;
        const double half = pinch_half_ * std::exp(by);
        if (half > pinch_room_ * 1.001 || half < pinch_room_ * 0.2) {
            lift_pinch();
            pinch_at_ = now + 2 * kPinchMs;
            return;
        }
        pinch_left_ -= by;
        pinch_half_ = half;
        pinch_rest_at_ = now + kPinchHoldMs;
        send_pinch(TouchPhase::Moved);
    }

    void finger(TouchPhase ph, const SDL_TouchFingerEvent& f) {
        // A trackpad's fingers are not positions on the screen; its pointer arrives as the mouse.
        const SDL_TouchDeviceType type = SDL_GetTouchDeviceType(f.touchID);
        if (type == SDL_TOUCH_DEVICE_INDIRECT_ABSOLUTE || type == SDL_TOUCH_DEVICE_INDIRECT_RELATIVE) return;
        int slot = -1;
        for (int i = 0; i < kMaxFingers; i++)
            if (finger_[i].used && finger_[i].touch == f.touchID && finger_[i].finger == f.fingerID) slot = i;
        int out_w, out_h, x, y;
        const Letterbox b = box(out_w, out_h);
        const bool inside = surface_to_picture(b, (double)f.x * out_w, (double)f.y * out_h, x, y);   // f.x, f.y: 0..1
        if (ph == TouchPhase::Began) {
            if (!inside) return;
            for (int i = 0; slot < 0 && i < kMaxFingers; i++)
                if (!finger_[i].used) slot = i;
        }
        if (slot < 0) return;
        finger_[slot] = {ph != TouchPhase::Ended, f.touchID, f.fingerID, x, y};
        queue_touch(2 + (uint64_t)slot, ph, x, y);   // 0 and 1 are the mouse's two fingers
    }

    static bool button_of(SDL_Keycode k, Button& b) {
        switch (k) {
            case SDLK_H: b = Button::Home; return true;
            case SDLK_P: b = Button::Power; return true;
            case SDLK_EQUALS: case SDLK_PLUS: case SDLK_KP_PLUS: b = Button::VolumeUp; return true;
            case SDLK_MINUS: case SDLK_KP_MINUS: b = Button::VolumeDown; return true;
            default: return false;
        }
    }
    void key(const SDL_KeyboardEvent& k) {
        if (k.repeat) return;
        if (lean_key(k)) return;
        const bool command = (k.mod & (SDL_KMOD_CTRL | SDL_KMOD_GUI)) != 0;
        if (k.down && command && k.key == SDLK_Q) return close();
        if (k.down && command && k.key == SDLK_LEFT) return turn(1);
        if (k.down && command && k.key == SDLK_RIGHT) return turn(-1);
        if (k.down && !command && k.key == SDLK_M) return ringer();
        if (k.down && !command && k.key == SDLK_C) return recentre();
        Button b;
        if (!button_of(k.key, b)) return;
        if (!k.down || !command) press(b, k.down);
    }
    void press(Button b, bool down) {
        const uint32_t bit = 1u << (int)b;
        if (down == !!(held_ & bit)) return;
        held_ ^= bit;
        if (cb_.button) cb_.button(b, down);
    }
    void ringer() {   // the ring/silent switch: a level (down = ring), not a press
        silent_ = !silent_, redraw_ = true;
        if (cb_.button) cb_.button(Button::Ringer, !silent_);
    }

    // --- leaning the device, and the bar --------------------------------------------------------------------------
    void recentre() { pose_.recentre(), redraw_ = true; }
    void lean(double clockwise, double away) { pose_.lean(clockwise, away), redraw_ = true; }
    bool lean_key(const SDL_KeyboardEvent& k) {
        const int bit = k.key == SDLK_LEFT ? 1 : k.key == SDLK_RIGHT ? 2 : k.key == SDLK_UP ? 4 : k.key == SDLK_DOWN ? 8 : 0;
        if (!bit || (k.down && (k.mod & (SDL_KMOD_CTRL | SDL_KMOD_GUI | SDL_KMOD_ALT)))) return false;
        if (!k.down && !(lean_keys_ & bit)) return false;
        lean_keys_ = k.down ? lean_keys_ | bit : lean_keys_ & ~bit;
        lean((!!(lean_keys_ & 2) - !!(lean_keys_ & 1)) * kKeyRoll, (!!(lean_keys_ & 4) - !!(lean_keys_ & 8)) * kKeyAway);
        return true;
    }
    void surface_point(float x, float y, double& px, double& py) {
        int pw = 0, ph = 0, ww = 0, wh = 0;
        SDL_GetWindowSizeInPixels(window_, &pw, &ph);
        SDL_GetWindowSize(window_, &ww, &wh);
        px = ww > 0 ? (double)x * pw / ww : 0, py = wh > 0 ? (double)y * ph / wh : 0;
    }
    void pad_to(double px, double py) {
        const SDL_FRect& r = panel_.rect(Panel::Pad);
        const double reach = r.h;   // further than the pad is drawn: finer
        lean((px - (r.x + r.w / 2)) / reach * MotionPose::kMaxLean, (r.y + r.h * 0.36 - py) / reach * MotionPose::kMaxLean);
    }
    // The pointer, before the guest gets it. True: it was the bar's or a lean's.
    bool pointer(const SDL_Event& e) {
        if (e.type == SDL_EVENT_MOUSE_MOTION) {
            const SDL_MouseMotionEvent& m = e.motion;
            double px, py;
            surface_point(m.x, m.y, px, py);
            if (drag_) {
                const double dx = m.x - drag_x_, dy = m.y - drag_y_;
                if (drag_ == 1) lean(dx * kDragLean, -dy * kDragLean);
                else pose_.look(dx * kDragLean, -dy * kDragLean), drag_x_ = m.x, drag_y_ = m.y;
                return true;
            }
            if (panel_.down == Panel::Pad) return pad_to(px, py), true;
            const int hot = !mouse_down_ && panel_on_ && panel_.over(px, py) ? panel_.at(px, py) : Panel::None;
            if (hot != panel_.hot) panel_.hot = hot, redraw_ = true;
            return panel_.down != Panel::None;
        }
        const SDL_MouseButtonEvent& b = e.button;
        if (b.button == SDL_BUTTON_RIGHT) {
            if (b.down && !drag_) drag_ = SDL_GetModState() & SDL_KMOD_SHIFT ? 2 : 1, drag_x_ = b.x, drag_y_ = b.y, SDL_CaptureMouse(true);
            else if (!b.down) end_lean();
            return true;
        }
        if (b.button != SDL_BUTTON_LEFT) return true;
        if (!b.down) {
            if (panel_.down == Panel::None) return false;
            release_panel();
            return true;
        }
        double px, py;
        surface_point(b.x, b.y, px, py);
        if (!panel_on_ || mouse_down_ || !panel_.over(px, py)) return false;
        panel_.down = panel_.at(px, py), redraw_ = true;
        switch (panel_.down) {
            case Panel::Left: turn(1); break;
            case Panel::Right: turn(-1); break;
            case Panel::Auto:
                auto_ = !auto_;
                if (auto_) app_done_.reset();   // at once for the app that is in front
                break;
            case Panel::Pad:
                if (b.clicks == 2) recentre();
                else SDL_CaptureMouse(true), pad_to(px, py);
                break;
            case Panel::Mute: ringer(); break;
            default:
                if (const std::optional<Button> g = panel_button(panel_.down)) press(*g, true);
        }
        return true;
    }
    static std::optional<Button> panel_button(int i) {
        return i == Panel::Home ? std::optional(Button::Home) : i == Panel::Lock ? std::optional(Button::Power)
             : i == Panel::VolUp ? std::optional(Button::VolumeUp) : i == Panel::VolDown ? std::optional(Button::VolumeDown) : std::nullopt;
    }
    void release_panel() {
        if (const std::optional<Button> g = panel_button(panel_.down)) press(*g, false);
        const bool pad = panel_.down == Panel::Pad;
        panel_.down = Panel::None, redraw_ = true;
        if (pad) end_lean();
    }
    void end_lean() {
        if (drag_ != 2) lean(0, 0);
        drag_ = 0, lean_keys_ = 0;
        SDL_CaptureMouse(false);
    }
    // Auto-rotate: once per app that comes to the front, so a turn by hand stays.
    void follow_app() {
        std::optional<AppTurns> app;
        {
            std::lock_guard<std::mutex> lk(mu_);
            app = app_;
        }
        if (!auto_ || !app || app == app_done_) return;
        app_done_ = app;
        if (const std::optional<int> t = turn_for(*app)) turn(*t - turn_);
    }

    // Focus or window gone: the release events will never come.
    void release_input() {
        if (panel_.down != Panel::None) release_panel();
        if (drag_ || lean_keys_) end_lean();
        release_guest_input();
    }
    void release_guest_input() {
        flush_touches();
        end_pinch();
        std::vector<TouchPoint> pts;
        if (mouse_down_) {
            int w, h;
            size(w, h);
            pts.push_back({0, TouchPhase::Ended, mouse_x_, mouse_y_});
            if (two_) {
                const int x1 = pan_ ? mouse_x_ + pan_dx_ : w - 1 - mouse_x_, y1 = pan_ ? mouse_y_ : h - 1 - mouse_y_;
                pts.push_back({1, TouchPhase::Ended, std::clamp(x1, 0, w - 1), std::clamp(y1, 0, h - 1)});
            }
            mouse_down_ = false;
        }
        for (int i = 0; i < kMaxFingers; i++)
            if (finger_[i].used) {
                pts.push_back({2 + (uint64_t)i, TouchPhase::Ended, finger_[i].x, finger_[i].y});
                finger_[i].used = false;
            }
        send(pts);
        for (int i = 0; held_; i++)
            if (held_ & (1u << i)) {
                held_ &= ~(1u << i);
                if (cb_.button) cb_.button((Button)i, false);
            }
    }

    void turn(int by) {   // quarter turns, + counterclockwise; the shorter way round
        by = ((by % 4) + 5) % 4 - 1;   // -1..2
        if (!by) return;
        release_guest_input();
        const int t = ((turn_ + by) % 4 + 5) % 4 - 1;
        const bool swapped = (turn_ ^ t) & 1;
        turn_ = t;
        const uint64_t now = SDL_GetTicks();
        pose_.turn(by, now);
        tilt_until_ = now + kTiltTailMs;
        tilt_at_ = 0;
        redraw_ = true;
        if (!window_ || !swapped) return;
        int win_w = 0, win_h = 0, w, h;
        SDL_GetWindowSize(window_, &win_w, &win_h);
        shown_size(w, h);
        if (!panel_on_) {
            SDL_SetWindowAspectRatio(window_, 0, 0);
            SDL_SetWindowSize(window_, win_h, win_w);
            return keep_shape(w, h);
        }
        // The picture keeps its size if the screen has room, and the window its middle.
        const int bar = (int)std::lround(panel_height() / std::max(0.1f, SDL_GetWindowPixelDensity(window_)));
        int x = 0, y = 0, top = 0, left = 0, bottom = 0, right = 0;
        SDL_Rect vis{0, 0, 1280, 800};
        SDL_GetWindowPosition(window_, &x, &y);
        SDL_GetWindowBordersSize(window_, &top, &left, &bottom, &right);
        SDL_GetDisplayUsableBounds(SDL_GetDisplayForWindow(window_), &vis);
        const double s = std::min({Letterbox::fit(win_w, std::max(1, win_h - bar), h, w).scale,
                                   (double)(vis.h - top - bottom - bar) / h, (double)(vis.w - left - right) / w});
        if (s <= 0) return;
        const int nw = (int)std::lround(w * s), nh = (int)std::lround(h * s) + bar;
        const int lo_x = vis.x + left, lo_y = vis.y + top;
        SDL_SetWindowSize(window_, nw, nh);
        SDL_SetWindowPosition(window_, std::clamp(x + (win_w - nw) / 2, lo_x, std::max(lo_x, vis.x + vis.w - right - nw)),
                              std::clamp(y + (win_h - nh) / 2, lo_y, std::max(lo_y, vis.y + vis.h - bottom - nh)));
    }
    // How often the sensors report now, 0 = not. As the Mac app's: an upright device at rest sends nothing, unless
    // the guest asks for readings so often that it must be following them.
    uint64_t feed_ms() {
        const uint64_t now = SDL_GetTicks();
        uint32_t us = 0;
        for (const auto& w : wanted_)
            if (const uint32_t v = w.load(); v && v <= kStreamUs && (!us || v < us)) us = v;
        if (!pose_.resting(now)) tilt_until_ = now + kTiltTailMs;
        if (!us && !turn_ && now >= tilt_until_) return 0;
        return us ? std::clamp<uint64_t>(us / 1000, 8, kTiltMs) : pose_.resting(now) ? kTiltMs : 16;
    }
    void feed_motion() {
        const uint64_t now = SDL_GetTicks(), every = feed_ms();
        if (!every || now < tilt_at_ || !cb_.motion) return;
        tilt_at_ = std::max(now, tilt_at_ + every);   // a late turn of the loop does not lower the rate
        if (tilt_at_ < now + every / 2) tilt_at_ = now + every;
        const MotionSample m = pose_.sample(now);
        cb_.motion(m);
        if (panel_on_ && !pose_.resting(now)) redraw_ = true;   // the pad's dot
    }

    // Closing the window shuts iOS down if the host can (the window stays, showing that); again, or with no such
    // host, ends at once.
    void close() {
        release_input();
        if (quit_) return;
        const uint64_t now = SDL_GetTicks();
        if (closing_) {
            if (now - closing_at_ < kForceCloseMs) return;
        } else if (close_request_ && close_request_()) {
            closing_ = true, closing_at_ = now;
            if (window_) SDL_SetWindowTitle(window_, (title_ + " - shutting down, close again to stop now").c_str());
            return;
        }
        if (quit_.exchange(true)) return;
        if (cb_.closed) cb_.closed();
    }

    // --- test hook ----------------------------------------------------------------------------------------------
    // Where a picture pixel (its middle) lies in the window, in window units: the inverse of mouse_to_picture.
    bool picture_to_window(double gx, double gy, float& x, float& y) {
        int out_w, out_h, win_w = 0, win_h = 0, w, h;
        const Letterbox b = box(out_w, out_h);
        if (window_) SDL_GetWindowSize(window_, &win_w, &win_h);
        if (out_w <= 0 || out_h <= 0 || b.scale <= 0) return false;
        size(w, h);
        gx += 0.5, gy += 0.5;
        const double u = turn_ == 2 ? w - gx : turn_ > 0 ? gy : turn_ < 0 ? h - gy : gx;
        const double v = turn_ == 2 ? h - gy : turn_ > 0 ? w - gx : turn_ < 0 ? gx : gy;
        x = (float)((b.x + u * b.scale) * win_w / out_w);
        y = (float)((b.y + v * b.scale) * win_h / out_h);
        return true;
    }
    void run_script() {
        std::ifstream f(script_);
        f.seekg(script_off_);
        std::string line;
        while (f.good() && std::getline(f, line)) {
            if (f.eof()) break;   // partial last line: next time
            script_off_ = f.tellg();
            script_line(line);
        }
    }
    void push_window(Uint32 type) {
        SDL_Event e{};
        e.type = type;
        e.window.windowID = window_id_;
        SDL_PushEvent(&e);
    }
    // mouse down|up|move X Y      (picture pixels)     wmouse down|up|move X Y   (window units)
    // wheel X Y NOTCHES           (picture pixels)
    // finger down|up|move ID X Y  (picture pixels)     key down|up NAME          mod none|alt|ctrl|shift|alt+shift
    // event focuslost|focusgained|minimize|restore|occluded|devicelost|close|quit
    // window minimize|restore|hide|show|destroy|size W H
    // shot PATH.png (what the window shows)            info
    void script_line(const std::string& line) {
        std::istringstream in(line);
        std::string cmd, a;
        if (!(in >> cmd) || cmd[0] == '#') return;
        SDL_Event e{};
        if (cmd == "mouse" || cmd == "wmouse" || cmd == "rmouse") {
            double gx = 0, gy = 0;
            float x = 0, y = 0;
            in >> a >> gx >> gy;
            if (cmd != "mouse") x = (float)gx, y = (float)gy;
            else if (!picture_to_window(gx, gy, x, y)) return;
            if (a == "move") {
                e.type = SDL_EVENT_MOUSE_MOTION;
                e.motion.windowID = window_id_, e.motion.which = 1, e.motion.x = x, e.motion.y = y;
            } else {
                e.type = a == "down" ? SDL_EVENT_MOUSE_BUTTON_DOWN : SDL_EVENT_MOUSE_BUTTON_UP;
                e.button.windowID = window_id_, e.button.which = 1, e.button.button = cmd == "rmouse" ? SDL_BUTTON_RIGHT : SDL_BUTTON_LEFT;
                e.button.down = a == "down", e.button.x = x, e.button.y = y;
            }
            SDL_PushEvent(&e);
        } else if (cmd == "wheel") {
            double gx = 0, gy = 0, by = 0;
            in >> gx >> gy >> by;
            if (!picture_to_window(gx, gy, e.wheel.mouse_x, e.wheel.mouse_y)) return;
            e.type = SDL_EVENT_MOUSE_WHEEL;
            e.wheel.windowID = window_id_, e.wheel.which = 1, e.wheel.y = (float)by;
            SDL_PushEvent(&e);
        } else if (cmd == "finger") {
            unsigned long long id = 0;
            double gx = 0, gy = 0;
            float x = 0, y = 0;
            int win_w = 0, win_h = 0;
            in >> a >> id >> gx >> gy;
            if (!picture_to_window(gx, gy, x, y)) return;
            SDL_GetWindowSize(window_, &win_w, &win_h);
            e.type = a == "down" ? SDL_EVENT_FINGER_DOWN : a == "up" ? SDL_EVENT_FINGER_UP : SDL_EVENT_FINGER_MOTION;
            e.tfinger.windowID = window_id_, e.tfinger.touchID = 7, e.tfinger.fingerID = id + 1;
            e.tfinger.x = x / win_w, e.tfinger.y = y / win_h;
            SDL_PushEvent(&e);
        } else if (cmd == "key") {
            std::string name;
            in >> a >> name;
            e.type = a == "down" ? SDL_EVENT_KEY_DOWN : SDL_EVENT_KEY_UP;
            e.key.windowID = window_id_, e.key.down = a == "down";
            e.key.key = SDL_GetKeyFromName(name.c_str()), e.key.mod = SDL_GetModState();
            if (e.key.key != SDLK_UNKNOWN) SDL_PushEvent(&e);
            else fprintf(stderr, "[display] script: no key %s\n", name.c_str());
        } else if (cmd == "mod") {
            in >> a;
            SDL_Keymod m = SDL_KMOD_NONE;
            if (a.find("alt") != std::string::npos) m |= SDL_KMOD_LALT;
            if (a.find("ctrl") != std::string::npos) m |= SDL_KMOD_LCTRL;
            if (a.find("shift") != std::string::npos) m |= SDL_KMOD_LSHIFT;
            SDL_SetModState(m);
        } else if (cmd == "event") {
            in >> a;
            if (a == "focuslost") push_window(SDL_EVENT_WINDOW_FOCUS_LOST);
            else if (a == "focusgained") push_window(SDL_EVENT_WINDOW_FOCUS_GAINED);
            else if (a == "minimize") push_window(SDL_EVENT_WINDOW_MINIMIZED);
            else if (a == "restore") push_window(SDL_EVENT_WINDOW_RESTORED);
            else if (a == "occluded") push_window(SDL_EVENT_WINDOW_OCCLUDED);
            else if (a == "devicelost") push_window(SDL_EVENT_RENDER_DEVICE_LOST);
            else if (a == "close") push_window(SDL_EVENT_WINDOW_CLOSE_REQUESTED);
            else if (a == "quit") e.type = SDL_EVENT_QUIT, SDL_PushEvent(&e);
        } else if (cmd == "window") {
            int w = 0, h = 0;
            in >> a >> w >> h;
            bool ok = false;
            if (a == "minimize") ok = SDL_MinimizeWindow(window_);
            else if (a == "restore") ok = SDL_RestoreWindow(window_);
            else if (a == "hide") ok = SDL_HideWindow(window_);
            else if (a == "show") ok = SDL_ShowWindow(window_);
            else if (a == "destroy") destroy_renderer(), SDL_DestroyWindow(window_), ok = true;   // as if lost
            else if (a == "size") SDL_SetWindowAspectRatio(window_, 0, 0), ok = SDL_SetWindowSize(window_, w, h);
            fprintf(stderr, "[display] script: window %s %s\n", a.c_str(), ok ? "ok" : SDL_GetError());
        } else if (cmd == "shot") {
            std::getline(in >> std::ws, a);
            std::vector<uint32_t> px;
            int w = 0, h = 0;
            bool ok = readback(px, w, h);
            if (ok) {
                std::lock_guard<std::mutex> lk(png_mu_);
                png_->resize(w, h);
                png_->present(px.data(), w);
                ok = png_->savePNG(a);
            }
            fprintf(stderr, "[display] script: shot %s %dx%d %s\n", a.c_str(), w, h, ok ? "ok" : "failed");
        } else if (cmd == "info") {
            int ww = 0, wh = 0, pw = 0, ph = 0, w, h;
            SDL_GetWindowSize(window_, &ww, &wh);
            SDL_GetWindowSizeInPixels(window_, &pw, &ph);
            size(w, h);
            fprintf(stderr, "[display] script: window %dx%d pixels %dx%d guest %dx%d turn %d visible %d presented %llu shown %llu renderer %s\n",
                    ww, wh, pw, ph, w, h, turn_, visible(), (unsigned long long)presented_.load(),
                    (unsigned long long)shown_.load(), renderer_ ? SDL_GetRendererName(renderer_) : "-");
        }
    }

    void handle(const SDL_Event& e) {
        if (e.type == wake_type_) {
            wake_pending_ = false;
            return;
        }
        switch (e.type) {
            case SDL_EVENT_MOUSE_BUTTON_DOWN:
            case SDL_EVENT_MOUSE_BUTTON_UP:
                if (e.button.which != SDL_TOUCH_MOUSEID && !pointer(e))
                    mouse(e.button.down ? TouchPhase::Began : TouchPhase::Ended, e.button.x, e.button.y);
                break;
            case SDL_EVENT_MOUSE_MOTION:
                if (e.motion.which != SDL_TOUCH_MOUSEID && !pointer(e)) mouse(TouchPhase::Moved, e.motion.x, e.motion.y);
                break;
            case SDL_EVENT_MOUSE_WHEEL: if (e.wheel.which != SDL_TOUCH_MOUSEID) wheel(e.wheel); break;
            case SDL_EVENT_FINGER_DOWN: finger(TouchPhase::Began, e.tfinger); break;
            case SDL_EVENT_FINGER_MOTION: finger(TouchPhase::Moved, e.tfinger); break;
            case SDL_EVENT_FINGER_UP:
            case SDL_EVENT_FINGER_CANCELED: finger(TouchPhase::Ended, e.tfinger); break;
            case SDL_EVENT_KEY_DOWN:
            case SDL_EVENT_KEY_UP: key(e.key); break;
            case SDL_EVENT_WINDOW_FOCUS_LOST: release_input(); break;
            case SDL_EVENT_WINDOW_MOUSE_LEAVE: if (panel_.hot != Panel::None) panel_.hot = Panel::None, redraw_ = true; break;
            case SDL_EVENT_WINDOW_MINIMIZED:
            case SDL_EVENT_WINDOW_HIDDEN: hidden_ = true, release_input(); break;
            case SDL_EVENT_WINDOW_OCCLUDED: hidden_ = true; break;
            case SDL_EVENT_WINDOW_PIXEL_SIZE_CHANGED: redraw_ = true; break;
            case SDL_EVENT_WINDOW_EXPOSED:
            case SDL_EVENT_WINDOW_MAXIMIZED:
            case SDL_EVENT_WINDOW_RESTORED:
            case SDL_EVENT_WINDOW_SHOWN: hidden_ = false, redraw_ = true; break;
            // Android: no surface between these two.
            case SDL_EVENT_WILL_ENTER_BACKGROUND: background_ = true, release_input(); break;
            case SDL_EVENT_DID_ENTER_FOREGROUND: background_ = false, redraw_ = true; break;
            case SDL_EVENT_RENDER_TARGETS_RESET:
            case SDL_EVENT_RENDER_DEVICE_RESET: destroy_texture(), redraw_ = true; break;
            case SDL_EVENT_RENDER_DEVICE_LOST: destroy_renderer(), redraw_ = true; break;
            case SDL_EVENT_WINDOW_CLOSE_REQUESTED:
            case SDL_EVENT_QUIT:
            case SDL_EVENT_TERMINATING: close(); break;
            default: break;
        }
    }

    DisplayCallbacks cb_;
    std::string title_;

    std::mutex mu_;   // w_, h_, frame_, fresh_, sized_
    int w_, h_;
    std::vector<uint32_t> frame_;
    bool fresh_ = false, sized_ = false;
    std::optional<AppTurns> app_;   // the app in front (mu_)
    std::atomic<uint32_t> wanted_[2] = {0, 0};   // the guest's interval, us: accelerometer, gyroscope

    std::mutex png_mu_;
    std::unique_ptr<Display> png_;   // the headless display, for its PNG writer

    std::atomic<uint64_t> presented_{0}, shown_{0};
    std::atomic<bool> quit_{false}, wake_pending_{false};
    Uint32 wake_type_ = 0;

    // SDL thread only.
    bool video_ = false, redraw_ = false, background_ = false, complained_ = false;
    uint64_t retry_at_ = 0;
    SDL_Window* window_ = nullptr;
    SDL_WindowID window_id_ = 0;
    SDL_Renderer* renderer_ = nullptr;
    SDL_Texture* texture_ = nullptr;
    bool mouse_down_ = false, two_ = false, pan_ = false;
    int mouse_x_ = 0, mouse_y_ = 0, pan_dx_ = 0;
    bool pinch_down_ = false, pinch_flat_ = false;
    int pinch_x_ = 0, pinch_y_ = 0;
    double pinch_left_ = 0, pinch_half_ = 0, pinch_room_ = 0;   // log of the scale still to go; finger to centre, and its most
    uint64_t pinch_at_ = 0, pinch_rest_at_ = 0;
    uint32_t held_ = 0;   // bit per Button
    bool hidden_ = false, silent_ = false, closing_ = false;
    uint64_t closing_at_ = 0, tilt_until_ = 0, tilt_at_ = 0;
    int turn_ = 0;   // quarter turns of the device: 1 = its top to the left, -1 = to the right, 2 = upside down
    MotionPose pose_;
    Panel panel_;
    bool panel_on_ = false, auto_ = false;
    std::optional<AppTurns> app_done_;   // the one auto-rotate has turned for
    int drag_ = 0, lean_keys_ = 0;       // right-drag: 1 lean, 2 look around
    float drag_x_ = 0, drag_y_ = 0;
    std::function<bool()> close_request_;
    std::string script_;
    std::streamoff script_off_ = 0;
    Finger finger_[kMaxFingers];
    std::vector<TouchPoint> batch_;
};

}  // namespace

std::unique_ptr<Display> create_sdl_display(int width, int height, const std::string& title, DisplayCallbacks cb) {
    if (width <= 0 || height <= 0) return nullptr;
    auto d = std::make_unique<SdlDisplay>(width, height, title, std::move(cb));
    if (!d->open()) return nullptr;
    return d;
}

void sdl_set_close_request(Display& d, std::function<bool()> shutdown) {
    if (auto* s = dynamic_cast<SdlDisplay*>(&d)) s->set_close_request(std::move(shutdown));
}
bool sdl_pump(Display& d, int wait_ms) {
    auto* s = dynamic_cast<SdlDisplay*>(&d);
    return s && s->pump(wait_ms);
}
SDL_Window* sdl_window(Display& d) {
    auto* s = dynamic_cast<SdlDisplay*>(&d);
    return s ? s->window() : nullptr;
}
bool sdl_readback(Display& d, std::vector<uint32_t>& out, int& w, int& h) {
    auto* s = dynamic_cast<SdlDisplay*>(&d);
    return s && s->readback(out, w, h);
}

}  // namespace host
