// T75: Android's sensor axes and camera pictures into the guest's (host/sensors_axes.h, media/camera_convert.h).
#include "host/sensors_axes.h"
#include "media/camera_convert.h"

#include <cmath>
#include <cstdio>
#include <vector>

static int failures;
#define CHECK(x) do { if (!(x)) { printf("FAIL %s:%d %s\n", __FILE__, __LINE__, #x); failures++; } } while (0)

static bool near3(const float* v, float x, float y, float z) {
    return std::fabs(v[0] - x) < 1e-3f && std::fabs(v[1] - y) < 1e-3f && std::fabs(v[2] - z) < 1e-3f;
}

static void axes() {
    using namespace sensors_android;
    const float g = kStandardGravity;
    float out[3];
    const float upright[3] = {0, g, 0}, flat[3] = {0, 0, g}, on_left_side[3] = {g, 0, 0};
    ios_accel(0, upright, out); CHECK(near3(out, 0, -1, 0));       // iOS: upright portrait
    ios_accel(0, flat, out); CHECK(near3(out, 0, 0, -1));          // face up on a table
    ios_accel(0, on_left_side, out); CHECK(near3(out, -1, 0, 0));  // turned left: gravity to the screen's left
    // A landscape-natural tablet held upright in portrait: Display.getRotation() is 1 when it was turned left
    // (counter-clockwise) from natural, so its natural right edge points up; 3 when turned right.
    const float turned_left[3] = {g, 0, 0}, turned_right[3] = {-g, 0, 0}, upside_down[3] = {0, -g, 0};
    ios_accel(1, turned_left, out); CHECK(near3(out, 0, -1, 0));
    ios_accel(3, turned_right, out); CHECK(near3(out, 0, -1, 0));
    ios_accel(2, upside_down, out); CHECK(near3(out, 0, -1, 0));
    const float w[3] = {1, 2, 3};
    ios_vector(0, w, out); CHECK(near3(out, 1, 2, 3));
    ios_vector(1, w, out); CHECK(near3(out, -2, 1, 3));
    ios_vector(2, w, out); CHECK(near3(out, -1, -2, 3));
    ios_vector(3, w, out); CHECK(near3(out, 2, -1, 3));
    CHECK(sample_period(0, 0) == 0);
    CHECK(sample_period(0, 100000) == 100000);
    CHECK(sample_period(1, 1000) == 10000);
    CHECK(sample_period(2, 1000) == 20000);
}

static void turns() {
    using namespace camera_android;
    CHECK(guest_turn(false, 90, 0) == 0);     // the usual back camera: as it comes
    CHECK(guest_turn(true, 270, 0) == 180);   // the usual front camera
    CHECK(upright_turn(false, 90, 90) == 0);  // phone turned left, back camera: already upright
    CHECK(upright_turn(true, 270, 90) == 0);
    CHECK(guest_turn(false, 0, 270) == 0);    // a tablet's back camera, portrait app at rotation 270
    const std::vector<std::pair<int, int>> sizes = {{320, 240}, {640, 480}, {1280, 720}, {1920, 1080}};
    CHECK(pick_size(sizes, 640, 480) == std::make_pair(640, 480));
    CHECK(pick_size(sizes, 960, 540) == std::make_pair(1280, 720));
    CHECK(pick_size(sizes, 720, 1280) == std::make_pair(1920, 1080));   // none is tall enough: the largest
    CHECK(pick_size(sizes, 4000, 3000) == std::make_pair(1920, 1080));   // none covers it: the largest
    CHECK(pick_size({}, 640, 480) == std::make_pair(0, 0));
}

// A 4x2 picture, luma 1..8, one chroma pair per 2x2 block.
static void planes() {
    using namespace camera_android;
    const uint8_t luma[8] = {1, 2, 3, 4, 5, 6, 7, 8};
    const uint8_t cb[2] = {100, 101}, cr[2] = {200, 201};
    const Source src{luma, cb, cr, 4, 2, 4, 2, 2, 1, 1};
    std::vector<uint8_t> y, uv;
    convert(src, 0, 4, 2, false, y, uv);
    CHECK((y == std::vector<uint8_t>{1, 2, 3, 4, 5, 6, 7, 8}));
    CHECK((uv == std::vector<uint8_t>{100, 200, 101, 201}));
    convert(src, 90, 2, 4, false, y, uv);   // clockwise: the top left goes to the top right
    CHECK((y == std::vector<uint8_t>{5, 1, 6, 2, 7, 3, 8, 4}));
    CHECK((uv == std::vector<uint8_t>{100, 200, 101, 201}));
    convert(src, 180, 4, 2, false, y, uv);
    CHECK((y == std::vector<uint8_t>{8, 7, 6, 5, 4, 3, 2, 1}));
    CHECK((uv == std::vector<uint8_t>{101, 201, 100, 200}));
    convert(src, 270, 2, 4, false, y, uv);
    CHECK((y == std::vector<uint8_t>{4, 8, 3, 7, 2, 6, 1, 5}));
    CHECK((uv == std::vector<uint8_t>{101, 201, 100, 200}));
    // The same picture with interleaved chroma and padded rows, the last row cut short.
    const uint8_t pad_y[10] = {1, 2, 3, 4, 0, 0, 5, 6, 7, 8};
    const uint8_t vu[4] = {200, 100, 201, 101};
    const Source semi{pad_y, vu + 1, vu, 4, 2, 6, 4, 4, 2, 2};
    convert(semi, 0, 4, 2, false, y, uv);
    CHECK((y == std::vector<uint8_t>{1, 2, 3, 4, 5, 6, 7, 8}));
    CHECK((uv == std::vector<uint8_t>{100, 200, 101, 201}));
    // Cut to the shape asked for (a square out of the middle), and scaled.
    convert(src, 0, 2, 2, false, y, uv);
    CHECK((y == std::vector<uint8_t>{2, 3, 6, 7}));
    convert(src, 0, 8, 4, false, y, uv);
    CHECK(y.size() == 32 && y[0] == 1 && y[1] == 1 && y[7] == 4 && y[31] == 8);
    // Full range to video range.
    const uint8_t ends[4] = {0, 255, 0, 255};
    const uint8_t mid[1] = {128}, high[1] = {255};
    convert(Source{ends, mid, high, 2, 2, 2, 1, 1, 1, 1}, 0, 2, 2, true, y, uv);
    CHECK((y == std::vector<uint8_t>{16, 235, 16, 235}));
    CHECK((uv == std::vector<uint8_t>{128, 240}));
    const uint8_t zero[1] = {0};
    convert(Source{ends, zero, mid, 2, 2, 2, 1, 1, 1, 1}, 0, 2, 2, true, y, uv);
    CHECK((uv == std::vector<uint8_t>{16, 128}));
    // Odd sizes stay inside their planes.
    convert(src, 90, 3, 3, false, y, uv);
    CHECK(y.size() == 9 && uv.size() == 6);
}

int main() {
    axes();
    turns();
    planes();
    printf("%s phone_sensors_test\n", failures ? "FAIL" : "PASS");
    return failures != 0;
}
