// The parts of the app's screen and input with no Android in them, so plat/tests/screen_test.cpp can check them:
// the vsync pacer, a touch from the app, and purplish_app_status's JSON.
#pragma once
#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>

#include "host/display.h"
#include "plat/android/app.h"

namespace purplish_app {

// Turns the screen's refresh callbacks (60, 90, 120 Hz) into the guest's ticks at `hz`. A screen that runs at about
// the guest's rate (59.9, 60.5 Hz) is followed tick for tick: skipping one of its refreshes would drop a frame.
class Pacer {
public:
    // t: this callback's frame time, ns. True: the guest gets a tick now.
    bool tick(int64_t t, double hz) {
        const int64_t period = (int64_t)(1e9 / hz);
        // the screen's period, from the last two callbacks (a late one reads as longer: then every callback ticks)
        const int64_t host = prev_ && t > prev_ && t - prev_ < period ? t - prev_ : period;
        prev_ = t;
        if (host > period * 95 / 100 || !next_ || t - next_ > period || next_ - t > 2 * period) {
            next_ = t + period;   // follow the screen; also the first callback, and after a pause
            return true;
        }
        if (t < next_ - host / 2) return false;
        next_ += period;
        return true;
    }

private:
    int64_t next_ = 0, prev_ = 0;
};

// The app's finger as the guest's: 0 began, 1 moved, 2 (and anything else) ended; clamped to the screen.
inline host::TouchPoint touch_point(const PurplishTouch& t, int width, int height) {
    return {t.id, t.phase == 0 ? host::TouchPhase::Began : t.phase == 1 ? host::TouchPhase::Moved : host::TouchPhase::Ended,
            std::clamp((int)t.x, 0, std::max(width - 1, 0)), std::clamp((int)t.y, 0, std::max(height - 1, 0))};
}

struct Status {
    const char* phase = "starting";   // starting, booting, running, ended
    int width = 0, height = 0;
    bool lit = false;                 // a frame with something on it has been presented
    uint64_t frames = 0;              // guest frames presented to the display
    uint64_t presented = 0;           // pictures put in the app's window
    uint32_t wanted = 0;
    std::string error;
    uint64_t gl = 0;                  // guest GL frames presented (Show FPS)
    uint64_t memory = 0, jit_used = 0, jit_size = 0;   // bytes, while the app watches them (Performance Monitor)
};

// The whole object and its NUL, or nothing: returns the length, or the size needed if n is too small.
inline size_t status_json(const Status& s, char* buf, size_t n) {
    std::string e;
    for (unsigned char c : s.error) {
        if (c == '"' || c == '\\') e += '\\', e += (char)c;
        else if (c < 0x20) {
            char u[8];
            snprintf(u, sizeof u, "\\u%04x", c);
            e += u;
        } else e += (char)c;
    }
    char head[320];
    snprintf(head, sizeof head,
             "{\"phase\":\"%s\",\"width\":%d,\"height\":%d,\"lit\":%s,\"frames\":%llu,\"presented\":%llu,"
             "\"wanted\":%u,\"gl\":%llu,\"memory\":%llu,\"jitUsed\":%llu,\"jitSize\":%llu,\"error\":\"",
             s.phase, s.width, s.height, s.lit ? "true" : "false", (unsigned long long)s.frames,
             (unsigned long long)s.presented, s.wanted, (unsigned long long)s.gl, (unsigned long long)s.memory,
             (unsigned long long)s.jit_used, (unsigned long long)s.jit_size);
    const std::string all = head + e + "\"}";
    if (all.size() < n) {
        std::memcpy(buf, all.c_str(), all.size() + 1);
        return all.size();
    }
    if (buf && n) buf[0] = 0;
    return all.size() + 1;
}

}  // namespace purplish_app
