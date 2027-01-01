// How the window holds the device: host/app_turns.h (auto-rotate) and host/motion_pose.h (simulated sensors).
#include <cstdio>

#include "host/app_turns.h"
#include "host/motion_pose.h"

static int fails = 0;
#define CHECK(c, ...) do { if (!(c)) { fails++; printf("FAIL %s:%d %s: ", __FILE__, __LINE__, #c); printf(__VA_ARGS__); printf("\n"); } } while (0)

static std::optional<int> turn(const char* keys) {
    const std::string x = std::string("<?xml version=\"1.0\"?><plist version=\"1.0\"><dict>") + keys + "</dict></plist>";
    plat::plist::Value v;
    CHECK(plat::plist::parse(x.data(), x.size(), &v), "%s", keys);
    return host::turn_for(host::turns_of(v));
}
static bool near(double a, double b) { return std::abs(a - b) < 0.02; }

int main() {
#define UI "UIInterfaceOrientation"
#define S(x) "<string>" x "</string>"
#define SUPPORTED(x) "<key>UISupportedInterfaceOrientations</key>" x
#define START(x) "<key>" UI "</key>" x
    CHECK(turn(SUPPORTED("<array>" S(UI "LandscapeRight") S(UI "LandscapeLeft") "</array>")) == 1, "landscape");
    CHECK(turn(SUPPORTED("<array>" S(UI "LandscapeLeft") S(UI "LandscapeRight") "</array>")) == -1, "the first one counts");
    CHECK(turn(SUPPORTED("<array>" S(UI "LandscapeLeft") S(UI "LandscapeRight") "</array>") START(S(UI "LandscapeRight"))) == 1, "start");
    CHECK(turn(SUPPORTED("<array>" S(UI "LandscapeRight") "</array>") START(S(UI "Portrait"))) == 1, "a start it cannot have");
    CHECK(turn(START(S("Landscape"))) == 1, "short name");
    CHECK(turn(START("<array>" S(UI "LandscapeLeft") "</array>")) == -1, "an array");
    CHECK(turn(SUPPORTED("<array>" S(UI "Portrait") S(UI "PortraitUpsideDown") "</array>")) == 0, "portrait");
    CHECK(!turn(SUPPORTED("<array>" S(UI "Portrait") S(UI "LandscapeLeft") "</array>")), "both");
    CHECK(!turn(START(S("Initial orientation"))), "junk");
    CHECK(!turn("") && host::turn_for(host::home_screen_turns()) == 0, "nothing said; home screen");
    CHECK(turn("<key>UISupportedInterfaceOrientations~iphone</key><array>" S(UI "Portrait") "</array>"
               SUPPORTED("<array>" S(UI "LandscapeLeft") "</array>")) == 0, "~iphone");

    const double deg = host::MotionPose::kPi / 180;
    for (const int by : {1, -1}) {
        host::MotionPose p;
        host::MotionSample m = p.sample(1000);
        CHECK(m.ax == 0 && m.ay == -1 && m.az == 0 && m.gz == 0 && p.resting(1000), "upright");
        p.turn(by, 1000);
        CHECK(!p.resting(1100), "turning");
        double sum = 0;
        for (uint64_t t = 1016; t <= 1400; t += 16) m = p.sample(t), sum += m.gz * 0.016;
        CHECK(near(sum, by * host::MotionPose::kPi / 2), "the gyroscope adds up to the turn: %f", sum);
        CHECK(m.ax == -by && m.ay == 0 && m.gz == 0 && p.resting(1400), "turned %d: %f %f", by, m.ax, m.ay);
        // Steering right in landscape: gravity moves along the device's long side, the same way on the screen.
        p.lean(30 * deg, 0);
        for (uint64_t t = 1416; t <= 2600; t += 16) m = p.sample(t);
        CHECK(near(m.ax, -by * std::cos(30 * deg)) && near(m.ay, -by * 0.5) && near(m.az, 0), "steer: %f %f %f", m.ax, m.ay, m.az);
        p.lean(0, 30 * deg);   // the far edge away: gravity goes into the back of the device
        for (uint64_t t = 2616; t <= 3800; t += 16) m = p.sample(t);
        CHECK(near(m.az, -0.5) && near(m.ax, -by * std::cos(30 * deg)), "lean away: %f %f", m.ax, m.az);
        p.lean(0, 0);
        for (uint64_t t = 3816; t <= 5000; t += 16) m = p.sample(t);
        CHECK(m.ax == -by && m.az == 0 && p.resting(5000), "sprung back");
    }
    host::MotionPose p;
    p.sample(1000);
    p.look(40 * deg, 0);
    double sum = 0;
    host::MotionSample m;
    for (uint64_t t = 1016; t <= 2000; t += 16) m = p.sample(t), sum += m.gy * 0.016;
    CHECK(near(sum, -40 * deg) && m.ay == -1, "looking right is a turn about the vertical, gravity stays: %f", sum);
    CHECK(p.resting(2000), "a heading is no lean");

    printf(fails ? "rotate_test: %d failed\n" : "rotate_test: ok\n", fails);
    return fails != 0;
}
