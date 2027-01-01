// The SDL window and sound output (host/display_sdl.cpp, audio/out_sdl.cpp).
//   sdl_demo                   a window with a moving picture, touches and buttons printed, a beeping tone
//   sdl_demo --selfcheck [dir] no person needed: offscreen video, injected events, pixel readback, dummy sound;
//                              with a directory also a PNG and the sound the disk driver wrote
//   sdl_demo --nodisplay       run without DISPLAY / WAYLAND_DISPLAY: creating the window must fail cleanly
#include <cstdio>

#if defined(PURPLISH_SDL) && !defined(__APPLE__)
#include <SDL3/SDL.h>
#include <sys/stat.h>
#include <unistd.h>

#include <atomic>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "audio/out_device.h"
#include "host/app_turns.h"
#include "host/display_sdl.h"
#include "host/panel_sdl.h"

namespace {

using host::Button;
using host::TouchPhase;
using host::TouchPoint;

int g_failed = 0, g_checks = 0;
#define CHECK(c, ...) \
    do { \
        g_checks++; \
        if (!(c)) g_failed++, printf("FAIL %s:%d: %s: ", __FILE__, __LINE__, #c), printf(__VA_ARGS__), printf("\n"); \
    } while (0)

constexpr uint32_t kRate = 44100, kDelay = 2048;   // as audio.cpp
const char* kPhase[] = {"began", "moved", "ended"};

// Colour blocks with a moving white square: every edge is visible if the picture is shifted or scaled.
uint32_t pixel(int x, int y, int w, int h, int t) {
    const int sx = t % (w - 32), sy = (t * 2) % (h - 32);
    if (x >= sx && x < sx + 32 && y >= sy && y < sy + 32) return 0x00ffffff;
    const uint32_t r = x * 4 / w * 80, g = y * 4 / h * 80, b = ((x / 16 + y / 16) & 1) ? 200 : 40;
    return r << 16 | g << 8 | b;
}
std::vector<uint32_t> picture(int w, int h, int stride, int t) {
    std::vector<uint32_t> f((size_t)stride * h, 0x00ff00ff);   // the padding must never show
    for (int y = 0; y < h; y++)
        for (int x = 0; x < w; x++) f[(size_t)y * stride + x] = pixel(x, y, w, h, t) | 0x5a000000u;   // alpha: ignored
    return f;
}

struct Log {
    std::vector<std::vector<TouchPoint>> touches;
    std::vector<std::pair<Button, bool>> buttons;
    std::vector<host::MotionSample> motion;
    int closed = 0;
    void clear() { touches.clear(), buttons.clear(); }
    host::DisplayCallbacks callbacks() {
        host::DisplayCallbacks cb;
        cb.touches = [this](const std::vector<TouchPoint>& p) { touches.push_back(p); };
        cb.button = [this](Button b, bool down) { buttons.push_back({b, down}); };
        cb.closed = [this] { closed++; };
        cb.motion = [this](const host::MotionSample& m) { motion.push_back(m); };
        return cb;
    }
};

void pump(host::Display& d) {
    for (int i = 0; i < 3; i++) host::sdl_pump(d, 5);
}
void mouse(float x, float y, int down /* 1, 0, -1 = motion */, SDL_MouseID which = 1) {
    SDL_Event e{};
    if (down < 0) {
        e.type = SDL_EVENT_MOUSE_MOTION;
        e.motion.which = which, e.motion.x = x, e.motion.y = y;
    } else {
        e.type = down ? SDL_EVENT_MOUSE_BUTTON_DOWN : SDL_EVENT_MOUSE_BUTTON_UP;
        e.button.which = which, e.button.button = SDL_BUTTON_LEFT, e.button.down = down;
        e.button.x = x, e.button.y = y;
    }
    SDL_PushEvent(&e);
}
void finger(SDL_EventType type, SDL_FingerID id, float x, float y) {
    SDL_Event e{};
    e.type = type;
    e.tfinger.touchID = 7, e.tfinger.fingerID = id, e.tfinger.x = x, e.tfinger.y = y;
    SDL_PushEvent(&e);
}
void key(SDL_Keycode k, bool down, bool repeat = false, SDL_Keymod mod = SDL_KMOD_NONE) {
    SDL_Event e{};
    e.type = down ? SDL_EVENT_KEY_DOWN : SDL_EVENT_KEY_UP;
    e.key.key = k, e.key.down = down, e.key.repeat = repeat, e.key.mod = mod;
    SDL_PushEvent(&e);
}
void event(SDL_EventType type) {
    SDL_Event e{};
    e.type = type;
    SDL_PushEvent(&e);
}

// What is on screen against the source frame: exact at whole-pixel 1:1, at block centres when scaled. turn: the
// device's quarter turns (1 = its top to the left).
void compare(host::Display& d, int gw, int gh, int t, const char* what, int turn = 0) {
    std::vector<uint32_t> shot;
    int w = 0, h = 0;
    CHECK(host::sdl_readback(d, shot, w, h), "%s: %s", what, SDL_GetError());
    if (shot.empty()) return;
    const int sw = turn ? gh : gw, sh = turn ? gw : gh;
    const host::Letterbox box = host::Letterbox::fit(w, h, sw, sh);
    const bool exact = box.scale == 1 && box.x == std::floor(box.x) && box.y == std::floor(box.y);
    long long bad = 0, seen = 0, lit = 0;
    for (int y = 0; y < h; y++)
        for (int x = 0; x < w; x++) {
            const uint32_t got = shot[(size_t)y * w + x] & 0xffffff;
            const double u = (x + 0.5 - box.x) / box.scale, v = (y + 0.5 - box.y) / box.scale;
            const double fx = turn > 0 ? gw - v : turn < 0 ? v : u, fy = turn > 0 ? u : turn < 0 ? gh - u : v;
            if (u < -1 || v < -1 || u > sw + 1 || v > sh + 1) {
                lit += got != 0;
                continue;
            }
            if (fx < 0 || fy < 0 || fx >= gw || fy >= gh) continue;
            const uint32_t want = pixel((int)fx, (int)fy, gw, gh, t);
            if (!exact) {   // only where the neighbourhood is one colour
                bool flat = true;
                for (int dy = -2; dy <= 2 && flat; dy += 2)
                    for (int dx = -2; dx <= 2 && flat; dx += 2)
                        flat = pixel(std::clamp((int)fx + dx, 0, gw - 1), std::clamp((int)fy + dy, 0, gh - 1), gw, gh, t) == want;
                if (!flat) continue;
            }
            seen++;
            int diff = 0;
            for (int s = 0; s < 24; s += 8) diff = std::max(diff, std::abs((int)(got >> s & 255) - (int)(want >> s & 255)));
            bad += diff > (exact ? 0 : 2);
        }
    CHECK(bad == 0 && seen > (long long)gw * gh / 4, "%s: %lld of %lld pixels differ", what, bad, seen);
    CHECK(lit == 0, "%s: %lld lit pixels in the bars", what, lit);
    printf("  %-28s surface %dx%d scale %.3f: %lld pixels compared (%s), %lld differ, bars lit %lld\n", what, w, h,
           box.scale, seen, exact ? "exact" : "flat areas", bad, lit);
}

void set_size(host::Display& d, int w, int h) {
    pump(d);   // a guest resize() sets the window's aspect on its next draw: before, not after, we override it
    SDL_Window* win = host::sdl_window(d);
    SDL_SetWindowAspectRatio(win, 0, 0);
    SDL_SetWindowSize(win, w, h);
    SDL_SyncWindow(win);
    pump(d);
}

void check_letterbox() {
    // High DPI: a 360x480 window with 2 pixels per unit; a 320x480 picture has 40-pixel bars.
    const auto b = host::Letterbox::fit(720, 960, 320, 480);
    int x, y;
    CHECK(b.scale == 2 && b.x == 40 && b.y == 0, "scale %f x %f", b.scale, b.x);
    CHECK(b.to_picture(100 * 2.0, 50 * 2.0, x, y) && x == 80 && y == 50, "%d,%d", x, y);
    CHECK(!b.to_picture(10, 10, x, y) && x == 0 && y == 5, "%d,%d", x, y);
    CHECK(!b.to_picture(719, 959, x, y) && x == 319 && y == 479, "%d,%d", x, y);
}

void check_window(const char* dir) {
    Log log;
    auto d = host::Display::create(320, 480, "sdl_demo", log.callbacks(), false);
    CHECK(d && host::sdl_window(*d), "no window: %s", SDL_GetError());
    if (!d) return;
    printf("video driver %s\n", SDL_GetCurrentVideoDriver());

    set_size(*d, 400, 480);   // 40-pixel bars left and right at 1:1
    const auto f1 = picture(320, 480, 333, 5);
    d->present(f1.data(), 333);
    pump(*d);
    compare(*d, 320, 480, 5, "1:1, side bars, stride 333");
    set_size(*d, 640, 1000);
    compare(*d, 320, 480, 5, "2x, top and bottom bars");
    d->resize(480, 320);
    const auto f2 = picture(480, 320, 480, 9);
    d->present(f2.data(), 480);
    set_size(*d, 480, 400);
    compare(*d, 480, 320, 9, "guest resized to 480x320");
    d->resize(320, 480);
    d->present(f1.data(), 333);
    set_size(*d, 400, 480);
    CHECK(d->framesPresented() == 3 && d->framesShown() >= 2, "presented %llu shown %llu",
          (unsigned long long)d->framesPresented(), (unsigned long long)d->framesShown());
    std::vector<uint32_t> latest;
    CHECK(d->latestFrame(latest) && latest.size() == 320 * 480 && (latest[0] & 0xffffff) == pixel(0, 0, 320, 480, 5), "latest");

    // Window coordinates: the picture starts 40 pixels in.
    pump(*d);
    log.clear();
    SDL_SetModState(SDL_KMOD_NONE);
    mouse(10, 10, 1);   // in the bar: ignored, and so is its drag
    mouse(100, 100, -1);
    mouse(10, 10, 0);
    pump(*d);
    CHECK(log.touches.empty(), "a press in the bar made %zu calls", log.touches.size());
    mouse(140, 100, 1);
    mouse(500, -20, -1);   // outside: clamped
    mouse(150, 110, 0);
    mouse(200, 200, -1);   // no button: nothing
    mouse(140, 100, 1, SDL_TOUCH_MOUSEID);   // made from a touch: ignored
    pump(*d);
    CHECK(log.touches.size() == 3, "%zu calls", log.touches.size());
    if (log.touches.size() == 3) {
        const TouchPoint a = log.touches[0].at(0), b = log.touches[1].at(0), c = log.touches[2].at(0);
        CHECK(a.id == 0 && a.phase == TouchPhase::Began && a.x == 100 && a.y == 100, "%d,%d", a.x, a.y);
        CHECK(b.phase == TouchPhase::Moved && b.x == 319 && b.y == 0, "%d,%d", b.x, b.y);
        CHECK(c.phase == TouchPhase::Ended && c.x == 110 && c.y == 110, "%d,%d", c.x, c.y);
    }
    for (const bool pan : {false, true}) {
        log.clear();
        SDL_SetModState(pan ? (SDL_Keymod)(SDL_KMOD_LCTRL | SDL_KMOD_LSHIFT) : SDL_KMOD_LALT);
        mouse(140, 100, 1);
        mouse(150, 120, -1);
        mouse(150, 120, 0);
        pump(*d);
        SDL_SetModState(SDL_KMOD_NONE);
        CHECK(log.touches.size() == 3 && log.touches[1].size() == 2, "two fingers: %zu calls", log.touches.size());
        if (log.touches.size() == 3 && log.touches[1].size() == 2) {
            const TouchPoint a = log.touches[1][0], b = log.touches[1][1];
            const int wx = pan ? a.x + 80 : 319 - a.x, wy = pan ? a.y : 479 - a.y;
            CHECK(a.id == 0 && b.id == 1 && b.x == wx && b.y == wy, "%s: %d,%d and %d,%d", pan ? "pan" : "pinch", a.x, a.y, b.x, b.y);
        }
    }
    for (const int notches : {2, -2, 12}) {   // the last is more than one pinch has room for
        log.clear();
        SDL_Event e{};
        e.type = SDL_EVENT_MOUSE_WHEEL;
        e.wheel.which = 1, e.wheel.y = (float)notches;
        e.wheel.mouse_x = 200, e.wheel.mouse_y = 200;
        SDL_PushEvent(&e);
        for (const uint64_t end = SDL_GetTicks() + 1500; SDL_GetTicks() < end;) host::sdl_pump(*d, 5);
        int began = 0, ended = 0, widest = 0;
        double scale = 1, from = 0, last = 0;
        bool two = true;
        for (const auto& call : log.touches) {
            if (call.size() != 2 || call[0].id == call[1].id) { two = false; break; }
            const double gap = std::hypot(call[1].x - call[0].x, call[1].y - call[0].y);
            if (call[0].phase == TouchPhase::Began) began++, from = gap;
            else if (call[0].phase == TouchPhase::Ended) ended++, scale *= last / from;
            else widest = std::max(widest, (int)std::abs(gap - last));
            last = gap;
        }
        CHECK(two && began == ended && (notches == 12 ? began > 1 : began == 1), "wheel %d: %d began, %d ended", notches, began, ended);
        CHECK(std::abs(std::log(scale) - notches * 0.18) < 0.15, "wheel %d scaled by %f", notches, scale);
        CHECK(widest > 0 && widest < 80, "wheel %d: a step of %d", notches, widest);
    }
    log.clear();
    finger(SDL_EVENT_FINGER_DOWN, 100, 0.5f, 0.5f);
    finger(SDL_EVENT_FINGER_DOWN, 200, 0.25f, 0.25f);
    finger(SDL_EVENT_FINGER_DOWN, 300, 0.01f, 0.5f);   // in the bar
    finger(SDL_EVENT_FINGER_MOTION, 100, 0.6f, 0.5f);
    finger(SDL_EVENT_FINGER_MOTION, 200, 0.3f, 0.25f);
    finger(SDL_EVENT_FINGER_UP, 100, 0.6f, 0.5f);
    finger(SDL_EVENT_FINGER_CANCELED, 200, 0.3f, 0.25f);
    pump(*d);
    CHECK(log.touches.size() == 3, "%zu calls", log.touches.size());
    if (log.touches.size() == 3) {
        for (const auto& call : log.touches) CHECK(call.size() == 2 && call[0].id == 2 && call[1].id == 3, "batch of %zu", call.size());
        CHECK(log.touches[0][0].x == 160 && log.touches[0][0].y == 240, "%d,%d", log.touches[0][0].x, log.touches[0][0].y);
        CHECK(log.touches[1][0].x == 200 && log.touches[1][1].x == 80, "%d %d", log.touches[1][0].x, log.touches[1][1].x);
        CHECK(log.touches[2][1].phase == TouchPhase::Ended, "cancel");
    }
    log.clear();
    for (SDL_Keycode k : {SDLK_H, SDLK_P, SDLK_EQUALS, SDLK_MINUS}) {
        key(k, true);
        key(k, true, true);   // repeat
        key(k, false);
    }
    key(SDLK_A, true);
    key(SDLK_H, true, false, SDL_KMOD_LCTRL);
    key(SDLK_H, false);
    pump(*d);
    const Button order[] = {Button::Home, Button::Power, Button::VolumeUp, Button::VolumeDown};
    CHECK(log.buttons.size() == 8, "%zu button calls", log.buttons.size());
    for (size_t i = 0; i < 8 && i < log.buttons.size(); i++)
        CHECK(log.buttons[i].first == order[i / 2] && log.buttons[i].second == !(i & 1), "button call %zu", i);
    log.clear();
    key(SDLK_H, true);
    mouse(140, 100, 1);
    finger(SDL_EVENT_FINGER_DOWN, 100, 0.5f, 0.5f);
    event(SDL_EVENT_WINDOW_FOCUS_LOST);
    pump(*d);
    CHECK(log.buttons.size() == 2 && !log.buttons[1].second, "held button: %zu calls", log.buttons.size());
    CHECK(log.touches.size() == 3 && log.touches[2].size() == 2 && log.touches[2][1].phase == TouchPhase::Ended,
          "held touches: %zu calls", log.touches.size());

    // The ring/silent switch is a level, so focus loss leaves it alone.
    log.clear();
    key(SDLK_M, true), key(SDLK_M, false);
    event(SDL_EVENT_WINDOW_FOCUS_LOST);
    key(SDLK_M, true), key(SDLK_M, false);
    pump(*d);
    CHECK(log.buttons.size() == 2 && log.buttons[0].first == Button::Ringer && !log.buttons[0].second &&
              log.buttons[1].second, "ringer: %zu calls", log.buttons.size());

    // Turned: the window swaps its sides, the picture turns, touches follow, gravity is reported.
    for (const int turn : {1, -1}) {
        const char* name = turn > 0 ? "turned left" : "turned right";
        int before_w = 0, before_h = 0, now_w = 0, now_h = 0;
        SDL_GetWindowSize(host::sdl_window(*d), &before_w, &before_h);
        log.motion.clear();
        key(turn > 0 ? SDLK_LEFT : SDLK_RIGHT, true, false, SDL_KMOD_LCTRL);
        pump(*d);
        SDL_GetWindowSize(host::sdl_window(*d), &now_w, &now_h);
        // As wide as it was high, in the turned picture's shape.
        CHECK(now_w == before_h && now_w * 320 == now_h * 480, "%s: window %dx%d after %dx%d", name, now_w, now_h, before_w, before_h);
        d->present(f1.data(), 333);
        set_size(*d, 480, 400);   // the turned picture is 480x320: bars above and below
        compare(*d, 320, 480, 5, name, turn);
        for (const uint64_t until = SDL_GetTicks() + 500; SDL_GetTicks() < until;) host::sdl_pump(*d, 20);   // it turns in 0.3 s
        CHECK(!log.motion.empty() && log.motion.back().ax == -turn && log.motion.back().ay == 0, "%s: gravity", name);
        // A press where the picture's (10, 20) now lies.
        const double u = turn > 0 ? 20.5 : 480 - 20.5, v = turn > 0 ? 320 - 10.5 : 10.5;
        log.clear();
        mouse((float)u, (float)(40 + v), 1);
        mouse((float)u, (float)(40 + v), 0);
        pump(*d);
        CHECK(log.touches.size() == 2 && log.touches[0].at(0).x == 10 && log.touches[0].at(0).y == 20, "%s: %d,%d", name,
              log.touches.empty() ? -1 : log.touches[0].at(0).x, log.touches.empty() ? -1 : log.touches[0].at(0).y);
        key(turn > 0 ? SDLK_RIGHT : SDLK_LEFT, true, false, SDL_KMOD_LCTRL);
        pump(*d);
        set_size(*d, 400, 480);
        compare(*d, 320, 480, 5, "upright again");
        log.motion.clear();
        for (const uint64_t until = SDL_GetTicks() + 2300; SDL_GetTicks() < until;) host::sdl_pump(*d, 20);
        CHECK(!log.motion.empty() && log.motion.back().ay == -1, "%s: upright gravity", name);
        const size_t sent = log.motion.size();
        for (const uint64_t until = SDL_GetTicks() + 200; SDL_GetTicks() < until;) host::sdl_pump(*d, 20);
        CHECK(log.motion.size() == sent, "%s: gravity still sent when upright", name);
    }

    // Minimised: frames are taken but not drawn until the window is back.
    event(SDL_EVENT_WINDOW_MINIMIZED);
    pump(*d);
    const uint64_t shown = d->framesShown();
    d->present(f1.data(), 333);
    pump(*d);
    CHECK(d->framesShown() == shown, "drawn while minimised");
    event(SDL_EVENT_WINDOW_RESTORED);
    pump(*d);
    CHECK(d->framesShown() == shown + 1, "not drawn after restore");

    // More events at once than one turn of the loop takes: none may be lost.
    log.clear();
    mouse(140, 100, 1);
    for (int i = 0; i < 300; i++) mouse(140 + i % 7, 100, -1);
    mouse(150, 110, 0);
    pump(*d);
    CHECK(log.touches.size() == 302 && log.touches.back().at(0).phase == TouchPhase::Ended, "flood: %zu of 302 calls",
          log.touches.size());

    // A renderer that cannot be made again at once: retried with no new frame, without spinning.
    SDL_SetHintWithPriority(SDL_HINT_RENDER_DRIVER, "no such driver", SDL_HINT_OVERRIDE);
    event(SDL_EVENT_RENDER_DEVICE_LOST);
    pump(*d);
    CHECK(!SDL_GetRenderer(host::sdl_window(*d)), "a renderer from a driver that does not exist");
    SDL_SetHintWithPriority(SDL_HINT_RENDER_DRIVER, "software", SDL_HINT_OVERRIDE);
    int turns = 0;
    for (const uint64_t until = SDL_GetTicks() + 1200; SDL_GetTicks() < until; turns++) host::sdl_pump(*d, 50);
    CHECK(SDL_GetRenderer(host::sdl_window(*d)) != nullptr, "not retried");
    CHECK(turns < 100, "%d turns in 1.2 s", turns);
    compare(*d, 320, 480, 5, "after a failed redraw");

    // Loss: the renderer, then the whole window behind the display's back.
    event(SDL_EVENT_RENDER_DEVICE_LOST);
    pump(*d);
    compare(*d, 320, 480, 5, "after renderer loss");
    event(SDL_EVENT_RENDER_DEVICE_RESET);
    pump(*d);
    compare(*d, 320, 480, 5, "after texture loss");
    const SDL_WindowID before = SDL_GetWindowID(host::sdl_window(*d));
    SDL_DestroyWindow(host::sdl_window(*d));
    pump(*d);
    CHECK(host::sdl_window(*d) && SDL_GetWindowID(host::sdl_window(*d)) != before, "window not re-created");
    set_size(*d, 400, 480);
    compare(*d, 320, 480, 5, "after window loss");
    if (dir) CHECK(d->savePNG(std::string(dir) + "/sdl_demo.png"), "savePNG");

    // Closing first asks the host to shut down and keeps the window; again stops at once.
    int asked = 0;
    host::sdl_set_close_request(*d, [&asked] { return ++asked, true; });
    event(SDL_EVENT_WINDOW_CLOSE_REQUESTED);
    event(SDL_EVENT_WINDOW_CLOSE_REQUESTED);   // the same click twice over
    pump(*d);
    CHECK(asked == 1 && log.closed == 0 && host::sdl_pump(*d, 0), "asked %d, closed %d", asked, log.closed);
    SDL_Delay(1100);
    event(SDL_EVENT_WINDOW_CLOSE_REQUESTED);
    event(SDL_EVENT_QUIT);
    pump(*d);
    CHECK(asked == 1 && log.closed == 1 && !host::sdl_pump(*d, 0), "asked %d, closed %d times", asked, log.closed);
    d.reset();

    // Frames and quit() from another thread while run() has the loop.
    d = host::Display::create(320, 480, "sdl_demo", {}, false);
    CHECK(d != nullptr, "second window: %s", SDL_GetError());
    if (!d) return;
    std::thread guest([&] {
        for (int i = 0; i < 120; i++) {
            const auto f = picture(320, 480, 320, i);
            d->present(f.data(), 320);
            SDL_Delay(4);
        }
        SDL_Delay(50);
        d->quit();
    });
    const uint64_t t0 = SDL_GetTicks();
    d->run();
    guest.join();
    CHECK(d->framesPresented() == 120 && d->framesShown() > 0, "presented %llu shown %llu",
          (unsigned long long)d->framesPresented(), (unsigned long long)d->framesShown());
    printf("  run(): %llu frames from another thread, %llu shown, returned after %llu ms\n",
           (unsigned long long)d->framesPresented(), (unsigned long long)d->framesShown(),
           (unsigned long long)(SDL_GetTicks() - t0));
    d.reset();
    d = host::Display::create(320, 480, "sdl_demo", {}, false);
    if (d) d->quit(), d->run();   // quit() before run(): returns at once
    CHECK(d != nullptr, "third window");
}

// The button bar, and turning by itself for the app in front.
void check_bar(const char* dir) {
    setenv("PURPLISH_PANEL", "1", 1);
    Log log;
    auto d = host::Display::create(320, 480, "sdl_demo", log.callbacks(), false);
    unsetenv("PURPLISH_PANEL");
    CHECK(d != nullptr, "window with a bar: %s", SDL_GetError());
    if (!d) return;
    const auto f = picture(320, 480, 320, 5);
    d->present(f.data(), 320);
    pump(*d);
    int w = 0, h = 0;
    auto press = [&](host::Panel::Item i, int down) {
        SDL_GetWindowSize(host::sdl_window(*d), &w, &h);
        host::Panel p;
        p.layout(w, h, host::Panel::kHeight);
        const SDL_FRect& r = p.rect(i);
        mouse(r.x + r.w / 2, r.y + r.h / 2, down);
        pump(*d);
    };
    auto wide = [&] { return SDL_GetWindowSize(host::sdl_window(*d), &w, &h), w == 480 && h == 320 + host::Panel::kHeight; };
    auto tall = [&] { return SDL_GetWindowSize(host::sdl_window(*d), &w, &h), w == 320 && h == 480 + host::Panel::kHeight; };
    CHECK(tall(), "%dx%d", w, h);
    press(host::Panel::Home, 1);
    CHECK(log.buttons.size() == 1 && log.buttons[0] == std::make_pair(Button::Home, true), "home down");
    press(host::Panel::Home, 0);
    CHECK(log.buttons.size() == 2 && !log.buttons[1].second && log.touches.empty(), "home up, no touch");
    press(host::Panel::Left, 1), press(host::Panel::Left, 0);
    CHECK(wide(), "turned by its button: %dx%d", w, h);
    mouse(20.5f, 320 - 10.5f, 1), mouse(20.5f, 320 - 10.5f, 0);
    pump(*d);
    CHECK(log.touches.size() == 2 && log.touches[0].at(0).x == 10 && log.touches[0].at(0).y == 20, "touch above the bar");
    if (dir) {
        std::vector<uint32_t> px;
        host::sdl_readback(*d, px, w, h);
        d->resize(w, h);
        d->present(px.data(), w);
        d->savePNG(std::string(dir) + "/sdl_bar.png");
        d->resize(320, 480);
    }
    press(host::Panel::Right, 1), press(host::Panel::Right, 0);
    press(host::Panel::Right, 1), press(host::Panel::Right, 0);
    press(host::Panel::Right, 1), press(host::Panel::Right, 0);   // upside down
    log.clear();
    mouse(20.5f, 40.5f, 1), mouse(20.5f, 40.5f, 0);
    pump(*d);
    CHECK(tall() && log.touches.size() == 2 && log.touches[0].at(0).x == 299 && log.touches[0].at(0).y == 439, "upside down");
    press(host::Panel::Left, 1), press(host::Panel::Left, 0);
    press(host::Panel::Left, 1), press(host::Panel::Left, 0);

    const host::AppTurns game{host::AppTurns::TopLeft | host::AppTurns::TopRight, 1};
    d->appInFront(game);
    pump(*d);
    CHECK(wide(), "a landscape app");
    press(host::Panel::Right, 1), press(host::Panel::Right, 0);
    d->appInFront(game);
    pump(*d);
    CHECK(tall(), "a turn by hand stays");
    d->appInFront(host::AppTurns{});
    pump(*d);
    CHECK(tall(), "an app that does not say");
    d->appInFront(game);
    pump(*d);
    d->appInFront(host::home_screen_turns());
    pump(*d);
    CHECK(tall(), "the home screen");
    press(host::Panel::Auto, 1), press(host::Panel::Auto, 0);
    d->appInFront(game);
    pump(*d);
    CHECK(tall(), "switched off");

    // A guest that follows the sensors gets them at its rate, also from a device at rest.
    for (const uint64_t until = SDL_GetTicks() + 2400; SDL_GetTicks() < until;) host::sdl_pump(*d, 20);
    log.motion.clear();
    d->motionWanted(1, 16667);
    for (const uint64_t until = SDL_GetTicks() + 1000; SDL_GetTicks() < until;) host::sdl_pump(*d, 200);
    CHECK(log.motion.size() > 45 && log.motion.size() < 65 && log.motion.back().hasGyro, "%zu readings in 1 s", log.motion.size());
}

// --- sound -------------------------------------------------------------------------------------------------------

struct Pull {
    uint64_t frame, time, now;
    uint32_t n;
    bool resync;
};

// The ring position host_out takes from a due time.
int64_t position(uint64_t time, uint64_t t0) {
    return (int64_t)((double)(time - t0) / ((double)plat::ns_to_ticks(1000000000) / kRate)) - kDelay;
}

struct Stats {
    int resyncs = 0, back = 0, gaps = 0;
    double worst_step = 0;   // ring position: how far a buffer starts from where the last one ended, in frames
};
Stats examine(const std::vector<Pull>& p) {
    Stats s;
    for (size_t i = 0; i < p.size(); i++) {
        s.resyncs += p[i].resync;
        if (!i) continue;
        s.back += p[i].time < p[i - 1].time;
        s.gaps += p[i].frame != p[i - 1].frame + p[i - 1].n;
        const int64_t step = position(p[i].time, p[0].time) - position(p[i - 1].time, p[0].time);
        if (!p[i].resync) s.worst_step = std::max(s.worst_step, std::abs((double)(step - (int64_t)p[i - 1].n)));
    }
    return s;
}

// The smoother with made-up times: a device of `frames` per call, `ppm` off, callbacks up to `jitter_ms` late,
// and one stall of `stall_ms` half way. Returns the worst error over the last tenth, in ms.
double simulate(const char* what, double ppm, double jitter_ms, double stall_ms, double seconds, int want_resyncs,
                int max_step = 512 / 64 + 2) {
    audio::out::Clock clock(kRate);
    const uint32_t frames = 512;
    const double period = 1e9 * frames / kRate / (1 + ppm * 1e-6);
    const int calls = (int)(seconds * 1e9 / period);
    std::vector<Pull> p;
    double now = 1e12, worst = 0;
    uint32_t seed = 1;
    for (int i = 0; i < calls; i++, now += period) {
        if (i == calls / 2) now += stall_ms * 1e6;
        seed = seed * 1103515245 + 12345;
        const double seen = now + (seed >> 16 & 1023) / 1023.0 * jitter_ms * 1e6;
        const auto t = clock.next((uint64_t)seen, 11000000, frames);
        p.push_back({t.frame, t.time, (uint64_t)seen, frames, t.resync});
        const double ideal = now + jitter_ms * 0.5e6 + 11000000;
        if (i > calls * 9 / 10) worst = std::max(worst, std::abs((double)plat::ticks_to_ns(t.time) - ideal) / 1e6);
    }
    const Stats s = examine(p);
    CHECK(s.back == 0 && s.gaps == 0, "%s: %d back, %d gaps", what, s.back, s.gaps);
    CHECK(s.resyncs == want_resyncs, "%s: %d resyncs", what, s.resyncs);
    CHECK(s.worst_step <= max_step, "%s: a step of %.0f frames", what, s.worst_step);
    printf("  clock %-34s %6d calls, worst step %2.0f frames, resyncs %d, final error %.2f ms\n", what, calls,
           s.worst_step, s.resyncs, worst);
    return worst;
}

void check_clock() {
    CHECK(simulate("exact", 0, 0, 0, 60, 1) < 0.1, "error");
    CHECK(simulate("+300 ppm, 8 ms jitter", 300, 8, 0, 120, 1) < 7, "error");
    CHECK(simulate("-300 ppm, 8 ms jitter", -300, 8, 0, 120, 1) < 7, "error");
    CHECK(simulate("underrun 500 ms", 0, 4, 500, 40, 2) < 6, "error");
    CHECK(simulate("stall 60 ms (below the jump)", 0, 4, 60, 40, 1) < 6, "error");
    CHECK(simulate("device 5 % fast (half speed)", 50000, 0, 0, 60, 1, 512 / 2 + 2) < 140, "error");
    audio::out::Clock c(kRate);
    const auto a = c.next(5000000000, 11000000, 512);
    c.reset();
    const auto b = c.next(5000000001, 11000000, 512);   // restart at once: not back
    CHECK(b.resync && b.frame == 512 && b.time > a.time, "after reset");
}

struct Recorder {
    std::mutex mu;
    std::vector<Pull> pulls;
    std::atomic<int> stall_ms{0};
    uint64_t phase = 0;
    // The dummy driver paces itself by sleeping, which oversleeps by milliseconds in a VM: with its own delay
    // off, render() holds it to absolute deadlines instead. A stall or a pause moves the deadlines on, as a
    // device that played silence meanwhile.
    bool paced = false;
    uint64_t base_ns = 0, paced_frames = 0;
    void pace(uint32_t n) {
        const uint64_t now = plat::monotonic_ns();
        uint64_t due = base_ns + paced_frames * 1000000000ull / kRate;
        if (!base_ns || now > due + 100000000) base_ns = due = now, paced_frames = 0;
        if (due > now) SDL_DelayNS(due - now);
        paced_frames += n;
    }
    static void render(void* self, int16_t* out, uint32_t n, const audio::out::Timing& t) {
        auto* r = static_cast<Recorder*>(self);
        const uint64_t now = plat::ticks();
        for (uint32_t i = 0; i < n; i++, r->phase++)
            out[2 * i] = out[2 * i + 1] = (int16_t)(8000 * std::sin(2 * M_PI * 441.0 * r->phase / kRate));
        if (const int ms = r->stall_ms.exchange(0)) SDL_Delay(ms);
        if (r->paced) r->pace(n);
        std::lock_guard<std::mutex> g(r->mu);
        r->pulls.push_back({t.frame, t.time, now, n, t.resync});
    }
    std::vector<Pull> take() {
        std::lock_guard<std::mutex> g(mu);
        return pulls;
    }
};

void check_sound(const char* dir) {
    SDL_SetHintWithPriority(SDL_HINT_AUDIO_DUMMY_TIMESCALE, "0", SDL_HINT_OVERRIDE);
    Recorder r;
    r.paced = true;
    auto dev = audio::out::open(kRate, &Recorder::render, &r);
    CHECK(dev != nullptr, "open: %s", SDL_GetError());
    if (!dev) return;
    printf("audio driver %s\n", SDL_GetCurrentAudioDriver());
    SDL_Delay(50);
    CHECK(r.take().empty(), "rendering before start()");
    CHECK(dev->start() && dev->start(), "start");
    SDL_Delay(2000);
    auto p = r.take();
    CHECK(p.size() > 100, "%zu calls", p.size());
    if (p.size() < 100) return;
    auto rate_of = [](const std::vector<Pull>& v, size_t from, uint64_t Pull::* clock) {
        return (double)(v.back().frame - v[from].frame) / (plat::ticks_to_ns(v.back().*clock - v[from].*clock) / 1e9);
    };
    Stats s = examine(p);
    const size_t half = p.size() / 2;
    CHECK(s.back == 0 && s.gaps == 0 && s.resyncs == 1, "%d back, %d gaps, %d resyncs", s.back, s.gaps, s.resyncs);
    CHECK(std::abs(rate_of(p, half, &Pull::time) / kRate - 1) < 0.02, "rate by due time %.0f", rate_of(p, half, &Pull::time));
    CHECK(s.worst_step <= audio::out::kChunkFrames / 64 + 2, "step %.0f", s.worst_step);
    printf("  %zu calls of %u frames; %.0f Hz by due time, %.0f Hz by wall clock, worst step %.0f frames, lead %.1f ms\n",
           p.size(), p.back().n, rate_of(p, half, &Pull::time), rate_of(p, half, &Pull::now), s.worst_step,
           ((double)plat::ticks_to_ns(p.back().time) - (double)plat::ticks_to_ns(p.back().now)) / 1e6);

    // Underrun: the device thread is held for 400 ms.
    const size_t n0 = p.size();
    r.stall_ms = 400;
    SDL_Delay(1400);
    p = r.take();
    s = examine(p);
    double jump = 0;
    for (size_t i = n0; i < p.size(); i++)
        if (p[i].resync) jump = plat::ticks_to_ns(p[i].time - p[i - 1].time) / 1e6;
    const double lead = ((double)plat::ticks_to_ns(p.back().time) - (double)plat::ticks_to_ns(p.back().now)) / 1e6;
    CHECK(s.back == 0 && s.gaps == 0 && s.resyncs == 2, "%d back, %d gaps, %d resyncs", s.back, s.gaps, s.resyncs);
    CHECK(jump > 300 && std::abs(lead) < 40, "jump %.0f ms, lead %.1f ms", jump, lead);
    printf("  underrun: due time jumped %.0f ms forward, lead afterwards %.1f ms, never back\n", jump, lead);

    dev->stop();
    const size_t stopped = r.take().size();
    SDL_Delay(300);
    CHECK(r.take().size() == stopped, "rendering after stop()");
    CHECK(dev->start(), "restart");
    SDL_Delay(300);
    p = r.take();
    s = examine(p);
    CHECK(p.size() > stopped && p[stopped].resync && s.back == 0 && s.gaps == 0 && s.resyncs == 3,
          "%d back, %d gaps, %d resyncs", s.back, s.gaps, s.resyncs);
    printf("  stop 300 ms and start: %zu more calls, frame count continuous, due time never back\n", p.size() - stopped);
    dev.reset();

    if (!dir) return;
    // What reaches the device: the disk driver writes it to a file.
    const std::string path = std::string(dir) + "/tone.raw";
    for (auto [name, value] : {std::pair<const char*, const char*>{SDL_HINT_AUDIO_DRIVER, "disk"},
                               {SDL_HINT_AUDIO_DISK_OUTPUT_FILE, path.c_str()}, {SDL_HINT_AUDIO_FORMAT, "s16le"},
                               {SDL_HINT_AUDIO_FREQUENCY, "44100"}, {SDL_HINT_AUDIO_CHANNELS, "2"}})
        SDL_SetHintWithPriority(name, value, SDL_HINT_OVERRIDE);
    Recorder r2;
    dev = audio::out::open(kRate, &Recorder::render, &r2);
    CHECK(dev && dev->start(), "disk driver: %s", SDL_GetError());
    if (!dev) return;
    SDL_Delay(1000);
    dev.reset();
    std::vector<int16_t> pcm;
    if (FILE* f = fopen(path.c_str(), "rb")) {
        int16_t buf[4096];
        for (size_t n; (n = fread(buf, 2, 4096, f)) > 0;) pcm.insert(pcm.end(), buf, buf + n);
        fclose(f);
    }
    size_t first = 0, last = 0;
    for (size_t i = 0; i < pcm.size() / 2; i++)
        if (pcm[2 * i]) {
            if (!first) first = i;
            last = i;
        }
    int cycles = 0, peak = 0;
    for (size_t i = first + 1; i <= last; i++) {
        cycles += pcm[2 * (i - 1)] < 0 && pcm[2 * i] >= 0;
        peak = std::max(peak, std::abs((int)pcm[2 * i]));
    }
    const double secs = (double)(last - first) / kRate, hz = secs > 0 ? cycles / secs : 0;
    CHECK(secs > 0.4 && std::abs(hz - 441) < 2 && peak > 7900 && peak <= 8000, "%.2f s of %.1f Hz, peak %d", secs, hz, peak);
    printf("  disk driver wrote %.2f s of %.1f Hz at peak %d\n", secs, hz, peak);
}

// No device at first, one later (the disk driver with a folder that is not there yet): host_out tries again at the
// next sound, and that try must work.
void check_late_device() {
    const std::string dir = "/tmp/sdl_demo-late-" + std::to_string((long long)plat::monotonic_ns());
    const std::string path = dir + "/out.raw";
    SDL_SetHintWithPriority(SDL_HINT_AUDIO_DRIVER, "disk", SDL_HINT_OVERRIDE);
    SDL_SetHintWithPriority(SDL_HINT_AUDIO_DISK_OUTPUT_FILE, path.c_str(), SDL_HINT_OVERRIDE);
    auto silence = [](void*, int16_t* out, uint32_t n, const audio::out::Timing&) { memset(out, 0, n * 4); };
    CHECK(!audio::out::open(kRate, silence, nullptr), "opened without a folder");
    CHECK(!audio::out::open(kRate, silence, nullptr), "opened without a folder, again");
    CHECK(mkdir(dir.c_str(), 0700) == 0, "mkdir %s", dir.c_str());
    auto dev = audio::out::open(kRate, silence, nullptr);
    CHECK(dev && dev->start(), "not opened once it could be: %s", SDL_GetError());
    SDL_Delay(100);
    dev.reset();
    remove(path.c_str()), rmdir(dir.c_str());
}

int selfcheck(const char* dir) {
    // Never a real window or real sound here.
    SDL_SetHintWithPriority(SDL_HINT_VIDEO_DRIVER, "offscreen", SDL_HINT_OVERRIDE);
    SDL_SetHintWithPriority(SDL_HINT_RENDER_DRIVER, "software", SDL_HINT_OVERRIDE);
    SDL_SetHintWithPriority(SDL_HINT_AUDIO_DRIVER, "dummy", SDL_HINT_OVERRIDE);
    SDL_SetHintWithPriority(SDL_HINT_AUDIO_DEVICE_SAMPLE_FRAMES, "441", SDL_HINT_OVERRIDE);
    check_letterbox();
    check_window(dir);
    check_bar(dir);
    check_clock();
    check_sound(dir);
    check_late_device();
    SDL_Quit();
    printf("%s: %d checks, %d failed\n", g_failed ? "FAIL" : "PASS", g_checks, g_failed);
    return g_failed ? 1 : 0;
}

int demo() {
    host::DisplayCallbacks cb;
    cb.touches = [](const std::vector<TouchPoint>& pts) {
        for (const auto& p : pts) printf("touch %llu %s %d,%d\n", (unsigned long long)p.id, kPhase[(int)p.phase], p.x, p.y);
    };
    cb.button = [](Button b, bool down) { printf("button %d %s\n", (int)b, down ? "down" : "up"); };
    auto d = host::Display::create(640, 960, "sdl_demo", cb, false);
    if (!d) return 1;
    auto tone = [](void*, int16_t* out, uint32_t n, const audio::out::Timing& t) {
        for (uint32_t i = 0; i < n; i++) {
            const uint64_t f = t.frame + i;   // a 100 ms beep every second
            const double v = f % kRate < kRate / 10 ? 6000 * std::sin(2 * M_PI * 440.0 * f / kRate) : 0;
            out[2 * i] = out[2 * i + 1] = (int16_t)v;
        }
    };
    auto dev = audio::out::open(kRate, tone, nullptr);
    if (dev) dev->start();
    std::atomic<bool> stop{false};
    std::thread guest([&] {
        for (int t = 0; !stop; t += 4) {
            const auto f = picture(640, 960, 640, t);
            d->present(f.data(), 640);
            SDL_Delay(16);
        }
    });
    d->run();
    stop = true;
    guest.join();
    printf("presented %llu, shown %llu\n", (unsigned long long)d->framesPresented(), (unsigned long long)d->framesShown());
    return 0;
}

}  // namespace

int main(int argc, char** argv) {
    setvbuf(stdout, nullptr, _IOLBF, 0);
    if (argc > 1 && !strcmp(argv[1], "--selfcheck")) return selfcheck(argc > 2 ? argv[2] : nullptr);
    if (argc > 1 && !strcmp(argv[1], "--nodisplay")) {
        auto d = host::Display::create(640, 960, "sdl_demo", {}, false);
        printf("%s\n", d ? "FAIL: got a window" : "PASS: no display, create() returned nullptr");
        return d ? 1 : 0;
    }
    return demo();
}
#else
int main() {
    puts("sdl_demo: built without PURPLISH_SDL (Linux only)");
    return 0;
}
#endif
