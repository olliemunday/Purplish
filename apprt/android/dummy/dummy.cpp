// A stand-in libpurplish.so with the real entry point, to test the app without the core (build.sh without
// --core). It serves the real embedding API (native/host/api.cpp) with a moving test picture; a touch
// leaves a white square. Not part of the app.
//   --api [host:]port   serve the API        --threads <n>     worker threads (default 4)
//   --seconds <n>       _exit(0) after n s   --heartbeat <s>   print a line every s seconds
//   --exit <code>       _exit(code)          --return <code>   return from purplish_core_main
//   --segv, --abort     die                  --after <s>       delay before --exit/--segv/--abort
//   --exec-self         what main.cpp's restart does: execv() of /proc/self/exe with these arguments
//   --probe             measurements (probe.c), then carry on
// Unknown arguments are accepted, so the app's default command line works.
#include <fcntl.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <pthread.h>
#include <signal.h>
#include <time.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "host/api.h"
#include "plat/crypto.h"

extern "C" void purplish_probe(const char* dir);

// api.cpp needs SHA-1 for the WebSocket handshake only; the real one would bring Mbed TLS with it.
namespace plat::crypto {
void sha1(const void* data, size_t n, uint8_t out[kSha1Len]) {
    uint32_t h[5] = {0x67452301, 0xefcdab89, 0x98badcfe, 0x10325476, 0xc3d2e1f0};
    std::vector<uint8_t> m((const uint8_t*)data, (const uint8_t*)data + n);
    m.push_back(0x80);
    while (m.size() % 64 != 56) m.push_back(0);
    for (int i = 7; i >= 0; i--) m.push_back((uint8_t)(((uint64_t)n * 8) >> (i * 8)));
    auto rol = [](uint32_t v, int s) { return (v << s) | (v >> (32 - s)); };
    for (size_t o = 0; o < m.size(); o += 64) {
        uint32_t w[80];
        for (int i = 0; i < 16; i++)
            w[i] = (uint32_t)m[o + 4 * i] << 24 | m[o + 4 * i + 1] << 16 | m[o + 4 * i + 2] << 8 | m[o + 4 * i + 3];
        for (int i = 16; i < 80; i++) w[i] = rol(w[i - 3] ^ w[i - 8] ^ w[i - 14] ^ w[i - 16], 1);
        uint32_t a = h[0], b = h[1], c = h[2], d = h[3], e = h[4];
        for (int i = 0; i < 80; i++) {
            const uint32_t f = i < 20   ? (b & c) | (~b & d)
                               : i < 40 ? b ^ c ^ d
                               : i < 60 ? (b & c) | (b & d) | (c & d)
                                        : b ^ c ^ d;
            const uint32_t k = i < 20 ? 0x5a827999 : i < 40 ? 0x6ed9eba1 : i < 60 ? 0x8f1bbcdc : 0xca62c1d6;
            const uint32_t t = rol(a, 5) + f + e + k + w[i];
            e = d, d = c, c = rol(b, 30), b = a, a = t;
        }
        h[0] += a, h[1] += b, h[2] += c, h[3] += d, h[4] += e;
    }
    for (int i = 0; i < 20; i++) out[i] = (uint8_t)(h[i / 4] >> (24 - 8 * (i % 4)));
}
}  // namespace plat::crypto

namespace {

constexpr int W = 640, H = 1136;

struct Screen final : host::Display {
    std::mutex mu;
    std::vector<uint32_t> px = std::vector<uint32_t>(W * H, 0xff000000u);
    void present(const uint32_t* p, int stride) override {
        std::lock_guard<std::mutex> g(mu);
        for (int y = 0; y < H; y++) memcpy(&px[(size_t)y * W], p + (size_t)y * stride, W * 4);
    }
    bool savePNG(const std::string&) override { return false; }
    void run() override {}
    void quit() override {}
    uint64_t framesPresented() const override { return 0; }
    uint64_t framesShown() const override { return 0; }
    bool latestFrame(std::vector<uint32_t>& out) override {
        std::lock_guard<std::mutex> g(mu);
        out = px;
        return true;
    }
};

std::atomic<int> g_touch_x{-1}, g_touch_y{-1};
std::atomic<bool> g_quit{false};

double now(clockid_t c) {
    timespec t;
    clock_gettime(c, &t);
    return (double)t.tv_sec + (double)t.tv_nsec / 1e9;
}

std::string first_line(const char* path) {
    char b[256] = "";
    if (FILE* f = fopen(path, "r")) {
        if (!fgets(b, sizeof b, f)) b[0] = 0;
        fclose(f);
    }
    b[strcspn(b, "\n")] = 0;
    return b;
}

}  // namespace

