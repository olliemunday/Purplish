// media/camera_host.cpp: the JPEG of a guest still (both plane layouts, both ranges), decoding a picture back
// into the pixel buffer, and refusing what is not a picture. With a folder argument it also writes the JPEGs there.
#ifdef __APPLE__
int main() { return 0; }
#else
#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

#include "media/camera.h"

namespace {

int g_failed = 0, g_checks = 0;
#define CHECK(c, ...) \
    do { \
        g_checks++; \
        if (!(c)) g_failed++, printf("FAIL %s:%d: %s: ", __FILE__, __LINE__, #c), printf(__VA_ARGS__), printf("\n"); \
    } while (0)

// Four quadrants: red, green, blue, white, as BT.601 video-range Y Cb Cr.
struct Colour { int r, g, b, y, cb, cr; };
const Colour kQuad[4] = {{255, 0, 0, 81, 90, 240}, {0, 255, 0, 145, 54, 34}, {0, 0, 255, 41, 240, 110}, {255, 255, 255, 235, 128, 128}};
const Colour& at(int x, int y, int w, int h) { return kQuad[(y >= h / 2) * 2 + (x >= w / 2)]; }

void check_quads(const std::vector<uint8_t>& rgbx, int w, int h, const char* what) {
    CHECK(rgbx.size() == (size_t)w * h * 4, "%s: %zu bytes", what, rgbx.size());
    if (rgbx.size() != (size_t)w * h * 4) return;
    for (int q = 0; q < 4; q++) {
        const int x = w / 4 + (q & 1) * w / 2, y = h / 4 + (q >> 1) * h / 2;
        const uint8_t* p = &rgbx[((size_t)y * w + x) * 4];
        CHECK(std::abs(p[0] - kQuad[q].r) <= 8 && std::abs(p[1] - kQuad[q].g) <= 8 && std::abs(p[2] - kQuad[q].b) <= 8,
              "%s quadrant %d: %d %d %d", what, q, p[0], p[1], p[2]);
    }
}

std::string g_dir;
void keep(const std::vector<uint8_t>& jpg, const char* name) {
    if (g_dir.empty()) return;
    if (FILE* f = fopen((g_dir + "/" + name).c_str(), "wb")) fwrite(jpg.data(), 1, jpg.size(), f), fclose(f);
}

void still(bool yuvs, bool full, int w, int h) {
    const size_t yRow = (yuvs ? (size_t)w * 2 : (size_t)w) + 16, uvRow = (size_t)w + 16;   // padded rows
    std::vector<uint8_t> y(yRow * h, 0xAA), uv(uvRow * ((h + 1) / 2), 0xAA);
    for (int r = 0; r < h; r++)
        for (int x = 0; x < w; x++) {
            const Colour& c = at(x, r, w, h);
            int Y = c.y, U = c.cb, V = c.cr;
            if (full) Y = std::min(255, std::max(0, (Y - 16) * 255 / 219)), U = (U - 128) * 255 / 224 + 128, V = (V - 128) * 255 / 224 + 128;
            if (yuvs) {
                y[r * yRow + 2 * x] = (uint8_t)Y;
                y[r * yRow + 2 * x + 1] = (uint8_t)std::min(255, std::max(0, x & 1 ? V : U));
            } else {
                y[r * yRow + x] = (uint8_t)Y;
                uv[(r / 2) * uvRow + (x & ~1)] = (uint8_t)std::min(255, std::max(0, U));
                uv[(r / 2) * uvRow + (x | 1)] = (uint8_t)std::min(255, std::max(0, V));
            }
        }
    char name[64];
    snprintf(name, sizeof name, "%s-%s-%dx%d.jpg", yuvs ? "yuvs" : "420", full ? "full" : "video", w, h);
    std::vector<uint8_t> jpg, rgb;
    CHECK(media::camera::jpeg(y.data(), yRow, yuvs ? nullptr : uv.data(), uvRow, w, h, full, 0.9f, jpg), "%s", name);
    CHECK(jpg.size() > 100 && jpg[0] == 0xff && jpg[1] == 0xd8 && jpg[jpg.size() - 2] == 0xff && jpg.back() == 0xd9, "%s markers", name);
    if (jpg.size() < 100) return;
    // APP0 JFIF first (CameraRoll inserts its EXIF around it) and no encoder comment.
    CHECK(jpg[2] == 0xff && jpg[3] == 0xe0 && !memcmp(&jpg[6], "JFIF", 4), "%s: %02x%02x", name, jpg[2], jpg[3]);
    for (size_t i = 2; i + 18 < jpg.size(); i += 2 + (size_t)(jpg[i + 2] << 8 | jpg[i + 3]))   // the frame header: 4:2:0
        if (jpg[i + 1] == 0xc0) {
            CHECK(jpg[i + 11] == 0x22 && jpg[i + 14] == 0x11 && jpg[i + 17] == 0x11, "%s sampling %02x %02x", name, jpg[i + 11], jpg[i + 14]);
            break;
        }
    keep(jpg, name);
    CHECK(media::camera::decode(jpg.data(), jpg.size(), w, h, rgb), "%s: decode", name);
    check_quads(rgb, w, h, name);
    CHECK(media::camera::decode(jpg.data(), jpg.size(), 75, 133, rgb), "%s: thumbnail", name);
    check_quads(rgb, 75, 133, name);
}

// An 8x8 PNG, left half red, right half fully transparent green (palette with tRNS), made with zlib's stored blocks.
uint32_t crc(const uint8_t* p, size_t n) {
    uint32_t c = 0xffffffffu;
    for (size_t i = 0; i < n; i++) {
        c ^= p[i];
        for (int k = 0; k < 8; k++) c = c >> 1 ^ (0xedb88320u & (0u - (c & 1)));
    }
    return c ^ 0xffffffffu;
}
void chunk(std::vector<uint8_t>& o, const char* type, const std::vector<uint8_t>& d) {
    for (int s = 24; s >= 0; s -= 8) o.push_back((uint8_t)(d.size() >> s));
    const size_t a = o.size();
    o.insert(o.end(), type, type + 4);
    o.insert(o.end(), d.begin(), d.end());
    const uint32_t c = crc(&o[a], o.size() - a);
    for (int s = 24; s >= 0; s -= 8) o.push_back((uint8_t)(c >> s));
}
std::vector<uint8_t> png() {
    std::vector<uint8_t> o = {0x89, 'P', 'N', 'G', 13, 10, 26, 10};
    chunk(o, "IHDR", {0, 0, 0, 8, 0, 0, 0, 8, 8, 3, 0, 0, 0});
    chunk(o, "PLTE", {255, 0, 0, 0, 255, 0});
    chunk(o, "tRNS", {255, 0});
    std::vector<uint8_t> raw;
    for (int r = 0; r < 8; r++) {
        raw.push_back(0);
        for (int x = 0; x < 8; x++) raw.push_back(x >= 4);
    }
    uint32_t a = 1, b = 0;
    for (uint8_t v : raw) a = (a + v) % 65521, b = (b + a) % 65521;
    std::vector<uint8_t> z = {0x78, 0x01, 0x01, (uint8_t)raw.size(), (uint8_t)(raw.size() >> 8), (uint8_t)~raw.size(),
                              (uint8_t)(~raw.size() >> 8)};
    z.insert(z.end(), raw.begin(), raw.end());
    const uint32_t ad = b << 16 | a;
    for (int s = 24; s >= 0; s -= 8) z.push_back((uint8_t)(ad >> s));
    chunk(o, "IDAT", z);
    chunk(o, "IEND", {});
    return o;
}

void pictures() {
    std::vector<uint8_t> rgb;
    const std::vector<uint8_t> p = png();
    CHECK(media::camera::decode(p.data(), p.size(), 16, 16, rgb), "png");
    if (rgb.size() == 16 * 16 * 4) {
        CHECK(rgb[(8 * 16 + 3) * 4] > 247 && rgb[(8 * 16 + 3) * 4 + 1] < 8, "png left: %d %d", rgb[(8 * 16 + 3) * 4], rgb[(8 * 16 + 3) * 4 + 1]);
        CHECK(rgb[(8 * 16 + 12) * 4] < 8 && rgb[(8 * 16 + 12) * 4 + 1] < 8, "transparent is not black: %d %d", rgb[(8 * 16 + 12) * 4], rgb[(8 * 16 + 12) * 4 + 1]);
    }
    const uint8_t junk[64] = {'G', 'I', 'F', '8', '9', 'a'};
    CHECK(!media::camera::decode(junk, sizeof junk, 16, 16, rgb), "a GIF header");
    CHECK(!media::camera::decode(p.data(), 0, 16, 16, rgb), "no bytes");
    CHECK(!media::camera::decode(p.data(), 20, 16, 16, rgb), "a cut-off PNG");
    std::vector<uint8_t> big = p;   // a header that claims 60000 x 60000
    big[16] = 0, big[17] = 0, big[18] = 0xea, big[19] = 0x60, big[20] = 0, big[21] = 0, big[22] = 0xea, big[23] = 0x60;
    CHECK(!media::camera::decode(big.data(), big.size(), 16, 16, rgb), "a huge PNG");
    std::vector<uint8_t> j = {0xff, 0xd8, 0xff, 0xe0};
    CHECK(!media::camera::decode(j.data(), j.size(), 16, 16, rgb), "a JPEG with no picture");
    uint32_t seed = 1;   // damaged pictures: any answer, no crash
    for (int n = 0; n < 400; n++) {
        std::vector<uint8_t> d = p;
        for (int k = 0; k < 4; k++) seed = seed * 1103515245 + 12345, d[8 + seed / 7 % (d.size() - 8)] ^= (uint8_t)(seed >> 16);
        media::camera::decode(d.data(), d.size(), 16, 16, rgb);
    }
    std::vector<uint8_t> y(64 * 64, 16), uv(64 * 32, 128), out;
    CHECK(!media::camera::jpeg(y.data(), 64, uv.data(), 64, 0, 64, false, 0.9f, out), "zero width");
}

}  // namespace

int main(int argc, char** argv) {
    if (argc > 1) g_dir = argv[1];
    std::vector<uint8_t> yy, uu;
    CHECK(!media::camera::start(false, 1280, 720), "a host camera off Apple");
    CHECK(!media::camera::frame(1280, 720, yy, uu), "a frame with no camera");
    media::camera::stop();
    still(false, false, 640, 480);
    still(false, true, 3264, 2448);
    still(true, false, 1280, 960);
    still(false, false, 641, 479);   // odd sizes
    pictures();
    printf("camera_host_test: %d checks, %d failed\n", g_checks, g_failed);
    return g_failed != 0;
}
#endif
