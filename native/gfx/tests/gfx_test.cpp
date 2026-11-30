// Standalone test: drives the AppleCLCD and IOCoreSurfaceRoot clients with a fake guest (byte layouts
// taken from the iOS 4.2.1 trace), checks the contracts, and shows the frame in the host window.
//   gfx_test --headless --png out.png     checks + one composed frame to PNG, no window
//   gfx_test [--seconds N]                window; guest thread animates, mouse draws, H/P/+/- log buttons
#include <sys/mman.h>

#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <string>
#include <thread>
#include <vector>

#include "../../host/display.h"
#include "../gfx.h"

static int failures = 0;
#define CHECK(c)                                                              \
    do {                                                                      \
        if (!(c)) { fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); failures++; } \
    } while (0)

// ---- fake guest: 256 MB of address space, bump allocator, captured async messages ----------------
struct FakeGuest {
    uint8_t* mem;
    static constexpr uint32_t kSize = 0x10000000;
    uint32_t brk = 0x01000000;
    std::mutex amu;
    std::vector<std::vector<uint8_t>> async;
    kern::iokit::UserClientHost host;

    FakeGuest() {
        mem = (uint8_t*)mmap(nullptr, kSize, PROT_READ | PROT_WRITE, MAP_ANON | MAP_PRIVATE, -1, 0);
        host.read = [this](uint32_t a, void* d, size_t n) {
            if ((uint64_t)a + n > kSize) return false;
            memcpy(d, mem + a, n);
            return true;
        };
        host.write = [this](uint32_t a, const void* s, size_t n) {
            if ((uint64_t)a + n > kSize) return false;
            memcpy(mem + a, s, n);
            return true;
        };
        host.map_anywhere = [this](uint32_t size) {
            uint32_t a = brk;
            brk += (size + 0xfff) & ~0xfffu;
            return brk <= kSize ? a : 0u;
        };
        host.send_async = [this](uint32_t type, int32_t, const void* b, size_t n) {
            std::lock_guard<std::mutex> lk(amu);
            async.emplace_back((const uint8_t*)b, (const uint8_t*)b + n);
        };
    }
    ~FakeGuest() { munmap(mem, kSize); }
    uint32_t* px(uint32_t a) { return (uint32_t*)(mem + a); }
};

static uint32_t rd32(const uint8_t* p) { uint32_t v; memcpy(&v, p, 4); return v; }

// io_connect_method with struct in / struct out.
static int callStruct(gfx::UserClient& c, uint32_t sel, const void* in, size_t inSize, void* out, size_t* outSize) {
    uint32_t n = 0;
    return c.externalMethod(sel, nullptr, 0, in, inSize, nullptr, &n, out, outSize);
}
static int callScalar(gfx::UserClient& c, uint32_t sel, std::initializer_list<uint64_t> in, uint64_t* out = nullptr,
                      uint32_t nOut = 0) {
    std::vector<uint64_t> v(in);
    size_t z = 0;
    return c.externalMethod(sel, v.data(), (uint32_t)v.size(), nullptr, 0, out, &nOut, nullptr, &z);
}

// The screen surface's creation dictionary, byte for byte from the trace (538 bytes).
static const char kCreateXML[] =
    "<dict><key>IOSurfaceWidth</key><integer size=\"32\">0x280</integer><key>IOSurfaceMemoryRegion</key><string>"
    "PurpleGfxMem</string><key>IOSurfaceIsGlobal</key><true/><key>IOSurfaceBytesPerRow</key><integer size=\"32\">"
    "0xa00</integer><key>IOSurfacePixelFormat</key><integer size=\"32\">0x42475241</integer><key>IOSurfaceAllocSize"
    "</key><integer size=\"32\">0x258000</integer><key>IOSurfaceBytesPerElement</key><integer size=\"32\">0x4</integer>"
    "<key>IOSurfaceHeight</key><integer size=\"32\">0x3c0</integer><key>IOSurfaceBufferTileMode</key><true/></dict>";

static uint32_t rgb(int r, int g, int b) { return 0xff000000u | r << 16 | g << 8 | b; }

