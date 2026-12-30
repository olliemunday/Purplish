// The Installer stand-in repository (net/apptapp.cpp) against what net/apptapp.mm answers on the Mac, plus
// the downloads with a fake Internet Archive. No network.
//   apptapp_test              compare with data/apptapp.expected, then the download cases
//   apptapp_test print        print the transcript
//   apptapp_test damaged [rounds]   broken requests, plists and downloads (Linux only, under sanitizers)
// Recording from the .mm (Mac): put data/apptapp_test_catalog.inc in <tmp>/net/apptapp_catalog.inc, then
//   clang++ -std=c++20 -fobjc-arc -DAPPTAPP_TEST_REFERENCE -I<tmp> -I. plat/tests/apptapp_test.cpp
//       net/apptapp.mm -framework Foundation -o ref && ./ref print > plat/tests/data/apptapp.expected
#include <cstdio>
#if defined(__APPLE__) && !defined(APPTAPP_TEST_REFERENCE) && !defined(APPTAPP_TEST_PORTABLE_ON_APPLE)
int main() {
    puts("apptapp_test: Linux only (Apple builds use net/apptapp.mm)");
    return 0;
}
#else
#ifndef APPTAPP_TEST_REFERENCE
#define PURPLISH_APPTAPP_CATALOG_INC "plat/tests/data/apptapp_test_catalog.inc"
#include "net/apptapp.cpp"
#include "net/net_util.h"
#else
#include "net/apptapp.h"
#endif
#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>
#include <cstdlib>
#include <cstring>
#include <map>
#include <random>
#include <string>

namespace net::apptapp {
bool enabled() { return true; }   // net.cpp owns this; the test does not link it
}

