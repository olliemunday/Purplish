// host/display.h off Apple without a window: keeps the latest frame for latestFrame() and savePNG()
// (--headless, --api). With PURPLISH_SDL, a windowed request goes to host/display_sdl.cpp (T16). Android: always
// host/display_android.cpp.
// Pixels are 0xXXRRGGBB, as on Apple. present() may come from any thread.
#include <zlib.h>

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <mutex>

#include "host/display.h"

namespace host {
#ifdef PURPLISH_SDL
std::unique_ptr<Display> create_sdl_display(int width, int height, const std::string& title, DisplayCallbacks cb);
#endif
#ifdef __ANDROID__
std::unique_ptr<Display> create_android_display(int width, int height, DisplayCallbacks cb);   // display_android.cpp
#endif
bool write_png(const std::string& path, const uint32_t* px, int w, int h);
namespace {

void put32(std::string& o, uint32_t v) { for (int s = 24; s >= 0; s -= 8) o += (char)(v >> s); }
void chunk(std::string& png, const char* type, const std::string& data) {
    put32(png, (uint32_t)data.size());
    const std::string body = std::string(type, 4) + data;
    png += body;
    put32(png, (uint32_t)crc32(0, (const Bytef*)body.data(), (uInt)body.size()));
}

}  // namespace

bool write_png(const std::string& path, const uint32_t* px, int w, int h) {
    std::string raw, png("\x89PNG\r\n\x1a\n", 8), ihdr;
    raw.reserve((size_t)h * (1 + 3 * (size_t)w));
    for (int y = 0; y < h; y++) {
        raw += '\0';   // filter: none
        for (int x = 0; x < w; x++) {
            const uint32_t p = px[(size_t)y * w + x];
            raw += (char)(p >> 16), raw += (char)(p >> 8), raw += (char)p;
        }
    }
    uLongf n = compressBound((uLong)raw.size());
    std::string z(n, '\0');
    if (compress2((Bytef*)z.data(), &n, (const Bytef*)raw.data(), (uLong)raw.size(), 6) != Z_OK) return false;
    z.resize(n);
    put32(ihdr, (uint32_t)w), put32(ihdr, (uint32_t)h);
    ihdr.append("\x08\x02\x00\x00\x00", 5);   // 8-bit RGB
    chunk(png, "IHDR", ihdr), chunk(png, "IDAT", z), chunk(png, "IEND", "");
    FILE* f = fopen(path.c_str(), "wb");
    if (!f) return false;
    const bool ok = fwrite(png.data(), 1, png.size(), f) == png.size();
    return fclose(f) == 0 && ok;
}

namespace {

class Headless final : public Display {
public:
    Headless(int w, int h) : w_(w), h_(h), frame_((size_t)w * h, 0) {}
    void resize(int w, int h) override {
        std::lock_guard<std::mutex> lk(mu_);
        w_ = w, h_ = h;
        frame_.assign((size_t)w * h, 0);
    }
    void present(const uint32_t* px, int stride) override {
        std::lock_guard<std::mutex> lk(mu_);
        for (int y = 0; y < h_; y++) std::copy_n(px + (size_t)y * stride, w_, frame_.data() + (size_t)y * w_);
        presented_++;
    }
    bool savePNG(const std::string& path) override {
        std::vector<uint32_t> px;
        int w, h;
        {
            std::lock_guard<std::mutex> lk(mu_);
            px = frame_, w = w_, h = h_;
        }
        return write_png(path, px.data(), w, h);
    }
    void run() override {}
    void quit() override {}
    uint64_t framesPresented() const override { return presented_; }
    uint64_t framesShown() const override { return 0; }
    bool latestFrame(std::vector<uint32_t>& out) override {
        std::lock_guard<std::mutex> lk(mu_);
        out = frame_;
        return true;
    }

private:
    std::mutex mu_;
    int w_, h_;
    std::vector<uint32_t> frame_;
    std::atomic<uint64_t> presented_{0};
};

}  // namespace

void start_location() {}   // no host location source (Apple app builds: host/location.mm)

std::unique_ptr<Display> Display::create(int width, int height, const std::string& title, DisplayCallbacks cb, bool headless) {
#ifdef __ANDROID__
    // Always the app's screen: with no window it only keeps the frames. (--headless says nothing here: the app's
    // boot plan passes it, and in ios-user from adb shell no window ever comes.)
    (void)title, (void)headless;
    return create_android_display(width, height, std::move(cb));
#endif
#ifdef PURPLISH_SDL
    if (!headless) return create_sdl_display(width, height, title, std::move(cb));
#else
    (void)title, (void)cb;
    if (!headless) fprintf(stderr, "[display] built without a window (PURPLISH_SDL=OFF): headless\n");
#endif
    return std::make_unique<Headless>(width, height);
}

}  // namespace host
