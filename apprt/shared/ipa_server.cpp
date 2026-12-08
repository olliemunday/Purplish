// See ipa_server.h.
#include "ipa_server.h"
#include <CoreFoundation/CoreFoundation.h>
#include <arpa/inet.h>
#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>
#include <algorithm>
#include <mutex>
#include <string>
#include <thread>
#include <vector>
#include "ipsw.h"   // native/ipsw: Zip

namespace {

std::mutex g_mu;
std::string g_work;   // overlay .../Media/Purplish/work
std::string g_base;   // http://127.0.0.1:<port>

void logf(const char* fmt, ...) __attribute__((format(printf, 1, 2)));
void logf(const char* fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    fprintf(stderr, "[ipa-server] ");
    vfprintf(stderr, fmt, ap);
    fputc('\n', stderr);
    va_end(ap);
}

std::string work_dir() { std::lock_guard<std::mutex> lk(g_mu); return g_work; }

int hexv(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}
std::string pct_decode(const std::string& s) {
    std::string o;
    for (size_t i = 0; i < s.size(); i++) {
        if (s[i] == '%' && i + 2 < s.size() && hexv(s[i + 1]) >= 0 && hexv(s[i + 2]) >= 0) {
            o += (char)(hexv(s[i + 1]) * 16 + hexv(s[i + 2]));
            i += 2;
        } else o += s[i];
    }
    return o;
}
std::string pct_encode(const std::string& s) {
    static const char* h = "0123456789ABCDEF";
    std::string o;
    for (unsigned char c : s) {
        if (isalnum(c) || c == '-' || c == '_' || c == '.' || c == '~') o += (char)c;
        else { o += '%'; o += h[c >> 4]; o += h[c & 15]; }
    }
    return o;
}
std::string xml_escape(const std::string& s) {
    std::string o;
    for (char c : s) {
        if (c == '&') o += "&amp;";
        else if (c == '<') o += "&lt;";
        else if (c == '>') o += "&gt;";
        else if (c == '"') o += "&quot;";
        else o += c;
    }
    return o;
}

bool write_all(int fd, const void* p, size_t n) {
    const char* b = (const char*)p;
    while (n) {
        ssize_t w = send(fd, b, n, 0);
        if (w <= 0) return false;
        b += w;
        n -= (size_t)w;
    }
    return true;
}

void reply(int fd, int code, const char* status, const std::string& type, const std::string& body, bool head) {
    char h[256];
    int n = snprintf(h, sizeof h, "HTTP/1.1 %d %s\r\nContent-Type: %s\r\nContent-Length: %zu\r\nConnection: close\r\n\r\n",
                     code, status, type.c_str(), body.size());
    write_all(fd, h, (size_t)n);
    if (!head && !body.empty()) write_all(fd, body.data(), body.size());
}

// ---- IPA metadata ----
struct IpaInfo {
    std::string bundle_id, version, title, min_os;
    std::vector<uint8_t> icon;
};

std::string cfstr(CFTypeRef v) {
    if (!v || CFGetTypeID(v) != CFStringGetTypeID()) return "";
    CFStringRef s = (CFStringRef)v;
    CFIndex n = CFStringGetMaximumSizeForEncoding(CFStringGetLength(s), kCFStringEncodingUTF8) + 1;
    std::string o((size_t)n, '\0');
    if (!CFStringGetCString(s, o.data(), n, kCFStringEncodingUTF8)) return "";
    o.resize(strlen(o.c_str()));
    return o;
}
CFTypeRef dget(CFTypeRef d, const char* k) {
    if (!d || CFGetTypeID(d) != CFDictionaryGetTypeID()) return nullptr;
    CFStringRef key = CFStringCreateWithCString(nullptr, k, kCFStringEncodingUTF8);
    CFTypeRef v = CFDictionaryGetValue((CFDictionaryRef)d, key);
    CFRelease(key);
    return v;
}
void add_names(CFTypeRef v, std::vector<std::string>& out) {
    if (!v) return;
    if (CFGetTypeID(v) == CFStringGetTypeID()) { out.push_back(cfstr(v)); return; }
    if (CFGetTypeID(v) != CFArrayGetTypeID()) return;
    for (CFIndex i = 0; i < CFArrayGetCount((CFArrayRef)v); i++) out.push_back(cfstr(CFArrayGetValueAtIndex((CFArrayRef)v, i)));
}
std::string lower(std::string s) { for (auto& c : s) c = (char)tolower((unsigned char)c); return s; }

bool read_ipa(const std::string& path, IpaInfo* info, bool want_icon) {
    ipsw::Zip z;
    std::string err;
    if (!z.open(path, &err)) { logf("%s: %s", path.c_str(), err.c_str()); return false; }
    std::string app;   // "Payload/X.app/"
    const ipsw::ZipEntry* pl = nullptr;
    for (auto& e : z.entries()) {
        const std::string& n = e.name;
        if (n.rfind("Payload/", 0) != 0) continue;
        size_t a = n.find(".app/", 8);
        if (a == std::string::npos || n.compare(a + 5, std::string::npos, "Info.plist") != 0) continue;
        if (n.find('/', 8) != a + 4) continue;   // Payload/X.app/Info.plist only
        app = n.substr(0, a + 5);
        pl = &e;
        break;
    }
    if (!pl) { logf("%s: no Payload/*.app/Info.plist", path.c_str()); return false; }
    std::vector<uint8_t> data;
    if (!z.read_all(*pl, &data, &err)) { logf("%s: Info.plist: %s", path.c_str(), err.c_str()); return false; }
    CFDataRef d = CFDataCreate(nullptr, data.data(), (CFIndex)data.size());
    CFPropertyListRef p = CFPropertyListCreateWithData(nullptr, d, kCFPropertyListImmutable, nullptr, nullptr);
    CFRelease(d);
    if (!p) { logf("%s: Info.plist does not parse", path.c_str()); return false; }
    info->bundle_id = cfstr(dget(p, "CFBundleIdentifier"));
    info->version = cfstr(dget(p, "CFBundleVersion"));
    if (info->version.empty()) info->version = cfstr(dget(p, "CFBundleShortVersionString"));
    if (info->version.empty()) info->version = "1.0";
    info->title = cfstr(dget(p, "CFBundleDisplayName"));
    if (info->title.empty()) info->title = cfstr(dget(p, "CFBundleName"));
    info->min_os = cfstr(dget(p, "MinimumOSVersion"));
    std::vector<std::string> icons;
    add_names(dget(dget(dget(p, "CFBundleIcons"), "CFBundlePrimaryIcon"), "CFBundleIconFiles"), icons);
    add_names(dget(p, "CFBundleIconFiles"), icons);
    add_names(dget(p, "CFBundleIconFile"), icons);
    CFRelease(p);
    if (info->bundle_id.empty()) { logf("%s: no CFBundleIdentifier", path.c_str()); return false; }
    if (!want_icon) return true;
    icons.push_back("Icon.png");
    icons.push_back("Icon@2x.png");
    // Every candidate (name, name.png, name@2x.png), case-insensitive; the biggest file wins (sharpest on the
    // placeholder). CgBI-crushed PNGs are fine: guest UIKit reads them.
    std::vector<std::string> want;
    for (auto& n : icons) {
        if (n.empty()) continue;
        std::string l = lower(app + n);
        want.push_back(l);
        if (l.size() < 4 || l.compare(l.size() - 4, 4, ".png") != 0) {
            want.push_back(l + ".png");
            want.push_back(l + "@2x.png");
        } else want.push_back(l.substr(0, l.size() - 4) + "@2x.png");
    }
    const ipsw::ZipEntry* best = nullptr;
    for (auto& e : z.entries()) {
        if (e.usize == 0 || e.usize > (4u << 20)) continue;
        if (std::find(want.begin(), want.end(), lower(e.name)) == want.end()) continue;
        if (!best || e.usize > best->usize) best = &e;
    }
    if (best && !z.read_all(*best, &info->icon, &err)) info->icon.clear();
    return true;
}

std::string manifest(const std::string& name, const IpaInfo& i, const std::string& base) {
    std::string e = pct_encode(name);
    std::string s =
        "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n"
        "<!DOCTYPE plist PUBLIC \"-//Apple//DTD PLIST 1.0//EN\" \"http://www.apple.com/DTDs/PropertyList-1.0.dtd\">\n"
        "<plist version=\"1.0\"><dict><key>items</key><array><dict>\n"
        "<key>assets</key><array>\n"
        "<dict><key>kind</key><string>software-package</string><key>url</key><string>" + xml_escape(base + "/i/" + e) + "</string></dict>\n";
    if (!i.icon.empty())
        s += "<dict><key>kind</key><string>display-image</string><key>needs-shine</key><false/><key>url</key><string>" +
             xml_escape(base + "/c/" + e) + "</string></dict>\n";
    s += "</array>\n<key>metadata</key><dict>\n"
         "<key>bundle-identifier</key><string>" + xml_escape(i.bundle_id) + "</string>\n"
         "<key>bundle-version</key><string>" + xml_escape(i.version) + "</string>\n"
         "<key>kind</key><string>software</string>\n"
         "<key>title</key><string>" + xml_escape(i.title.empty() ? name : i.title) + "</string>\n"
         "</dict></dict></array></dict></plist>\n";
    return s;
}


// Minimal unsigned URL bag for itunesstored: just what the download policies read. "WiFi": 0 (and the other
// networks) = no size limit, so a download of any size proceeds. itunesstored accepts it unsigned because the overlay
// is marked an internal build (ipa_server_seed_internal_build) + UnsignedBags (ipa_server_seed_prefs). The outer
// {bag:<data>} shape is what -[ISURLBag loadFromDictionary:] reads on the unsigned path.
std::string url_bag() {
    time_t now = time(nullptr);
    char ts[32];
    strftime(ts, sizeof ts, "%Y-%m-%dT%H:%M:%SZ", gmtime(&now));
    std::string inner =
        "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n"
        "<!DOCTYPE plist PUBLIC \"-//Apple//DTD PLIST 1.0//EN\" \"http://www.apple.com/DTDs/PropertyList-1.0.dtd\">\n"
        "<plist version=\"1.0\"><dict>\n"
        "<key>timestamp</key><date>" + std::string(ts) + "</date>\n"
        "<key>mobile-network-constraints</key><array><dict>\n"
        "<key>kinds</key><array><string>software</string><string>book</string><string>ebook</string></array>\n"
        "<key>enabled</key><true/>\n"
        "<key>size-limits</key><dict><key>WiFi</key><integer>0</integer><key>4G</key><integer>0</integer>"
        "<key>3G</key><integer>0</integer><key>2G</key><integer>0</integer></dict>\n"
        "</dict></array>\n"
        // iOS 4 reads per-kind cellular limits instead (ITEM_TOO_BIG_FOR_NETWORK past them): 1 TB = none.
        "<key>software-download-size-limit-in-bytes</key><integer>1099511627776</integer>\n"
        "<key>eBook-download-size-limit-in-bytes</key><integer>1099511627776</integer>\n"
        // iOS 3 (ISNetworkConfigurationStore): one config per network type; a download needs a network type at least
        // the first one whose config allows it, and with no configs that is none ("too big for network"). Limit 0 = none.
        "<key>mobile-connection-type-allows</key><dict>\n"
        "<key>2G</key><dict><key>p2-software-store-available</key><true/><key>software-download-size-limit-in-bytes</key><integer>0</integer></dict>\n"
        "<key>3G</key><dict><key>p2-software-store-available</key><true/><key>software-download-size-limit-in-bytes</key><integer>0</integer></dict>\n"
        "<key>WiFi</key><dict><key>p2-software-store-available</key><true/><key>software-download-size-limit-in-bytes</key><integer>0</integer></dict>\n"
        "</dict>\n"
        "</dict></plist>\n";
    CFDataRef d = CFDataCreate(nullptr, (const UInt8*)inner.data(), (CFIndex)inner.size());
    CFStringRef k = CFSTR("bag");
    CFDictionaryRef outer = CFDictionaryCreate(nullptr, (const void**)&k, (const void**)&d, 1,
                                               &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
    CFDataRef x = CFPropertyListCreateData(nullptr, outer, kCFPropertyListXMLFormat_v1_0, 0, nullptr);
    std::string out = x ? std::string((const char*)CFDataGetBytePtr(x), (size_t)CFDataGetLength(x)) : "";
    if (x) CFRelease(x);
    CFRelease(outer);
    CFRelease(d);
    return out;
}

// Sets keys in a guest preferences plist (binary), keeping the others.
void set_prefs(const std::string& path, const std::vector<std::pair<const char*, CFTypeRef>>& kv) {
    CFMutableDictionaryRef m = nullptr;
    if (FILE* f = fopen(path.c_str(), "rb")) {
        std::vector<uint8_t> b;
        uint8_t buf[65536];
        for (size_t n; (n = fread(buf, 1, sizeof buf, f)) > 0;) b.insert(b.end(), buf, buf + n);
        fclose(f);
        CFDataRef d = CFDataCreate(nullptr, b.data(), (CFIndex)b.size());
        CFPropertyListRef p = CFPropertyListCreateWithData(nullptr, d, kCFPropertyListMutableContainersAndLeaves, nullptr, nullptr);
        CFRelease(d);
        if (p && CFGetTypeID(p) == CFDictionaryGetTypeID()) m = (CFMutableDictionaryRef)p;
        else if (p) CFRelease(p);
    }
    if (!m) m = CFDictionaryCreateMutable(nullptr, 0, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
    for (auto& [k, v] : kv) {
        CFStringRef ks = CFStringCreateWithCString(nullptr, k, kCFStringEncodingUTF8);
        CFDictionarySetValue(m, ks, v);
        CFRelease(ks);
    }
    CFDataRef x = CFPropertyListCreateData(nullptr, m, kCFPropertyListBinaryFormat_v1_0, 0, nullptr);
    CFRelease(m);
    if (!x) return;
    std::string tmp = path + ".tmp";
    if (FILE* f = fopen(tmp.c_str(), "wb")) {
        fwrite(CFDataGetBytePtr(x), 1, (size_t)CFDataGetLength(x), f);
        fclose(f);
        chmod(tmp.c_str(), 0600);
        rename(tmp.c_str(), path.c_str());
    }
    CFRelease(x);
}

void put_side(const std::string& path, const std::string& body) {
    std::string tmp = path + ".tmp";
    if (FILE* f = fopen(tmp.c_str(), "w")) {
        fwrite(body.data(), 1, body.size(), f);
        fclose(f);
        chmod(tmp.c_str(), 0644);
        rename(tmp.c_str(), path.c_str());
    }
}

void serve_file(int fd, const std::string& path, const std::string& range, bool head, bool pace = false) {
    int f = open(path.c_str(), O_RDONLY);
    struct stat st;
    if (f < 0 || fstat(f, &st) != 0) {
        if (f >= 0) close(f);
        reply(fd, 404, "Not Found", "text/plain", "not found\n", head);
        return;
    }
    uint64_t size = (uint64_t)st.st_size, a = 0, b = size ? size - 1 : 0;
    bool partial = false;
    if (range.rfind("bytes=", 0) == 0 && size) {
        unsigned long long x = 0, y = 0;
        const char* r = range.c_str() + 6;
        if (sscanf(r, "%llu-%llu", &x, &y) == 2) { a = x; b = std::min<uint64_t>(y, size - 1); partial = true; }
        else if (sscanf(r, "%llu-", &x) == 1) { a = x; partial = true; }
        if (partial && a > b) {
            close(f);
            char h[160];
            int n = snprintf(h, sizeof h, "HTTP/1.1 416 Range Not Satisfiable\r\nContent-Range: bytes */%llu\r\nContent-Length: 0\r\nConnection: close\r\n\r\n",
                             (unsigned long long)size);
            write_all(fd, h, (size_t)n);
            return;
        }
    }
    uint64_t len = size ? b - a + 1 : 0;
    char h[400];
    int n = partial
        ? snprintf(h, sizeof h, "HTTP/1.1 206 Partial Content\r\nContent-Type: application/octet-stream\r\nContent-Length: %llu\r\n"
                   "Content-Range: bytes %llu-%llu/%llu\r\nAccept-Ranges: bytes\r\nConnection: close\r\n\r\n",
                   (unsigned long long)len, (unsigned long long)a, (unsigned long long)b, (unsigned long long)size)
        : snprintf(h, sizeof h, "HTTP/1.1 200 OK\r\nContent-Type: application/octet-stream\r\nContent-Length: %llu\r\n"
                   "Accept-Ranges: bytes\r\nConnection: close\r\n\r\n", (unsigned long long)len);
    bool ok = write_all(fd, h, (size_t)n);
    if (ok && !head && len) {
        // Pace the IPA transfer over ~kPaceSecs so SpringBoard's placeholder shows a moving progress bar: over loopback
        // the file would otherwise arrive instantly and the bar would jump straight to "Installing". Small files are
        // left alone (nothing to show). 64 KiB chunks keep the bar smooth.
        const double kPaceSecs = 6.0;
        bool throttle = pace && len > (2u << 20);
        uint64_t total = len;
        struct timeval t0; gettimeofday(&t0, nullptr);
        std::vector<char> buf(throttle ? (1 << 16) : (1 << 18));
        if (lseek(f, (off_t)a, SEEK_SET) < 0) ok = false;
        while (ok && len) {
            ssize_t r = read(f, buf.data(), (size_t)std::min<uint64_t>(len, buf.size()));
            if (r <= 0) break;
            ok = write_all(fd, buf.data(), (size_t)r);
            len -= (uint64_t)r;
            if (throttle && len) {
                double sent_frac = (double)(total - len) / (double)total;
                struct timeval now; gettimeofday(&now, nullptr);
                double elapsed = (now.tv_sec - t0.tv_sec) + (now.tv_usec - t0.tv_usec) / 1e6;
                double want = sent_frac * kPaceSecs;
                if (want > elapsed) usleep((useconds_t)((want - elapsed) * 1e6));
            }
        }
    }
    close(f);
}

void handle(int fd) {
    int one = 1;
    setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof one);
    struct timeval tv = {30, 0};
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
    std::string req;
    char buf[2048];
    while (req.find("\r\n\r\n") == std::string::npos && req.size() < 16384) {
        ssize_t r = recv(fd, buf, sizeof buf, 0);
        if (r <= 0) { close(fd); return; }
        req.append(buf, (size_t)r);
    }
    size_t sp1 = req.find(' '), sp2 = sp1 == std::string::npos ? sp1 : req.find(' ', sp1 + 1);
    if (sp2 == std::string::npos) { close(fd); return; }
    std::string method = req.substr(0, sp1), target = req.substr(sp1 + 1, sp2 - sp1 - 1), range;
    for (size_t p = req.find("\r\n"); p != std::string::npos && p + 2 < req.size(); p = req.find("\r\n", p + 2)) {
        std::string line = req.substr(p + 2, req.find("\r\n", p + 2) - p - 2);
        if (lower(line.substr(0, 6)) == "range:") { range = line.substr(6); range.erase(0, range.find_first_not_of(' ')); }
    }
    bool head = method == "HEAD";
    if (size_t q = target.find('?'); q != std::string::npos) target.resize(q);
    if (target == "/bag.xml") {   // itunesstored's URL bag (ipa_server_seed_prefs points InitiateSessionURL here)
        logf("%s %s", method.c_str(), target.c_str());
        reply(fd, 200, "OK", "text/xml", url_bag(), head);
        close(fd);
        return;
    }
    std::string name = target.size() > 3 ? pct_decode(target.substr(3)) : "";
    std::string work = work_dir();
    logf("%s %s", method.c_str(), target.c_str());
    if ((method != "GET" && !head) || target.size() < 4 || target[0] != '/' || target[2] != '/' || name.empty() ||
        name.find('/') != std::string::npos || name[0] == '.' || work.empty()) {
        reply(fd, 404, "Not Found", "text/plain", "not found\n", head);
        close(fd);
        return;
    }
    std::string ipa = work + "/" + name;
    char kind = target[1];
    if (kind == 'i') {
        if (!head) put_side(work + "/." + name + ".fetched", "1\n");
        serve_file(fd, ipa, range, head, /*pace=*/true);
    } else if (kind == 'm' || kind == 'c') {
        IpaInfo info;
        if (!read_ipa(ipa, &info, true)) reply(fd, 404, "Not Found", "text/plain", "no such IPA\n", head);
        else if (kind == 'c') {
            if (info.icon.empty()) reply(fd, 404, "Not Found", "text/plain", "no icon\n", head);
            else reply(fd, 200, "OK", "image/png", std::string(info.icon.begin(), info.icon.end()), head);
        } else {
            std::string base;
            { std::lock_guard<std::mutex> lk(g_mu); base = g_base; }
            put_side(work + "/." + name + ".info", info.bundle_id + "\t" + info.version + "\t" + info.title + "\n");
            reply(fd, 200, "OK", "text/xml", manifest(name, info, base), head);
        }
    } else reply(fd, 404, "Not Found", "text/plain", "not found\n", head);
    close(fd);
}

}  // namespace

std::string ipa_server_start(const std::string& work_dir) {
    std::lock_guard<std::mutex> lk(g_mu);
    g_work = work_dir;
    if (!g_base.empty()) return g_base;
    int s = socket(AF_INET, SOCK_STREAM, 0);
    if (s < 0) { logf("socket: %s", strerror(errno)); return ""; }
    int one = 1;
    setsockopt(s, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
    sockaddr_in a{};
    a.sin_len = sizeof a;
    a.sin_family = AF_INET;
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    a.sin_port = 0;   // any free port: two app instances, or a stale one, never clash
    socklen_t al = sizeof a;
    if (bind(s, (sockaddr*)&a, sizeof a) != 0 || listen(s, 16) != 0 || getsockname(s, (sockaddr*)&a, &al) != 0) {
        logf("bind/listen: %s", strerror(errno));
        close(s);
        return "";
    }
    g_base = "http://127.0.0.1:" + std::to_string(ntohs(a.sin_port));
    logf("listening on %s", g_base.c_str());
    std::thread([s] {
        for (;;) {
            int c = accept(s, nullptr, nullptr);
            if (c < 0) { if (errno == EINTR) continue; usleep(100000); continue; }
            std::thread(handle, c).detach();
        }
    }).detach();
    return g_base;
}

static void mkdirs(const std::string& path) {   // mkdir -p
    for (size_t i = 1; i <= path.size(); i++)
        if (i == path.size() || path[i] == '/') mkdir(path.substr(0, i).c_str(), 0755);
}

// Points the guest's itunesstored at this server's URL bag (GET /bag.xml): InitiateSessionURL + UnsignedBags in the
// overlay's mobile preferences. Apple's real bag is signed with a chain iOS 6 cannot verify, and without a bag every
// download waits forever; an unsigned bag is accepted once the overlay is marked an internal build (see
// ipa_server_seed_internal_build). Call before iOS boots (itunesstored reads its preferences at launch).
void ipa_server_seed_prefs(const std::string& overlay, const std::string& base) {
    if (base.empty()) return;
    std::string dir = overlay + "/private/var/mobile/Library/Preferences";
    mkdirs(dir);
    CFStringRef url = CFStringCreateWithCString(nullptr, (base + "/bag.xml").c_str(), kCFStringEncodingUTF8);
    // Both domains: iTunesStore.framework reads the bag URL override from one of them, StoreServices from the other.
    for (const char* dom : {"com.apple.itunesstored", "com.apple.iTunesStore"})
        set_prefs(dir + "/" + dom + ".plist", {{"InitiateSessionURL", url}, {"UnsignedBags", kCFBooleanTrue}});
    CFRelease(url);
}

// Marks the overlay an "internal build" so itunesstored's +[ISURLBag _allowUnsignedBags] is true and it accepts our
// unsigned bag. MobileGestalt derives InternalBuild from ReleaseType in SystemVersion.plist, so we shadow that file in
// the overlay (copied from the rootfs, ReleaseType added). This is device-independent -- unlike the bag disk-cache key,
// it needs no per-device reverse-engineering. It does make other system frameworks run in internal-build mode (extra
// logging/asserts); benign for the emulator. Call before iOS boots.
void ipa_server_seed_internal_build(const std::string& overlay, const std::string& rootfs) {
    const std::string rel = "/System/Library/CoreServices/SystemVersion.plist";
    std::string dst = overlay + rel, src = rootfs + rel;
    // Read whichever copy already exists in the overlay, else the rootfs original.
    CFMutableDictionaryRef m = nullptr;
    for (const std::string& p : {dst, src}) {
        if (FILE* f = fopen(p.c_str(), "rb")) {
            std::vector<uint8_t> b; uint8_t buf[65536];
            for (size_t n; (n = fread(buf, 1, sizeof buf, f)) > 0;) b.insert(b.end(), buf, buf + n);
            fclose(f);
            CFDataRef d = CFDataCreate(nullptr, b.data(), (CFIndex)b.size());
            CFPropertyListRef pl = CFPropertyListCreateWithData(nullptr, d, kCFPropertyListMutableContainersAndLeaves, nullptr, nullptr);
            CFRelease(d);
            if (pl && CFGetTypeID(pl) == CFDictionaryGetTypeID()) { m = (CFMutableDictionaryRef)pl; break; }
            else if (pl) CFRelease(pl);
        }
    }
    if (!m) return;   // no SystemVersion to base it on: leave the overlay as is
    CFDictionarySetValue(m, CFSTR("ReleaseType"), CFSTR("Internal"));
    CFDataRef x = CFPropertyListCreateData(nullptr, m, kCFPropertyListXMLFormat_v1_0, 0, nullptr);
    CFRelease(m);
    if (!x) return;
    mkdirs(overlay + "/System/Library/CoreServices");
    std::string tmp = dst + ".tmp";
    if (FILE* f = fopen(tmp.c_str(), "wb")) {
        fwrite(CFDataGetBytePtr(x), 1, (size_t)CFDataGetLength(x), f);
        fclose(f);
        chmod(tmp.c_str(), 0644);
        rename(tmp.c_str(), dst.c_str());
    }
    CFRelease(x);
}

// "4.3" vs "4.2.1": compares dotted numbers field by field (missing fields are 0). <0, 0, >0.
static int version_cmp(const std::string& a, const std::string& b) {
    size_t i = 0, j = 0;
    while (i < a.size() || j < b.size()) {
        long x = 0, y = 0;
        while (i < a.size() && a[i] != '.') { if (isdigit((unsigned char)a[i])) x = x * 10 + (a[i] - '0'); i++; }
        while (j < b.size() && b[j] != '.') { if (isdigit((unsigned char)b[j])) y = y * 10 + (b[j] - '0'); j++; }
        if (x != y) return x < y ? -1 : 1;
        i++; j++;
    }
    return 0;
}

std::string ipa_check_min_os(const std::string& path, const std::string& os_version) {
    IpaInfo info;
    if (os_version.empty() || !read_ipa(path, &info, false) || info.min_os.empty()) return "";   // cannot tell: let iOS decide
    if (version_cmp(os_version, info.min_os) >= 0) return "";
    std::string name = info.title.empty() ? info.bundle_id : info.title;
    return name + " needs iOS " + info.min_os + " or later. This iPhone runs iOS " + os_version + ".";
}

