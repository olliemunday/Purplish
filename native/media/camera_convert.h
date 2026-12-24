// Android camera pictures into the guest's: turned, cropped to the guest's shape, scaled, and brought to '420v'.
// No Android headers: the tests run anywhere.
#pragma once
#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <utility>
#include <vector>

namespace camera_android {

// Clockwise turn (0, 90, 180, 270) that stands an Android sensor picture upright on the screen.
// sensor: ACAMERA_SENSOR_ORIENTATION; screen: Display.getRotation() in degrees.
inline int upright_turn(bool front, int sensor, int screen) {
    return ((front ? sensor + screen : sensor - screen) % 360 + 360) % 360;
}

// The guest's buffer is an iPhone's: it stands upright after a quarter turn clockwise. So the Android picture is
// turned a quarter turn less than it takes to stand it upright: not at all for the usual back camera (90).
inline int guest_turn(bool front, int sensor, int screen) { return (upright_turn(front, sensor, screen) + 270) % 360; }

// The stream to open for a guest picture of need_w x need_h (in the sensor's own axes): the smallest one that
// covers it, else the largest there is. {0, 0}: none.
inline std::pair<int, int> pick_size(const std::vector<std::pair<int, int>>& sizes, int need_w, int need_h) {
    std::pair<int, int> best{0, 0}, largest{0, 0};
    for (auto& s : sizes) {
        const long long area = (long long)s.first * s.second;
        if (area > (long long)largest.first * largest.second) largest = s;
        if (s.first >= need_w && s.second >= need_h && (!best.first || area < (long long)best.first * best.second)) best = s;
    }
    return best.first ? best : largest;
}

// A YUV_420_888 picture as Android gives it: chroma halved both ways, pixel step 1 (planar) or 2 (interleaved).
struct Source {
    const uint8_t* y;
    const uint8_t* u;
    const uint8_t* v;
    int width, height;
    int y_row, u_row, v_row;   // bytes from one row to the next
    int u_step, v_step;        // bytes from one pixel to the next
};

// Into w x h '420v' (Y, then interleaved CbCr): src turned clockwise by turn degrees, its middle cut to the shape
// w:h, scaled. Android's pictures are full range (JFIF) and the guest expects video range: full_range converts.
inline void convert(const Source& src, int turn, int w, int h, bool full_range, std::vector<uint8_t>& y,
                    std::vector<uint8_t>& uv) {
    y.assign((size_t)w * h, 16);
    uv.assign((size_t)w * ((h + 1) / 2), 128);
    if (w <= 0 || h <= 0 || src.width <= 0 || src.height <= 0) return;
    const bool quarter = turn == 90 || turn == 270;
    const int rw = quarter ? src.height : src.width, rh = quarter ? src.width : src.height;   // the turned picture
    int cw = rw, ch = (int)((int64_t)rw * h / w);
    if (ch > rh) ch = rh, cw = (int)((int64_t)rh * w / h);
    cw = std::max(cw, 1), ch = std::max(ch, 1);
    const int cx = (rw - cw) / 2, cy = (rh - ch) / 2;
    // A column of the result picks one coordinate of the source and a row the other.
    std::vector<int> col((size_t)w), row((size_t)h);
    for (int x = 0; x < w; x++) {
        const int r = cx + (int)((int64_t)x * cw / w);
        col[(size_t)x] = turn == 90 ? src.height - 1 - r : turn == 180 ? src.width - 1 - r : r;
    }
    for (int j = 0; j < h; j++) {
        const int r = cy + (int)((int64_t)j * ch / h);
        row[(size_t)j] = turn == 180 ? src.height - 1 - r : turn == 270 ? src.width - 1 - r : r;
    }
    uint8_t luma[256], chroma[256];
    for (int i = 0; i < 256; i++) {
        luma[i] = (uint8_t)(full_range ? 16 + (i * 219 + 127) / 255 : i);
        chroma[i] = (uint8_t)(full_range ? 128 + ((i - 128) * 224 + (i < 128 ? -127 : 127)) / 255 : i);
    }
    // Source offset of result pixel (x, j) = across[x] + down[j].
    std::vector<ptrdiff_t> across((size_t)w), down((size_t)h);
    for (int x = 0; x < w; x++) across[(size_t)x] = quarter ? (ptrdiff_t)col[(size_t)x] * src.y_row : col[(size_t)x];
    for (int j = 0; j < h; j++) down[(size_t)j] = quarter ? row[(size_t)j] : (ptrdiff_t)row[(size_t)j] * src.y_row;
    for (int j = 0; j < h; j++) {
        const uint8_t* s = src.y + down[(size_t)j];
        uint8_t* o = &y[(size_t)j * w];
        for (int x = 0; x < w; x++) o[x] = luma[s[across[(size_t)x]]];
    }
    std::vector<ptrdiff_t> au((size_t)w / 2), av((size_t)w / 2);
    for (int x = 0; x < w / 2; x++) {
        const int c = col[(size_t)2 * x] / 2;
        au[(size_t)x] = quarter ? (ptrdiff_t)c * src.u_row : (ptrdiff_t)c * src.u_step;
        av[(size_t)x] = quarter ? (ptrdiff_t)c * src.v_row : (ptrdiff_t)c * src.v_step;
    }
    for (int j = 0; j < (h + 1) / 2; j++) {
        const int c = row[(size_t)2 * j] / 2;
        const uint8_t* su = src.u + (quarter ? (ptrdiff_t)c * src.u_step : (ptrdiff_t)c * src.u_row);
        const uint8_t* sv = src.v + (quarter ? (ptrdiff_t)c * src.v_step : (ptrdiff_t)c * src.v_row);
        uint8_t* o = &uv[(size_t)j * w];
        for (int x = 0; x < w / 2; x++) o[2 * x] = chroma[su[au[(size_t)x]]], o[2 * x + 1] = chroma[sv[av[(size_t)x]]];
    }
}

}  // namespace camera_android