static void drawPattern(uint32_t* p, uint32_t stridePx, int frame, int tx, int ty) {
    static const uint32_t bars[8] = {rgb(255, 255, 255), rgb(255, 255, 0), rgb(0, 255, 255), rgb(0, 255, 0),
                                     rgb(255, 0, 255),   rgb(255, 0, 0),   rgb(0, 0, 255),   rgb(0, 0, 0)};
    for (int y = 0; y < 960; y++) {
        uint32_t* row = p + (size_t)y * stridePx;
        for (int x = 0; x < 640; x++) {
            uint32_t c;
            if (y < 240) c = bars[x / 80];
            else if (y < 480) c = ((x / 40 + y / 40) & 1) ? rgb(220, 220, 220) : rgb(40, 40, 40);
            else c = rgb(x * 255 / 639, (y - 480) * 255 / 479, 128);
            row[x] = c;
        }
    }
    // a moving white bar (animation) and a ring
    int bx = (frame * 8) % 640;
    for (int y = 900; y < 940; y++)
        for (int x = bx; x < bx + 40 && x < 640; x++) p[(size_t)y * stridePx + x] = rgb(255, 255, 255);
    for (int y = 0; y < 960; y++)
        for (int x = 0; x < 640; x++) {
            double d = std::hypot(x - 320.0, y - 600.0);
            if (d > 90 && d < 100) p[(size_t)y * stridePx + x] = rgb(255, 128, 0);
        }
    if (tx >= 0)  // last touch position: red dot
        for (int y = ty - 12; y <= ty + 12; y++)
            for (int x = tx - 12; x <= tx + 12; x++)
                if (x >= 0 && y >= 0 && x < 640 && y < 960 && (x - tx) * (x - tx) + (y - ty) * (y - ty) <= 144)
                    p[(size_t)y * stridePx + x] = rgb(255, 0, 0);
}

struct Scene {
    FakeGuest guest;
    std::shared_ptr<gfx::Gfx> g;
    std::unique_ptr<gfx::UserClient> cs, clcd;
    uint32_t screenId = 0, screenAddr = 0, badgeId = 0, badgeAddr = 0, bpr = 0;

    explicit Scene(gfx::PresentFn present) {
        gfx::Config cfg;
        cfg.present = std::move(present);
        g = std::make_shared<gfx::Gfx>(cfg);
        cs = gfx::makeCoreSurfaceClient(g);
        clcd = gfx::makeClcdClient(g);
        cs->host = &guest.host;
        clcd->host = &guest.host;
    }

    void setup() {
        uint8_t info[gfx::kInfoSize];
        size_t n;
        // limits (sel 16) as __iosConnectInitalize asks
        uint32_t lim[5] = {};
        n = sizeof lim;
        CHECK(callStruct(*cs, 16, nullptr, 0, lim, &n) == 0 && n == 20 && lim[0] == 31 && lim[2] == 0x7fffffff);

        // display size / default surface / id (AppleCLCD 8, 3, 7)
        uint64_t o[2] = {};
        CHECK(callScalar(*clcd, 8, {}, o, 2) == 0 && o[0] == 640 && o[1] == 960);
        CHECK(callScalar(*clcd, 3, {}, o, 1) == 0 && o[0] == 1);
        CHECK(callScalar(*clcd, 7, {}, o, 1) == 0);

        // Lookup(1) (sel 6): the framebuffer surface gets mapped into the caller
        size_t z = sizeof info;
        uint64_t one = 1;
        uint32_t nOut = 0;
        CHECK(cs->externalMethod(6, &one, 1, nullptr, 0, nullptr, &nOut, info, &z) == 0 && z == gfx::kInfoSize);
        CHECK(rd32(info + 4) == 1 && rd32(info + 8) == 0x258000 && rd32(info + 0xc) == 640 && rd32(info) != 0);

        // Create the screen surface (sel 0) with the trace's XML; reply layout as CONTRACTS.md
        n = sizeof info;
        CHECK(callStruct(*cs, 0, kCreateXML, sizeof kCreateXML, info, &n) == 0 && n == gfx::kInfoSize);
        screenAddr = rd32(info);
        screenId = rd32(info + 4);
        bpr = rd32(info + 0x14);
        CHECK(screenId == 2 && rd32(info + 8) == 0x258000 && rd32(info + 0xc) == 640 && rd32(info + 0x10) == 960);
        CHECK(bpr == 0xa00 && rd32(info + 0x1c) == gfx::kFmtBGRA && info[0x2c] == 4 && screenAddr != 0);
        uint32_t state = rd32(info + 0x34);
        CHECK(state != 0);
        // shared state block: seed at +8
        CHECK(state && *guest.px(state + 8) == rd32(info + 0x30));

        // Wrap a client image (sel 8): 128x128 badge in client memory, 28-byte struct as in the trace
        badgeAddr = guest.host.map_anywhere(128 * 128 * 4);
        for (int y = 0; y < 128; y++)
            for (int x = 0; x < 128; x++) {
                bool ring = std::abs(std::hypot(x - 63.5, y - 63.5) - 50) < 8;
                guest.px(badgeAddr)[y * 128 + x] = ring ? rgb(0, 200, 255) : (x < 64 ? rgb(30, 30, 160) : rgb(160, 30, 30));
            }
        uint32_t wrap[7] = {128, 128, gfx::kFmtBGRA, 4, 512, 128 * 128 * 4, badgeAddr};
        n = sizeof info;
        CHECK(callStruct(*cs, 8, wrap, sizeof wrap, info, &n) == 0 && rd32(info) == badgeAddr);
        badgeId = rd32(info + 4);

        // SetValue / CopyValue round trip (sel 11 / 12) with the trace's SharedArt payload
        std::string sv = std::string(4, '\0') + "<array><true/><string>SharedArt</string></array>";
        memcpy(&sv[0], &screenId, 4);
        sv.push_back('\0');
        n = 0;
        CHECK(callStruct(*cs, 11, sv.data(), sv.size(), nullptr, &n) == 0);
        std::string key = std::string(4, '\0') + "SharedArt";
        memcpy(&key[0], &screenId, 4);
        key.push_back('\0');
        char xml[256] = {};
        n = sizeof xml;
        CHECK(callStruct(*cs, 12, key.data(), key.size(), xml, &n) == 0 && std::string(xml) == "<true/>");

        // use count (17/18) reaches the state block
        CHECK(callScalar(*cs, 17, {screenId}) == 0 && *guest.px(state + 12) == 1);
        CHECK(callScalar(*cs, 18, {screenId}) == 0 && *guest.px(state + 12) == 0);
    }