extern "C" __attribute__((visibility("default"))) void purplish_core_network_changed(const char* dns) {
    printf("dummy: network changed, DNS %s\n", dns ? dns : "(kept)");
}

// The package tool, as far as the services need it:
//   purplish [options] fake <seconds> <exit status>   a job for ToolService
//   purplish [options] hold <seconds>                 a job that has the device's lock, as a build or an erase does
//   purplish [options] --out F [--hold-lock] plan <device> -- <args>
//                                                     the answer for BootPlan, as `purplish plan` gives it. The lock is
//                                                     <state>/dummy.lock. Device "none:x" is unknown.
extern "C" __attribute__((visibility("default"))) int purplish_tool_main(int argc, char** argv) {
    std::string state = ".", out;
    bool hold_lock = false;
    std::vector<std::string> rest, extra;
    for (int i = 1; i < argc; i++) {
        const std::string a = argv[i];
        if (a == "--") {
            extra.assign(argv + i + 1, argv + argc);
            break;
        }
        if (a == "--headless" || a == "--no-build") continue;
        if (a == "--hold-lock") hold_lock = true;
        else if (a.rfind("--", 0) == 0 && i + 1 < argc) {
            if (a == "--state") state = argv[i + 1];
            if (a == "--out") out = argv[i + 1];
            i++;
        } else rest.push_back(a);
    }
    if (rest.size() == 3 && rest[0] == "fake") {
        fprintf(stderr, "purplish:  50%% fake job of %s s\n", rest[1].c_str());
        usleep((useconds_t)(atof(rest[1].c_str()) * 1e6));
        fprintf(stderr, "purplish: 100%% done\n");
        return atoi(rest[2].c_str());
    }
    mkdir(state.c_str(), 0700);
    auto take = [&]() {
        const int fd = open((state + "/dummy.lock").c_str(), O_RDWR | O_CREAT | O_CLOEXEC, 0644);
        if (fd >= 0 && flock(fd, LOCK_EX | LOCK_NB)) {
            close(fd);
            return -1;
        }
        return fd;
    };
    // Plain names only, so nothing here needs JSON escaping but what a test gives it.
    auto quoted = [](const std::string& s) {
        std::string q = "\"";
        for (char c : s) {
            if (c == '"' || c == '\\') q += '\\';
            q += c;
        }
        return q + "\"";
    };
    auto answer = [&](const std::string& json) {
        FILE* f = out.empty() ? stdout : fopen(out.c_str(), "we");
        if (!f) return;
        fprintf(f, "%s\n", json.c_str());
        if (f != stdout) fclose(f);
        else fflush(f);
    };
    auto refuse = [&](const std::string& why) {
        fprintf(stderr, "purplish: %s\n", why.c_str());
        if (rest.size() && rest[0] == "plan") answer("{\"ok\":false,\"error\":" + quoted(why) + ",\"log\":[]}");
        return 1;
    };
    if (rest.size() == 2 && rest[0] == "hold") {
        const int fd = take();
        if (fd < 0) return refuse("in use");
        fprintf(stderr, "purplish: holding the lock for %s s\n", rest[1].c_str());
        usleep((useconds_t)(atof(rest[1].c_str()) * 1e6));
        close(fd);
        return 0;
    }
    if (rest.size() != 2 || rest[0] != "plan" || rest[1] == "none:x") return refuse("unknown device or command");
    const int fd = take();
    if (fd < 0) return refuse(rest[1] + " is in use");
    std::string args = "\"ios-user\",\"--root\",\"/nowhere\",\"--profile\"," + quoted(rest[1]);
    for (const std::string& a : extra) args += "," + quoted(a);
    const char* gl = getenv("PURPLISH_GL");
    answer("{\"ok\":true,\"error\":\"\",\"device\":" + quoted(rest[1]) + ",\"argv\":[" + args + ",\"/sbin/launchd\"]," +
           "\"env\":{\"PURPLISH_DUMMY_PLAN\":" + quoted(rest[1]) + (gl ? ",\"PURPLISH_GL\":" + quoted(gl) : std::string()) +
           "},\"log\":[\"dummy plan\"]}");
    if (!hold_lock) close(fd);
    return 0;
}

