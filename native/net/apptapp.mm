// Stand-in AppTapp repository for Installer.app on iPhone OS 1.x (see apptapp.h). Plain HTTP server, one request per
// connection, GET only. The package list is offline (the catalog built into the binary, apptapp_catalog.inc, made by tools/apptapp, plus
// local packages); package zips from the catalog are fetched from the Wayback Machine on first download (host
// HTTPS, NSURLSession), checked against the catalog's size and SHA-256 and kept in <dir>/cache.
#include "net/apptapp.h"
#import <Foundation/Foundation.h>
#include <CommonCrypto/CommonDigest.h>
#include <arpa/inet.h>
#include <dirent.h>
#include <errno.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>
#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <mutex>
#include <set>
#include <sstream>
#include <thread>
#include <vector>

namespace net::apptapp {
namespace {

// Catalog: 2007 AppTapp packages whose zips the Wayback Machine holds byte for byte (native/tools/apptapp/).
struct CatPkg {
    const char* sha256;    // of the zip
    unsigned size;         // zip bytes (Installer checks it against the download)
    const char* wayback;   // https://web.archive.org/web/<ts>id_/<original location>
    const char* dict;      // the package dict's keys and values (plist XML), without location / size
};
#include "net/apptapp_catalog.inc"   // kCatalog (std::vector<CatPkg>), kCatalogInfo

constexpr const char* kHost = "http://iphone.nullriver.com/";
constexpr const char* kInstallerZip = "Installer-2.63.zip";

std::mutex g_mu;
std::string g_dir;

std::string dir() {
    std::lock_guard<std::mutex> lk(g_mu);
    if (!g_dir.empty()) return g_dir;
    if (const char* e = getenv("PURPLISH_APPTAPP_DIR")) return e;
    const char* h = getenv("HOME");
    return std::string(h ? h : "") + "/Library/Application Support/Purplish/apptapp";
}

bool read_file(const std::string& p, std::string* out) {
    std::ifstream f(p, std::ios::binary);
    if (!f) return false;
    std::ostringstream s;
    s << f.rdbuf();
    *out = s.str();
    return true;
}

long long file_size(const std::string& p) {
    struct stat st;
    return stat(p.c_str(), &st) == 0 && S_ISREG(st.st_mode) ? (long long)st.st_size : -1;
}

std::string sha256(const std::string& d) {
    uint8_t md[CC_SHA256_DIGEST_LENGTH];
    CC_SHA256(d.data(), (CC_LONG)d.size(), md);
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
    if (a == std::string::npos || b == std::string::npos || b < a) return "";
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
        if (sz <= 0 || !read_file(d + "/" + n + ".plist", &plist) || (body = package_body(plist)).empty()) continue;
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
    static NSURLSession* session = [] {
        NSURLSessionConfiguration* c = [NSURLSessionConfiguration ephemeralSessionConfiguration];
        c.timeoutIntervalForRequest = 60;
        c.HTTPAdditionalHeaders = @{@"User-Agent": @"Purplish-AppTapp/1.0"};
        return [NSURLSession sessionWithConfiguration:c];
    }();
    for (int attempt = 0; attempt < 4; attempt++) {
        if (attempt) sleep(2 * attempt);
        __block NSData* data = nil;
        __block long status = 0;
        dispatch_semaphore_t sem = dispatch_semaphore_create(0);
        [[session dataTaskWithURL:[NSURL URLWithString:@(url)] completionHandler:^(NSData* d, NSURLResponse* r, NSError* e) {
            status = e ? -1 : (long)[(NSHTTPURLResponse*)r statusCode];
            if (!e) data = d;
            dispatch_semaphore_signal(sem);
        }] resume];
        dispatch_semaphore_wait(sem, dispatch_time(DISPATCH_TIME_NOW, 120 * NSEC_PER_SEC));
        if (status == 200 && data) {
            out->assign((const char*)data.bytes, data.length);
            return true;
        }
        fprintf(stderr, "[apptapp] fetch %s: %s (try %d)\n", url, status < 0 ? "network error" : ("HTTP " + std::to_string(status)).c_str(), attempt + 1);
        if (status == 404 || status == 403) return false;
    }
    return false;
}

// /wb/<sha256>.zip: a catalog package's zip, from the cache or the Wayback Machine. False: not available now.
bool catalog_zip(const std::string& sha, std::string* body) {
    const CatPkg* c = nullptr;
    for (const CatPkg& p : kCatalog)
        if (sha == p.sha256) { c = &p; break; }
    if (!c) return false;
    const std::string cdir = dir() + "/cache", path = cdir + "/" + sha + ".zip";
    if (read_file(path, body) && body->size() == c->size && sha256(*body) == sha) return true;
    static std::mutex fetch_mu;   // one download at a time: Installer asks once per package
    std::lock_guard<std::mutex> lk(fetch_mu);
    if (!wayback_fetch(c->wayback, body)) return false;
    if (body->size() != c->size || sha256(*body) != sha) {
        fprintf(stderr, "[apptapp] %s: Wayback copy is %zu bytes / another SHA-256, not the catalog's\n", c->wayback, body->size());
        return false;
    }
    mkdir(dir().c_str(), 0755);
    mkdir(cdir.c_str(), 0755);
    std::ofstream(path + ".part", std::ios::binary).write(body->data(), (std::streamsize)body->size());
    rename((path + ".part").c_str(), path.c_str());
    return true;
}

void reply(int c, int status, const char* type, const std::string& body) {
    const char* what = status == 200 ? " OK" : status == 404 ? " Not Found" : " Service Unavailable";
    std::string out = "HTTP/1.0 " + std::to_string(status) + what + "\r\nContent-Type: " + type +
                      "\r\nContent-Length: " + std::to_string(body.size()) + "\r\nConnection: close\r\n\r\n";
    out += body;
    for (size_t o = 0; o < out.size();) {
        ssize_t n = send(c, out.data() + o, out.size() - o, 0);
        if (n <= 0) break;
        o += (size_t)n;
    }
}

bool zip_name_ok(const std::string& name) {
    return !name.empty() && name.find('/') == std::string::npos && name[0] != '.' && name.size() > 4 &&
           name.compare(name.size() - 4, 4, ".zip") == 0;
}

void serve(int c) {
    @autoreleasepool {
        std::string req;
        char b[4096];
        while (req.find("\r\n\r\n") == std::string::npos && req.size() < (64 << 10)) {
            ssize_t n = recv(c, b, sizeof b, 0);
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
            type = "application/zip";
            if (!zip_name_ok(name) || !read_file(dir() + "/" + name, &body)) status = 404;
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
        reply(c, status, type, body);
        close(c);
    }
}

uint16_t start() {
    if (const char* e = getenv("PURPLISH_APPTAPP_PORT")) return (uint16_t)atoi(e);
    int s = socket(AF_INET, SOCK_STREAM, 0);
    if (s < 0) return 0;
    sockaddr_in a{};
    a.sin_len = sizeof a;
    a.sin_family = AF_INET;
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    socklen_t l = sizeof a;
    if (bind(s, (sockaddr*)&a, sizeof a) < 0 || listen(s, 16) < 0 || getsockname(s, (sockaddr*)&a, &l) < 0) { close(s); return 0; }
    std::thread([s] {
        while (true) {
            int c = accept(s, nullptr, nullptr);
            if (c < 0) { if (errno == EINTR) continue; break; }
            try { std::thread(serve, c).detach(); } catch (const std::exception&) { close(c); }   // no host thread (app cap)
        }
    }).detach();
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