namespace {

int g_fail = 0;
void check(bool ok, const char* what) {
    if (!ok) printf("FAIL: %s\n", what), g_fail++;
}

std::string g_dir;
void put(const std::string& name, const std::string& data) {
    FILE* f = fopen((g_dir + "/" + name).c_str(), "wb");
    if (!f || fwrite(data.data(), 1, data.size(), f) != data.size()) { perror(name.c_str()); exit(1); }
    fclose(f);
}
std::string slurp(const std::string& path) {
    std::string out;
    if (FILE* f = fopen(path.c_str(), "rb")) {
        char b[4096];
        for (size_t n; (n = fread(b, 1, sizeof b, f)) > 0;) out.append(b, n);
        fclose(f);
    }
    return out;
}

std::string exchange(const std::string& request) {
    int s = socket(AF_INET, SOCK_STREAM, 0);
    sockaddr_in a{};
    a.sin_family = AF_INET;
    a.sin_port = htons(net::apptapp::port());
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (s < 0 || connect(s, (sockaddr*)&a, sizeof a) != 0) { perror("connect"); exit(1); }
    if (send(s, request.data(), request.size(), 0) != (ssize_t)request.size()) { perror("send"); exit(1); }
    std::string reply;
    char b[4096];
    for (ssize_t n; (n = recv(s, b, sizeof b, 0)) > 0;) reply.append(b, (size_t)n);
    close(s);
    return reply;
}
std::string get(const std::string& target) { return exchange("GET " + target + " HTTP/1.1\r\nHost: iphone.nullriver.com\r\n\r\n"); }
bool is_200(const std::string& r) { return r.rfind("HTTP/1.0 200 OK\r\n", 0) == 0; }
std::string body(const std::string& r) {
    const size_t at = r.find("\r\n\r\n");
    return at == std::string::npos ? "" : r.substr(at + 4);
}

std::string transcript() {
    put("Installer-2.63.zip", "PK installer\n");
    put("alpha.zip", "PK alpha package\n");
    put("alpha.plist", "<plist version=\"1.0\"><dict><key>bundleIdentifier</key><string>test.alpha</string>"
                       "<key>location</key><string>http://old/</string><key>size</key><string>1</string>"
                       "<key>name</key><string>Alpha &amp; co</string></dict></plist>\n");
    put("broken.zip", "PK broken\n");
    put("broken.plist", "no dictionary here\n");
    put("lonely.plist", "<dict><key>name</key><string>no zip</string></dict>\n");
    put("notes.txt", "not served\n");
    mkdir((g_dir + "/cache").c_str(), 0755);
    put("cache/514f5426b98039c6a2c1608c3bf3d0675be08f93072fee00b50defed9d7939db.zip", "PK cached package\n");

    std::string out;
    for (const char* t : {"/", "/?x=1", "http://iphone.nullriver.com/", "http://iphone.nullriver.com", "/trusted.plist",
                          "/zips/Installer-2.63.zip", "/zips/alpha.zip", "/zips/notes.txt", "/zips/none.zip", "/zips/.zip",
                          "/zips/../alpha.zip", "/zips/cache/x.zip", "/wb/nonesuch.txt",
                          "/wb/514f5426b98039c6a2c1608c3bf3d0675be08f93072fee00b50defed9d7939db.zip", "/favicon.ico"}) {
        out += std::string(">>> GET ") + t + "\n" + get(t) + "\n";
    }
    return out;
}

#ifndef APPTAPP_TEST_REFERENCE
// The fake Internet Archive: by the package name at the end of the URL.
std::map<std::string, int> g_asked;
net::util::Got archive(const std::string& url) {
    const size_t slash = url.rfind('/');
    const std::string name = url.substr(slash + 1, url.size() - slash - 5);
    const int n = ++g_asked[name];
    net::util::Got g;
    g.status = 200;
    g.body = "PK " + name + " package\n";
    if (name == "wrong") g.body = "PK wronG package\n";           // same length, other hash
    if (name == "gone") g.status = 404, g.body.clear();
    if (name == "flaky" && n < 2) g.status = 503, g.body.clear();
    return g;
}

void downloads() {
    net::util::set_transport(archive);
    const std::string good = "/wb/59e6dfeed45b0607dadc3f4db81063b1037eb26467c8313d3abf891e03e2307c.zip";
    const std::string cached = g_dir + "/cache/59e6dfeed45b0607dadc3f4db81063b1037eb26467c8313d3abf891e03e2307c.zip";
    std::string r = get(good);
    check(is_200(r) && body(r) == "PK good package\n", "a good download is served");
    check(slurp(cached) == "PK good package\n", "and kept in the cache");
    r = get(good);
    check(is_200(r) && g_asked["good"] == 1, "the second request comes from the cache");
    FILE* f = fopen(cached.c_str(), "wb");
    if (f) fputs("PK goof package\n", f), fclose(f);
    r = get(good);
    check(is_200(r) && body(r) == "PK good package\n" && g_asked["good"] == 2, "a damaged cache file is fetched again");

    r = get("/wb/a603b0e15e8b7a203454166871a5a326500d74524fe855af588b77653f1724cb.zip");
    check(r.rfind("HTTP/1.0 503 ", 0) == 0, "a wrong SHA-256 is refused");
    check(slurp(g_dir + "/cache/a603b0e15e8b7a203454166871a5a326500d74524fe855af588b77653f1724cb.zip").empty(), "and not cached");
    r = get("/wb/861d4a56990b987b88230f5d107183af1f24b1fa58084a6930ce6f074f038d36.zip");
    check(r.rfind("HTTP/1.0 503 ", 0) == 0 && g_asked["gone"] == 1, "404 stops at once");
    r = get("/wb/886a5a4c4b23bd803dcbd7abfd41e4279bf35c3a5fcc20ac98bb57eb24222a40.zip");
    check(is_200(r) && g_asked["flaky"] == 2, "503 is retried");
    r = get("/wb/0000000000000000000000000000000000000000000000000000000000000000.zip");
    check(r.rfind("HTTP/1.0 503 ", 0) == 0 && g_asked.size() == 4, "an unknown hash fetches nothing");
    net::util::set_transport({});
}

#ifndef __APPLE__
// Random bytes where the server reads something: the request, a local package's plist, the archive's reply.
void damaged(int rounds) {
    static std::mt19937 rng(54321);
    auto junk = [](size_t n) { std::string s(n, 0); for (char& c : s) c = (char)rng(); return s; };
    auto send_some = [](const std::string& req) {
        int s = socket(AF_INET, SOCK_STREAM, 0);
        sockaddr_in a{};
        a.sin_family = AF_INET;
        a.sin_port = htons(net::apptapp::port());
        a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        if (s < 0 || connect(s, (sockaddr*)&a, sizeof a) != 0) { perror("connect"); exit(1); }
        send(s, req.data(), req.size(), MSG_NOSIGNAL);
        shutdown(s, SHUT_WR);
        char b[4096];
        while (recv(s, b, sizeof b, 0) > 0) {}
        close(s);
    };
    net::util::set_transport([&](const std::string&) {
        net::util::Got g;
        g.status = rng() % 3 ? 200 : 404;
        g.body = junk(rng() % 64);
        return g;
    });
    const char* const parts[] = {"GET ", "/", "wb/", "zips/", ".zip", "..", " HTTP/1.1", "\r\n\r\n", "http://", "?", "%00",
                                 "<dict>", "</dict>", "<key>location</key>", "<key>size</key>", "</string>",
                                 "59e6dfeed45b0607dadc3f4db81063b1037eb26467c8313d3abf891e03e2307c"};
    for (int round = 0; round < rounds; round++) {
        std::string text, req = rng() % 4 ? "GET " : "";
        for (int n = rng() % 12; n; n--) text += rng() % 4 ? std::string(parts[rng() % 17]) : junk(rng() % 20);
        for (int n = rng() % 8; n; n--) req += rng() % 4 ? std::string(parts[rng() % 17]) : junk(rng() % 20);
        if (!(rng() % 50)) req += std::string(70000, 'a');
        put("alpha.plist", text);
        send_some(req);
        send_some("GET / HTTP/1.1\r\n\r\n");
        send_some("GET /wb/59e6dfeed45b0607dadc3f4db81063b1037eb26467c8313d3abf891e03e2307c.zip HTTP/1.1\r\n\r\n");
    }
    check(is_200(get("/trusted.plist")), "the server still answers");
    net::util::set_transport({});
}
#endif
#endif

}  // namespace

