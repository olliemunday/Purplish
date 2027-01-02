// See ipa_server.h.
#include "ipa_server.h"
#include <arpa/inet.h>
#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <poll.h>
#include <atomic>
#include <sys/stat.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>
#include <algorithm>
#include <mutex>
#include <functional>
#include <string>
#include <thread>
#include <vector>
#include "ipsw.h"   // native/ipsw: Zip
#include "store_server.h"
#include <dirent.h>
// Property lists: CoreFoundation on Apple hosts, plat/plist.h elsewhere. PURPLISH_SERVERS_PORTABLE builds the
// second form on the Mac, to compare the two (native/plat/tests/servers_test.cpp).
#if defined(__APPLE__) && !defined(PURPLISH_SERVERS_PORTABLE)
#define SERVERS_CF 1
#include <CoreFoundation/CoreFoundation.h>
#else
#include "plat/plist.h"
#endif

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

// A send to a client that went away must give an error, not SIGPIPE: a socket option on Apple, a send flag elsewhere.
#ifdef __APPLE__
const int kSendFlags = 0;
#else
const int kSendFlags = MSG_NOSIGNAL;
#endif
void no_sigpipe(int fd) {
#ifdef __APPLE__
    int one = 1;
    setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof one);
#else
    (void)fd;
#endif
}
sockaddr_in inet_addr4(uint16_t port) {
    sockaddr_in a{};
#ifdef __APPLE__
    a.sin_len = sizeof a;
#endif
    a.sin_family = AF_INET;
    a.sin_port = htons(port);
    return a;
}

