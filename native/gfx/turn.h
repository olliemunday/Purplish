// A quarter turn of a picture, with or without flips, at the same size: dst[y][x] = src[X(x)][Y(y)], where
// X(x) is x or dw-1-x (from_bottom) and Y(y) is y or dh-1-y (from_right). Clockwise is from_bottom alone.
//
// The display scaler's work for every frame of a landscape game (the render server has the game's 960x640 picture
// turned to the 640x960 panel), so NEON transposes in 32x32 tiles: 0.33 -> 0.20 ms a frame inside the app on an M4,
// where 16 and 64 were slower (the picture comes from another core's cache). Same bytes as the plain loop:
// plat/tests/gfx_turn.cpp compares them.
#pragma once
#include <cstddef>
#include <cstdint>
#include <cstring>
#if defined(__ARM_NEON) || defined(__aarch64__)
#include <arm_neon.h>
#define GFX_TURN_NEON 1
#endif

namespace gfx::turn {

template <size_t E>
struct Px {
    static constexpr uint32_t K = 1;   // the block's side in pixels
    static void block(const uint8_t* const* s, uint8_t* const* d) { memcpy(d[0], s[0], E); }
};

#ifdef GFX_TURN_NEON
template <>
struct Px<4> {
    static constexpr uint32_t K = 4;
    static void block(const uint8_t* const* s, uint8_t* const* d) {
        uint32x4_t a = vreinterpretq_u32_u8(vld1q_u8(s[0])), b = vreinterpretq_u32_u8(vld1q_u8(s[1]));
        uint32x4_t c = vreinterpretq_u32_u8(vld1q_u8(s[2])), e = vreinterpretq_u32_u8(vld1q_u8(s[3]));
        uint64x2_t ab0 = vreinterpretq_u64_u32(vtrn1q_u32(a, b)), ab1 = vreinterpretq_u64_u32(vtrn2q_u32(a, b));
        uint64x2_t ce0 = vreinterpretq_u64_u32(vtrn1q_u32(c, e)), ce1 = vreinterpretq_u64_u32(vtrn2q_u32(c, e));
        vst1q_u8(d[0], vreinterpretq_u8_u64(vtrn1q_u64(ab0, ce0)));
        vst1q_u8(d[1], vreinterpretq_u8_u64(vtrn1q_u64(ab1, ce1)));
        vst1q_u8(d[2], vreinterpretq_u8_u64(vtrn2q_u64(ab0, ce0)));
        vst1q_u8(d[3], vreinterpretq_u8_u64(vtrn2q_u64(ab1, ce1)));
    }
};

template <>
struct Px<2> {   // the CbCr plane of a video picture
    static constexpr uint32_t K = 8;
    static void block(const uint8_t* const* s, uint8_t* const* d) {
        uint16x8_t r[8];
        for (int i = 0; i < 8; i++) r[i] = vreinterpretq_u16_u8(vld1q_u8(s[i]));
        uint32x4_t p[8];
        for (int i = 0; i < 8; i += 2) {
            p[i] = vreinterpretq_u32_u16(vtrn1q_u16(r[i], r[i + 1]));
            p[i + 1] = vreinterpretq_u32_u16(vtrn2q_u16(r[i], r[i + 1]));
        }
        for (int j = 0; j < 2; j++) {
            uint64x2_t a0 = vreinterpretq_u64_u32(vtrn1q_u32(p[j], p[j + 2])), a1 = vreinterpretq_u64_u32(vtrn2q_u32(p[j], p[j + 2]));
            uint64x2_t b0 = vreinterpretq_u64_u32(vtrn1q_u32(p[j + 4], p[j + 6]));
            uint64x2_t b1 = vreinterpretq_u64_u32(vtrn2q_u32(p[j + 4], p[j + 6]));
            vst1q_u8(d[j], vreinterpretq_u8_u64(vtrn1q_u64(a0, b0)));
            vst1q_u8(d[j + 2], vreinterpretq_u8_u64(vtrn1q_u64(a1, b1)));
            vst1q_u8(d[j + 4], vreinterpretq_u8_u64(vtrn2q_u64(a0, b0)));
            vst1q_u8(d[j + 6], vreinterpretq_u8_u64(vtrn2q_u64(a1, b1)));
        }
    }
};

template <>
struct Px<1> {   // the Y plane
    static constexpr uint32_t K = 8;
    static void block(const uint8_t* const* s, uint8_t* const* d) {
        uint16x4_t p[8];
        for (int i = 0; i < 8; i += 2) {
            uint8x8_t a = vld1_u8(s[i]), b = vld1_u8(s[i + 1]);
            p[i] = vreinterpret_u16_u8(vtrn1_u8(a, b));
            p[i + 1] = vreinterpret_u16_u8(vtrn2_u8(a, b));
        }
        for (int j = 0; j < 2; j++) {
            uint32x2_t a0 = vreinterpret_u32_u16(vtrn1_u16(p[j], p[j + 2])), a1 = vreinterpret_u32_u16(vtrn2_u16(p[j], p[j + 2]));
            uint32x2_t b0 = vreinterpret_u32_u16(vtrn1_u16(p[j + 4], p[j + 6]));
            uint32x2_t b1 = vreinterpret_u32_u16(vtrn2_u16(p[j + 4], p[j + 6]));
            vst1_u8(d[j], vreinterpret_u8_u32(vtrn1_u32(a0, b0)));
            vst1_u8(d[j + 2], vreinterpret_u8_u32(vtrn1_u32(a1, b1)));
            vst1_u8(d[j + 4], vreinterpret_u8_u32(vtrn2_u32(a0, b0)));
            vst1_u8(d[j + 6], vreinterpret_u8_u32(vtrn2_u32(a1, b1)));
        }
    }
};
#endif

template <size_t E, uint32_t T = 32>
void quarter(const uint8_t* sp, size_t sbpr, uint8_t* dp, uint32_t dw, uint32_t dh, size_t dbpr, bool from_bottom, bool from_right) {
    using P = Px<E>;
    constexpr uint32_t K = P::K;
    static_assert(T % K == 0);
    auto row = [&](uint32_t x) { return sp + (size_t)(from_bottom ? dw - 1 - x : x) * sbpr; };
    auto col = [&](uint32_t y) { return (size_t)(from_right ? dh - 1 - y : y) * E; };
    auto one = [&](uint32_t x, uint32_t y) { memcpy(dp + (size_t)y * dbpr + (size_t)x * E, row(x) + col(y), E); };
    const uint32_t bw = dw / K * K, bh = dh / K * K;
    for (uint32_t x0 = 0; x0 < bw; x0 += T) {
        const uint32_t x1 = x0 + T < bw ? x0 + T : bw;
        for (uint32_t y0 = 0; y0 < bh; y0 += T) {
            const uint32_t y1 = y0 + T < bh ? y0 + T : bh;
            for (uint32_t y = y0; y < y1; y += K) {
                // A block's K source columns, lowest first, are the rows y.. downwards, or y+K-1.. upwards.
                const size_t c = from_right ? col(y + K - 1) : col(y);
                uint8_t* d[K];
                for (uint32_t j = 0; j < K; j++) d[j] = dp + (size_t)(from_right ? y + K - 1 - j : y + j) * dbpr + (size_t)x0 * E;
                for (uint32_t x = x0; x < x1; x += K) {
                    const uint8_t* s[K];
                    for (uint32_t i = 0; i < K; i++) s[i] = row(x + i) + c;
                    P::block(s, d);
                    for (uint32_t j = 0; j < K; j++) d[j] += K * E;
                }
            }
        }
    }
    for (uint32_t y = 0; y < dh; y++)
        for (uint32_t x = y < bh ? bw : 0; x < dw; x++) one(x, y);
}

}  // namespace gfx::turn
