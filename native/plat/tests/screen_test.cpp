// plat/android/screen_logic.h: the vsync pacer on 30 to 144 Hz screens, the app's touches, the status JSON.
// Build: ninja screen_test. Anywhere: c++ -std=c++20 -I. plat/tests/screen_test.cpp
#include "plat/android/screen_logic.h"

#include <cstdio>
#include <vector>

static int fails, checks;
#define CHECK(cond, ...) do { checks++; if (!(cond)) { fails++; printf("FAIL " __VA_ARGS__); printf("\n"); } } while (0)

// `seconds` of a screen at `screen` Hz (callbacks up to `jitter` ns off): the ticks' rate, and the longest and
// shortest gap between two ticks, in ms.
struct Run { double rate, longest, shortest; };
static Run run(double screen, double guest, int64_t jitter = 0, double seconds = 20) {
    purplish_app::Pacer p;
    const int64_t t0 = 1000000000;
    int ticks = 0;
    int64_t last = 0, longest = 0, shortest = 1000000000;
    for (int i = 0; i < (int)(seconds * screen); i++) {
        const int64_t off = jitter ? (int64_t)((i * 7919) % 11 - 5) * jitter / 5 : 0;
        const int64_t t = t0 + (int64_t)(i * 1e9 / screen) + off;
        if (!p.tick(t, guest)) continue;
        if (last && t - last > longest) longest = t - last;
        if (last && t - last < shortest) shortest = t - last;
        last = t;
        ticks++;
    }
    return {ticks / seconds, longest / 1e6, shortest / 1e6};
}

int main() {
    // screen Hz, the guest's ticks a second, the longest and shortest gap allowed (ms)
    const struct { double screen, rate, longest, shortest; } want[] = {
        {60, 60, 17, 16}, {59.94, 59.94, 17, 16}, {60.5, 60.5, 17, 16}, {90, 60, 23, 11}, {120, 60, 17, 16},
        {144, 60, 21, 13}, {30, 30, 34, 33}};
    for (const auto& w : want) {
        const Run r = run(w.screen, 60);
        CHECK(r.rate > w.rate - 0.6 && r.rate < w.rate + 0.6, "%g Hz screen: %g ticks a second", w.screen, r.rate);
        CHECK(r.longest < w.longest + 0.5 && r.shortest > w.shortest - 0.5, "%g Hz screen: gaps %g..%g ms", w.screen,
              r.shortest, r.longest);
        const Run j = run(w.screen, 60, 300000);   // 0.3 ms of jitter
        CHECK(j.rate > w.rate - 0.8 && j.rate < w.rate + 0.8, "%g Hz screen with jitter: %g", w.screen, j.rate);
    }
    CHECK(run(120, 120).rate > 119.4, "120 Hz guest on a 120 Hz screen");
    {   // after a pause the next callback ticks, and no burst follows
        purplish_app::Pacer p;
        int n = 0;
        for (int i = 0; i < 12; i++) p.tick(1000000000 + i * 8333333ll, 60);
        for (int i = 0; i < 12; i++) n += p.tick(5000000000 + i * 8333333ll, 60);
        CHECK(n >= 6 && n <= 7, "after a pause: %d ticks in 12 callbacks at 120 Hz", n);
    }
    {
        const auto a = purplish_app::touch_point({7, 0, -3, 2000}, 640, 1136);
        CHECK(a.id == 7 && a.phase == host::TouchPhase::Began && a.x == 0 && a.y == 1135, "clamp: %d %d", a.x, a.y);
        CHECK(purplish_app::touch_point({1, 1, 5, 6}, 640, 1136).phase == host::TouchPhase::Moved, "moved");
        CHECK(purplish_app::touch_point({1, 2, 5, 6}, 640, 1136).phase == host::TouchPhase::Ended, "ended");
        const auto c = purplish_app::touch_point({1, 99, 5, 6}, 0, 0);
        CHECK(c.phase == host::TouchPhase::Ended && c.x == 0 && c.y == 0, "no screen, a phase of no meaning");
    }
    {
        purplish_app::Status s;
        s.phase = "running", s.width = 640, s.height = 1136, s.lit = true, s.frames = 123, s.presented = 120;
        s.wanted = 1, s.gl = 7, s.memory = 3000000000, s.jit_used = 5, s.jit_size = 6;
        const std::string want =
            "{\"phase\":\"running\",\"width\":640,\"height\":1136,\"lit\":true,\"frames\":123,\"presented\":120,"
            "\"wanted\":1,\"gl\":7,\"memory\":3000000000,\"jitUsed\":5,\"jitSize\":6,\"error\":\"\"}";
        char buf[400];
        CHECK(purplish_app::status_json(s, buf, sizeof buf) == want.size() && buf == want, "status: %s", buf);
        CHECK(purplish_app::status_json(s, buf, want.size() + 1) == want.size() && buf == want, "exact fit");
        CHECK(purplish_app::status_json(s, buf, want.size()) == want.size() + 1 && !buf[0], "one short: nothing");
        CHECK(purplish_app::status_json(s, nullptr, 0) == want.size() + 1, "size only");
        s.error = "a \"b\"\\\n";
        purplish_app::status_json(s, buf, sizeof buf);
        CHECK(std::string(buf).find("\"error\":\"a \\\"b\\\"\\\\\\u000a\"}") != std::string::npos, "escapes: %s", buf);
    }
    printf("screen_test: %d checks, %d failures\n", checks, fails);
    return fails ? 1 : 0;
}
