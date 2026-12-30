// host/api.cpp over a real WebSocket: what reaches the input and location hooks when the numbers are out of
// range, the wrong type, or not numbers. The client's input is untrusted.
#ifdef __APPLE__
int main() { return 0; }
#else
#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>

#include <cstdio>
#include <cstring>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

#include "hid/gps.h"
#include "host/api.h"

namespace {

int g_failed = 0, g_checks = 0;
#define CHECK(c, ...) \
    do { \
        g_checks++; \
        if (!(c)) g_failed++, printf("FAIL %s:%d: %s: ", __FILE__, __LINE__, #c), printf(__VA_ARGS__), printf("\n"); \
    } while (0)

struct NoScreen final : host::Display {
    void present(const uint32_t*, int) override {}
    bool savePNG(const std::string&) override { return false; }
    void run() override {}
    void quit() override {}
    uint64_t framesPresented() const override { return 0; }
    uint64_t framesShown() const override { return 0; }
    bool latestFrame(std::vector<uint32_t>& out) override { return out.assign(640 * 1136, 0), true; }
};

std::mutex g_mu;
std::vector<host::MotionSample> g_motion;
std::vector<host::TouchPoint> g_touch;
std::vector<int> g_battery;
std::vector<gps::Fix> g_fix;
int g_cleared = 0;

int g_fd = -1;

bool read_all(void* p, size_t n) {
    for (char* c = (char*)p; n;) {
        const ssize_t r = recv(g_fd, c, n, 0);
        if (r <= 0) return false;
        c += r, n -= (size_t)r;
    }
    return true;
}
bool read_frame(std::string& out) {
    unsigned char h[2];
    if (!read_all(h, 2)) return false;
    size_t len = h[1] & 0x7f;
    if (len == 126 || len == 127) {
        unsigned char x[8];
        const int n = len == 126 ? 2 : 8;
        if (!read_all(x, (size_t)n)) return false;
        len = 0;
        for (int i = 0; i < n; i++) len = len << 8 | x[i];
    }
    out.resize(len);
    return !len || read_all(&out[0], len);
}
void send_text(const std::string& s) {
    std::string f;
    f += (char)0x81;
    if (s.size() < 126) f += (char)(0x80 | s.size());
    else f += (char)(0x80 | 126), f += (char)(s.size() >> 8), f += (char)s.size();
    f.append(4, '\0');   // a zero mask leaves the text as it is
    f += s;
    if (send(g_fd, f.data(), f.size(), MSG_NOSIGNAL) != (ssize_t)f.size()) printf("send failed\n"), g_failed++;
}
// Sends one message and returns the error it drew, "" for none (messages are handled in order).
std::string say(const std::string& json) {
    send_text(json);
    send_text("{\"op\":\"ping\",\"id\":\"sync\"}");
    std::string err, m;
    while (read_frame(m)) {
        if (m.find("\"pong\"") != std::string::npos) return err;
        if (m.find("\"error\"") != std::string::npos) err = m;
    }
    printf("FAIL: connection lost after %s\n", json.c_str()), g_failed++;
    return "lost";
}
bool has(const std::string& s, const char* part) { return s.find(part) != std::string::npos; }

void motion() {
    CHECK(say("{\"op\":\"motion\",\"accel\":[0.25,-1,0.5],\"gyro\":[1,2,3],\"mag\":[10,20,-30]}").empty(), "error");
    CHECK(g_motion.size() == 1, "%zu samples", g_motion.size());
    host::MotionSample m = g_motion.back();
    CHECK(m.hasAccel && m.hasGyro && m.hasMag && m.ax == 0.25f && m.ay == -1 && m.gz == 3 && m.mz == -30, "values");

    say("{\"op\":\"motion\",\"accel\":[1e300,-1e300,17],\"gyro\":[1e40,-99,0],\"mag\":[1e9,-1e9,0]}");
    m = g_motion.back();
    CHECK(m.ax == 16 && m.ay == -16 && m.az == 16, "accel %g %g %g", m.ax, m.ay, m.az);
    CHECK(m.gx == 35 && m.gy == -35, "gyro %g %g", m.gx, m.gy);
    CHECK(m.mx == 5000 && m.my == -5000, "mag %g %g", m.mx, m.my);

    say("{\"op\":\"motion\",\"accel\":[null,0,-1],\"gyro\":[1,2],\"mag\":\"north\"}");
    m = g_motion.back();
    CHECK(!m.hasAccel && !m.hasGyro && !m.hasMag, "a bad sensor was passed on");

    const size_t n = g_motion.size();
    for (const char* v : {"NaN", "nan", "Infinity", "inf", "-inf", "-nan", "1e999", "-1e999", "+1"}) {
        const std::string r = say(std::string("{\"op\":\"motion\",\"accel\":[") + v + ",0,0]}");
        CHECK(has(r, "bad json"), "%s: %s", v, r.c_str());
    }
    CHECK(g_motion.size() == n, "a sample got through");
}

void touch_and_battery() {
    say("{\"op\":\"touch\",\"id\":-1,\"phase\":\"began\",\"x\":1e300,\"y\":-5}");
    CHECK(g_touch.size() == 1 && g_touch.back().x == 639 && g_touch.back().y == 0 && g_touch.back().id == 0, "touch");
    say("{\"op\":\"touch\",\"touches\":[{\"id\":1e300,\"phase\":\"moved\",\"x\":\"a\",\"y\":10.5}]}");
    CHECK(g_touch.back().x == 0 && g_touch.back().y == 10 && g_touch.back().id == (1ull << 53), "touches");
    say("{\"op\":\"battery\",\"percent\":1e300}");
    say("{\"op\":\"battery\",\"percent\":-7}");
    CHECK(g_battery.size() == 2 && g_battery[0] == 100 && g_battery[1] == 0, "battery");
    CHECK(say("{\"op\":\"frame\",\"after\":-1e300}").empty(), "frame");
}

void location() {
    CHECK(has(say("{\"op\":\"location\",\"lat\":1,\"lon\":2}"), "no location here"), "no sink yet");
    gps::api_fix = [](const gps::Fix* f) {
        std::lock_guard<std::mutex> g(g_mu);
        if (f) g_fix.push_back(*f);
        else g_cleared++;
    };
    CHECK(say("{\"op\":\"location\",\"lat\":51.5007,\"lon\":-0.1246,\"accuracy\":25,\"alt\":12}").empty(), "error");
    CHECK(g_fix.size() == 1 && g_fix[0].lat == 51.5007 && g_fix[0].lon == -0.1246 && g_fix[0].accuracy == 25 &&
              g_fix[0].alt == 12 && g_fix[0].speed == -1, "fix");
    for (const char* bad : {"\"lat\":91,\"lon\":0", "\"lat\":0,\"lon\":180.5", "\"lat\":1e300,\"lon\":0", "\"lat\":\"51\",\"lon\":0",
                            "\"lat\":null,\"lon\":0", "\"lat\":10", "\"lon\":10"}) {
        const std::string r = say(std::string("{\"op\":\"location\",") + bad + "}");
        CHECK(has(r, "bad location"), "%s: %s", bad, r.c_str());
    }
    CHECK(g_fix.size() == 1, "a bad place was passed on");
    CHECK(say("{\"op\":\"location\",\"clear\":true}").empty() && g_cleared == 1, "clear");
}

}  // namespace

int main() {
    // A free port: the server only prints the one it picks.
    sockaddr_in a{};
    a.sin_family = AF_INET;
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    socklen_t al = sizeof a;
    int s = socket(AF_INET, SOCK_STREAM, 0);
    if (bind(s, (sockaddr*)&a, sizeof a) || getsockname(s, (sockaddr*)&a, &al)) return perror("bind"), 2;
    close(s);

    host::api::Config cfg;
    cfg.port = ntohs(a.sin_port);
    cfg.token = "t";
    host::api::Hooks hk;
    hk.input.touches = [](const std::vector<host::TouchPoint>& p) { g_touch = p; };
    hk.input.motion = [](const host::MotionSample& m) { g_motion.push_back(m); };
    hk.input.battery = [](int pct, bool, bool) { g_battery.push_back(pct); };
    // wrap() tells the server the screen's size.
    auto display = host::api::wrap(std::make_unique<NoScreen>(), 640, 1136);
    if (!host::api::start(cfg, hk)) return 2;

    g_fd = socket(AF_INET, SOCK_STREAM, 0);
    if (connect(g_fd, (sockaddr*)&a, sizeof a)) return perror("connect"), 2;
    const char* req =
        "GET /?token=t HTTP/1.1\r\nHost: 127.0.0.1\r\nUpgrade: websocket\r\nConnection: Upgrade\r\n"
        "Sec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\nSec-WebSocket-Version: 13\r\n\r\n";
    send(g_fd, req, strlen(req), MSG_NOSIGNAL);
    std::string head;
    for (char c; head.find("\r\n\r\n") == std::string::npos && read_all(&c, 1);) head += c;
    if (head.compare(0, 12, "HTTP/1.1 101")) return printf("handshake: %s\n", head.c_str()), 2;

    motion();
    touch_and_battery();
    location();
    printf("api_input_test: %d checks, %d failed\n", g_checks, g_failed);
    fflush(stdout);
    _exit(g_failed != 0);   // the server's threads are still running
}
#endif
