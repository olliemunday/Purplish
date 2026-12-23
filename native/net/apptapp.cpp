// Stand-in AppTapp repository for Installer.app on iPhone OS 1.x (see apptapp.h): the portable version of
// apptapp.mm, built off Apple. Plain HTTP server on loopback, one request per connection. The package list
// is offline (the catalog built into the binary plus local packages); catalog zips are fetched from the
// Internet Archive on first download (plat/http.h through net_util), checked against the catalog's size and
// SHA-256 and kept in <dir>/cache.
#include "net/apptapp.h"
#include "net/net_util.h"
#include "plat/crypto.h"
#include "plat/thread.h"
#include <arpa/inet.h>
#include <dirent.h>
#include <errno.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <unistd.h>
#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <thread>
#include <vector>

#ifndef PURPLISH_APPTAPP_CATALOG_INC   // tests build with a catalog of their own
#define PURPLISH_APPTAPP_CATALOG_INC "net/apptapp_catalog.inc"
#endif

namespace net::apptapp {
namespace {

// Catalog: 2007 AppTapp packages whose zips the Wayback Machine holds byte for byte (native/tools/apptapp/).
struct CatPkg {
    const char* sha256;    // of the zip
    unsigned size;         // zip bytes (Installer checks it against the download)
    const char* wayback;   // https://web.archive.org/web/<ts>id_/<original location>
    const char* dict;      // the package dict's keys and values (plist XML), without location / size
};
#include PURPLISH_APPTAPP_CATALOG_INC   // kCatalog (std::vector<CatPkg>), kCatalogInfo

constexpr const char* kHost = "http://iphone.nullriver.com/";
constexpr const char* kInstallerZip = "Installer-2.63.zip";
constexpr const char* kAgent = "Purplish-AppTapp/1.0";
constexpr size_t kMaxPlist = 1u << 20;   // a local package's <name>.plist
constexpr int kMaxClients = 16;

std::mutex g_mu;
std::string g_dir;
std::atomic<int> g_clients{0};

std::string dir() {
    std::lock_guard<std::mutex> lk(g_mu);
    if (!g_dir.empty()) return g_dir;
    if (const char* e = getenv("PURPLISH_APPTAPP_DIR")) return e;
    const char* x = getenv("XDG_DATA_HOME");
    if (x && *x == '/') return std::string(x) + "/Purplish/apptapp";
    const char* h = getenv("HOME");
    return std::string(h ? h : "") + "/.local/share/Purplish/apptapp";
}

void make_dirs(const std::string& p) {
    for (size_t i = 1; i <= p.size(); i++)
        if (i == p.size() || p[i] == '/') mkdir(p.substr(0, i).c_str(), 0755);
}

// Size of a regular file, else -1.
long long file_size(const std::string& p) {
    struct stat st;
    return stat(p.c_str(), &st) == 0 && S_ISREG(st.st_mode) ? (long long)st.st_size : -1;
}

// A regular file of at most `max` bytes.
bool read_file(const std::string& p, std::string* out, size_t max) {
    const long long n = file_size(p);
    if (n < 0 || (unsigned long long)n > max) return false;
    FILE* f = fopen(p.c_str(), "rb");
    if (!f) return false;
    out->resize((size_t)n);
    const bool ok = fread(out->data(), 1, out->size(), f) == out->size();
    fclose(f);
    return ok;
}

std::string hex_sha256(const std::string& d) {
    uint8_t md[plat::crypto::kSha256Len];
    plat::crypto::sha256(d.data(), d.size(), md);
    static const char* x = "0123456789abcdef";
    std::string s;
    for (uint8_t b : md) { s += x[b >> 4]; s += x[b & 15]; }
    return s;
}

std::string esc(const std::string& s) {
    std::string o;
    for (char c : s) {
        if (c == '&') o += "&amp;";
        else if (c == '<') o += "&lt;";
        else if (c == '>') o += "&gt;";
        else o += c;
    }
    return o;
}

std::string kv(const char* k, const std::string& v) { return std::string("<key>") + k + "</key><string>" + esc(v) + "</string>"; }

// A package's dict with location (a path on this server) and size. body: the dict's inner XML (keys and values).
std::string package(const std::string& path, long long size, const std::string& body) {
    return "<dict>" + kv("location", std::string(kHost) + path) + kv("size", std::to_string(size)) + body + "</dict>";
}

// <name>.plist next to <name>.zip: the dict's inner XML (between the outermost <dict> and </dict>), without
// location / size (those come from the zip). Empty if the file has no dict.
std::string package_body(const std::string& plist) {
    size_t a = plist.find("<dict>"), b = plist.rfind("</dict>");
    if (a == std::string::npos || b == std::string::npos || b < a + 6) return "";
    std::string in = plist.substr(a + 6, b - a - 6);
    for (const char* key : {"location", "size"}) {   // drop a stale <key>k</key><string>..</string>
        std::string k = std::string("<key>") + key + "</key>";
        size_t p = in.find(k);
        if (p == std::string::npos) continue;
        size_t e = in.find("</string>", p);
        if (e != std::string::npos) in.erase(p, e + 9 - p);
    }
    return in;
}

std::string repository() {
    const std::string d = dir();
    std::string pk;
    long long isz = file_size(d + "/" + kInstallerZip);
    if (isz > 0)
        pk += package(std::string("zips/") + kInstallerZip, isz,
                      kv("bundleIdentifier", "com.nullriver.iphone.Installer") + kv("name", "Installer") +
                      kv("version", "2.63") + kv("category", "System") +
                      kv("description", "This is the package manager you are using :)") +
                      "<key>scripts</key><dict><key>install</key><array><array><string>CopyPath</string>"
                      "<string>Installer.app</string><string>/Applications/Installer.app</string></array></array></dict>"
                      "<key>restartInstaller</key><true/>");
    static const bool catalog = [] { const char* e = getenv("PURPLISH_APPTAPP_CATALOG"); return !e || strcmp(e, "0") != 0; }();
    if (catalog)
        for (const CatPkg& c : kCatalog) pk += package(std::string("wb/") + c.sha256 + ".zip", c.size, c.dict);
    std::vector<std::string> names;
    if (DIR* dd = opendir(d.c_str())) {
        while (dirent* e = readdir(dd)) {
            std::string n = e->d_name;
            if (n.size() > 6 && n.compare(n.size() - 6, 6, ".plist") == 0) names.push_back(n.substr(0, n.size() - 6));
        }
        closedir(dd);
    }
    std::sort(names.begin(), names.end());
    for (auto& n : names) {
        std::string plist, body;
        long long sz = file_size(d + "/" + n + ".zip");
        if (sz <= 0 || !read_file(d + "/" + n + ".plist", &plist, kMaxPlist) || (body = package_body(plist)).empty()) continue;
        pk += package("zips/" + n + ".zip", sz, body);
    }
    return "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n"
           "<!DOCTYPE plist PUBLIC \"-//Apple Computer//DTD PLIST 1.0//EN\" \"http://www.apple.com/DTDs/PropertyList-1.0.dtd\">\n"
           "<plist version=\"1.0\"><dict><key>info</key><dict>" +
           kv("name", "Nullriver Software") + kv("maintainer", "Nullriver, Inc.") + kv("contact", "support@nullriver.com") +
           kv("url", kHost) + kv("category", "Nullriver") + kv("description", kCatalogInfo) +
           "</dict><key>packages</key><array>" + pk + "</array></dict></plist>\n";
}

std::string trusted() {
    return "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n"
           "<!DOCTYPE plist PUBLIC \"-//Apple Computer//DTD PLIST 1.0//EN\" \"http://www.apple.com/DTDs/PropertyList-1.0.dtd\">\n"
           "<plist version=\"1.0\"><array><string>http://iphone.nullriver.com/</string>"
           "<string>http://iphone.nullriver.com</string></array></plist>\n";
}

// Wayback HTTPS, blocking (server thread). Retries: the Wayback Machine is often briefly "Temporarily Offline".
bool wayback_fetch(const char* url, std::string* out) {
    for (int attempt = 0; attempt < 4; attempt++) {
        if (attempt) sleep(2 * attempt);
        util::Got g = util::get(url, kAgent, 60, 120);
        if (g.status == 200) {
            *out = std::move(g.body);
            return true;
        }
        const std::string what = g.status <= 0 ? "network error" : "HTTP " + std::to_string(g.status);
        fprintf(stderr, "[apptapp] fetch %s: %s (try %d)\n", url, what.c_str(), attempt + 1);
        if (g.status == 404 || g.status == 403) return false;
    }
    return false;
}

// Writes `body` to <path> through <path>.part. A failure leaves no half file.
void store(const std::string& path, const std::string& body) {
    const std::string part = path + ".part";
    FILE* f = fopen(part.c_str(), "wb");
    if (!f) return;
    const bool wrote = fwrite(body.data(), 1, body.size(), f) == body.size();
    if (fclose(f) != 0 || !wrote || rename(part.c_str(), path.c_str()) != 0) unlink(part.c_str());
}

// /wb/<sha256>.zip: a catalog package's zip, from the cache or the Wayback Machine. False: not available now.
bool catalog_zip(const std::string& sha, std::string* body) {
    const CatPkg* c = nullptr;
    for (const CatPkg& p : kCatalog)
        if (sha == p.sha256) { c = &p; break; }
    if (!c) return false;
    const std::string cdir = dir() + "/cache", path = cdir + "/" + c->sha256 + ".zip";
    if (read_file(path, body, c->size) && body->size() == c->size && hex_sha256(*body) == sha) return true;
    static std::mutex fetch_mu;   // one download at a time: Installer asks once per package
    std::lock_guard<std::mutex> lk(fetch_mu);
    if (!wayback_fetch(c->wayback, body)) return false;
    if (body->size() != c->size || hex_sha256(*body) != sha) {
        fprintf(stderr, "[apptapp] %s: Wayback copy is %zu bytes / another SHA-256, not the catalog's\n", c->wayback, body->size());
        return false;
    }
    make_dirs(cdir);
    store(path, *body);
    return true;
}

bool send_all(int c, const char* p, size_t n) {
    while (n) {
        ssize_t w = send(c, p, n, MSG_NOSIGNAL);
        if (w < 0 && errno == EINTR) continue;
        if (w <= 0) return false;
        p += w;
        n -= (size_t)w;
    }
    return true;
}

bool send_head(int c, int status, const char* type, unsigned long long length) {
    const char* what = status == 200 ? " OK" : status == 404 ? " Not Found" : " Service Unavailable";
    const std::string h = "HTTP/1.0 " + std::to_string(status) + what + "\r\nContent-Type: " + type +
                          "\r\nContent-Length: " + std::to_string(length) + "\r\nConnection: close\r\n\r\n";
    return send_all(c, h.data(), h.size());
}

bool zip_name_ok(const std::string& name) {
    return name.find('/') == std::string::npos && name.find('\0') == std::string::npos && name.size() > 4 && name[0] != '.' &&
           name.compare(name.size() - 4, 4, ".zip") == 0;
}

// A local package, sent from the file: these can be larger than what is worth holding in memory.
bool serve_file(int c, const std::string& path, const std::string& target) {
    const long long size = file_size(path);
    FILE* f = size < 0 ? nullptr : fopen(path.c_str(), "rb");
    if (!f) return false;
    fprintf(stderr, "[apptapp] GET %s -> 200, %lld bytes\n", target.c_str(), size);
    if (send_head(c, 200, "application/zip", (unsigned long long)size)) {
        std::vector<char> b(64 << 10);
        for (long long left = size; left > 0;) {
            const size_t n = fread(b.data(), 1, (size_t)std::min<long long>(left, (long long)b.size()), f);
            if (!n || !send_all(c, b.data(), n)) break;
            left -= (long long)n;
        }
    }
    fclose(f);
    return true;
}

void serve(int c) {
    std::string req;
    char b[4096];
    while (req.find("\r\n\r\n") == std::string::npos && req.size() < (64 << 10)) {
        ssize_t n = recv(c, b, sizeof b, 0);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) break;
        req.append(b, (size_t)n);
    }
    std::string line = req.substr(0, req.find("\r\n"));
    size_t sp1 = line.find(' '), sp2 = line.rfind(' ');
    std::string target = sp1 != std::string::npos && sp2 > sp1 ? line.substr(sp1 + 1, sp2 - sp1 - 1) : "/";
    if (size_t q = target.find('?'); q != std::string::npos) target.resize(q);
    if (target.compare(0, 7, "http://") == 0) {   // absolute form
        size_t s = target.find('/', 7);
        target = s == std::string::npos ? "/" : target.substr(s);
    }
    int status = 200;
    const char* type = "text/xml";
    std::string body;
    if (target == "/trusted.plist") {
        body = trusted();
    } else if (target.compare(0, 6, "/zips/") == 0) {   // local packages and Installer itself
        std::string name = target.substr(6);
        if (zip_name_ok(name) && serve_file(c, dir() + "/" + name, target)) return;
        status = 404;
    } else if (target.compare(0, 4, "/wb/") == 0) {   // catalog packages (Wayback)
        std::string name = target.substr(4);
        type = "application/zip";
        if (!zip_name_ok(name)) status = 404;
        else if (!catalog_zip(name.substr(0, name.size() - 4), &body)) status = 503;
    } else if (target == "/" || target.empty()) {
        body = repository();
    } else {
        status = 404;
    }
    if (status != 200) type = "text/plain", body = status == 404 ? "not found\n" : "the Internet Archive did not answer; try again\n";
    fprintf(stderr, "[apptapp] GET %s -> %d, %zu bytes\n", target.c_str(), status, body.size());
    if (send_head(c, status, type, body.size())) send_all(c, body.data(), body.size());
}

uint16_t start() {
    if (const char* e = getenv("PURPLISH_APPTAPP_PORT")) return (uint16_t)atoi(e);
    int s = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (s < 0) return 0;
    sockaddr_in a{};
    a.sin_family = AF_INET;
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    socklen_t l = sizeof a;
    if (bind(s, (sockaddr*)&a, sizeof a) < 0 || listen(s, 16) < 0 || getsockname(s, (sockaddr*)&a, &l) < 0) { close(s); return 0; }
    try {
        std::thread([s] {
            plat::set_thread_name("apptapp");
            while (true) {
                int c = accept4(s, nullptr, nullptr, SOCK_CLOEXEC);
                if (c < 0) { if (errno == EINTR || errno == ECONNABORTED) continue; break; }
                const timeval in{30, 0}, out{120, 0};   // a silent or stuck client does not keep its thread
                setsockopt(c, SOL_SOCKET, SO_RCVTIMEO, &in, sizeof in);
                setsockopt(c, SOL_SOCKET, SO_SNDTIMEO, &out, sizeof out);
                if (g_clients >= kMaxClients) { close(c); continue; }
                g_clients++;
                try {
                    std::thread([c] {
                        try { serve(c); } catch (const std::exception& e) { fprintf(stderr, "[apptapp] %s\n", e.what()); }
                        close(c);
                        g_clients--;
                    }).detach();
                } catch (const std::exception&) { close(c); g_clients--; }   // no host thread (app cap)
            }
        }).detach();
    } catch (const std::exception&) { close(s); return 0; }
    uint16_t port = ntohs(a.sin_port);
    fprintf(stderr, "[apptapp] stand-in repository (Installer.app, %zu archived packages) on 127.0.0.1:%u, folder %s\n",
            kCatalog.size(), port, dir().c_str());
    return port;
}

}  // namespace

void set_dir(const std::string& d) {
    std::lock_guard<std::mutex> lk(g_mu);
    g_dir = d;
}

uint16_t port() {
    static const uint16_t p = enabled() ? start() : 0;
    return p;
}

}  // namespace net::apptapp