    // Lock, draw, unlock, then SwapBegin/SwapEnd with a two-layer swap block.
    void frame(int f, int tx, int ty) {
        uint8_t info[gfx::kInfoSize];
        uint32_t lk[3] = {screenId, 0, 0};
        size_t n = sizeof info;
        CHECK(callStruct(*cs, 2, lk, 12, info, &n) == 0 && rd32(info) == screenAddr);
        uint32_t seed0 = rd32(info + 0x30);
        drawPattern(guest.px(screenAddr), bpr / 4, f, tx, ty);
        uint32_t seed = 0;
        n = 4;
        CHECK(callStruct(*cs, 3, lk, 12, &seed, &n) == 0 && n == 4 && seed == seed0 + 1);

        uint64_t id = 0;
        CHECK(callScalar(*clcd, 4, {}, &id, 1) == 0 && id >= 3);
        uint32_t sw[35] = {};
        sw[0] = (uint32_t)id;
        sw[1] = screenId;                  // layer 0
        sw[2] = badgeId;                   // layer 1
        sw[4 + 0] = 0; sw[5] = 0; sw[6] = 640; sw[7] = 960;          // layer0 src
        sw[16 + 0] = 0; sw[17] = 0; sw[18] = 640; sw[19] = 960;      // layer0 dst
        sw[8 + 0] = 0; sw[9] = 0; sw[10] = 128; sw[11] = 128;        // layer1 src
        sw[20 + 0] = 448; sw[21] = 16; sw[22] = 176; sw[23] = 176;   // layer1 dst (scaled 1.375x)
        sw[28] = 0x80000003;               // layers 0,1 + background
        sw[29] = 0x80000003;
        sw[30] = 0xff000000;
        CHECK(callStruct(*clcd, 5, sw, sizeof sw, nullptr, &n) == 0);
        uint64_t wait3[3] = {0, 2, 0};
        uint32_t no = 0;
        size_t z = 0;
        CHECK(clcd->externalMethod(6, wait3, 3, nullptr, 0, nullptr, &no, nullptr, &z) == 0);
    }

    // A swap that names only layer 0: layer 1 (the badge) must stay on screen; then take it off.
    void checkPersistence() {
        uint64_t id = 0;
        size_t n = 0;
        uint32_t sw[35] = {};
        CHECK(callScalar(*clcd, 4, {}, &id, 1) == 0);
        sw[0] = (uint32_t)id; sw[1] = screenId; sw[6] = 640; sw[7] = 960; sw[18] = 640; sw[19] = 960;
        sw[28] = 0x1; sw[29] = 0x1;
        CHECK(callStruct(*clcd, 5, sw, sizeof sw, nullptr, &n) == 0);
        checkFrame();
        CHECK(callScalar(*clcd, 4, {}, &id, 1) == 0);
        uint32_t off[35] = {};
        off[0] = (uint32_t)id; off[28] = 0x2; off[29] = 0x2;  // layer 1 with surface 0 = removed
        CHECK(callStruct(*clcd, 5, off, sizeof off, nullptr, &n) == 0);
        {
            std::lock_guard<std::mutex> lk(g->screenMu);
            CHECK(g->screen[(16 + 88) * 640 + 448 + 4] != rgb(30, 30, 160));
        }
        frame(1, 100, 700);  // back to the two-layer picture for the PNG
    }