bool write_all(int fd, const void* p, size_t n) {
    const char* b = (const char*)p;
    while (n) {
        ssize_t w = send(fd, b, n, kSendFlags);
        if (w < 0 && errno == EINTR) continue;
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

// ---- files ----
// The overlay and its media folder are written by the guest, and a link it plants there would send the host
// elsewhere. Below `root`, the parts of `rel` ("a/b/c") are used only when none of them is one.
bool no_links(const std::string& root, const std::string& rel) {
    for (size_t b = 0; b != std::string::npos;) {
        b = rel.find('/', b + 1);
        struct stat st;
        if (lstat((root + "/" + rel.substr(0, b)).c_str(), &st) != 0) return errno == ENOENT;
        if (S_ISLNK(st.st_mode)) return false;
    }
    return true;
}
// The work folder, opened part by part from the overlay down when it is the guest's media folder.
int open_work(const std::string& work) {
    static const char kTail[] = "/private/var/mobile/Media/Purplish/work";
    const size_t n = sizeof kTail - 1;
    if (work.size() < n || work.compare(work.size() - n, n, kTail) != 0) return open(work.c_str(), O_RDONLY | O_DIRECTORY);
    int fd = open(work.substr(0, work.size() - n).c_str(), O_RDONLY | O_DIRECTORY);
    for (const char* part : {"private", "var", "mobile", "Media", "Purplish", "work"}) {
        if (fd < 0) break;
        int next = openat(fd, part, O_RDONLY | O_DIRECTORY | O_NOFOLLOW);
        close(fd);
        fd = next;
    }
    return fd;
}
bool read_whole(const std::string& path, std::vector<uint8_t>* b) {
    FILE* f = fopen(path.c_str(), "rb");
    if (!f) return false;
    uint8_t buf[65536];
    for (size_t n; (n = fread(buf, 1, sizeof buf, f)) > 0;) b->insert(b->end(), buf, buf + n);
    fclose(f);
    return true;
}
// Writes path through path.tmp. These folders are guest-writable, so a link planted at the tmp name is removed, not
// followed (the rename replaces a link at path itself).
void replace_file(const std::string& path, const void* p, size_t n, mode_t mode) {
    std::string tmp = path + ".tmp";
    unlink(tmp.c_str());
    int fd = open(tmp.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW, 0600);
    if (fd < 0) return;
    for (const char* b = (const char*)p; n;) {
        ssize_t w = write(fd, b, n);
        if (w < 0 && errno == EINTR) continue;
        if (w <= 0) { close(fd); unlink(tmp.c_str()); return; }
        b += w;
        n -= (size_t)w;
    }
    fchmod(fd, mode);
    close(fd);
    rename(tmp.c_str(), path.c_str());
}

// ---- IPA metadata ----
struct IpaInfo {
    std::string bundle_id, version, title, min_os;
    std::string executable;   // CFBundleExecutable; after read_ipa, the program's name in the zip
    std::vector<uint8_t> icon;
};

// ---- property lists (two forms of the same five functions) ----
#ifdef SERVERS_CF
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
// The Info.plist fields, and the icon names in order of preference. false: it does not parse.
bool parse_info_plist(const std::vector<uint8_t>& data, IpaInfo* info, std::vector<std::string>* icons) {
    CFDataRef d = CFDataCreate(nullptr, data.data(), (CFIndex)data.size());
    CFPropertyListRef p = CFPropertyListCreateWithData(nullptr, d, kCFPropertyListImmutable, nullptr, nullptr);
    CFRelease(d);
    if (!p) return false;
    info->bundle_id = cfstr(dget(p, "CFBundleIdentifier"));
    info->version = cfstr(dget(p, "CFBundleVersion"));
    if (info->version.empty()) info->version = cfstr(dget(p, "CFBundleShortVersionString"));
    if (info->version.empty()) info->version = "1.0";
    info->title = cfstr(dget(p, "CFBundleDisplayName"));
    if (info->title.empty()) info->title = cfstr(dget(p, "CFBundleName"));
    info->min_os = cfstr(dget(p, "MinimumOSVersion"));
    info->executable = cfstr(dget(p, "CFBundleExecutable"));
    add_names(dget(dget(dget(p, "CFBundleIcons"), "CFBundlePrimaryIcon"), "CFBundleIconFiles"), *icons);
    add_names(dget(p, "CFBundleIconFiles"), *icons);
    add_names(dget(p, "CFBundleIconFile"), *icons);
    CFRelease(p);
    return true;
}

// {bag: <the bag as data>}, XML.
std::string wrap_bag(const std::string& inner) {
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
    if (std::vector<uint8_t> b; read_whole(path, &b)) {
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
    replace_file(path, CFDataGetBytePtr(x), (size_t)CFDataGetLength(x), 0600);
    CFRelease(x);
}

// The two keys that point itunesstored at our bag.
void set_bag_prefs(const std::string& path, const std::string& bag_url) {
    CFStringRef url = CFStringCreateWithCString(nullptr, bag_url.c_str(), kCFStringEncodingUTF8);
    set_prefs(path, {{"InitiateSessionURL", url}, {"UnsignedBags", kCFBooleanTrue}});
    CFRelease(url);
}

// Removes keys starting with any of `prefixes` from a guest preferences plist (if it exists).
void drop_prefs(const std::string& path, const std::vector<const char*>& prefixes) {
    std::vector<uint8_t> b;
    if (!read_whole(path, &b)) return;
    CFDataRef d = CFDataCreate(nullptr, b.data(), (CFIndex)b.size());
    CFPropertyListRef p = CFPropertyListCreateWithData(nullptr, d, kCFPropertyListMutableContainersAndLeaves, nullptr, nullptr);
    CFRelease(d);
    if (!p || CFGetTypeID(p) != CFDictionaryGetTypeID()) { if (p) CFRelease(p); return; }
    CFMutableDictionaryRef m = (CFMutableDictionaryRef)p;
    CFIndex n = CFDictionaryGetCount(m);
    std::vector<const void*> keys((size_t)n);
    CFDictionaryGetKeysAndValues(m, keys.data(), nullptr);
    bool changed = false;
    for (const void* k : keys) {
        std::string ks = cfstr((CFTypeRef)k);
        for (const char* pre : prefixes)
            if (ks.rfind(pre, 0) == 0) { CFDictionaryRemoveValue(m, k); changed = true; break; }
    }
    if (changed)
        if (CFDataRef x = CFPropertyListCreateData(nullptr, m, kCFPropertyListBinaryFormat_v1_0, 0, nullptr)) {
            replace_file(path, CFDataGetBytePtr(x), (size_t)CFDataGetLength(x), 0600);
            CFRelease(x);
        }
    CFRelease(m);
}

// SystemVersion.plist: ProductVersion ("" if none) and the same list, as XML, with ReleaseType Internal.
// false: not a dictionary.
bool system_version(const std::vector<uint8_t>& b, std::string* product_version, std::string* internal_xml) {
    CFDataRef d = CFDataCreate(nullptr, b.data(), (CFIndex)b.size());
    CFPropertyListRef pl = CFPropertyListCreateWithData(nullptr, d, kCFPropertyListMutableContainersAndLeaves, nullptr, nullptr);
    CFRelease(d);
    if (!pl || CFGetTypeID(pl) != CFDictionaryGetTypeID()) { if (pl) CFRelease(pl); return false; }
    CFMutableDictionaryRef m = (CFMutableDictionaryRef)pl;
    char ver[16] = "";
    if (CFStringRef v = (CFStringRef)CFDictionaryGetValue(m, CFSTR("ProductVersion")); v && CFGetTypeID(v) == CFStringGetTypeID())
        CFStringGetCString(v, ver, sizeof ver, kCFStringEncodingUTF8);
    *product_version = ver;
    CFDictionarySetValue(m, CFSTR("ReleaseType"), CFSTR("Internal"));
    if (CFDataRef x = CFPropertyListCreateData(nullptr, m, kCFPropertyListXMLFormat_v1_0, 0, nullptr)) {
        internal_xml->assign((const char*)CFDataGetBytePtr(x), (size_t)CFDataGetLength(x));
        CFRelease(x);
    }
    CFRelease(m);
    return true;
}
#else
namespace pl = plat::plist;

// CoreFoundation gives "" for anything but a string, and stops at a NUL.
std::string plstr(const pl::Value* v) { return v && v->is(pl::Value::Type::String) ? std::string(v->s.c_str()) : std::string(); }
const pl::Value* dget(const pl::Value* d, const char* k) { return d ? d->get(k) : nullptr; }
void add_names(const pl::Value* v, std::vector<std::string>& out) {
    if (!v) return;
    if (v->is(pl::Value::Type::String)) { out.push_back(plstr(v)); return; }
    if (v->is(pl::Value::Type::Array)) for (auto& e : v->a) out.push_back(plstr(&e));
}

bool parse_info_plist(const std::vector<uint8_t>& data, IpaInfo* info, std::vector<std::string>* icons) {
    pl::Value root;
    if (!pl::parse(data.data(), data.size(), &root)) return false;
    const pl::Value* p = &root;
    info->bundle_id = plstr(dget(p, "CFBundleIdentifier"));
    info->version = plstr(dget(p, "CFBundleVersion"));
    if (info->version.empty()) info->version = plstr(dget(p, "CFBundleShortVersionString"));
    if (info->version.empty()) info->version = "1.0";
    info->title = plstr(dget(p, "CFBundleDisplayName"));
    if (info->title.empty()) info->title = plstr(dget(p, "CFBundleName"));
    info->min_os = plstr(dget(p, "MinimumOSVersion"));
    info->executable = plstr(dget(p, "CFBundleExecutable"));
    add_names(dget(dget(dget(p, "CFBundleIcons"), "CFBundlePrimaryIcon"), "CFBundleIconFiles"), *icons);
    add_names(dget(p, "CFBundleIconFiles"), *icons);
    add_names(dget(p, "CFBundleIconFile"), *icons);
    return true;
}

std::string wrap_bag(const std::string& inner) {
    pl::Value outer = pl::Value::dict();
    outer.set("bag", pl::Value::data(inner.data(), inner.size()));
    std::string out;
    return pl::write(outer, pl::Format::Xml, &out) ? out : std::string();
}

bool load_dict(const std::vector<uint8_t>& b, pl::Value* out) {
    return pl::parse(b.data(), b.size(), out) && out->is(pl::Value::Type::Dict);
}
void write_prefs(const std::string& path, const pl::Value& m) {
    std::string out;
    if (pl::write(m, pl::Format::Binary, &out)) replace_file(path, out.data(), out.size(), 0600);
}
void set_bag_prefs(const std::string& path, const std::string& bag_url) {
    pl::Value m;
    if (std::vector<uint8_t> b; !read_whole(path, &b) || !load_dict(b, &m)) m = pl::Value::dict();
    m.set("InitiateSessionURL", pl::Value(bag_url));
    m.set("UnsignedBags", pl::Value(true));
    write_prefs(path, m);
}
void drop_prefs(const std::string& path, const std::vector<const char*>& prefixes) {
    pl::Value m;
    if (std::vector<uint8_t> b; !read_whole(path, &b) || !load_dict(b, &m)) return;
    bool changed = false;
    for (auto it = m.d.begin(); it != m.d.end();) {
        bool hit = false;
        for (const char* pre : prefixes) hit = hit || it->first.rfind(pre, 0) == 0;
        if (hit) { it = m.d.erase(it); changed = true; }
        else ++it;
    }
    if (changed) write_prefs(path, m);
}

bool system_version(const std::vector<uint8_t>& b, std::string* product_version, std::string* internal_xml) {
    pl::Value m;
    if (!load_dict(b, &m)) return false;
    std::string v = plstr(m.get("ProductVersion"));
    *product_version = v.size() < 16 ? v : std::string();
    m.set("ReleaseType", pl::Value("Internal"));
    pl::write(m, pl::Format::Xml, internal_xml);
    return true;
}
#endif

std::string lower(std::string s) { for (auto& c : s) c = (char)tolower((unsigned char)c); return s; }

// IPAs come from anywhere: nothing bigger than this is read into memory.
constexpr uint64_t kMaxInfoPlist = 8u << 20, kMaxIcon = 4u << 20;
constexpr size_t kMaxIconNames = 64;

bool read_ipa_unchecked(const std::string& path, IpaInfo* info, bool want_icon) {
    ipsw::Zip z;
    std::string err;
    if (!z.open(path, &err)) { logf("%s: %s", path.c_str(), err.c_str()); return false; }
    std::string app;   // "Payload/X.app/"
    const ipsw::ZipEntry* ent = nullptr;
    for (auto& e : z.entries()) {
        const std::string& n = e.name;
        if (n.rfind("Payload/", 0) != 0) continue;
        size_t a = n.find(".app/", 8);
        if (a == std::string::npos || n.compare(a + 5, std::string::npos, "Info.plist") != 0) continue;
        if (n.find('/', 8) != a + 4) continue;   // Payload/X.app/Info.plist only
        app = n.substr(0, a + 5);
        ent = &e;
        break;
    }
    if (!ent) { logf("%s: no Payload/*.app/Info.plist", path.c_str()); return false; }
    std::vector<uint8_t> data;
    if (ent->csize > kMaxInfoPlist || ent->usize > kMaxInfoPlist) { logf("%s: Info.plist too large", path.c_str()); return false; }
    if (!z.read_all(*ent, &data, &err)) { logf("%s: Info.plist: %s", path.c_str(), err.c_str()); return false; }
    std::vector<std::string> icons;
    if (!parse_info_plist(data, info, &icons)) { logf("%s: Info.plist does not parse", path.c_str()); return false; }
    if (info->bundle_id.empty()) { logf("%s: no CFBundleIdentifier", path.c_str()); return false; }
    // "Payload/X.app/" + the program ("X" when the Info.plist names none).
    info->executable = app + (info->executable.empty() ? app.substr(8, app.size() - 13) : info->executable);
    if (!want_icon) return true;
    if (icons.size() > kMaxIconNames) icons.resize(kMaxIconNames);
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
        if (e.usize == 0 || e.usize > kMaxIcon || e.csize > kMaxIcon + 4096) continue;
        if (std::find(want.begin(), want.end(), lower(e.name)) == want.end()) continue;
        if (!best || e.usize > best->usize) best = &e;
    }
    if (best && !z.read_all(*best, &info->icon, &err)) info->icon.clear();
    return true;
}

bool read_ipa(const std::string& path, IpaInfo* info, bool want_icon) {
    try {
        return read_ipa_unchecked(path, info, want_icon);
    } catch (const std::exception& e) {   // a damaged zip can ask for more memory than there is
        logf("%s: %s", path.c_str(), e.what());
        return false;
    }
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
std::string url_bag(const std::string& base) {
    time_t now = time(nullptr);
    char ts[32];
    struct tm tm;
    strftime(ts, sizeof ts, "%Y-%m-%dT%H:%M:%SZ", gmtime_r(&now, &tm));
    std::string inner = std::string(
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
        "</dict>\n") +
        // The stock iOS 6 App Store's pages, purchases and downloads (store_server.h).
        store_bag_entries(base) +
        "</dict></plist>\n";
    return wrap_bag(inner);
}

// A side file in the work folder, through a temporary name, so a link at either name is replaced, not followed.
void put_side(int dir, const std::string& name, const std::string& body) {
    const std::string tmp = name + ".tmp";
    unlinkat(dir, tmp.c_str(), 0);
    int fd = openat(dir, tmp.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW, 0600);
    if (fd < 0) return;
    bool ok = write(fd, body.data(), body.size()) == (ssize_t)body.size();
    fchmod(fd, 0644);
    close(fd);
    if (!ok || renameat(dir, tmp.c_str(), dir, name.c_str()) != 0) unlinkat(dir, tmp.c_str(), 0);
}

// f: the open file (closed here), or < 0.
void serve_fd(int fd, int f, const std::string& range, bool head, bool pace) {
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
void serve_file(int fd, const std::string& path, const std::string& range, bool head) {
    serve_fd(fd, open(path.c_str(), O_RDONLY), range, head, false);
}

// A body produced while it is sent (store_server: an IPA proxied from the Internet Archive). Range "bytes=a-[b]" honoured.
void serve_stream(int fd, uint64_t size, const std::function<bool(uint64_t, void*, size_t)>& src, const std::string& range, bool head) {
    uint64_t a = 0, b = size ? size - 1 : 0;
    bool partial = false;
    unsigned long long x = 0, y = 0;
    if (range.rfind("bytes=", 0) == 0 && size) {
        if (sscanf(range.c_str() + 6, "%llu-%llu", &x, &y) == 2) { a = x; b = std::min<uint64_t>(y, size - 1); partial = true; }
        else if (sscanf(range.c_str() + 6, "%llu-", &x) == 1) { a = x; partial = true; }
    }
    if (partial && a > b) {
        char h[160];
        int n = snprintf(h, sizeof h, "HTTP/1.1 416 Range Not Satisfiable\r\nContent-Range: bytes */%llu\r\nContent-Length: 0\r\nConnection: close\r\n\r\n",
                         (unsigned long long)size);
        write_all(fd, h, (size_t)n);
        return;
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
    std::vector<char> buf(1 << 20);
    for (uint64_t off = a; ok && !head && off <= b && len;) {
        size_t k = (size_t)std::min<uint64_t>(buf.size(), b + 1 - off);
        if (!src(off, buf.data(), k)) { logf("stream: source failed at %llu", (unsigned long long)off); break; }
        ok = write_all(fd, buf.data(), k);
        off += k;
    }
}

// Store development: PURPLISH_STORE_DEV=host:port forwards /s/ to a separately built store server (store-dev.sh), so
// store_server.cpp changes need no app restart. Falls back to the built-in store when nothing listens there.
bool store_proxy(int fd, const std::string& method, const std::string& target, const std::string& query,
                 const std::string& range, const std::string& body, const std::string& base) {
    const char* dev = getenv("PURPLISH_STORE_DEV");
    if (!dev || !*dev || getenv("PURPLISH_STORE_DEV_SERVER")) return false;   // (not in the dev server itself)
    std::string hp = dev;
    size_t c = hp.rfind(':');
    if (c == std::string::npos) return false;
    int s = socket(AF_INET, SOCK_STREAM, 0);
    if (s < 0) return false;
    sockaddr_in a = inet_addr4((uint16_t)atoi(hp.c_str() + c + 1));
    inet_pton(AF_INET, hp.substr(0, c).c_str(), &a.sin_addr);
    if (connect(s, (sockaddr*)&a, sizeof a) != 0) { close(s); return false; }
    no_sigpipe(s);
    std::string rq = method + " " + target + (query.empty() ? "" : "?" + query) + " HTTP/1.1\r\nHost: " + hp +
                     "\r\nX-Store-Base: " + base + "\r\nContent-Length: " + std::to_string(body.size()) + "\r\n" +
                     (range.empty() ? "" : "Range: " + range + "\r\n") + "Connection: close\r\n\r\n" + body;
    if (!write_all(s, rq.data(), rq.size())) { close(s); return false; }
    std::vector<char> buf(1 << 16);
    std::string head;   // the start of the reply, for the purchase check
    bool any = false;
    for (;;) {
        ssize_t r = recv(s, buf.data(), buf.size(), 0);
        if (r <= 0) break;
        any = true;
        if (head.size() < 4096) head.append(buf.data(), (size_t)std::min<ssize_t>(r, 4096));
        if (!write_all(fd, buf.data(), (size_t)r)) break;
    }
    close(s);
    logf("%s %s -> dev %s", method.c_str(), target.c_str(), any ? "ok" : "(empty)");
    if (target == "/s/buy" && head.find("purchaseSuccess") != std::string::npos) store_purchase_started();
    return any;
}

void handle(int fd) {
    no_sigpipe(fd);
    struct timeval tv = {30, 0};
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
    std::string req;
    char buf[2048];
    while (req.find("\r\n\r\n") == std::string::npos && req.size() < 16384) {
        ssize_t r = recv(fd, buf, sizeof buf, 0);
        if (r < 0 && errno == EINTR) continue;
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
    std::string query;
    if (size_t q = target.find('?'); q != std::string::npos) { query = target.substr(q + 1); target.resize(q); }
    std::string base;
    { std::lock_guard<std::mutex> lk(g_mu); base = g_base; }
    // iOS 7 appends "&os=7&locale=.." to the URL with no "?" before it, so match the prefix.
    if (target == "/bag.xml" || target.compare(0, 9, "/bag.xml&") == 0) {   // itunesstored's URL bag (ipa_server_seed_prefs points InitiateSessionURL here)
        logf("%s %s", method.c_str(), target.c_str());
        reply(fd, 200, "OK", "text/xml", url_bag(base), head);
        close(fd);
        return;
    }
    if (target.rfind("/s/", 0) == 0) {   // the stock App Store's backend (store_server.h)
        // POST body (purchases): Content-Length bytes, some already read with the headers. Capped: these are small plists.
        std::string body;
        size_t hend = req.find("\r\n\r\n") + 4;
        size_t clen = 0;
        for (size_t p = req.find("\r\n"); p != std::string::npos && p + 2 < hend; p = req.find("\r\n", p + 2))
            if (lower(req.substr(p + 2, 15)) == "content-length:") clen = (size_t)strtoul(req.c_str() + p + 17, nullptr, 10);
        if (clen > (1u << 20)) clen = 0;
        body = req.substr(hend, clen);
        while (body.size() < clen) {
            ssize_t r = recv(fd, buf, std::min(sizeof buf, clen - body.size()), 0);
            if (r <= 0) break;
            body.append(buf, (size_t)r);
        }
        for (size_t p = req.find("\r\n"); p != std::string::npos && p + 2 < hend; p = req.find("\r\n", p + 2))
            if (lower(req.substr(p + 2, 13)) == "x-store-base:") {   // forwarded by the app (store dev server)
                base = req.substr(p + 15, req.find("\r\n", p + 2) - p - 15);
                base.erase(0, base.find_first_not_of(' '));
            }
        if (store_proxy(fd, method, target, query, range, body, base)) { close(fd); return; }
        StoreReply sr;
        store_handle(method, target, query, body, base, &sr);
        logf("%s %s%s%s -> %d", method.c_str(), target.c_str(), query.empty() ? "" : "?", query.c_str(), sr.code);
        if (!sr.file.empty()) serve_file(fd, sr.file, range, head);
        else if (sr.stream) serve_stream(fd, sr.stream_size, sr.stream, range, head);
        else reply(fd, sr.code, sr.code == 200 ? "OK" : "Not Found", sr.type.empty() ? "text/plain" : sr.type, sr.body, head);
        close(fd);
        return;
    }
    std::string name = target.size() > 3 ? pct_decode(target.substr(3)) : "";
    std::string work = work_dir();
    logf("%s %s", method.c_str(), target.c_str());
    if ((method != "GET" && !head) || target.size() < 4 || target[0] != '/' || target[2] != '/' || name.empty() ||
        name.find('/') != std::string::npos || name.find('\0') != std::string::npos || name[0] == '.' || work.empty()) {
        reply(fd, 404, "Not Found", "text/plain", "not found\n", head);
        close(fd);
        return;
    }
    std::string ipa = work + "/" + name;
    char kind = target[1];
    // The work folder is guest-writable: a link or a pipe there must not send the host elsewhere or hang it.
    int dir = open_work(work);
    struct stat st;
    if (dir < 0 || (fstatat(dir, name.c_str(), &st, AT_SYMLINK_NOFOLLOW) == 0 && !S_ISREG(st.st_mode))) {
        reply(fd, 404, "Not Found", "text/plain", "not found\n", head);
    } else if (kind == 'i') {
        if (!head) put_side(dir, "." + name + ".fetched", "1\n");
        serve_fd(fd, openat(dir, name.c_str(), O_RDONLY | O_NOFOLLOW | O_NONBLOCK), range, head, /*pace=*/true);
    } else if (kind == 'm' || kind == 'c') {
        IpaInfo info;
        if (!read_ipa(ipa, &info, true)) reply(fd, 404, "Not Found", "text/plain", "no such IPA\n", head);
        else if (kind == 'c') {
            if (info.icon.empty()) reply(fd, 404, "Not Found", "text/plain", "no icon\n", head);
            else reply(fd, 200, "OK", "image/png", std::string(info.icon.begin(), info.icon.end()), head);
        } else {
            put_side(dir, "." + name + ".info", info.bundle_id + "\t" + info.version + "\t" + info.title + "\n");
            reply(fd, 200, "OK", "text/xml", manifest(name, info, base), head);
        }
    } else reply(fd, 404, "Not Found", "text/plain", "not found\n", head);
    if (dir >= 0) close(dir);
    close(fd);
}

// An exception that leaves a detached thread ends the whole emulator.
void serve_client(int fd) {
    try {
        handle(fd);   // closes fd as its last step
    } catch (const std::exception& e) {
        logf("request: %s", e.what());
        close(fd);
    }
}

}  // namespace

static std::atomic<bool> g_reopen{false};

void ipa_server_resume() { g_reopen = true; }

std::string ipa_server_start(const std::string& work_dir) {
    std::lock_guard<std::mutex> lk(g_mu);
    g_work = work_dir;
    if (!g_base.empty()) return g_base;
    int s = socket(AF_INET, SOCK_STREAM, 0);
    if (s < 0) { logf("socket: %s", strerror(errno)); return ""; }
    int one = 1;
    setsockopt(s, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
    // 0: any free port, so two app instances never clash.
    sockaddr_in a = inet_addr4((uint16_t)atoi(getenv("PURPLISH_IPA_PORT") ? getenv("PURPLISH_IPA_PORT") : "0"));
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    socklen_t al = sizeof a;
    if (bind(s, (sockaddr*)&a, sizeof a) != 0 || listen(s, 16) != 0 || getsockname(s, (sockaddr*)&a, &al) != 0) {
        logf("bind/listen: %s", strerror(errno));
        close(s);
        return "";
    }
    fcntl(s, F_SETFL, fcntl(s, F_GETFL) | O_NONBLOCK);
    g_base = "http://127.0.0.1:" + std::to_string(ntohs(a.sin_port));
    logf("listening on %s", g_base.c_str());
    // iOS reclaims a suspended app's sockets. Back in the foreground the old listener may fail every accept, or
    // (iPhone 8 Plus, iOS 16) just never return one while clients' connects hang. So: wait with poll, and listen
    // again on the same port (the guest's bag URL and the App Store's tab URLs name it) after an error, or when
    // ipa_server_resume() says the app was in the background.
    uint16_t port = ntohs(a.sin_port);
    std::thread([s, port]() mutable {
        int fails = 0;
        for (;;) {
            bool reopen = g_reopen.exchange(false);
            if (!reopen && s >= 0) {
                pollfd pf{s, POLLIN, 0};
                int r = poll(&pf, 1, 500);
                if (r == 0 || (r < 0 && errno == EINTR)) continue;
                if (r > 0 && !(pf.revents & (POLLERR | POLLHUP | POLLNVAL))) {
                    int c = accept(s, nullptr, nullptr);
                    if (c >= 0) {
                        fcntl(c, F_SETFL, fcntl(c, F_GETFL) & ~O_NONBLOCK);   // BSD: accepted sockets inherit it
                        fails = 0;
                        try { std::thread(serve_client, c).detach(); }
                        catch (const std::exception& e) { logf("thread: %s", e.what()); close(c); }
                        continue;
                    }
                    if (errno == EINTR || errno == ECONNABORTED || errno == EWOULDBLOCK) continue;
                }
                usleep(100000);
                if (++fails < 3) continue;
            }
            if (s >= 0) { close(s); s = -1; }   // free the port first; a failed rebind retries next round
            int n = socket(AF_INET, SOCK_STREAM, 0);
            int one = 1;
            setsockopt(n, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
            sockaddr_in b = inet_addr4(port);
            b.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
            if (n >= 0 && bind(n, (sockaddr*)&b, sizeof b) == 0 && listen(n, 16) == 0) {
                fcntl(n, F_SETFL, fcntl(n, F_GETFL) | O_NONBLOCK);
                s = n;
                fails = 0;
                logf("listener reopened on port %u (%s)", port, reopen ? "after background" : strerror(errno));
            } else {
                if (n >= 0) close(n);
                if (fails % 50 == 3) logf("listener on port %u is gone and cannot be reopened: %s", port, strerror(errno));
                usleep(100000);
                ++fails;
            }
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
    for (const char* sub : {"private/var/mobile/Library/Preferences/com.apple.itunesstored.plist",
                            "private/var/mobile/Library/Preferences/com.apple.iTunesStore.plist",
                            "private/var/mobile/Library/Preferences/com.apple.AppStore.plist",
                            "private/var/mobile/Library/Caches/com.apple.iTunesStore/ISURLBag",
                            "private/var/mobile/Library/Caches/com.apple.AppStore"})
        if (!no_links(overlay, sub)) { logf("%s: a link in the path: the overlay's preferences are left alone", sub); return; }
    std::string dir = overlay + "/private/var/mobile/Library/Preferences";
    mkdirs(dir);
    // Both domains: iTunesStore.framework reads the bag URL override from one of them, StoreServices from the other.
    for (const char* dom : {"com.apple.itunesstored", "com.apple.iTunesStore"})
        set_bag_prefs(dir + "/" + dom + ".plist", base + "/bag.xml");
    // The server's port changes every launch, and the bag and the App Store's tab list hold absolute URLs: drop what an
    // earlier run cached (bag files + their ISURLBagExpire_* dates, AppStore's sections and navigation state).
    std::string caches = overlay + "/private/var/mobile/Library/Caches";
    for (const char* sub : {"/com.apple.iTunesStore/ISURLBag", "/com.apple.AppStore"}) {
        std::string d = caches + sub;
        std::vector<std::string> stack;
        if (struct stat st; lstat(d.c_str(), &st) == 0 && S_ISDIR(st.st_mode)) stack.push_back(d);   // not through a link
        while (!stack.empty()) {   // rm -r below d, keeping d
            std::string cur = stack.back();
            stack.pop_back();
            if (DIR* dp = opendir(cur.c_str())) {
                while (dirent* e = readdir(dp)) {
                    if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, "..")) continue;
                    std::string p = cur + "/" + e->d_name;
                    struct stat st;
                    bool isdir = e->d_type == DT_DIR ||
                                 (e->d_type == DT_UNKNOWN && lstat(p.c_str(), &st) == 0 && S_ISDIR(st.st_mode));
                    if (isdir) stack.push_back(p);
                    else unlink(p.c_str());
                }
                closedir(dp);
            }
        }
    }
    drop_prefs(dir + "/com.apple.itunesstored.plist", {"ISURLBagExpire_"});
    drop_prefs(dir + "/com.apple.AppStore.plist", {"ISURLBagExpire_", "SURootSections", "SULastSectionsVersion", "SULastSectionsStoreFront",
                                                    "SUSectionNavigationPath", "SUTransientNavigationPath"});
}

// Marks the overlay an "internal build" so itunesstored's +[ISURLBag _allowUnsignedBags] is true and it accepts our
// unsigned bag. MobileGestalt derives InternalBuild from ReleaseType in SystemVersion.plist, so we shadow that file in
// the overlay (copied from the rootfs, ReleaseType added). This is device-independent -- unlike the bag disk-cache key,
// it needs no per-device reverse-engineering. It does make other system frameworks run in internal-build mode (extra
// logging/asserts); benign for the emulator. Call before iOS boots.
// Not from iOS 8: there internal mode shows on screen (SpringBoard's raw INTERNAL_INSTALL_LEGAL_* lock screen text,
// AppleBasebandManager's "Baseband Firmware Not Found" alert) and the store backend serves iOS 6 and older (iOS 8 and 9 take the bag through storeshim.dylib, store_shim.h). An
// overlay marked by an older build gets the mark taken off, and its MobileGestalt cache (which kept ReleaseType
// Internal in CacheExtra) is dropped so it is rebuilt.
void ipa_server_seed_internal_build(const std::string& overlay, const std::string& rootfs) {
    const std::string rel = "/System/Library/CoreServices/SystemVersion.plist";
    std::string dst = overlay + rel, src = rootfs + rel;
    for (const char* sub : {"System/Library/CoreServices/SystemVersion.plist",
                            "private/var/mobile/Library/Caches/com.apple.MobileGestalt.plist"})
        if (!no_links(overlay, sub)) { logf("%s: a link in the path: left alone", sub); return; }
    // Read whichever copy already exists in the overlay, else the rootfs original.
    std::string ver, xml;
    bool found = false;
    for (const std::string& p : {dst, src}) {
        std::vector<uint8_t> b;
        if (read_whole(p, &b) && (found = system_version(b, &ver, &xml))) break;
    }
    if (!found) return;   // no SystemVersion to base it on: leave the overlay as is
    if (atoi(ver.c_str()) >= 8) {
        if (access(dst.c_str(), F_OK) == 0) {
            unlink(dst.c_str());   // only this function writes the overlay copy
            const std::string mg = overlay + "/private/var/mobile/Library/Caches/com.apple.MobileGestalt.plist";
            if (std::vector<uint8_t> b; read_whole(mg, &b)) {
                // base64(MD5("MGCopyAnswerReleaseType"))[:22], the cached ReleaseType answer
                static const char key[] = "9UCjT7Qfi4xLVvPAKIzTCQ";
                if (std::search(b.begin(), b.end(), key, key + sizeof key - 1) != b.end()) unlink(mg.c_str());
            }
        }
        return;
    }
    if (xml.empty()) return;
    mkdirs(overlay + "/System/Library/CoreServices");
    replace_file(dst, xml.data(), xml.size(), 0644);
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

bool ipa_read_info(const std::string& path, std::string* bundle_id, std::string* version, std::string* title,
                   std::vector<uint8_t>* icon) {
    IpaInfo i;
    if (!read_ipa(path, &i, icon != nullptr)) return false;
    if (bundle_id) *bundle_id = i.bundle_id;
    if (version) *version = i.version;
    if (title) *title = i.title;
    if (icon) *icon = std::move(i.icon);
    return true;
}

std::string ipa_check_min_os(const std::string& path, const std::string& os_version) {
    IpaInfo info;
    if (os_version.empty() || !read_ipa(path, &info, false) || info.min_os.empty()) return "";   // cannot tell: let iOS decide
    if (version_cmp(os_version, info.min_os) >= 0) return "";
    std::string name = info.title.empty() ? info.bundle_id : info.title;
    return name + " needs iOS " + info.min_os + " or later. This iPhone runs iOS " + os_version + ".";
}


bool ipa_macho_armv6_only(const std::string& path) {
    FILE* f = fopen(path.c_str(), "rb");
    if (!f) return false;
    unsigned char h[8 + 20 * 8] = {0};
    size_t n = fread(h, 1, sizeof h, f);
    fclose(f);
    if (n < 12) return false;
    auto be = [&](int o) { return (uint32_t)h[o] << 24 | h[o + 1] << 16 | h[o + 2] << 8 | h[o + 3]; };
    auto le = [&](int o) { return (uint32_t)h[o] | h[o + 1] << 8 | h[o + 2] << 16 | (uint32_t)h[o + 3] << 24; };
    if (be(0) == 0xcafebabe) {   // fat: armv7 slice present?
        uint32_t cnt = be(4);
        for (uint32_t i = 0; i < cnt && 8 + (i + 1) * 20 <= n; i++)
            if (be(8 + i * 20) == 12 && be(12 + i * 20) == 9) return false;
        return true;
    }
    return le(0) == 0xfeedface && le(4) == 12 && le(8) == 6;   // thin armv6
}

std::string ipa_guest_os_version(const std::string& rootfs) {
    std::vector<uint8_t> b;
    std::string version, xml;
    if (!read_whole(rootfs + "/System/Library/CoreServices/SystemVersion.plist", &b) || !system_version(b, &version, &xml))
        return "";
    return version;
}

namespace {
struct Slice {
    uint32_t cputype = 0, subtype = 0;
    bool encrypted = false;
};
// The slices of the Mach-O file f (thin or fat), with whether each one's FairPlay protection is still on.
std::vector<Slice> macho_slices(FILE* f) {
    auto at = [&](uint64_t off, void* p, size_t n) { return fseeko(f, (off_t)off, SEEK_SET) == 0 && fread(p, 1, n, f) == n; };
    auto be = [](const unsigned char* p) { return (uint32_t)p[0] << 24 | p[1] << 16 | p[2] << 8 | p[3]; };
    auto le = [](const unsigned char* p) { return (uint32_t)p[0] | p[1] << 8 | p[2] << 16 | (uint32_t)p[3] << 24; };
    std::vector<uint64_t> offsets;
    unsigned char h[28];
    if (!at(0, h, 8)) return {};
    if (be(h) == 0xcafebabe) {
        const uint32_t n = std::min<uint32_t>(be(h + 4), 20);
        for (uint32_t i = 0; i < n; i++) {
            unsigned char a[20];
            if (at(8 + i * 20, a, sizeof a)) offsets.push_back(be(a + 8));
        }
    } else offsets.push_back(0);
    std::vector<Slice> out;
    for (uint64_t off : offsets) {
        if (!at(off, h, sizeof h) || (le(h) != 0xfeedface && le(h) != 0xfeedfacf)) continue;
        Slice s;
        s.cputype = le(h + 4);
        s.subtype = le(h + 8) & 0x00ffffff;
        const uint32_t ncmds = le(h + 16), size = le(h + 20);
        std::vector<unsigned char> cmds(std::min<uint32_t>(size, 1u << 20));
        if (!cmds.empty() && at(off + (le(h) == 0xfeedfacf ? 32 : 28), cmds.data(), cmds.size()))
            for (size_t p = 0, i = 0; i < ncmds && p + 8 <= cmds.size(); i++) {
                const uint32_t cmd = le(&cmds[p]), len = le(&cmds[p + 4]);
                if (len < 8 || len > cmds.size() - p) break;
                if ((cmd == 0x21 || cmd == 0x2c) && len >= 20 && le(&cmds[p + 16]) != 0) s.encrypted = true;   // cryptid
                p += len;
            }
        out.push_back(s);
    }
    return out;
}
// How well a slice suits the processor: 0 = it cannot run there.
int slice_rank(const Slice& s, IpaCpu cpu) {
    if (s.cputype == 0x0100000c && s.subtype <= 1) return cpu == IpaCpu::arm64 ? 7 : 0;   // CPU_TYPE_ARM64: all, v8
    if (s.cputype != 12) return 0;   // CPU_TYPE_ARM
    switch (s.subtype) {
        case 0: return 1;
        case 5: return 2;                                   // v4t
        case 7: return 3;                                   // v5tej
        case 6: return 4;                                   // v6
        case 9: return cpu == IpaCpu::armv6 ? 0 : 5;        // v7
        case 11: return cpu == IpaCpu::armv7s || cpu == IpaCpu::arm64 ? 6 : 0;   // v7s
        default: return 0;
    }
}
}  // namespace

std::string ipa_check_binary(const std::string& path, IpaCpu cpu, const std::string& scratch_dir) {
    IpaInfo info;
    if (!read_ipa(path, &info, false)) return "";
    const std::string name = info.title.empty() ? info.bundle_id : info.title;
    std::string tmp = scratch_dir + "/program.XXXXXX";
    std::vector<Slice> slices;
    try {
        ipsw::Zip z;
        std::string err;
        const ipsw::ZipEntry* e = z.open(path, &err) ? z.find(info.executable) : nullptr;
        if (!e || e->usize > (1u << 30)) return "";
        const int fd = mkstemp(tmp.data());
        if (fd < 0) return "";
        close(fd);
        if (z.extract(*e, tmp, nullptr, &err)) {
            if (FILE* f = fopen(tmp.c_str(), "rb")) {
                slices = macho_slices(f);
                fclose(f);
            }
        } else logf("%s: %s", path.c_str(), err.c_str());
        unlink(tmp.c_str());
    } catch (const std::exception& ex) {   // as read_ipa: a damaged zip
        logf("%s: %s", path.c_str(), ex.what());
        unlink(tmp.c_str());
        return "";
    }
    if (slices.empty()) return "";   // not a Mach-O we can read: let iOS decide
    const Slice* best = nullptr;
    bool arm32 = false, arm64 = false;
    for (const Slice& s : slices) {
        arm32 = arm32 || s.cputype == 12;
        arm64 = arm64 || s.cputype == 0x0100000c;
        if (slice_rank(s, cpu) > (best ? slice_rank(*best, cpu) : 0)) best = &s;
    }
    if (!best) {
        if (arm32) return name + " is built for a newer processor than this iPhone has.";
        if (arm64) return name + " is built for 64-bit devices only. This iPhone is 32-bit.";
        return name + " has no code for an iPhone processor.";
    }
    if (best->encrypted && best->cputype == 0x0100000c) {   // the 32-bit one runs then (loader::has_arm64_slice)
        const Slice* best32 = nullptr;
        for (const Slice& s : slices)
            if (s.cputype == 12 && slice_rank(s, cpu) > (best32 ? slice_rank(*best32, cpu) : 0)) best32 = &s;
        if (best32) best = best32;
    }
    if (best->encrypted)
        return name + " is encrypted: it still has the App Store's copy protection. Only a decrypted IPA can be installed.";
    return "";
}