extern "C" __attribute__((visibility("default"))) int purplish_core_main(int argc, char** argv) {
    printf("dummy: pid %d, %d arguments\n", (int)getpid(), argc);
    for (int i = 0; i < argc; i++) printf("dummy: argv[%d] = %s\n", i, argv[i]);
    for (const char* n : {"HOME", "TMPDIR", "PURPLISH_DNS", "PURPLISH_TZ", "PURPLISH_REGION", "PURPLISH_ZONEINFO",
                          "PURPLISH_GUEST_DIR", "PURPLISH_CA_PATH", "PURPLISH_DUMMY_PLAN", "PURPLISH_GL", "PURPLISH_RAM_LIMIT_MB", "IOSUSER_RESTARTED", "IOSUSER_TEST"}) {
        const char* v = getenv(n);
        printf("dummy: %s=%s\n", n, v ? v : "(unset)");
    }
    char cwd[512] = "";
    if (!getcwd(cwd, sizeof cwd)) cwd[0] = 0;
    pthread_attr_t at;
    size_t stack = 0;
    if (!pthread_getattr_np(pthread_self(), &at)) {
        void* base;
        pthread_attr_getstack(&at, &base, &stack);
        pthread_attr_destroy(&at);
    }
    sigset_t blocked;
    pthread_sigmask(SIG_SETMASK, nullptr, &blocked);
    struct sigaction pipe_act{};
    sigaction(SIGPIPE, nullptr, &pipe_act);
    printf("dummy: cwd %s, stack %zu KB, SIGPIPE %s, blocked signals:", cwd, stack >> 10,
           pipe_act.sa_handler == SIG_IGN ? "ignored" : "NOT ignored");
    for (int s = 1; s < 32; s++)
        if (sigismember(&blocked, s)) printf(" %d", s);
    printf("\n");
    fprintf(stderr, "dummy: a line on stderr\n");

    std::string api, heartbeat_s;
    int threads = 4, exit_code = -1, ret = -1;
    double seconds = 0, after = 1, heartbeat = 0;
    bool segv = false, abrt = false, probe = false, exec_self = false;
    for (int i = 1; i < argc; i++) {
        const std::string a = argv[i];
        const char* v = i + 1 < argc ? argv[i + 1] : "";
        if (a == "--api") api = v, i++;
        else if (a == "--threads") threads = atoi(v), i++;
        else if (a == "--seconds") seconds = atof(v), i++;
        else if (a == "--heartbeat") heartbeat = atof(v), i++;
        else if (a == "--exit") exit_code = atoi(v), i++;
        else if (a == "--return") ret = atoi(v), i++;
        else if (a == "--after") after = atof(v), i++;
        else if (a == "--segv") segv = true;
        else if (a == "--abort") abrt = true;
        else if (a == "--probe") probe = true;
        else if (a == "--exec-self") exec_self = true;
    }
    if (ret >= 0) return ret;
    if (probe) purplish_probe(cwd);

    std::vector<std::thread> workers;
    for (int i = 0; i < threads; i++)
        workers.emplace_back([] {
            while (!g_quit) std::this_thread::sleep_for(std::chrono::milliseconds(200));
        });
    printf("dummy: %d worker threads\n", threads);

    std::unique_ptr<host::Display> screen;
    if (!api.empty()) {
        host::api::Config c;
        const size_t colon = api.rfind(':');
        if (colon != std::string::npos) c.host = api.substr(0, colon), c.port = atoi(api.c_str() + colon + 1);
        else c.port = atoi(api.c_str());
        if (const char* t = getenv("PURPLISH_API_TOKEN")) c.token = t;
        c.profile = "dummy";
        c.scale = 2;
        screen = host::api::wrap(std::make_unique<Screen>(), W, H);
        host::api::Hooks hooks;
        auto touched = [](int x, int y) { g_touch_x = x, g_touch_y = y; };
        hooks.input.touches = [touched](const std::vector<host::TouchPoint>& t) {
            for (const auto& p : t) printf("dummy: touch %d %d,%d\n", (int)p.phase, p.x, p.y), touched(p.x, p.y);
        };
        hooks.input.touch = [touched](host::TouchPhase p, int x, int y) {
            printf("dummy: touch %d %d,%d\n", (int)p, x, y), touched(x, y);
        };
        hooks.input.button = [](host::Button b, bool down) { printf("dummy: button %d %d\n", (int)b, (int)down); };
        hooks.savePNG = [](const std::string&) { return false; };
        hooks.quit = [] {
            printf("dummy: api quit\n");
            fflush(stdout);
            host::api::exiting(0, "api quit");
            _exit(0);
        };
        if (!host::api::start(c, std::move(hooks))) {
            fprintf(stderr, "dummy: api: cannot start\n");
            return 1;
        }
    }

    const double t0 = now(CLOCK_MONOTONIC);
    double next_beat = t0;
    std::vector<uint32_t> pic(W * H);
    for (int frame = 0;; frame++) {
        const double t = now(CLOCK_MONOTONIC) - t0;
        if ((exit_code >= 0 || segv || abrt) && t >= after) {
            printf("dummy: ending now (%s)\n", segv ? "segv" : abrt ? "abort" : "exit");
            fflush(stdout);
            if (segv) {
                volatile int* bad = nullptr;
                *bad = 1;
            }
            if (abrt) abort();
            _exit(exit_code);
        }
        if (seconds > 0 && t >= seconds) {
            printf("dummy: --seconds reached\n");
            fflush(stdout);
            _exit(0);
        }
        if (exec_self && t >= after) {
            char exe[512];
            const ssize_t n = readlink("/proc/self/exe", exe, sizeof exe - 1);
            exe[n > 0 ? n : 0] = 0;
            printf("dummy: execv %s\n", exe);
            fflush(stdout);
            for (int fd = 3; fd < 4096; fd++) fcntl(fd, F_SETFD, FD_CLOEXEC);
            execv(exe, argv);
            perror("dummy: execv");
            _exit(125);
        }
        if (heartbeat > 0 && now(CLOCK_MONOTONIC) >= next_beat) {
            next_beat += heartbeat;
            printf("beat t=%.0f mono=%.0f boot=%.0f oom_score_adj=%s\n", t, now(CLOCK_MONOTONIC), now(CLOCK_BOOTTIME),
                   first_line("/proc/self/oom_score_adj").c_str());
        }
        if (screen) {
            const int tx = g_touch_x, ty = g_touch_y, bar = (frame * 8) % H;
            for (int y = 0; y < H; y++) {
                const uint32_t c = 0xff000000u | (uint32_t)(y * 255 / H) << 16 | 0x4000u | (y >= bar && y < bar + 40 ? 0xffu : 0x40u);
                std::fill_n(&pic[(size_t)y * W], W, c);
            }
            if (tx >= 0)
                for (int y = std::max(0, ty - 30); y < std::min(H, ty + 30); y++)
                    for (int x = std::max(0, tx - 30); x < std::min(W, tx + 30); x++) pic[(size_t)y * W + x] = 0xffffffffu;
            screen->present(pic.data(), W);
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(200));
    }
}