int main(int argc, char** argv) {
    const char* base = getenv("TMPDIR");   // Android has no /tmp
    std::string name = std::string(base && *base ? base : "/tmp") + "/apptapp_test.XXXXXX";
    char* tmp = name.data();
    if (!mkdtemp(tmp)) { perror("mkdtemp"); return 1; }
    g_dir = tmp;
    setenv("PURPLISH_APPTAPP_DIR", tmp, 1);
    unsetenv("PURPLISH_APPTAPP_PORT");
    unsetenv("PURPLISH_APPTAPP_CATALOG");
    const std::string got = transcript();
    if (argc > 1 && !strcmp(argv[1], "damaged")) {
#if defined(__APPLE__) || defined(APPTAPP_TEST_REFERENCE)
        puts("apptapp_test: damaged input runs on Linux only");
        g_fail++;
#else
        damaged(argc > 2 ? atoi(argv[2]) : 500);
        printf(g_fail ? "apptapp_test damaged: %d FAILED\n" : "apptapp_test damaged: survived\n", g_fail);
#endif
    } else if (argc > 1 && !strcmp(argv[1], "print")) {
        fwrite(got.data(), 1, got.size(), stdout);
    } else {
        std::string here = __FILE__;
        here.resize(here.rfind('/'));
        const std::string want = slurp(here + "/data/apptapp.expected");
        check(!want.empty(), "data/apptapp.expected is there");
        check(got == want, "same replies as net/apptapp.mm");
        if (got != want) {
            size_t i = 0;
            while (i < got.size() && i < want.size() && got[i] == want[i]) i++;
            printf("first difference at byte %zu: got \"%s\", want \"%s\"\n", i, got.substr(i, 120).c_str(), want.substr(std::min(i, want.size()), 120).c_str());
        }
#ifndef APPTAPP_TEST_REFERENCE
        downloads();
#endif
        printf(g_fail ? "apptapp_test: %d FAILED\n" : "apptapp_test: all passed\n", g_fail);
    }
    for (const char* f : {"Installer-2.63.zip", "alpha.zip", "alpha.plist", "broken.zip", "broken.plist", "lonely.plist", "notes.txt"})
        unlink((g_dir + "/" + f).c_str());
    for (const char* f : {"59e6dfeed45b0607dadc3f4db81063b1037eb26467c8313d3abf891e03e2307c",
                          "886a5a4c4b23bd803dcbd7abfd41e4279bf35c3a5fcc20ac98bb57eb24222a40",
                          "514f5426b98039c6a2c1608c3bf3d0675be08f93072fee00b50defed9d7939db"})
        unlink((g_dir + "/cache/" + f + ".zip").c_str());
    rmdir((g_dir + "/cache").c_str());
    rmdir(tmp);
    return g_fail != 0;
}
#endif
