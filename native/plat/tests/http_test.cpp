// plat/http.h (libcurl) and the ipsw range reader over it. Run through the server:
//   python3 native/plat/tests/http_test_server.py <build>/http_test [--public] [--ipsw FILE]...
// Linux only: Apple keeps NSURLSession.
#ifdef __APPLE__
#include <cstdio>
int main() { puts("http_test: Linux only (Apple uses ipsw/http_dev.mm)"); return 0; }
#else
#include "ipsw/ipsw.h"
#include "plat/http.h"
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <thread>
#include <unistd.h>

namespace http = plat::http;

static std::atomic<int> g_pass{0}, g_fail{0};
#define CHECK(c, ...)                                                        \
    do {                                                                     \
        if (c) ++g_pass;                                                     \
        else {                                                               \
            ++g_fail;                                                        \
            printf("FAIL %s:%d %s | ", __FILE__, __LINE__, #c);              \
            printf(__VA_ARGS__);                                             \
            printf("\n");                                                    \
        }                                                                    \
    } while (0)

static std::string g_http, g_https_port, g_ca, g_tmp;

// Byte i of every generated body is g_pat[i % PAT_LEN] (the server makes the same table).
constexpr size_t PAT_LEN = 65537;
static unsigned char g_pat[PAT_LEN];
static void make_pattern() {
    uint32_t x = 1;
    for (auto& b : g_pat) { x = x * 1103515245u + 12345u; b = (x >> 16) & 0xFF; }
}
static bool is_pattern(const void* data, size_t n, uint64_t off) {
    const unsigned char* p = (const unsigned char*)data;
    while (n) {
        size_t at = off % PAT_LEN, take = std::min(n, PAT_LEN - at);
        if (memcmp(p, g_pat + at, take)) return false;
        p += take; off += take; n -= take;
    }
    return true;
}

static double now_s() {
    return std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count();
}
static long vm_kb(const char* field) {
    FILE* f = fopen("/proc/self/status", "r");
    if (!f) return -1;
    char line[256];
    long v = -1;
    while (fgets(line, sizeof line, f))
        if (!strncmp(line, field, strlen(field))) v = atol(line + strlen(field) + 1);
    fclose(f);
    return v;
}
static http::Request req(const std::string& path, int64_t from = -1, int64_t to = -1) {
    http::Request r;
    r.url = path[0] == '/' ? g_http + path : path;
    r.range_from = from;
    r.range_to = to;
    r.timeout_s = 20;
    return r;
}
static int stat_of(const char* name) {
    http::Response r = http::fetch(req("/stats"));
    size_t p = r.body.find(std::string(name) + "=");
    return p == std::string::npos ? -1 : atoi(r.body.c_str() + p + strlen(name) + 1);
}
static bool starts(const std::string& s, const char* p) { return s.rfind(p, 0) == 0; }
#define ERR r.error.c_str()
#define ST r.status

static void test_memory() {   // first: the peak must not be hidden by earlier allocations
    const uint64_t size = 1ull << 30;
    http::Client c;
    c.fetch(req("/data?size=1000000"), [](const void*, size_t) { return true; });
    long before = vm_kb("VmHWM");
    uint64_t done = 0;
    size_t calls = 0, largest = 0;
    bool good = true;
    double t = now_s();
    http::Response r = c.fetch(req("/data?size=" + std::to_string(size)), [&](const void* d, size_t n) {
        good = good && is_pattern(d, n, done);
        done += n; ++calls; largest = std::max(largest, n);
        return true;
    });
    long grew = vm_kb("VmHWM") - before;
    printf("1 GiB body: %.1f s, %zu pieces, largest %zu, peak memory grew %ld KiB\n", now_s() - t, calls, largest, grew);
    CHECK(r.status == 200 && done == size && good, "status %ld %s done %llu", ST, ERR, (unsigned long long)done);
    CHECK(r.body.empty(), "body %zu", r.body.size());
    CHECK(grew >= 0 && grew < 16 * 1024, "grew %ld KiB", grew);

    // The range reader, one big read into the caller's buffer and many small ones.
    std::string err;
    ipsw::DevPtr d = ipsw::open_http(g_http + "/data?size=" + std::to_string(size), &err);
    CHECK(d && d->size() == size, "%s", err.c_str());
    if (!d) return;
    before = vm_kb("VmHWM");
    std::vector<uint8_t> buf(1 << 16);
    bool ok = true;
    for (uint64_t off = 0; off < (256ull << 20); off += buf.size())
        ok = ok && d->read(off, buf.data(), buf.size()) && is_pattern(buf.data(), buf.size(), off);
    grew = vm_kb("VmHWM") - before;
    printf("range reader, 256 MiB in 64 KiB reads: peak memory grew %ld KiB\n", grew);
    CHECK(ok && grew < 8 * 1024, "ok %d grew %ld", ok, grew);
}

static void test_basic() {
    http::Client c;
    auto r = c.fetch(req("/data?size=100000"));
    CHECK(r.status == 200 && r.error.empty(), "%ld %s", ST, ERR);
    CHECK(r.body.size() == 100000 && is_pattern(r.body.data(), r.body.size(), 0), "size %zu", r.body.size());
    CHECK(r.header("content-length") == "100000" && r.header("etag") == "\"v1\"", "headers");
    r = c.fetch(req("/data?size=0"));
    CHECK(r.status == 200 && r.body.empty(), "empty file: %ld %s", ST, ERR);

    r = c.fetch(req("/echo"));
    CHECK(r.body.find("user-agent: curl/") != std::string::npos, "%s", r.body.c_str());
    CHECK(r.header("x-test-header") == "Mixed Case", "[%s]", r.header("x-test-header").c_str());
    CHECK(r.body.find("accept-encoding:") != std::string::npos, "%s", r.body.c_str());
    auto q = req("/echo");
    q.method = "POST";
    q.body = "hello=1";
    q.headers = {{"User-Agent", "Thing/1"}, {"X-Mine", "a b"}, {"X-Empty", ""}};
    r = c.fetch(q);
    CHECK(r.body.find("method=POST") != std::string::npos && r.body.find("body=hello=1") != std::string::npos, "%s", r.body.c_str());
    CHECK(r.body.find("user-agent: Thing/1") != std::string::npos && r.body.find("x-mine: a b") != std::string::npos, "%s", r.body.c_str());
    CHECK(r.body.find("x-empty: \n") != std::string::npos && r.body.find("expect:") == std::string::npos, "%s", r.body.c_str());
    q.method = "PUT";
    r = c.fetch(q);
    CHECK(r.body.find("method=PUT") != std::string::npos && r.body.find("body=hello=1") != std::string::npos, "%s", r.body.c_str());
    r = c.fetch(req("/echo"));   // nothing of the POST is left on the handle
    CHECK(r.body.find("method=GET") != std::string::npos && r.body.find("x-mine") == std::string::npos, "%s", r.body.c_str());

    q = req("/echo");
    q.headers = {{"X-A", "1\r\nX-Injected: 2"}};
    r = c.fetch(q);
    CHECK(r.status == 0 && r.error == "bad request", "%ld %s", ST, ERR);
    r = c.fetch(req("/data?size=10", 5, 2));
    CHECK(r.status == 0 && r.error == "bad request", "%ld %s", ST, ERR);
    r = c.fetch(req("file:///etc/hostname"));
    CHECK(r.status == 0 && r.body.empty(), "file: %ld %s", ST, r.body.c_str());
    r = c.fetch(req("ftp://127.0.0.1:1/x"));
    CHECK(r.status == 0, "ftp %ld", ST);
    r = c.fetch(req("http://127.0.0.1:1/x"));
    CHECK(r.status == 0 && !r.error.empty(), "refused: %ld %s", ST, ERR);
    r = c.fetch(req("http://no-such-host.invalid/x"));
    CHECK(r.status == 0 && !r.error.empty(), "dns: %ld %s", ST, ERR);

    q = req("/data?size=5000");
    q.method = "HEAD";
    r = c.fetch(q);
    CHECK(r.status == 200 && r.body.empty() && r.header("content-length") == "5000", "HEAD %ld %s", ST, ERR);
    q.range_from = 10;
    q.range_to = 19;
    r = c.fetch(q);
    CHECK(r.status == 206 && r.header("content-range") == "bytes 10-19/5000", "ranged HEAD %ld %s", ST, ERR);
}

static void test_ranges() {
    http::Client c;
    auto r = c.fetch(req("/data?size=200000", 1000, 70999));
    CHECK(r.status == 206 && r.body.size() == 70000 && is_pattern(r.body.data(), r.body.size(), 1000), "%ld %s", ST, ERR);
    r = c.fetch(req("/data?size=200000", 199000));
    CHECK(r.status == 206 && r.body.size() == 1000 && is_pattern(r.body.data(), 1000, 199000), "open end: %ld %s", ST, ERR);
    r = c.fetch(req("/data?size=200000", 199000, 999999));
    CHECK(r.status == 206 && r.body.size() == 1000, "past end: %ld %s", ST, ERR);
    r = c.fetch(req("/data?size=200000", 200000, 200010));
    CHECK(r.status == 416 && r.error.empty(), "beyond: %ld %s", ST, ERR);
    r = c.fetch(req("/data?size=300&mode=ignore", 0));
    CHECK(r.status == 200 && r.body.size() == 300, "bytes=0- answered 200: %ld %s", ST, ERR);

    struct { const char* mode; const char* error; } bad[] = {
        {"ignore", "range: server ignored Range (HTTP 200)"}, {"badcr", "range: bad Content-Range"},
        {"short_cl", "range: body shorter"}, {"short_chunked", "range: body shorter"},
        {"long", "range: body longer"}, {"gzip206", "range: compressed"}, {"short_close", ""}};
    for (auto& b : bad)
        for (int with_sink = 0; with_sink < 2; ++with_sink) {
            size_t sunk = 0;
            http::Sink sink;
            if (with_sink) sink = [&](const void*, size_t n) { sunk += n; return true; };
            r = c.fetch(req("/data?size=300000&mode=" + std::string(b.mode), 100, 100099), sink);
            CHECK(r.status == 0 && r.body.empty() && starts(r.error, b.error) && !r.error.empty(), "%s: %ld %s", b.mode, ST, ERR);
            if (!strcmp(b.mode, "ignore") || !strcmp(b.mode, "badcr")) CHECK(sunk == 0, "%s: sink got %zu", b.mode, sunk);
        }
    // Ignored Range on a huge file stops at once.
    double t = now_s();
    r = c.fetch(req("/data?size=2000000000&mode=ignore", 0, 0));
    CHECK(r.status == 0 && now_s() - t < 2, "%.1f s %s", now_s() - t, ERR);

    // Resume by hand after a dropped connection.
    std::string got;
    auto sink = [&](const void* d, size_t n) { got.append((const char*)d, n); return true; };
    r = c.fetch(req("/data?size=400000&mode=drop&key=hand", 0, 399999), sink);
    CHECK(r.status == 0 && got.size() == 200000 && r.header("etag") == "\"v1\"", "drop: %ld %zu %s", ST, got.size(), ERR);
    r = c.fetch(req("/data?size=400000&mode=drop&key=hand", (int64_t)got.size(), 399999), sink);
    CHECK(r.status == 206 && got.size() == 400000 && is_pattern(got.data(), got.size(), 0), "resume: %ld %s", ST, ERR);
}

static void test_redirects_and_status() {
    http::Client c;
    for (int code : {301, 302, 303, 307, 308}) {
        auto r = c.fetch(req("/redirect?code=" + std::to_string(code) + "&to=/data%3Fsize%3D500", 10, 19));
        CHECK(r.status == 206 && r.body.size() == 10 && is_pattern(r.body.data(), 10, 10), "%d: %ld %s", code, ST, ERR);
        CHECK(r.header("x-hop").empty(), "%d: headers of the redirect leaked", code);
    }
    auto q = req("/redirect?code=303&to=/echo");
    q.method = "POST";
    q.body = "x";
    auto r = c.fetch(q);
    CHECK(r.body.find("method=GET") != std::string::npos, "303 POST: %s %s", r.body.c_str(), ERR);
    q = req("/redirect?code=307&to=/echo");
    q.method = "POST";
    q.body = "x";
    r = c.fetch(q);
    CHECK(r.body.find("method=POST") != std::string::npos && r.body.find("body=x") != std::string::npos, "307 POST: %s", r.body.c_str());
    r = c.fetch(req("/loop"));
    CHECK(r.status == 0 && !r.error.empty(), "loop: %ld %s", ST, ERR);
    r = c.fetch(req("/redirect?to=file:///etc/hostname"));
    CHECK(r.status == 0 && r.body.empty(), "to file: %ld %s", ST, r.body.c_str());
    r = c.fetch(req("/cookie-set"));
    CHECK(r.body.find("cookie: t=12") != std::string::npos, "%s", r.body.c_str());

    size_t sunk = 0;
    auto sink = [&](const void*, size_t n) { sunk += n; return true; };
    r = c.fetch(req("/status?code=404"), sink);
    CHECK(r.status == 404 && r.error.empty() && sunk == 0 && r.body == std::string(32, 'E'), "404: %ld %zu %zu", ST, sunk, r.body.size());
    r = c.fetch(req("/status?code=503&size=5000000"), sink);
    CHECK(r.status == 503 && sunk == 0 && r.body.size() == (1u << 20), "503: %ld body %zu", ST, r.body.size());
    r = c.fetch(req("/status?code=503&size=5000000"));
    CHECK(r.status == 503 && r.body.size() == 5000000, "503 no sink: %zu", r.body.size());
    int tries = 0;
    do { r = c.fetch(req("/flaky?n=2&key=a")); ++tries; } while (r.status == 503 && tries < 5);
    CHECK(r.status == 200 && r.body == "fine" && tries == 3, "flaky: %ld after %d", ST, tries);
}

static void test_encodings() {
    http::Client c;
    auto r = c.fetch(req("/chunked?size=100000"));
    CHECK(r.status == 200 && r.body.size() == 100000 && is_pattern(r.body.data(), r.body.size(), 0), "chunked %ld %s", ST, ERR);
    // A whole-body download cut off by the server, with a length and chunked.
    for (const char* path : {"/cut?size=300000", "/cut?size=300000&chunked=1"}) {
        r = c.fetch(req(path));
        CHECK(r.status == 0 && r.body.empty() && !r.error.empty(), "%s: %ld %zu %s", path, ST, r.body.size(), ERR);
    }
}

static void test_compression() {
    http::Client c;
    auto whole = [](const std::string& b, size_t n) { return b.size() == n && is_pattern(b.data(), n, 0); };
    auto get = [&](const std::string& path, bool compressed, const http::Sink& sink = {}) {
        auto q = req(path);
        q.compressed = compressed;
        return c.fetch(q, sink);
    };
    auto r = get("/gzip?size=300000", false);
    CHECK(r.status == 200 && whole(r.body, 300000) && r.header("content-encoding").empty(), "plain: %ld %s", ST, ERR);
    CHECK(r.header("x-seen-accept-encoding") == "identity", "[%s]", r.header("x-seen-accept-encoding").c_str());
    r = get("/gzip?size=300000", true);
    CHECK(r.status == 200 && whole(r.body, 300000) && r.header("content-encoding") == "gzip", "gzip: %ld %zu %s", ST, r.body.size(), ERR);
    CHECK(r.header("x-seen-accept-encoding") == "gzip", "[%s]", r.header("x-seen-accept-encoding").c_str());
    auto q = req("/gzip?size=30000", 0, 99);
    q.compressed = true;
    r = c.fetch(q);
    CHECK(r.header("x-seen-accept-encoding") == "identity", "ranged: [%s]", r.header("x-seen-accept-encoding").c_str());

    for (const char* ok : {"/gzip?size=300000&force=1", "/gzip?size=300000&enc=deflate&force=1", "/gzip?size=300000&multi=1&force=1",
                           "/gzip?size=300000&chunked=1&force=1", "/gzip?size=0&force=1", "/gzip?size=300000&enc=x-gzip&force=1"})
        for (bool compressed : {false, true}) {
            r = get(ok, compressed);
            CHECK(r.status == 200 && whole(r.body, strstr(ok, "size=0&") ? 0 : 300000), "%s: %ld %zu %s", ok, ST, r.body.size(), ERR);
        }
    for (const char* bad : {"/gzip?size=300000&cut=1", "/gzip?size=300000&cut=1&chunked=1", "/gzip?size=300000&enc=deflate&cut=1",
                            "/gzip?size=300000&multi=1&cut=1", "/gzip?size=300000&empty=1", "/gzip?size=300000&enc=br",
                            "/gzip?size=300000&cut=1&code=404"})
        for (bool compressed : {false, true}) {
            std::string path = bad + std::string(compressed ? "" : "&force=1");
            size_t sunk = 0;
            r = get(path, compressed);
            CHECK(r.status == 0 && r.body.empty() && starts(r.error, "compressed body"), "%s: %ld %zu %s", path.c_str(), ST, r.body.size(), ERR);
            r = get(path, compressed, [&](const void*, size_t n) { sunk += n; return true; });
            CHECK(r.status == 0 && starts(r.error, "compressed body"), "%s, sink: %ld %s", path.c_str(), ST, ERR);
        }
    uint64_t done = 0;
    size_t largest = 0;
    bool good = true;
    r = get("/gzip?size=20000000", true, [&](const void* d, size_t n) {
        good = good && is_pattern(d, n, done);
        done += n; largest = std::max(largest, n);
        return true;
    });
    CHECK(r.status == 200 && good && done == 20000000 && largest <= (64u << 10), "20 MB gzip: %ld %llu %zu %s", ST, (unsigned long long)done, largest, ERR);
    r = get("/gzip?size=20000000", true, [](const void*, size_t) { return false; });
    CHECK(r.status == 0 && r.error == "aborted by sink", "%s", ERR);
    q = req("/gzip?size=1000&force=1");
    q.method = "HEAD";
    r = c.fetch(q);
    CHECK(r.status == 200 && r.body.empty(), "HEAD of a gzip file: %ld %s", ST, ERR);
}

// A cancel flag raised from another thread after a second, while the server says nothing.
static void test_cancel() {
    for (const char* path : {"/slow?delay=8", "/stall?size=200000&delay=8"}) {
        http::Client c;
        std::atomic<bool> stop{false};
        auto q = req(path);
        q.cancel = [&] { return stop.load(); };
        std::thread t([&] { sleep(1); stop = true; });
        double start = now_s();
        auto r = c.fetch(q, [](const void*, size_t) { return true; });
        double took = now_s() - start;
        t.join();
        CHECK(r.status == 0 && r.error == "cancelled" && took >= 0.9 && took < 2.5, "%s: %.2f s %s", path, took, ERR);
        printf("cancel after 1 s, %s: returned at %.2f s\n", path, took);
        r = c.fetch(req("/data?size=100"));
        CHECK(r.status == 200 && r.body.size() == 100, "after cancel: %ld %s", ST, ERR);
    }
    int before = stat_of("connections");
    auto q = req("/data?size=100");
    q.cancel = [] { return true; };
    auto r = http::fetch(q);
    CHECK(r.status == 0 && r.error == "cancelled" && stat_of("connections") - before == 1, "cancelled before starting: %s", ERR);
    q.cancel = []() -> bool { throw 1; };
    r = http::fetch(q);
    CHECK(r.status == 0 && r.error == "cancelled", "throwing cancel: %s", ERR);
    q.cancel = [] { return false; };
    r = http::fetch(q);
    CHECK(r.status == 200, "%ld %s", ST, ERR);
}

static void test_timeouts_and_cancel() {
    http::Client c;
    auto q = req("/slow?delay=6");
    q.timeout_s = 2;
    double t = now_s();
    auto r = c.fetch(q);
    double took = now_s() - t;
    CHECK(r.status == 0 && starts(r.error, "timed out") && took >= 1.9 && took < 4.5, "slow: %.1f s %s", took, ERR);
    q = req("/stall?size=200000&delay=8");
    q.timeout_s = 2;
    size_t sunk = 0;
    t = now_s();
    r = c.fetch(q, [&](const void*, size_t n) { sunk += n; return true; });
    took = now_s() - t;
    CHECK(r.status == 0 && starts(r.error, "timed out") && sunk == 100000 && took < 4.5, "stall: %.1f s %zu %s", took, sunk, ERR);
    q = req("/trickle?n=10&every=0.5");   // 5 s in all, never 2 s without a byte
    q.timeout_s = 2;
    r = c.fetch(q);
    CHECK(r.status == 200 && r.body.size() == 10, "trickle: %ld %s", ST, ERR);
    q = req("/data?size=3000000");   // a slow sink does not count against the server
    q.timeout_s = 1;
    bool slept = false;
    r = c.fetch(q, [&](const void*, size_t) { if (!slept) { slept = true; sleep(3); } return true; });
    CHECK(r.status == 200, "slow sink: %ld %s", ST, ERR);

    t = now_s();
    int calls = 0;
    r = c.fetch(req("/data?size=2000000000"), [&](const void*, size_t) { ++calls; return false; });
    took = now_s() - t;
    CHECK(r.status == 0 && r.error == "aborted by sink" && calls == 1 && took < 1, "cancel: %d calls %.2f s %s", calls, took, ERR);
    r = c.fetch(req("/data?size=100"));
    CHECK(r.status == 200 && r.body.size() == 100, "after cancel: %ld %s", ST, ERR);
    r = c.fetch(req("/data?size=100"), [](const void*, size_t) -> bool { throw 1; });
    CHECK(r.status == 0, "throwing sink: %ld %s", ST, ERR);
}

static void test_connections() {
    int before = stat_of("connections");
    {
        http::Client c;
        for (int i = 0; i < 10; ++i) c.fetch(req("/data?size=1000", i, i + 9));
    }
    int used = stat_of("connections") - before - 1;   // the second /stats made its own
    CHECK(used == 1, "10 requests on one client used %d connections", used);

    http::Client c;
    for (int i = 0; i < 3; ++i) {
        auto r = c.fetch(req("/silent-close"));
        CHECK(r.status == 200 && r.body == "ok", "dead connection reused: %ld %s", ST, ERR);
        usleep(100000);
    }

    before = stat_of("connections");
    std::string err;
    ipsw::DevPtr d = ipsw::open_http(g_http + "/data?size=20000000", &err);
    std::vector<uint8_t> b(100);
    for (int i = 0; d && i < 15; ++i) d->read((uint64_t)i * 1100000, b.data(), b.size());
    used = stat_of("connections") - before - 1;
    CHECK(d && used == 1, "range reader used %d connections", used);

    std::vector<std::thread> threads;
    std::atomic<int> good{0};
    for (int i = 0; i < 8; ++i)
        threads.emplace_back([i, &good] {
            http::Client mine;
            for (int k = 0; k < 10; ++k) {
                int64_t from = i * 100000 + k * 7777, to = from + 300000 + i;
                auto r = mine.fetch(req("/data?size=5000000", from, to));
                if (r.status == 206 && r.body.size() == size_t(to - from + 1) && is_pattern(r.body.data(), r.body.size(), from)) ++good;
                auto s = http::fetch(req("/data?size=1234"));
                if (s.status == 200 && s.body.size() == 1234) ++good;
            }
        });
    for (auto& t : threads) t.join();
    CHECK(good == 160, "8 clients in parallel: %d of 160", (int)good);
}

static void test_range_reader() {
    std::string err;
    const uint64_t size = 5000000;
    auto url = [&](const std::string& extra) { return g_http + "/data?size=" + std::to_string(size) + extra; };
    ipsw::DevPtr d = ipsw::open_http(url(""), &err);
    CHECK(d && d->size() == size, "%s", err.c_str());
    if (!d) return;
    std::vector<uint8_t> b(3 << 20);
    struct { uint64_t off; size_t len; } reads[] = {{0, 30}, {30, 100}, {size - 22, 22}, {1000000, 2000000}, {size - (3 << 20), 3 << 20}, {5, 1 << 20}, {123456, 0}};
    for (auto& rd : reads)
        CHECK(d->read(rd.off, b.data(), rd.len) && is_pattern(b.data(), rd.len, rd.off), "read %llu+%zu", (unsigned long long)rd.off, rd.len);
    CHECK(!d->read(size - 1, b.data(), 2), "past the end");
    CHECK(!d->read(~0ull - 1, b.data(), 4), "offset overflow");

    auto try_read = [&](const std::string& extra, size_t len, double* took) {
        ipsw::DevPtr x = ipsw::open_http(url(extra), &err);
        if (!x) { CHECK(false, "open %s: %s", extra.c_str(), err.c_str()); return false; }
        std::vector<uint8_t> v(len);
        double t = now_s();
        bool ok = x->read(1000, v.data(), len);
        if (took) *took = now_s() - t;
        if (ok) CHECK(is_pattern(v.data(), len, 1000), "wrong bytes accepted: %s", extra.c_str());
        return ok;
    };
    double took = 0;
    int drops = stat_of("drops");
    CHECK(try_read("&mode=drop&key=r1", 500000, nullptr), "one drop, small read");
    CHECK(try_read("&mode=drop&n=1&key=r2", 3000000, nullptr), "one drop, large read");
    CHECK(try_read("&mode=dropalways&chunk=200000&key=r3", 3000000, nullptr), "a drop every 200 kB");
    CHECK(stat_of("drops") - drops >= 16, "drops seen: %d", stat_of("drops") - drops);
    CHECK(!try_read("&mode=dropalways&chunk=1000&key=r4", 500000, &took), "a drop every 1000 bytes must give up");
    CHECK(took < 10, "gave up after %.1f s", took);
    CHECK(try_read("&mode=503&n=2&key=r5", 1000, &took) && took >= 1.4, "503 twice then fine (%.1f s)", took);
    CHECK(!try_read("&mode=503&n=100&key=r6", 1000, &took), "503 for good");
    CHECK(took >= 2.9 && took < 6, "4 attempts took %.1f s", took);
    CHECK(try_read("&mode=mirror&key=r7", 1000, nullptr), "one odd mirror");
    for (const char* mode : {"etag", "lm", "total", "badcr", "short_cl", "short_chunked", "long", "gzip206", "404"})
        CHECK(!try_read("&mode=" + std::string(mode) + "&key=c", 100000, nullptr), "%s accepted", mode);

    const char* expect[][2] = {{"&mode=ignore", "server does not support range requests (HTTP 200)"},
                               {"&mode=404all", "server does not support range requests (HTTP 404)"},
                               {"&mode=503all", "server does not support range requests (HTTP 503)"}};
    for (auto& e : expect) {
        err.clear();
        CHECK(!ipsw::open_http(url(e[0]), &err) && err == e[1], "%s: %s", e[0], err.c_str());
    }
    CHECK(!ipsw::open_http("http://127.0.0.1:1/x", &err) && starts(err, "server does not support range requests (HTTP 0): "), "%s", err.c_str());
    CHECK(!ipsw::open_http("", &err) && err == "bad url", "%s", err.c_str());
    CHECK(!ipsw::open_http(g_http + "/data?size=0", &err), "empty remote file");
    CHECK(ipsw::open_http(g_http + "/redirect?to=/data%3Fsize%3D10", &err) != nullptr, "%s", err.c_str());

    std::string body = "junk";
    CHECK(ipsw::http_fetch(g_http + "/data?size=999", &body) == 200 && body.size() == 999, "http_fetch %zu", body.size());
    CHECK(ipsw::http_fetch(g_http + "/status?code=404", &body) == 404 && body.size() == 32, "http_fetch 404 %zu", body.size());
    CHECK(ipsw::http_fetch("http://127.0.0.1:1/x", &body) == 0 && body.empty(), "http_fetch refused");
    CHECK(ipsw::http_fetch(g_http + "/echo", &body, "PurplishStore/1.0") == 200 && body.find("user-agent: PurplishStore/1.0") != std::string::npos, "%s", body.c_str());
}

static void test_https(bool pub) {
    std::string good = "https://localhost:" + g_https_port, wrong = "https://127.0.0.1:" + g_https_port;
    http::Client c;
    auto r = c.fetch(req(good + "/data?size=100"));
    CHECK(r.status == 0 && !r.error.empty(), "unknown CA accepted: %ld", ST);
    printf("unknown CA: %s\n", ERR);
    http::set_ca_file(g_ca);
    r = c.fetch(req(good + "/data?size=100000"));
    CHECK(r.status == 200 && is_pattern(r.body.data(), r.body.size(), 0) && r.body.size() == 100000, "%ld %s", ST, ERR);
    r = c.fetch(req(good + "/data?size=100000", 50, 99));
    CHECK(r.status == 206 && r.body.size() == 50, "%ld %s", ST, ERR);
    r = c.fetch(req(wrong + "/data?size=100"));
    CHECK(r.status == 0 && r.body.empty(), "wrong host name accepted: %ld", ST);
    printf("wrong host: %s\n", ERR);
    r = c.fetch(req(good + "/redirect?to=" + g_http + "/data%3Fsize%3D10"));
    CHECK(r.status == 0 && r.body.empty(), "https to http followed: %ld %s", ST, ERR);
    r = c.fetch(req("/redirect?to=" + good + "/data%3Fsize%3D10"));
    CHECK(r.status == 200 && r.body.size() == 10, "http to https: %ld %s", ST, ERR);
    for (int i = 0; i < 3; ++i) {
        r = c.fetch(req(good + "/silent-close"));
        CHECK(r.status == 200 && r.body == "ok", "dead TLS connection reused: %ld %s", ST, ERR);
        usleep(100000);
    }
    std::string err;
    ipsw::DevPtr d = ipsw::open_http(good + "/data?size=3000000", &err);
    std::vector<uint8_t> b(2000000);
    CHECK(d && d->read(500, b.data(), b.size()) && is_pattern(b.data(), b.size(), 500), "range reader over TLS: %s", err.c_str());

    http::set_ca_file(g_tmp + "/no-such-file.pem");
    r = c.fetch(req(good + "/data?size=100"));
    CHECK(r.status == 0, "missing CA file must fail: %ld", ST);
    http::set_ca_file("");
    r = c.fetch(req(good + "/data?size=100"));
    CHECK(r.status == 0, "trust from the old CA file was kept: %ld", ST);

    if (pub) {
        auto q = req("https://example.com/");
        q.method = "HEAD";
        r = http::fetch(q);
        CHECK(r.status == 200, "public site, built-in CA: %ld %s", ST, ERR);
        printf("public https, built-in CA: %ld\n", ST);
        http::set_ca_file(g_ca);   // then the system's certificates must not count
        r = http::fetch(q);
        CHECK(r.status == 0, "CA file is not the only source: %ld", ST);
        printf("public https, CA file set to the test CA: %s\n", ERR);
        http::set_ca_file("");
    }
}

// The listing and some members over HTTP against the same file read directly.
static std::string slurp_hash(const std::string& path, uint64_t* size) {
    FILE* f = fopen(path.c_str(), "rb");
    if (!f) return "";
    std::vector<char> b(1 << 20);
    uint64_t h = 1469598103934665603ull, total = 0;
    size_t n;
    while ((n = fread(b.data(), 1, b.size(), f)) > 0) {
        for (size_t i = 0; i < n; ++i) h = (h ^ (unsigned char)b[i]) * 1099511628211ull;
        total += n;
    }
    fclose(f);
    *size = total;
    return std::to_string(h);
}

static void test_ipsw(const std::string& path, const std::string& url) {
    std::string err;
    ipsw::Zip local, remote;
    CHECK(local.open(path, &err), "local: %s", err.c_str());
    ipsw::DevPtr dev = ipsw::open_http(url, &err);
    CHECK(dev && remote.open(dev, &err), "remote: %s", err.c_str());
    if (!dev || local.entries().empty()) return;
    CHECK(local.entries().size() == remote.entries().size(), "%zu / %zu entries", local.entries().size(), remote.entries().size());
    size_t same = 0;
    for (size_t i = 0; i < local.entries().size() && i < remote.entries().size(); ++i) {
        auto &a = local.entries()[i], &b = remote.entries()[i];
        same += a.name == b.name && a.method == b.method && a.csize == b.csize && a.usize == b.usize && a.local_off == b.local_off;
    }
    CHECK(same == local.entries().size(), "listing: %zu of %zu match", same, local.entries().size());

    // Every third small member, plus the largest one below 400 MB.
    std::vector<const ipsw::ZipEntry*> pick;
    const ipsw::ZipEntry* big = nullptr;
    size_t i = 0;
    for (auto& e : local.entries()) {
        if (!e.name.empty() && e.name.back() == '/') continue;
        if (e.usize < (8u << 20) && (i++ % 3 == 0 || e.name.find("Restore.plist") != std::string::npos)) pick.push_back(&e);
        if (e.usize < (400u << 20) && (!big || e.usize > big->usize)) big = &e;
    }
    size_t equal = 0;
    for (auto* e : pick) {
        std::vector<uint8_t> a, b;
        auto* r = remote.find(e->name);
        equal += r && local.read_all(*e, &a, &err) && remote.read_all(*r, &b, &err) && a == b;
    }
    CHECK(equal == pick.size(), "members: %zu of %zu equal (%s)", equal, pick.size(), err.c_str());
    if (big && remote.find(big->name)) {
        std::string a = g_tmp + "/direct", b = g_tmp + "/http";
        uint64_t na = 0, nb = 0;
        CHECK(local.extract(*big, a, nullptr, &err), "%s", err.c_str());
        double t = now_s();
        CHECK(remote.extract(*remote.find(big->name), b, nullptr, &err), "%s", err.c_str());
        t = now_s() - t;
        std::string ha = slurp_hash(a, &na), hb = slurp_hash(b, &nb);
        CHECK(na == big->usize && nb == na && ha == hb, "%s: %llu / %llu bytes", big->name.c_str(), (unsigned long long)na, (unsigned long long)nb);
        printf("%s: %zu entries, %zu members + %s (%llu bytes, %.3f s over HTTP)\n", path.substr(path.rfind('/') + 1).c_str(),
               local.entries().size(), pick.size(), big->name.c_str(), (unsigned long long)big->usize, t);
        unlink(a.c_str());
        unlink(b.c_str());
    }
}

int main(int argc, char** argv) {
    std::string port, pub_flag;
    bool pub = false;
    std::vector<std::pair<std::string, std::string>> ipsws;
    for (int i = 1; i < argc; ++i) {
        std::string a = argv[i];
        if (a == "--public") pub = true;
        else if (a == "--http" && i + 1 < argc) port = argv[++i];
        else if (a == "--https" && i + 1 < argc) g_https_port = argv[++i];
        else if (a == "--ca" && i + 1 < argc) g_ca = argv[++i];
        else if (a == "--tmp" && i + 1 < argc) g_tmp = argv[++i];
        else if (a == "--ipsw" && i + 2 < argc) { ipsws.emplace_back(argv[i + 1], argv[i + 2]); i += 2; }
    }
    if (port.empty()) { puts("run through http_test_server.py"); return 2; }
    setvbuf(stdout, nullptr, _IOLBF, 0);
    g_http = "http://127.0.0.1:" + port;
    make_pattern();
    struct { const char* name; void (*fn)(); } tests[] = {
        {"memory", test_memory}, {"basic", test_basic}, {"ranges", test_ranges},
        {"redirects and status", test_redirects_and_status}, {"encodings", test_encodings},
        {"compression", test_compression}, {"cancel", test_cancel},
        {"timeouts and cancel", test_timeouts_and_cancel}, {"connections", test_connections},
        {"range reader", test_range_reader}};
    for (auto& t : tests) {
        int p = g_pass, f = g_fail;
        t.fn();
        printf("%-22s %d pass, %d fail\n", t.name, g_pass - p, g_fail - f);
    }
    int p = g_pass, f = g_fail;
    test_https(pub);
    printf("%-22s %d pass, %d fail\n", "https", g_pass - p, g_fail - f);
    for (auto& [path, index] : ipsws)
        for (const char* extra : {"", "?dropevery=5"}) {
            p = g_pass; f = g_fail;
            int drops = stat_of("drops");
            test_ipsw(path, g_http + "/ipsw/" + index + extra);
            if (*extra) CHECK(stat_of("drops") > drops, "no drops happened");
            printf("%-22s %d pass, %d fail (%d dropped connections)\n", "ipsw", g_pass - p, g_fail - f, stat_of("drops") - drops);
        }
    printf("total: %d pass, %d fail\n", (int)g_pass, (int)g_fail);
    return g_fail ? 1 : 0;
}
#endif
