// gfx/turn.h against the plain loop: every pixel size, both flips, odd sizes and strides, and nothing written outside
// the picture. "bench" times a 960x640 and an 1136x640 frame, also against the 32x32 tiles used before.
#include "gfx/turn.h"
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <random>
#include <vector>

template <size_t E>
static void plain(const uint8_t* sp, size_t sbpr, uint8_t* dp, uint32_t dw, uint32_t dh, size_t dbpr, bool bottom, bool right) {
    for (uint32_t y = 0; y < dh; y++)
        for (uint32_t x = 0; x < dw; x++)
            memcpy(dp + y * dbpr + x * E, sp + (bottom ? dw - 1 - x : x) * sbpr + (right ? dh - 1 - y : y) * E, E);
}

static std::mt19937 rnd(1);
static unsigned long cases, bad;

template <size_t E>
static void one(uint32_t dw, uint32_t dh, size_t spad, size_t dpad) {
    const size_t sbpr = dh * E + spad, dbpr = dw * E + dpad;
    // The source ends with its last pixel, in a block of its own: a read past it shows under ASan.
    std::vector<uint8_t> src(sbpr * (dw - 1) + dh * E);
    for (auto& b : src) b = (uint8_t)rnd();
    for (int f = 0; f < 4; f++) {
        std::vector<uint8_t> a(dbpr * dh + 64, 0xA5), b = a;
        plain<E>(src.data(), sbpr, a.data() + 32, dw, dh, dbpr, f & 1, f & 2);
        gfx::turn::quarter<E>(src.data(), sbpr, b.data() + 32, dw, dh, dbpr, f & 1, f & 2);
        cases++;
        if (a != b && bad++ < 8) printf("differs: %zu bytes a pixel, %ux%u, strides %zu %zu, flips %d\n", E, dw, dh, sbpr, dbpr, f);
    }
}

template <size_t E>
static void all() {
    for (uint32_t w = 1; w <= 35; w++)
        for (uint32_t h = 1; h <= 35; h++) one<E>(w, h, (w * 7 + h) % 13, (w + h * 5) % 11);
    for (auto [w, h] : {std::pair{640u, 960u}, {640u, 1136u}, {320u, 480u}, {768u, 1024u}, {750u, 1334u}, {384u, 512u}}) one<E>(w, h, 0, 0), one<E>(w, h, 8, 64);
}

template <uint32_t T>
static void bench(const char* name, uint32_t dw, uint32_t dh, bool old) {
    std::vector<uint8_t> s((size_t)dw * dh * 4 * 3, 1), d((size_t)dw * dh * 4 * 2, 1);   // the game's three pictures, the screen's two
    double best = 1e9, sum = 0;
    const int N = 200;
    for (int i = 0; i < N; i++) {
        const uint8_t* sp = s.data() + (size_t)dw * dh * 4 * (i % 3);
        uint8_t* dp = d.data() + (size_t)dw * dh * 4 * (i % 2);
        auto t = std::chrono::steady_clock::now();
        if (old) {
            for (uint32_t y0 = 0; y0 < dh; y0 += 32)
                for (uint32_t x0 = 0; x0 < dw; x0 += 32)
                    for (uint32_t y = y0; y < y0 + 32 && y < dh; y++)
                        for (uint32_t x = x0; x < x0 + 32 && x < dw; x++)
                            memcpy(dp + ((size_t)y * dw + x) * 4, sp + ((size_t)(dw - 1 - x) * dh + y) * 4, 4);
        } else {
            gfx::turn::quarter<4, T>(sp, (size_t)dh * 4, dp, dw, dh, (size_t)dw * 4, true, false);
        }
        const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t).count();
        sum += ms;
        if (ms < best) best = ms;
    }
    printf("%ux%u %-14s best %.3f ms, mean %.3f ms\n", dh, dw, name, best, sum / N);
}

int main(int argc, char** argv) {
    if (argc > 1 && !strcmp(argv[1], "bench")) {
        for (uint32_t h : {960u, 1136u}) {
            bench<16>("32x32 before", 640, h, true);
            bench<8>("8x8", 640, h, false);
            bench<16>("16x16", 640, h, false);
            bench<32>("32x32", 640, h, false);
            bench<64>("64x64", 640, h, false);
        }
        return 0;
    }
    all<1>(), all<2>(), all<4>(), all<8>();
    printf("gfx_turn: %lu cases, %lu differ\n", cases, bad);
    return bad ? 1 : 0;
}
