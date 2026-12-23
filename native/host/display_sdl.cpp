// host/display.h on SDL3: the window of the Linux front end (Android reuses it), matching the Mac CLI window
// (display.mm). The guest frame is letterboxed at the surface's real pixel size and shown with vsync.
// Left mouse = one finger; Alt- or Ctrl-drag = two fingers mirrored around the centre, with Shift = two-finger
// pan. Real touch screens send their own fingers. Keys: h Home, p lock, + / - volume, m ringer switch,
// Ctrl+Left / Ctrl+Right turn the device a quarter (as the Mac app's Rotate), Ctrl+Q close.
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
#include <sstream>
#include <vector>

#include "host/display_sdl.h"

namespace host {
namespace {

constexpr int kMaxFingers = 10;
constexpr int kIdleWaitMs = 200;   // also how soon a lost window is noticed
constexpr int kTiltWaitMs = 50;    // gravity is resent while the device is turned (the Mac app's 20 Hz)
constexpr int kScriptWaitMs = 10;
constexpr uint64_t kTiltMs = 50, kTiltTailMs = 2000;   // and for a moment after it is upright, so iOS follows
constexpr uint64_t kForceCloseMs = 1000;
constexpr uint64_t kRetryMs = 500;

class SdlDisplay final : public Display {
public:
    SdlDisplay(int w, int h, const std::string& title, DisplayCallbacks cb)
        : cb_(std::move(cb)), title_(title), w_(w), h_(h), frame_((size_t)w * h, 0),
          png_(Display::create(w, h, title, {}, true)) {}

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
        if (turn_ || SDL_GetTicks() < tilt_until_) wait_ms = std::min(wait_ms, kTiltWaitMs);
        const bool due = redraw_ && visible() && SDL_GetTicks() >= retry_at_;   // else waiting is no loss
        if (SDL_WaitEventTimeout(&e, due ? 0 : wait_ms)) {
            // Bounded, so a flood of input cannot hold back drawing.
            for (int n = 0;; n++) {
                handle(e);
                if (n == 255 || !SDL_PollEvent(&e)) break;   // never take an event we will not handle
            }
        }
        flush_touches();
        feed_gravity();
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
        if (turn_) std::swap(w, h);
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
        const double s = std::max(0.1, std::min({1.0, (vis.h - 60.0) / h, (vis.w - 40.0) / w}));
        window_ = SDL_CreateWindow(title_.c_str(), (int)(w * s), (int)(h * s),
                                   SDL_WINDOW_RESIZABLE | SDL_WINDOW_HIGH_PIXEL_DENSITY);
        if (!window_) return false;
        window_id_ = SDL_GetWindowID(window_);
        SDL_SetWindowAspectRatio(window_, (float)w / h, (float)w / h);
        return true;
    }
    void destroy_texture() {
        if (texture_) SDL_DestroyTexture(texture_);
        texture_ = nullptr;
    }
    void destroy_renderer() {
        destroy_texture();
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
        const int sw = turn_ ? h : w, sh = turn_ ? w : h;
        if (sized) SDL_SetWindowAspectRatio(window_, (float)sw / sh, (float)sw / sh);
        if (!texture_ || !SDL_GetRenderOutputSize(renderer_, &out_w, &out_h)) {
            fail("renderer");
            destroy_renderer();
            return false;
        }
        const Letterbox box = Letterbox::fit(out_w, out_h, sw, sh);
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
        return Letterbox::fit(out_w, out_h, w, h);
    }
    // A surface pixel -> picture pixel, clamped. False if the point is outside the picture.
    bool surface_to_picture(const Letterbox& b, double px, double py, int& gx, int& gy) {
        int u, v, w, h;
        const bool inside = b.to_picture(px, py, u, v);
        size(w, h);
        if (b.scale <= 0) gx = gy = 0;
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
        const bool command = (k.mod & (SDL_KMOD_CTRL | SDL_KMOD_GUI)) != 0;
        if (k.down && command && k.key == SDLK_Q) return close();
        if (k.down && command && k.key == SDLK_LEFT) return turn(1);
        if (k.down && command && k.key == SDLK_RIGHT) return turn(-1);
        if (k.down && !command && k.key == SDLK_M) {   // the ring/silent switch: a level (down = ring), not a press
            silent_ = !silent_;
            if (cb_.button) cb_.button(Button::Ringer, !silent_);
            return;
        }
        Button b;
        if (!button_of(k.key, b)) return;
        const uint32_t bit = 1u << (int)b;
        if (k.down ? command || (held_ & bit) : !(held_ & bit)) return;
        held_ ^= bit;
        if (cb_.button) cb_.button(b, k.down);
    }

