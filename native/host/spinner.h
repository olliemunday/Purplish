// Shutdown spinner: the 12-spoke white activity wheel a real iPhone shows centred on black while iOS powers off
// or restarts. iOS 6 userland never draws it (backboardd exits first; the device draws it below userland), so the
// host draws it itself. Header-only, no host deps: every host gets it through Display::present().
#pragma once
#include <algorithm>
#include <cmath>
#include <cstdint>

namespace host {

constexpr int kSpinnerSpokes = 12;
constexpr int kSpinnerStepMs = 1000 / kSpinnerSpokes;   // one turn a second, one spoke per step

// Draw step `step` of the wheel into a w x h 0xAARRGGBB frame (stride w), black background.
inline void draw_spinner(uint32_t* px, int w, int h, int step) {
    std::fill(px, px + (size_t)w * h, 0xff000000u);
    // About 18 pt across in points (half UIActivityIndicatorViewStyleWhiteLarge); 320 pt wide screens.
    const float s = w / 320.0f;
    const float r0 = 4.5f * s, r1 = 9.0f * s, hw = 1.1f * s;   // spoke from r0 to r1, half width hw (round caps)
    const float cx = w * 0.5f, cy = h * 0.5f;
    const int lead = ((step % kSpinnerSpokes) + kSpinnerSpokes) % kSpinnerSpokes;
    float sx[kSpinnerSpokes], sy[kSpinnerSpokes], alpha[kSpinnerSpokes];
    for (int k = 0; k < kSpinnerSpokes; k++) {
        float a = k * (float)(2 * M_PI / kSpinnerSpokes);   // spoke 0 at 12 o'clock, clockwise
        sx[k] = std::sin(a);
        sy[k] = -std::cos(a);
        int behind = (lead - k + kSpinnerSpokes) % kSpinnerSpokes;   // 0 = leading spoke
        alpha[k] = std::max(0.28f, 1.0f - behind * (0.72f / 8));   // trail fades over 8 spokes, then a dim floor
    }
    const int x0 = std::max(0, (int)(cx - r1 - hw - 2)), x1 = std::min(w - 1, (int)(cx + r1 + hw + 2));
    const int y0 = std::max(0, (int)(cy - r1 - hw - 2)), y1 = std::min(h - 1, (int)(cy + r1 + hw + 2));
    for (int y = y0; y <= y1; y++)
        for (int x = x0; x <= x1; x++) {
            float dx = x + 0.5f - cx, dy = y + 0.5f - cy;
            float v = 0;
            for (int k = 0; k < kSpinnerSpokes; k++) {
                float t = std::clamp(dx * sx[k] + dy * sy[k], r0, r1);   // distance to the spoke's segment
                float ex = dx - t * sx[k], ey = dy - t * sy[k];
                float cov = std::clamp(hw + 0.5f - std::sqrt(ex * ex + ey * ey), 0.0f, 1.0f);
                v = std::max(v, cov * alpha[k]);
            }
            if (v > 0) {
                uint32_t g = (uint32_t)std::lround(v * 255);
                px[(size_t)y * w + x] = 0xff000000u | g << 16 | g << 8 | g;
            }
        }
}

}  // namespace host
