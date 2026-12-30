// NMEA feed for locationd's CLNmeaLocationProvider (see gps.h).
#include "hid/gps.h"

#include <fcntl.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

#include <atomic>
#include <cerrno>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <ctime>
#include <mutex>
#include <thread>
#include <vector>

#include "kern/kernel.h"

namespace gps {
namespace {
std::mutex g_mu;
Fix g_fix;
bool g_have = false;
std::vector<int> g_socks;   // host ends being fed
std::once_flag g_once;
void (*g_host_start)() = nullptr;

// The values besides the place, kept to what a receiver could report (they also size the NMEA sentences).
Fix sane(Fix f) {
    if (!(f.accuracy >= 0 && f.accuracy <= 100000)) f.accuracy = 10;
    if (!(std::fabs(f.alt) <= 100000)) f.alt = 0;
    if (!(f.speed >= 0 && f.speed <= 100000)) f.speed = -1;
    if (!(f.course >= 0 && f.course <= 360)) f.course = -1;
    return f;
}

void env_fix() {
    const char* e = getenv("PURPLISH_LOCATION");
    if (!e) e = getenv("IOSUSER_LOCATION");
    Fix f;
    if (e && sscanf(e, "%lf,%lf,%lf", &f.lat, &f.lon, &f.accuracy) >= 2 && valid(f)) { g_fix = sane(f); g_have = true; }
}

std::string sentence(const char* body) {
    unsigned c = 0;
    for (const char* p = body; *p; p++) c ^= (unsigned char)*p;
    char b[160];
    snprintf(b, sizeof b, "$%s*%02X\r\n", body, c);
    return b;
}
// ddmm.mmmm / dddmm.mmmm and the hemisphere letter
void dm(double v, bool lat, char* out, size_t n, char* hemi) {
    const long long t = llround(fabs(v) * 600000);   // 0.0001 minutes, rounded once: never "60.0000"
    const int d = (int)(t / 600000);
    const double m = (double)(t % 600000) / 10000;
    snprintf(out, n, lat ? "%02d%07.4f" : "%03d%07.4f", d, m);
    *hemi = lat ? (v >= 0 ? 'N' : 'S') : (v >= 0 ? 'E' : 'W');
}
std::string nmea(const Fix& f) {
    time_t now = time(nullptr);
    struct tm t;
    gmtime_r(&now, &t);
    char hms[16], dmy[16], la[16], lo[16], ns, ew, b[160];
    strftime(hms, sizeof hms, "%H%M%S.00", &t);
    strftime(dmy, sizeof dmy, "%d%m%y", &t);
    dm(f.lat, true, la, sizeof la, &ns);
    dm(f.lon, false, lo, sizeof lo, &ew);
    double hdop = f.accuracy > 0 ? f.accuracy / 5 : 1;
    snprintf(b, sizeof b, "GPGGA,%s,%s,%c,%s,%c,1,08,%.1f,%.1f,M,0.0,M,,", hms, la, ns, lo, ew, hdop, f.alt);
    std::string s = sentence(b);
    double knots = f.speed >= 0 ? f.speed * 1.943844 : 0, course = f.course >= 0 ? f.course : 0;
    snprintf(b, sizeof b, "GPRMC,%s,A,%s,%c,%s,%c,%.1f,%.1f,%s,,,A", hms, la, ns, lo, ew, knots, course, dmy);
    return s + sentence(b);
}

void feeder() {
    while (true) {
        std::this_thread::sleep_for(std::chrono::seconds(1));
        std::lock_guard<std::mutex> g(g_mu);
        if (!g_have || g_socks.empty()) continue;
        std::string s = nmea(g_fix);
        for (size_t i = 0; i < g_socks.size();) {
#ifdef __APPLE__
            ssize_t n = send(g_socks[i], s.data(), s.size(), 0);   // SO_NOSIGPIPE, set in open_hook
#else
            ssize_t n = send(g_socks[i], s.data(), s.size(), MSG_NOSIGNAL);   // reader gone: EPIPE, not SIGPIPE
#endif
            if (n < 0 && errno != EAGAIN && errno != EWOULDBLOCK) { close(g_socks[i]); g_socks.erase(g_socks.begin() + (long)i); continue; }
            i++;
        }
    }
}
}  // namespace

void set_fix(const Fix& f) {
    if (!valid(f)) return;
    std::lock_guard<std::mutex> g(g_mu);
    g_fix = sane(f);
    g_have = true;
}
void clear_fix() { std::lock_guard<std::mutex> g(g_mu); g_have = false; }
bool has_fix() { std::lock_guard<std::mutex> g(g_mu); return g_have; }
bool get_fix(Fix& out) { std::lock_guard<std::mutex> g(g_mu); if (g_have) out = g_fix; return g_have; }
void set_host_start(void (*fn)()) { g_host_start = fn; }
bool in_use() {
    std::lock_guard<std::mutex> g(g_mu);
    for (size_t i = 0; i < g_socks.size();) {   // an end the guest closed: POLLHUP (the feeder only sees it with a fix)
        pollfd p{g_socks[i], 0, 0};
        if (poll(&p, 1, 0) > 0 && (p.revents & (POLLHUP | POLLERR | POLLNVAL))) {
            close(g_socks[i]);
            g_socks.erase(g_socks.begin() + (long)i);
        } else i++;
    }
    return !g_socks.empty();
}
namespace {
[[maybe_unused]] const bool g_api = (api_fix = [](const Fix* f) { f ? set_fix(*f) : clear_fix(); }, true);
}

bool open_hook(kern::Kernel& k, const std::string& path, int flags, kern::Ret& r) {
    if (path != kDevice) return false;
    int sv[2];
    if (socketpair(AF_UNIX, SOCK_STREAM, 0, sv) < 0) { r = kern::Ret::fail(errno); return true; }
#ifdef SO_NOSIGPIPE
    int one = 1;
    setsockopt(sv[1], SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof one);   // reader gone: EPIPE, not a host SIGPIPE
#endif
    fcntl(sv[1], F_SETFL, O_NONBLOCK);
    fcntl(sv[1], F_SETFD, FD_CLOEXEC);
    std::call_once(g_once, [] {
        { std::lock_guard<std::mutex> g(g_mu); if (!g_have) env_fix(); }
        if (g_host_start) g_host_start();
        std::thread(feeder).detach();
    });
    { std::lock_guard<std::mutex> g(g_mu); g_socks.push_back(sv[1]); }
    int gfd = k.new_fd(sv[0], (flags & 0x1000000) != 0 /* O_CLOEXEC */);
    if (k.trace) fprintf(stderr, "[gps] %d open %s = %d (fix %s)\n", k.task().pid, path.c_str(), gfd, has_fix() ? "yes" : "none yet");
    r = kern::Ret::ok(gfd);
    return true;
}
}  // namespace gps