    // Focus or window gone: the release events will never come.
    void release_input() {
        flush_touches();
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

    void turn(int by) {   // the Mac app's three positions: left, upright, right
        const int t = std::clamp(turn_ + by, -1, 1);
        if (t == turn_) return;
        release_input();
        const bool swapped = (turn_ != 0) != (t != 0);
        turn_ = t;
        tilt_until_ = SDL_GetTicks() + kTiltTailMs;
        tilt_at_ = 0;
        redraw_ = true;
        if (!window_ || !swapped) return;
        int win_w = 0, win_h = 0, w, h;
        SDL_GetWindowSize(window_, &win_w, &win_h);
        shown_size(w, h);
        SDL_SetWindowAspectRatio(window_, 0, 0);
        SDL_SetWindowSize(window_, win_h, win_w);
        SDL_SetWindowAspectRatio(window_, (float)w / h, (float)w / h);
    }
    // Gravity for the guest's accelerometer (device frame, g), as the Mac app's: only while the device is turned
    // and just after, so an upright device sends nothing.
    void feed_gravity() {
        const uint64_t now = SDL_GetTicks();
        if ((!turn_ && now >= tilt_until_) || now < tilt_at_ || !cb_.motion) return;
        tilt_at_ = now + kTiltMs;
        MotionSample m;
        m.hasAccel = true;
        m.ax = (float)-turn_, m.ay = turn_ ? 0.0f : -1.0f, m.az = 0;
        cb_.motion(m);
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
        const double u = turn_ > 0 ? gy : turn_ < 0 ? h - gy : gx, v = turn_ > 0 ? w - gx : turn_ < 0 ? gx : gy;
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
    // finger down|up|move ID X Y  (picture pixels)     key down|up NAME          mod none|alt|ctrl|shift|alt+shift
    // event focuslost|focusgained|minimize|restore|occluded|devicelost|close|quit
    // window minimize|restore|hide|show|destroy|size W H
    // shot PATH.png (what the window shows)            info
    void script_line(const std::string& line) {
        std::istringstream in(line);
        std::string cmd, a;
        if (!(in >> cmd) || cmd[0] == '#') return;
        SDL_Event e{};
        if (cmd == "mouse" || cmd == "wmouse") {
            double gx = 0, gy = 0;
            float x = 0, y = 0;
            in >> a >> gx >> gy;
            if (cmd == "wmouse") x = (float)gx, y = (float)gy;
            else if (!picture_to_window(gx, gy, x, y)) return;
            if (a == "move") {
                e.type = SDL_EVENT_MOUSE_MOTION;
                e.motion.windowID = window_id_, e.motion.which = 1, e.motion.x = x, e.motion.y = y;
            } else {
                e.type = a == "down" ? SDL_EVENT_MOUSE_BUTTON_DOWN : SDL_EVENT_MOUSE_BUTTON_UP;
                e.button.windowID = window_id_, e.button.which = 1, e.button.button = SDL_BUTTON_LEFT;
                e.button.down = a == "down", e.button.x = x, e.button.y = y;
            }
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
                if (e.button.button == SDL_BUTTON_LEFT && e.button.which != SDL_TOUCH_MOUSEID)
                    mouse(e.button.down ? TouchPhase::Began : TouchPhase::Ended, e.button.x, e.button.y);
                break;
            case SDL_EVENT_MOUSE_MOTION:
                if (e.motion.which != SDL_TOUCH_MOUSEID) mouse(TouchPhase::Moved, e.motion.x, e.motion.y);
                break;
            case SDL_EVENT_FINGER_DOWN: finger(TouchPhase::Began, e.tfinger); break;
            case SDL_EVENT_FINGER_MOTION: finger(TouchPhase::Moved, e.tfinger); break;
            case SDL_EVENT_FINGER_UP:
            case SDL_EVENT_FINGER_CANCELED: finger(TouchPhase::Ended, e.tfinger); break;
            case SDL_EVENT_KEY_DOWN:
            case SDL_EVENT_KEY_UP: key(e.key); break;
            case SDL_EVENT_WINDOW_FOCUS_LOST: release_input(); break;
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
    uint32_t held_ = 0;   // bit per Button
    bool hidden_ = false, silent_ = false, closing_ = false;
    uint64_t closing_at_ = 0, tilt_until_ = 0, tilt_at_ = 0;
    int turn_ = 0;   // quarter turns of the device: 1 = its top to the left, -1 = to the right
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