    void checkFrame() {
        std::lock_guard<std::mutex> lk(g->screenMu);
        auto& s = g->screen;
        CHECK(s[10 * 640 + 10] == rgb(255, 255, 255));    // first bar
        CHECK(s[10 * 640 + 410] == rgb(255, 0, 0));       // sixth bar
        CHECK(s[300 * 640 + 20] == rgb(220, 220, 220));   // checker (x/40 + y/40 odd)
        CHECK(s[300 * 640 + 60] == rgb(40, 40, 40));
        CHECK(s[(16 + 88) * 640 + 448 + 4] == rgb(30, 30, 160));   // badge left half, scaled
        CHECK(s[(16 + 88) * 640 + 448 + 170] == rgb(160, 30, 30)); // badge right half
        CHECK(s[600 * 640 + 320 + 95] == rgb(255, 128, 0));        // ring
    }

    void checkVsync() {
        clcd->setNotificationPort(0);
        CHECK(callScalar(*clcd, 9, {0x32bacbb1, 0x323bc0}) == 0);
        std::this_thread::sleep_for(std::chrono::milliseconds(130));
        CHECK(callScalar(*clcd, 9, {0, 0}) == 0);
        std::this_thread::sleep_for(std::chrono::milliseconds(40));
        std::lock_guard<std::mutex> lk(guest.amu);
        CHECK(guest.async.size() >= 2 && guest.async.size() <= 12);  // ~8 at 60 Hz; loose for a loaded host
        if (!guest.async.empty()) {
            auto& b = guest.async.back();
            CHECK(b.size() == 68 && rd32(&b[0]) == 0x1c && rd32(&b[4]) == 150 && rd32(&b[12]) == 0x32bacbb1 &&
                  rd32(&b[16]) == 0x323bc0 && rd32(&b[40]) == 0);
            uint64_t period;
            memcpy(&period, &b[60], 8);
            CHECK(period > 0);
        }
        size_t n1 = guest.async.size();
        fprintf(stderr, "vsync messages in 130 ms: %zu\n", n1);
    }
};

int main(int argc, char** argv) {
    bool headless = false;
    std::string png;
    double seconds = 0;
    for (int i = 1; i < argc; i++) {
        std::string a = argv[i];
        if (a == "--headless") headless = true;
        else if (a == "--png" && i + 1 < argc) png = argv[++i];
        else if (a == "--seconds" && i + 1 < argc) seconds = atof(argv[++i]);
    }

    std::atomic<int> tx{-1}, ty{-1};
    host::DisplayCallbacks cb;
    std::atomic<bool> closed{false};
    cb.touch = [&](host::TouchPhase ph, int x, int y) {
        fprintf(stderr, "touch %s %d,%d\n", ph == host::TouchPhase::Began ? "began" : ph == host::TouchPhase::Moved ? "moved" : "ended", x, y);
        tx = x; ty = y;
    };
    cb.button = [](host::Button b, bool down) {
        static const char* names[] = {"home", "power", "volume-up", "volume-down"};
        fprintf(stderr, "button %s %s\n", names[(int)b], down ? "down" : "up");
    };
    cb.closed = [&] { closed = true; };
    auto disp = host::Display::create(640, 960, "ios-user gfx test", cb, headless);
    if (!disp) { fprintf(stderr, "display create failed\n"); return 2; }

    Scene sc([&](const uint32_t* p, uint32_t w, uint32_t h) { disp->present(p, (int)w); });

    if (headless) {
        sc.setup();
        sc.frame(0, 100, 700);
        sc.checkFrame();
        sc.checkPersistence();
        sc.checkFrame();
        sc.checkVsync();
        if (!png.empty()) CHECK(disp->savePNG(png));
        fprintf(stderr, "%s: %d failure(s), frames %llu%s%s\n", failures ? "FAILED" : "OK", failures,
                (unsigned long long)disp->framesPresented(), png.empty() ? "" : ", png ", png.c_str());
        return failures ? 1 : 0;
    }

    // Window mode: the "guest" runs on its own thread, AppKit on main.
    std::thread guest([&] {
        sc.setup();
        auto t0 = std::chrono::steady_clock::now();
        for (int f = 0; !closed; f++) {
            sc.frame(f, tx, ty);
            if (f == 0) sc.checkFrame();
            std::this_thread::sleep_for(std::chrono::milliseconds(33));
            if (seconds > 0 && std::chrono::steady_clock::now() - t0 > std::chrono::duration<double>(seconds)) break;
        }
        if (!png.empty()) disp->savePNG(png);
        disp->quit();
    });
    disp->run();
    closed = true;
    guest.join();
    fprintf(stderr, "%s: %d failure(s), frames presented %llu, shown in window %llu\n", failures ? "FAILED" : "OK",
            failures, (unsigned long long)disp->framesPresented(), (unsigned long long)disp->framesShown());
    return failures ? 1 : 0;
}
