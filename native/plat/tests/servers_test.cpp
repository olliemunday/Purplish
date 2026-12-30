// The two local servers of apprt/shared (ipa_server, store_server) over real loopback sockets, with the requests
// the guest sends. Test IPAs, the catalogue and the overlay are made here; nothing leaves the machine.
//   servers_test                     checks, in a fresh folder under $TMPDIR (removed afterwards)
//   servers_test --dump OUT FIXTURE  also writes every reply into OUT, to compare two builds of the servers
//                                    (same FIXTURE and PURPLISH_IPA_PORT for both)
// Damaged IPAs and hostile requests run off Apple only (in the Linux machine, under the sanitizers).
#include "../../../apprt/shared/ipa_server.h"
#ifndef __APPLE__
#include "../../../apprt/shared/seed_apps.h"
#include "../../ipsw/ipsw.h"
#include "../crypto.h"
#endif
#include "../../../apprt/shared/store_server.h"
#include <arpa/inet.h>
#include <dirent.h>
#include <netinet/in.h>
#include <signal.h>
#include <sqlite3.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>
#include <utime.h>
#include <zlib.h>
#include <algorithm>
#include <atomic>
#include <string>
#include <thread>
#include <vector>

namespace {

std::atomic<int> g_fails{0}, g_checks{0};
#define CHECK(c, what) do { g_checks++; if (!(c)) { g_fails++; fprintf(stderr, "FAIL line %d: %s\n", __LINE__, std::string(what).c_str()); } } while (0)

std::string g_fix, g_dump;
int g_port = 0;

void mkdirs(const std::string& p) {
    for (size_t i = 1; i <= p.size(); i++)
        if (i == p.size() || p[i] == '/') mkdir(p.substr(0, i).c_str(), 0755);
}
void put(const std::string& path, const std::string& data) {
    mkdirs(path.substr(0, path.rfind('/')));
    FILE* f = fopen(path.c_str(), "wb");
    if (!f) { perror(path.c_str()); exit(2); }
    fwrite(data.data(), 1, data.size(), f);
    fclose(f);
}
std::string slurp(const std::string& path) {
    std::string s;
    if (FILE* f = fopen(path.c_str(), "rb")) {
        char b[65536];
        for (size_t n; (n = fread(b, 1, sizeof b, f)) > 0;) s.append(b, n);
        fclose(f);
    }
    return s;
}
void remove_tree(const std::string& d) {
    if (DIR* dp = opendir(d.c_str())) {
        while (dirent* e = readdir(dp)) {
            if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, "..")) continue;
            std::string p = d + "/" + e->d_name;
            struct stat st;
            if (lstat(p.c_str(), &st) == 0 && S_ISDIR(st.st_mode)) remove_tree(p);
            else unlink(p.c_str());
        }
        closedir(dp);
    }
    rmdir(d.c_str());
}

// ---- test files ----
void le16(std::string& s, unsigned v) { s += (char)v; s += (char)(v >> 8); }
void le32(std::string& s, uint32_t v) { le16(s, v & 0xffff); le16(s, v >> 16); }
void be32(std::string& s, uint32_t v) { for (int i = 3; i >= 0; i--) s += (char)(v >> (i * 8)); }

struct Entry { std::string name, data; bool deflated; };
std::string zip(const std::vector<Entry>& es) {
    std::string out, cd;
    for (auto& e : es) {
        const uint32_t crc = (uint32_t)crc32(0, (const Bytef*)e.data.data(), (uInt)e.data.size());
        std::string body = e.data;
        if (e.deflated) {
            z_stream z = {};
            deflateInit2(&z, 6, Z_DEFLATED, -15, 8, Z_DEFAULT_STRATEGY);
            std::string o(deflateBound(&z, (uLong)e.data.size()), '\0');
            z.next_in = (Bytef*)e.data.data(); z.avail_in = (uInt)e.data.size();
            z.next_out = (Bytef*)&o[0]; z.avail_out = (uInt)o.size();
            deflate(&z, Z_FINISH);
            o.resize(z.total_out);
            deflateEnd(&z);
            body = o;
        }
        const uint32_t at = (uint32_t)out.size();
        le32(out, 0x04034b50); le16(out, 20); le16(out, 0x800); le16(out, e.deflated ? 8 : 0); le32(out, 0);
        le32(out, crc); le32(out, (uint32_t)body.size()); le32(out, (uint32_t)e.data.size());
        le16(out, (unsigned)e.name.size()); le16(out, 0);
        out += e.name; out += body;
        le32(cd, 0x02014b50); le16(cd, 20); le16(cd, 20); le16(cd, 0x800); le16(cd, e.deflated ? 8 : 0); le32(cd, 0);
        le32(cd, crc); le32(cd, (uint32_t)body.size()); le32(cd, (uint32_t)e.data.size());
        le16(cd, (unsigned)e.name.size()); le16(cd, 0); le16(cd, 0); le16(cd, 0); le16(cd, 0); le32(cd, 0); le32(cd, at);
        cd += e.name;
    }
    const uint32_t at = (uint32_t)out.size();
    out += cd;
    le32(out, 0x06054b50); le16(out, 0); le16(out, 0); le16(out, (unsigned)es.size()); le16(out, (unsigned)es.size());
    le32(out, (uint32_t)cd.size()); le32(out, at); le16(out, 0);
    return out;
}

std::string png_chunk(const char* type, const std::string& body) {
    std::string out, td = type + body;
    be32(out, (uint32_t)body.size());
    out += td;
    be32(out, (uint32_t)crc32(0, (const Bytef*)td.data(), (uInt)td.size()));
    return out;
}
// A w x h RGBA picture with a gradient; cgbi: as Xcode crushes them (raw deflate, BGRA).
std::string png(int w, int h, int seed, bool cgbi = false) {
    std::string raw, hdr, out("\x89PNG\r\n\x1a\n", 8);
    for (int y = 0; y < h; y++) {
        raw += '\0';
        for (int x = 0; x < w; x++) {
            char r = (char)(x * 255 / w), g = (char)(y * 255 / h), b = (char)seed;
            if (cgbi) std::swap(r, b);
            raw += r; raw += g; raw += b; raw += '\xff';
        }
    }
    be32(hdr, (uint32_t)w); be32(hdr, (uint32_t)h);
    hdr += std::string("\x08\x06\x00\x00\x00", 5);
    z_stream z = {};
    deflateInit2(&z, 6, Z_DEFLATED, cgbi ? -15 : 15, 8, Z_DEFAULT_STRATEGY);
    std::string o(deflateBound(&z, (uLong)raw.size()), '\0');
    z.next_in = (Bytef*)raw.data(); z.avail_in = (uInt)raw.size();
    z.next_out = (Bytef*)&o[0]; z.avail_out = (uInt)o.size();
    deflate(&z, Z_FINISH);
    o.resize(z.total_out);
    deflateEnd(&z);
    if (cgbi) out += png_chunk("CgBI", std::string("\x50\x00\x20\x02", 4));
    return out + png_chunk("IHDR", hdr) + png_chunk("IDAT", o) + png_chunk("IEND", "");
}
int png_side(const std::string& s, int at) {
    return s.size() < 24 || s.compare(1, 3, "PNG") != 0 ? -1
               : (uint8_t)s[at] << 24 | (uint8_t)s[at + 1] << 16 | (uint8_t)s[at + 2] << 8 | (uint8_t)s[at + 3];
}

std::string xml_plist(const std::string& dict) {
    return "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n<!DOCTYPE plist PUBLIC \"-//Apple//DTD PLIST 1.0//EN\" "
           "\"http://www.apple.com/DTDs/PropertyList-1.0.dtd\">\n<plist version=\"1.0\"><dict>" + dict + "</dict></plist>\n";
}
std::string xs(const char* k, const std::string& v) { return "<key>" + std::string(k) + "</key><string>" + v + "</string>"; }

// bplist00 of one dictionary whose values are strings (ASCII or, given as UTF-16BE, "u:") or integers ("i:").
std::string bplist(const std::vector<std::pair<std::string, std::string>>& kv) {
    std::string out = "bplist00";
    std::vector<uint32_t> at;
    auto head = [&](int type, size_t n) {
        if (n < 15) out += (char)(type << 4 | n);
        else { out += (char)(type << 4 | 15); out += '\x10'; out += (char)n; }
    };
    auto str = [&](const std::string& s) {
        at.push_back((uint32_t)out.size());
        if (s.rfind("u:", 0) == 0) { head(6, (s.size() - 2) / 2); out += s.substr(2); }
        else if (s.rfind("i:", 0) == 0) { out += '\x12'; be32(out, (uint32_t)atoi(s.c_str() + 2)); }
        else { head(5, s.size()); out += s; }
    };
    at.push_back((uint32_t)out.size());
    head(0xd, kv.size());
    for (size_t i = 0; i < kv.size() * 2; i++) out += (char)(i + 1);   // keys 1..n, values n+1..2n
    for (auto& [k, v] : kv) str(k);
    for (auto& [k, v] : kv) str(v);
    const uint32_t table = (uint32_t)out.size();
    for (uint32_t o : at) be32(out, o);
    out += std::string(6, '\0'); out += '\x04'; out += '\x01';
    auto be64 = [&](uint64_t v) { be32(out, (uint32_t)(v >> 32)); be32(out, (uint32_t)v); };
    be64(at.size()); be64(0); be64(table);
    return out;
}
std::string utf16(const std::u16string& s) {
    std::string o = "u:";
    for (char16_t c : s) { o += (char)(c >> 8); o += (char)c; }
    return o;
}

std::string fat_macho() {   // armv6 + armv7
    std::string s;
    be32(s, 0xcafebabe); be32(s, 2);
    be32(s, 12); be32(s, 6); be32(s, 4096); be32(s, 16); be32(s, 12);
    be32(s, 12); be32(s, 9); be32(s, 8192); be32(s, 16); be32(s, 12);
    return s + std::string(64, '\0');
}
std::string noise(size_t n) {
    std::string s(n, '\0');
    uint64_t x = 0x2545F4914F6CDD1DULL;
    for (size_t i = 0; i < n; i++) { x ^= x << 13; x ^= x >> 7; x ^= x << 17; s[i] = (char)x; }
    return s;
}

const std::string kSpaces = "My Game.ipa", kAccent = "Caf\xC3\xA9 D\xC3\xA9j\xC3\xA0 Ne\xCC\x81" "e.ipa",
                  kLong = "Long " + std::string(190, 'n') + ".ipa", kBig = "big.ipa";
const std::string kIconA = png(57, 57, 10), kIconB = png(114, 114, 90, true), kIconLandscape = png(960, 640, 200);

std::vector<std::pair<std::string, std::string>> make_ipas() {
    return {
        {kSpaces, zip({{"Payload/My Game.app/Info.plist",
                        xml_plist(xs("CFBundleIdentifier", "com.example.game") + xs("CFBundleVersion", "1.2.3") +
                                  xs("CFBundleDisplayName", "My Game") + xs("MinimumOSVersion", "4.0") +
                                  "<key>CFBundleIcons</key><dict><key>CFBundlePrimaryIcon</key><dict><key>CFBundleIconFiles</key>"
                                  "<array><string>AppIcon</string></array></dict></dict>"), true},
                       {"Payload/My Game.app/AppIcon.png", kIconA, true},
                       {"Payload/My Game.app/My Game", fat_macho(), true}})},
        {kAccent, zip({{"Payload/Caf\xC3\xA9.app/Info.plist",
                        bplist({{"CFBundleIdentifier", "com.example.cafe"}, {"CFBundleShortVersionString", "2.0"},
                                {"CFBundleName", utf16(u"Caf\u00e9 \u201cD\u00e9j\u00e0\u201d \u65e5\u672c")},
                                {"CFBundleIconFile", "icon"}, {"MinimumOSVersion", "5.1"}}), false},
                       {"Payload/Caf\xC3\xA9.app/Icon@2x.png", kIconB, false}})},
        {kLong, zip({{"Payload/L.app/Info.plist",
                      xml_plist(xs("CFBundleIdentifier", "com.example.long") + xs("CFBundleVersion", "7") +
                                xs("CFBundleName", "A &amp; B &lt;C&gt; \"D\" &apos;E&apos;") + xs("MinimumOSVersion", "99.0") +
                                xs("CFBundleIconFile", "shot.png")), true},
                     {"Payload/L.app/shot.png", kIconLandscape, true}})},
        {kBig, zip({{"Payload/Big.app/Info.plist",
                     bplist({{"CFBundleIdentifier", "com.example.big"}, {"CFBundleVersion", "i:5"}, {"CFBundleName", "Big"}}), true},
                    {"Payload/Big.app/data", noise(20u << 20), false}})},
    };
}

void sql(sqlite3* db, const std::string& q) {
    char* err = nullptr;
    if (sqlite3_exec(db, q.c_str(), nullptr, nullptr, &err) != SQLITE_OK) { fprintf(stderr, "sql: %s\n%s\n", err, q.c_str()); exit(2); }
}
// The tables tools/store makes, with three apps. Every URL in it points at this process.
void make_catalog(const std::string& path, const std::string& self) {
    unlink(path.c_str());
    sqlite3* db = nullptr;
    if (sqlite3_open(path.c_str(), &db) != SQLITE_OK) exit(2);
    sql(db, "CREATE TABLE store_bundles (id INTEGER PRIMARY KEY, bundleid TEXT, name TEXT, short TEXT, publisher TEXT,"
            " genreid INTEGER, dev INTEGER, best_rank INTEGER, min_key INTEGER, max_key INTEGER, icon_id TEXT)");
    sql(db, "CREATE TABLE apps (id INTEGER, bundleid TEXT, version TEXT, minimumversion TEXT, size TEXT, download TEXT, min_key INTEGER)");
    sql(db, "CREATE VIRTUAL TABLE search_fts USING fts5(name, publisher)");
    sql(db, "CREATE TABLE store_featured (os_key INTEGER, pos INTEGER, bundle INTEGER)");
    sql(db, "CREATE TABLE store_popularity(bundle INTEGER PRIMARY KEY, versions INT)");
    sql(db, "CREATE TABLE store_charts (snapshot TEXT, chart TEXT, rank INTEGER, bundle INTEGER, name TEXT)");
    sql(db, "CREATE TABLE store_chart_score (bundle INTEGER, chart TEXT, best INTEGER, score INTEGER, seen INTEGER, first TEXT,"
            " last TEXT, name TEXT, icon TEXT)");
    sql(db, "CREATE TABLE store_meta (bundle INTEGER PRIMARY KEY, store_id TEXT, captured TEXT, description TEXT, rating REAL,"
            " ratings INTEGER, updated TEXT, size TEXT, seller TEXT, copyright TEXT, rated TEXT, requirements TEXT)");
    sql(db, "CREATE TABLE store_reviews (bundle INTEGER, pos INTEGER, title TEXT, stars REAL, author TEXT, body TEXT)");
    sql(db, "CREATE TABLE store_shots (bundle INTEGER, pos INTEGER, url TEXT)");
    sql(db, "INSERT INTO store_bundles VALUES (1,'com.example.birds','Angry Test Birds','Birds','Rovio & Co',6014,1,1,40000,60000,'icon1')");
    sql(db, "INSERT INTO store_bundles VALUES (2,'com.example.notes','Notes Plus','Notes','Unknown',6002,1,2,30000,50000,'icon2')");
    sql(db, "INSERT INTO store_bundles VALUES (3,'com.example.more','More Birds','More','Rovio & Co',6014,3,3,40000,60000,NULL)");
    sql(db, "INSERT INTO search_fts(rowid,name,publisher) VALUES (1,'Angry Test Birds','Rovio'),(2,'Notes Plus','x'),(3,'More Birds','Rovio')");
    sql(db, "INSERT INTO apps VALUES (11,'com.example.birds','2.1','6.0','20 MB','" + self + "/i/My%20Game.ipa',60000)");
    sql(db, "INSERT INTO apps VALUES (12,'com.example.birds','1.0','4.0','10 MB','" + self + "/i/My%20Game.ipa',40000)");
    sql(db, "INSERT INTO apps VALUES (21,'com.example.notes','3.0','3.0','1 MB','" + self + "/i/big.ipa',30000)");
    sql(db, "INSERT INTO apps VALUES (31,'com.example.more','1.1','4.0','2 MB','',40000)");
    sql(db, "INSERT INTO store_featured VALUES (60000,1,1),(60000,2,2)");
    sql(db, "INSERT INTO store_popularity VALUES (1,9),(2,3),(3,1)");
    sql(db, "INSERT INTO store_charts VALUES ('2012-09-20','paid',1,1,'Birds'),('2012-10-20','paid',2,1,'Birds'),"
            "('2012-10-20','free',1,2,'Notes'),('2012-11-20','free',3,3,'More')");
    sql(db, "INSERT INTO store_chart_score VALUES (1,'paid',1,199,2,'2012-09-20','2012-10-20','Angry Test Birds HD',NULL),"
            "(2,'free',1,100,1,'2012-10-20','2012-10-20',NULL,'icon2'),(3,'free',3,98,1,'2012-11-20','2012-11-20',NULL,NULL)");
    sql(db, "INSERT INTO store_meta VALUES (1,'1','2012','Throw test birds.\nAt pigs.',4.5,1234,'Oct 1, 2012','21 MB','Rovio',"
            "'(c) 2012','4+','iPhone')");
    sql(db, "INSERT INTO store_reviews VALUES (1,1,'Great',5,'bob','Fun <b>game</b>.'),(1,2,'Meh',2,'al','No.')");
    sql(db, "INSERT INTO store_shots VALUES (1,1,'" + self + "/c/Long%20" + std::string(190, 'n') + ".ipa')");
    sqlite3_close(db);
}

// ---- client ----
struct Reply {
    int status = 0;
    std::string head, body;
    std::string header(const std::string& name) const {
        std::string l = head, n = "\r\n" + name + ": ";
        size_t a = l.find(n);
        return a == std::string::npos ? "" : l.substr(a + n.size(), l.find("\r\n", a + n.size()) - a - n.size());
    }
};

int dial() {
    int s = socket(AF_INET, SOCK_STREAM, 0);
    sockaddr_in a{};
#ifdef __APPLE__
    a.sin_len = sizeof a;
#endif
    a.sin_family = AF_INET;
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    a.sin_port = htons((uint16_t)g_port);
    if (connect(s, (sockaddr*)&a, sizeof a) != 0) { close(s); return -1; }
    return s;
}
// A server that closes early must not end the test with SIGPIPE.
ssize_t say(int s, const std::string& rq) {
#ifdef __APPLE__
    int one = 1;
    setsockopt(s, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof one);
    return send(s, rq.data(), rq.size(), 0);
#else
    return send(s, rq.data(), rq.size(), MSG_NOSIGNAL);
#endif
}
Reply raw_request(const std::string& rq) {
    Reply r;
    int s = dial();
    if (s < 0) return r;
    if (say(s, rq) != (ssize_t)rq.size()) { close(s); return r; }
    std::string all;
    char b[65536];
    for (ssize_t n; (n = recv(s, b, sizeof b, 0)) > 0;) all.append(b, (size_t)n);
    close(s);
    size_t e = all.find("\r\n\r\n");
    if (e == std::string::npos) return r;
    r.head = all.substr(0, e + 2);
    r.body = all.substr(e + 4);
    r.status = atoi(r.head.c_str() + 9);
    return r;
}

int g_n = 0;
// One recorded request; with --dump the reply goes to OUT/<nnn>-<label>.
Reply ask(const std::string& label, const std::string& method, const std::string& target, const std::string& extra = "",
          const std::string& body = "") {
    Reply r = raw_request(method + " " + target + " HTTP/1.1\r\nHost: 127.0.0.1\r\n" + extra +
                          (body.empty() ? "" : "Content-Length: " + std::to_string(body.size()) + "\r\n") + "\r\n" + body);
    if (!g_dump.empty()) {
        char n[16];
        snprintf(n, sizeof n, "%03d-", g_n++);
        put(g_dump + "/" + n + label, r.head + "\r\n" + r.body);
    }
    CHECK(r.status != 0, label + ": no reply");
    if (method != "HEAD" && !r.header("Content-Length").empty())
        CHECK(std::to_string(r.body.size()) == r.header("Content-Length"), label + ": length " + std::to_string(r.body.size()));
    return r;
}
Reply get(const std::string& label, const std::string& target, const std::string& extra = "") { return ask(label, "GET", target, extra); }

std::string url_name(const std::string& s) {
    static const char* h = "0123456789ABCDEF";
    std::string o;
    for (unsigned char c : s) {
        if (isalnum(c) || c == '.') o += (char)c;
        else { o += '%'; o += h[c >> 4]; o += h[c & 15]; }
    }
    return o;
}
std::string unbase64(const std::string& s) {
    std::string o;
    int acc = 0, bits = 0;
    for (char c : s) {
        int v = c >= 'A' && c <= 'Z' ? c - 'A' : c >= 'a' && c <= 'z' ? c - 'a' + 26 : c >= '0' && c <= '9' ? c - '0' + 52
                : c == '+' ? 62 : c == '/' ? 63 : -1;
        if (v < 0) continue;
        acc = acc << 6 | v;
        if ((bits += 6) >= 8) o += (char)(acc >> (bits -= 8));
    }
    return o;
}
bool has(const std::string& s, const std::string& what) { return s.find(what) != std::string::npos; }

// ---- the requests ----
void ipa_requests(const std::string& base) {
    Reply bag = get("bag", "/bag.xml");
    CHECK(bag.status == 200 && bag.header("Content-Type") == "text/xml", "bag");
    size_t a = bag.body.find("<data>"), b = bag.body.find("</data>");
    CHECK(a != std::string::npos && b != std::string::npos, "bag data");
    const std::string inner = unbase64(bag.body.substr(a + 6, b - a - 6));
    CHECK(has(inner, base + "/s/sections") && has(inner, base + "/s/buy") && has(inner, "<key>timestamp</key>"), "bag inner");
    if (!g_dump.empty()) put(g_dump + "/bag-inner", inner);
    CHECK(ask("bag-head", "HEAD", "/bag.xml").body.empty(), "bag head");
    CHECK(get("bag-ios7", "/bag.xml&os=7&locale=en_US").status == 200, "bag iOS 7");

    for (auto& [name, data] : make_ipas()) {
        const std::string u = url_name(name), tag = name.substr(0, 3);
        Reply m = get("manifest-" + tag, "/m/" + u);
        CHECK(m.status == 200 && m.header("Content-Type") == "text/xml" && has(m.body, base + "/i/" + u), "manifest " + name);
        Reply c = get("icon-" + tag, "/c/" + u);
        if (name == kBig) CHECK(c.status == 404 && c.body == "no icon\n", "no icon");
        else CHECK(c.status == 200 && c.body == (name == kSpaces ? kIconA : name == kAccent ? kIconB : kIconLandscape), "icon " + name);
        CHECK(slurp(g_fix + "/work/." + name + ".info").size() > 5 || name.size() > 240, "info file " + name);
        if (name == kBig) continue;   // below, paced
        Reply i = get("ipa-" + tag, "/i/" + u);
        CHECK(i.status == 200 && i.body == data && i.header("Accept-Ranges") == "bytes", "ipa " + name);
        CHECK(slurp(g_fix + "/work/." + name + ".fetched") == "1\n", "fetched " + name);
    }
    Reply m = get("manifest-again", "/m/" + url_name(kLong));
    CHECK(has(m.body, "A &amp; B &lt;C&gt; &quot;D&quot; 'E'"), "title escaping");

    const std::string data = slurp(g_fix + "/work/" + kSpaces), u = "/i/" + url_name(kSpaces);
    Reply h = ask("ipa-head", "HEAD", u);
    CHECK(h.status == 200 && h.body.empty() && h.header("Content-Length") == std::to_string(data.size()), "head");
    Reply r = get("range", u, "Range: bytes=10-99\r\n");
    CHECK(r.status == 206 && r.body == data.substr(10, 90) && r.header("Content-Range") == "bytes 10-99/" + std::to_string(data.size()), "range");
    r = get("range-open", u, "range: bytes=100-\r\n");
    CHECK(r.status == 206 && r.body == data.substr(100), "open range");
    r = get("range-long", u, "Range: bytes=5-999999999\r\n");
    CHECK(r.status == 206 && r.body == data.substr(5), "range past the end");
    r = get("range-outside", u, "Range: bytes=999999999-\r\n");
    CHECK(r.status == 416 && r.header("Content-Range") == "bytes */" + std::to_string(data.size()), "416");
    CHECK(get("missing-ipa", "/i/nothing.ipa").status == 404, "missing");
    CHECK(get("missing-manifest", "/m/nothing.ipa").body == "no such IPA\n", "missing manifest");
    CHECK(ask("post-ipa", "POST", u, "", "x").status == 404, "post");
    CHECK(get("unknown-kind", "/x/" + url_name(kSpaces)).status == 404, "unknown kind");
    CHECK(get("root", "/").status == 404, "root");

    // A client that leaves in the middle of a transfer (no SIGPIPE, the server stays up).
    for (int k = 0; k < 4; k++) {
        int s = dial();
        const std::string rq = "GET /i/big.ipa HTTP/1.1\r\n\r\n";
        CHECK(s >= 0 && say(s, rq) == (ssize_t)rq.size(), "early close: send");
        char b4[100];
        CHECK(recv(s, b4, sizeof b4, 0) > 0, "early close: recv");
        close(s);
    }
    const std::string big = slurp(g_fix + "/work/" + kBig);
    Reply bg = get("ipa-big", "/i/big.ipa");   // paced over some seconds
    CHECK(bg.status == 200 && bg.body == big, "large file");

    // Eight clients at once.
    const std::string manifest = get("manifest-par", "/m/" + url_name(kSpaces)).body;
    std::vector<std::thread> ts;
    for (int t = 0; t < 8; t++)
        ts.emplace_back([&, t] {
            for (int k = 0; k < 6; k++) {
                Reply x = raw_request("GET " + u + " HTTP/1.1\r\nRange: bytes=" + std::to_string(t * 7 + k) + "-\r\n\r\n");
                CHECK(x.status == 206 && x.body == data.substr((size_t)(t * 7 + k)), "parallel range");
                CHECK(raw_request("GET /m/" + url_name(kSpaces) + " HTTP/1.1\r\n\r\n").body == manifest, "parallel manifest");
                CHECK(raw_request("GET /s/search?term=birds HTTP/1.1\r\n\r\n").status == 200, "parallel search");
                CHECK(raw_request("GET /s/img/icon/1000000001-57.png HTTP/1.1\r\n\r\n").status == 200, "parallel icon");
            }
        });
    for (auto& t : ts) t.join();
}

void store_requests(const std::string& base) {
    const std::string db1 = "1000000001", db2 = "1000000002", db3 = "1000000003";
    Reply s = get("sections", "/s/sections");
    CHECK(s.status == 200 && s.header("Content-Type") == "application/x-apple-plist" && has(s.body, base + "/s/charts"), "sections");
    for (const char* m : {"", "?m=date", "?m=hot"}) {
        Reply f = get(std::string("featured") + (*m ? m + 3 : ""), std::string("/s/featured") + m);
        CHECK(f.status == 200 && has(f.body, "Ready to Install") && has(f.body, "Angry Test Birds HD"), "featured");
    }
    CHECK(has(get("genius", "/s/genius").body, "Genius for Apps"), "genius");
    CHECK(has(get("charts", "/s/charts").body, "Angry Test Birds HD"), "charts");
    CHECK(has(get("charts-free", "/s/charts?c=free").body, "Notes Plus"), "free charts");
    CHECK(has(get("categories", "/s/categories").body, "Games"), "categories");
    CHECK(has(get("category-games", "/s/category?g=Games").body, "More Birds"), "category");
    CHECK(has(get("category-util", "/s/category?g=Utilities").body, "Notes Plus"), "category 2");
    CHECK(has(get("search-empty", "/s/search").body, "Search the Store"), "empty search");
    CHECK(has(get("search", "/s/search?term=birds").body, "Angry Test Birds"), "search");
    CHECK(has(get("search-ipa", "/s/search?term=my+ga").body, "com.example.game"), "search a folder IPA");
    CHECK(has(get("search-accent", "/s/search?term=caf%C3%A9").body, "com.example.cafe"), "search with accents");
    CHECK(has(get("search-none", "/s/search?term=zzzz").body, "No Results"), "no results");
    CHECK(has(get("hints", "/s/hints?q=ang").body, "Angry Test Birds"), "hints");
    CHECK(has(get("hints-term", "/s/hints?term=no").body, "Notes Plus"), "hints by term");
    CHECK(get("updates", "/s/updates").status == 200, "updates");
    CHECK(get("updates-check", "/s/updates-check").status == 200, "updates check");

    Reply app = get("app", "/s/app/" + db1);
    CHECK(app.status == 200 && has(app.body, "Throw test birds") && has(app.body, "Fun &lt;b&gt;game"), "app page");
    CHECK(has(get("app-version", "/s/app/" + db1 + "?v=12").body, "Version</td><td>1.0"), "app page, older version");
    CHECK(has(get("app-plain", "/s/app/" + db2).body, "Notes Plus"), "app page without store data");
    CHECK(has(get("versions", "/s/versions/" + db1 + "?cur=11").body, "Version 2.1"), "versions");
    const std::string item = get("item", "/s/item/" + db1).body;
    CHECK(has(item, "<key>item-id</key><integer>" + db1) && has(item, "screenshot"), "item");
    CHECK(get("app-none", "/s/app/999").status == 404, "no such app");

    // The IPA folder's app id comes from the search result page.
    const std::string found = get("search-game", "/s/search?term=my+game").body;
    const size_t at = found.find("/s/app/");
    const std::string mine = at == std::string::npos ? "0" : found.substr(at + 7, found.find('"', at) - at - 7);
    CHECK(has(get("app-ipa", "/s/app/" + mine).body, "My Game"), "folder app page");
    CHECK(has(get("item-ipa", "/s/item/" + mine).body, "com.example.game"), "folder app item");

    auto buy = [&](const std::string& label, const std::string& body) {
        return ask(label, "POST", "/s/buy", "Content-Type: application/x-apple-plist\r\n", body).body;
    };
    CHECK(has(buy("buy-xml-int", xml_plist("<key>salableAdamId</key><integer>" + db1 + "</integer>")), "purchaseSuccess"), "buy int");
    CHECK(has(buy("buy-xml-str", xml_plist(xs("salableAdamId", db1) + xs("appRow", "12"))), "row=12"), "buy string + row");
    CHECK(has(buy("buy-xml-real", xml_plist("<key>salableAdamId</key><real>" + db1 + ".7</real>")), "purchaseSuccess"), "buy real");
    CHECK(has(buy("buy-bplist", bplist({{"salableAdamId", mine}})), "com.example.game"), "buy binary plist");
    CHECK(has(buy("buy-form", "productType=C&salableAdamId=" + db1 + "&price=0&appRow=12"), "row=12"), "buy form");
    CHECK(has(buy("buy-oldstyle", "salableAdamId=" + db2), "purchaseSuccess"), "buy one pair");
    CHECK(has(buy("buy-unknown", xml_plist(xs("salableAdamId", "77"))), "purchaseFailure"), "buy unknown");
    CHECK(has(buy("buy-no-url", "salableAdamId=" + db3), "Not Compatible"), "buy without a download");
    CHECK(has(buy("buy-nothing", ""), "purchaseFailure"), "buy nothing");
    CHECK(has(ask("buy-base", "POST", "/s/buy", "X-Store-Base: http://127.0.0.1:1\r\n", "salableAdamId=" + db1).body,
              "http://127.0.0.1:1/s/ipa/"), "forwarded base");
    CHECK(get("log", "/s/log?m=hello%20there").status == 200, "log");
    CHECK(has(ask("done", "POST", "/s/done", "", "x=1").body, "<key>status</key><integer>0"), "done");

    const std::string mineipa = slurp(g_fix + "/work/" + kSpaces);
    Reply d = get("dl-folder", "/s/ipa/" + mine + ".ipa");
    CHECK(d.status == 200 && d.body == mineipa, "folder download");
    d = get("dl-folder-range", "/s/ipa/" + mine + ".ipa", "Range: bytes=3-20\r\n");
    CHECK(d.status == 206 && d.body == mineipa.substr(3, 18), "folder download range");
    d = get("dl-catalog-range", "/s/ipa/" + db1 + ".ipa?row=12", "Range: bytes=3-20\r\n");
    CHECK(d.status == 206 && d.body == mineipa.substr(3, 18), "proxied range");
    const std::string big = slurp(g_fix + "/work/" + kBig);
    d = get("dl-catalog-big", "/s/ipa/" + db2 + ".ipa?row=21");
    CHECK(d.status == 200 && d.body == big, "proxied download");
    CHECK(slurp(g_fix + "/Store/cache/ipa/21.ipa") == big, "download cache");
    d = get("dl-cached", "/s/ipa/" + db2 + ".ipa?row=21");
    CHECK(d.status == 200 && d.body == big, "cached download");
    CHECK(get("dl-none", "/s/ipa/" + db3 + ".ipa").status != 200, "nothing to download");
    {   // a source that states 100 bytes less than the IPA has: served as it is, but never kept
        const std::string cut = slurp(g_fix + "/work/" + kBig);
        put(g_fix + "/work/cut.ipa", cut.substr(0, cut.size() - 100));
        sqlite3* c = nullptr;
        if (sqlite3_open((g_fix + "/Store/catalog.db").c_str(), &c) != SQLITE_OK) exit(2);
        sql(c, "INSERT INTO apps VALUES (22,'com.example.notes','0.1','3.0','1 MB','" + base + "/i/cut.ipa',30000)");
        sqlite3_close(c);
        d = get("dl-catalog-cut", "/s/ipa/" + db2 + ".ipa?row=22");
        CHECK(d.body.size() == cut.size() - 100 && access((g_fix + "/Store/cache/ipa/22.ipa").c_str(), F_OK) != 0,
              "a cut-off download is not cached");
    }

    auto image = [&](const std::string& label, const std::string& t, int w, int h) {
        Reply i = get(label, t);
        CHECK(i.status == 200 && i.header("Content-Type") == "image/png" && png_side(i.body, 16) == w && png_side(i.body, 20) == h,
              label + ": " + std::to_string(i.status) + " " + std::to_string(png_side(i.body, 16)) + "x" + std::to_string(png_side(i.body, 20)));
    };
    for (const char* n : {"featured", "charts", "genius", "search", "updates"})
        for (const char* v : {"d", "s", "m", "ms"}) {
            const bool art = !strcmp(n, "charts") && !strcmp(v, "d");   // from the old firmware's art folder
            const int px = art ? 46 : v[0] == 'm' ? 24 : 30;
            image(std::string("tab-") + n + "-" + v, std::string("/s/img/tab/") + n + ".png?v=" + v, px, px);
        }
    image("icon-catalog", "/s/img/icon/" + db1 + ".png", 114, 114);
    image("icon-catalog-57", "/s/img/icon/" + db1 + "-57.png", 57, 57);
    image("icon-version", "/s/img/icon/" + db1 + "-57.png?v=12", 57, 57);
    image("icon-generated", "/s/img/icon/" + db3 + ".png", 228, 228);
    image("icon-ipa", "/s/img/icon/" + mine + ".png", 114, 114);
    image("banner-catalog", "/s/img/banner/" + db1 + "-0.png", 640, 270);
    image("banner-ipa", "/s/img/banner/" + mine + "-1.png", 640, 270);
    image("banner-generated", "/s/img/banner/" + db3 + "-2.png", 640, 270);
    image("shot-generated", "/s/img/shot/" + mine + "-1.png", 640, 920);
    image("shot-period", "/s/img/shot/" + db1 + "-0.png", 640, 960);   // 960x640 turned and scaled
    CHECK(get("shot-none", "/s/img/shot/" + db1 + "-9.png").status == 404, "no such shot");
    CHECK(get("img-none", "/s/img/nothing").status == 404, "no such image");
    CHECK(get("s-none", "/s/nothing").status == 404, "unknown store path");
}

void api_checks(const std::string& base) {
    const std::string w = g_fix + "/work/";
    std::string id, ver, title;
    std::vector<uint8_t> icon;
    CHECK(ipa_read_info(w + kSpaces, &id, &ver, &title, &icon) && id == "com.example.game" && ver == "1.2.3" && title == "My Game" &&
              std::string(icon.begin(), icon.end()) == kIconA, "read info");
    CHECK(ipa_read_info(w + kAccent, &id, &ver, &title, nullptr) && ver == "2.0" &&
              title == "Caf\xC3\xA9 \xE2\x80\x9C" "D\xC3\xA9j\xC3\xA0\xE2\x80\x9D \xE6\x97\xA5\xE6\x9C\xAC", "read binary info: " + title);
    CHECK(ipa_read_info(w + kBig, &id, &ver, &title, &icon) && ver == "1.0" && icon.empty(), "a number is not a version");
    CHECK(ipa_check_min_os(w + kSpaces, "6.1.3").empty(), "min os ok");
    CHECK(ipa_check_min_os(w + kAccent, "4.2.1") == "Caf\xC3\xA9 \xE2\x80\x9C" "D\xC3\xA9j\xC3\xA0\xE2\x80\x9D \xE6\x97\xA5\xE6\x9C\xAC"
              " needs iOS 5.1 or later. This iPhone runs iOS 4.2.1.", "min os refusal");
    put(g_fix + "/bin/fat", fat_macho());
    CHECK(!ipa_macho_armv6_only(g_fix + "/bin/fat"), "fat with armv7");

    // Overlay seeding (what a front end does before iOS boots).
    const std::string ov = g_fix + "/overlay", root = g_fix + "/rootfs", prefs = ov + "/private/var/mobile/Library/Preferences";
    remove_tree(ov);
    put(root + "/System/Library/CoreServices/SystemVersion.plist",
        xml_plist(xs("ProductBuildVersion", "10B329") + xs("ProductName", "iPhone OS") + xs("ProductVersion", "6.1.3")));
    put(prefs + "/com.apple.itunesstored.plist",
        bplist({{"ISURLBagExpire_x", "old"}, {"Keep", utf16(u"caf\u00e9")}, {"Number", "i:42"}}));
    put(prefs + "/com.apple.AppStore.plist", xml_plist(xs("SURootSections", "a") + xs("SUTransientNavigationPath", "b") + xs("Stay", "c")));
    put(ov + "/private/var/mobile/Library/Caches/com.apple.AppStore/deep/er/file", "x");
    ipa_server_seed_prefs(ov, base);
    ipa_server_seed_internal_build(ov, root);
    const std::string p = slurp(prefs + "/com.apple.itunesstored.plist");
    CHECK(has(p, "InitiateSessionURL") && has(p, base + "/bag.xml") && has(p, "Keep") && !has(p, "ISURLBagExpire_"), "seeded prefs");
    CHECK(has(slurp(prefs + "/com.apple.iTunesStore.plist"), "UnsignedBags"), "seeded second domain");
    const std::string as = slurp(prefs + "/com.apple.AppStore.plist");
    CHECK(has(as, "Stay") && !has(as, "SURootSections") && !has(as, "SUTransient"), "dropped keys");
    CHECK(access((ov + "/private/var/mobile/Library/Caches/com.apple.AppStore/deep/er/file").c_str(), F_OK) != 0, "caches dropped");
    const std::string sv = slurp(ov + "/System/Library/CoreServices/SystemVersion.plist");
    CHECK(has(sv, "ReleaseType") && has(sv, "Internal") && has(sv, "10B329"), "internal build");
    if (!g_dump.empty()) {
        put(g_dump + "/seed-itunesstored.plist", p);
        put(g_dump + "/seed-iTunesStore.plist", slurp(prefs + "/com.apple.iTunesStore.plist"));
        put(g_dump + "/seed-AppStore.plist", as);
        put(g_dump + "/seed-SystemVersion.plist", sv);
    }
    // From iOS 8 the mark is taken off again.
    put(root + "/System/Library/CoreServices/SystemVersion.plist", xml_plist(xs("ProductVersion", "8.0")));
    put(ov + "/System/Library/CoreServices/SystemVersion.plist", xml_plist(xs("ProductVersion", "8.0") + xs("ReleaseType", "Internal")));
    ipa_server_seed_internal_build(ov, root);
    CHECK(access((ov + "/System/Library/CoreServices/SystemVersion.plist").c_str(), F_OK) != 0, "iOS 8 unmarked");
}

#ifndef __APPLE__
// Input nobody should send. Never on the Mac or iPhone: this runs in the Linux machine, under the sanitizers
// (ASAN_OPTIONS=max_allocation_size_mb=512, so an oversized allocation fails loudly). Needs ipsw/zip.cpp to check the
// central directory's size and extra field lengths.
void hostile(const std::string&) {
    const std::string w = g_fix + "/work/";
    const std::string good = slurp(w + kSpaces);
    // Damaged zips: cut at many places, and single bytes changed, mostly in the directory at the end.
    for (size_t cut = 0; cut < good.size(); cut += good.size() / 97 + 1) {
        put(w + "cut.ipa", good.substr(0, cut));
        raw_request("GET /m/cut.ipa HTTP/1.1\r\n\r\n");
    }
    for (size_t at = 0; at < good.size(); at += (at + 400 > good.size() ? 1 : 5)) {
        std::string bad = good;
        bad[at] = (char)0xff;
        put(w + "bad.ipa", bad);
        std::string id;
        ipa_read_info(w + "bad.ipa", &id, nullptr, nullptr, nullptr);
    }
    {   // a zip64 extra field that says it is longer than the extra area is
        std::string z = zip({{"Payload/Z.app/Info.plist", "x", false}});
        const size_t cd = z.find(std::string("PK\x01\x02", 4)), name = strlen("Payload/Z.app/Info.plist");
        for (int k = 0; k < 4; k++) z[cd + 24 + k] = (char)0xff;           // usize: in the zip64 field
        z[cd + 30] = 4;                                                    // four bytes of extra field ...
        z.insert(cd + 46 + name, std::string("\x01\x00\xf0\xff", 4));        // ... claiming 65520
        const size_t end = z.size() - 22;
        z[end + 12] = (char)(z[end + 12] + 4);                             // the directory grew
        put(w + "extra.ipa", z);
        CHECK(raw_request("GET /m/extra.ipa HTTP/1.1\r\n\r\n").status == 404, "lying extra field");
    }
    put(w + "text.ipa", "this is not a zip file at all, only some text");
    CHECK(raw_request("GET /m/text.ipa HTTP/1.1\r\n\r\n").status == 404, "not a zip");
    put(w + "empty.ipa", zip({{"Payload/E.app/Info.plist", "", false}}));
    CHECK(raw_request("GET /m/empty.ipa HTTP/1.1\r\n\r\n").status == 404, "empty plist");
    put(w + "huge.ipa", zip({{"Payload/H.app/Info.plist", std::string(9u << 20, ' '), true}}));
    CHECK(raw_request("GET /m/huge.ipa HTTP/1.1\r\n\r\n").status == 404, "oversized plist");

    CHECK(raw_request("GET /i/..%2Foverlay HTTP/1.1\r\n\r\n").status == 404, "traversal");
    CHECK(raw_request("GET /i/.hidden HTTP/1.1\r\n\r\n").status == 404, "hidden");
    CHECK(raw_request("GET /i/big.ipa%00.txt HTTP/1.1\r\n\r\n").status == 404, "NUL");
    put(g_fix + "/secret", "secret");
    CHECK(symlink("../secret", (w + "link.ipa").c_str()) == 0, "symlink");
    CHECK(raw_request("GET /i/link.ipa HTTP/1.1\r\n\r\n").status == 404, "link not followed");
    unlink((w + ".link.ipa.info").c_str());
    CHECK(symlink("../secret", (w + "." + kSpaces + ".info.tmp").c_str()) == 0, "symlink 2");
    raw_request("GET /m/" + url_name(kSpaces) + " HTTP/1.1\r\n\r\n");
    CHECK(slurp(g_fix + "/secret") == "secret", "planted tmp link not written through");
    CHECK(mkdir((w + "dir.ipa").c_str(), 0755) == 0, "mkdir");
    CHECK(raw_request("GET /i/dir.ipa HTTP/1.1\r\n\r\n").status == 404, "folder");

    for (const char* rq : {"\r\n\r\n", "GET\r\n\r\n", "GET /bag.xml\r\n\r\n", " \r\n\r\n", "GET  HTTP/1.1\r\n\r\n",
                           "GET /i/ HTTP/1.1\r\n\r\n", "GET /i HTTP/1.1\r\n\r\n", "GET /s/ HTTP/1.1\r\n\r\n",
                           "GET /s/app/ HTTP/1.1\r\n\r\n", "GET /s/app/-1 HTTP/1.1\r\n\r\n", "GET /s/img/ HTTP/1.1\r\n\r\n",
                           "GET /s/img/tab/ HTTP/1.1\r\n\r\n", "GET /s/img/icon/ HTTP/1.1\r\n\r\n",
                           "GET /s/img/shot/1000000001--5.png HTTP/1.1\r\n\r\n", "GET /s/search?term=%zz%&x HTTP/1.1\r\n\r\n",
                           "GET /s/search?term=%22%27%2A+AND+OR HTTP/1.1\r\n\r\n", "GET /s/category?g=%27%3B-- HTTP/1.1\r\n\r\n",
                           "POST /s/buy HTTP/1.1\r\nContent-Length: 99999999999999999999\r\n\r\n",
                           "GET /i/big.ipa HTTP/1.1\r\nRange: bytes=-500\r\n\r\n",
                           "GET /i/big.ipa HTTP/1.1\r\nRange: bytes=99999999999999999999-1\r\n\r\n",
                           "GET /i/big.ipa HTTP/1.1\r\nRange: bytes=\r\n\r\n", "GET /bag.xml HTTP/1.1\r\nRange:\r\n\r\n"})
        raw_request(rq);
    raw_request("GET /i/" + std::string(30000, 'a') + " HTTP/1.1\r\n\r\n");
    for (auto& body : {std::string("bplist00"), "bplist00" + std::string(40, '\xff'), std::string("<plist><dict><key>"),
                       std::string(100000, '('), std::string("{salableAdamId = (((;")})
        ask("hostile-buy", "POST", "/s/buy", "", body);
    CHECK(get("still-up", "/bag.xml").status == 200, "still up");
    remove_tree(w + "dir.ipa");

    // Links the guest plants higher up: in the path of the media folder, and of the preferences.
    const std::string ov = g_fix + "/linked", out = g_fix + "/outside", media = ov + "/private/var/mobile/Media";
    remove_tree(ov);
    remove_tree(out);
    put(out + "/Purplish/work/game.ipa", good);
    put(out + "/Caches/com.apple.AppStore/keep", "x");
    mkdirs(ov + "/private/var/mobile/Library");
    CHECK(symlink(out.c_str(), media.c_str()) == 0, "media link");
    CHECK(symlink((out + "/Caches").c_str(), (ov + "/private/var/mobile/Library/Caches").c_str()) == 0, "caches link");
    const std::string base = ipa_server_start(media + "/Purplish/work");
    CHECK(raw_request("GET /m/game.ipa HTTP/1.1\r\n\r\n").status == 404, "linked media folder");
    CHECK(raw_request("GET /i/game.ipa HTTP/1.1\r\n\r\n").status == 404, "linked media folder, download");
    CHECK(access((out + "/Purplish/work/.game.ipa.info").c_str(), F_OK) != 0 &&
              access((out + "/Purplish/work/.game.ipa.fetched").c_str(), F_OK) != 0, "nothing written through a link");
    ipa_server_seed_prefs(ov, base);
    CHECK(access((out + "/Caches/com.apple.AppStore/keep").c_str(), F_OK) == 0, "nothing removed through a link");
    ipa_server_start(g_fix + "/work");
}
#endif

}  // namespace

#ifndef __APPLE__
// ios-user's --jailbreak, with a two-file stand-in for Installer's zip and its own size and hash.
void jailbreak_checks() {
    const std::string w = g_fix + "/jb", ov = w + "/ov", state = ov + ".jailbreak", file = w + "/standin.zip";
    remove_tree(w);
    for (const std::string& d : {w, ov, w + "/root"}) mkdir(d.c_str(), 0755);
    const std::string z = zip({{"Installer.app/", "", false}, {"Installer.app/Info.plist", "stand-in", false},
                             {"Installer.app/Installer", "bin", false}});
    put(file, z);
    uint8_t md[plat::crypto::kSha256Len];
    plat::crypto::sha256(z.data(), z.size(), md);
    std::string hex;
    for (uint8_t b : md) { char h[3]; snprintf(h, sizeof h, "%02x", b); hex += h; }
    const ipsw::Bootstrap expect = {"http://127.0.0.1:1/never-fetched", hex.c_str(), z.size()};

    seed_apps::Boot b;
    b.overlay = ov;
    b.rootfs = w + "/root";
    b.profile = "ios1.0:m68ap";
    std::string err;
    auto run = [&](const std::string& f) { err.clear(); return seed_apps::jailbreak(b, f, expect, &err); };
    const std::string app = ov + "/Applications/Installer.app/Info.plist";
    auto there = [](const std::string& p) { return access(p.c_str(), F_OK) == 0; };

    put(w + "/short.zip", z.substr(1));
    CHECK(!run(w + "/short.zip") && err.find("unexpected size") != std::string::npos, "jailbreak: wrong size: " + err);
    std::string flipped = z;
    flipped[flipped.size() / 2] ^= 1;
    put(w + "/flipped.zip", flipped);
    CHECK(!run(w + "/flipped.zip") && err.find("SHA-256") != std::string::npos, "jailbreak: wrong hash: " + err);
    CHECK(!run(w + "/no-such-file"), "jailbreak: missing file");
    CHECK(!run("http://127.0.0.1:1/x.zip") && err.find("local file") != std::string::npos, "jailbreak: a URL: " + err);
    CHECK(run("") && !there(app) && !there(state), "jailbreak: no file, nothing unpacked: " + err);
    b.profile = "ios1.1:n45ap";
    CHECK(!run(file) && err.find("1.1") != std::string::npos, "jailbreak: 1.1 refused: " + err);
    CHECK(!there(app) && !there(state), "jailbreak: refusals leave nothing");

    b.profile = "ios1.0:m68ap";
    unsetenv("PURPLISH_APPTAPP_DIR");
    CHECK(run(file), "jailbreak: install: " + err);
    CHECK(there(app) && there(state + "/Installer-2.63.zip") && !there(state + "/unpacking"), "jailbreak: unpacked and kept");
    const char* repo = getenv("PURPLISH_APPTAPP_DIR");
    CHECK(repo && std::string(repo).find(".jailbreak") != std::string::npos, "jailbreak: repository folder");

    unlink(file.c_str());
    unlink((ov + "/Applications/Installer.app/Installer").c_str());
    unsetenv("PURPLISH_APPTAPP_DIR");
    CHECK(run("") && getenv("PURPLISH_APPTAPP_DIR"), "jailbreak: later boot needs no file: " + err);
    put(file, z);
    CHECK(run(file) && !there(ov + "/Applications/Installer.app/Installer"), "jailbreak: unpacked once only");
    put(state + "/unpacking", "");   // a run that was killed while unpacking
    CHECK(run(file) && there(ov + "/Applications/Installer.app/Installer") && !there(state + "/unpacking"),
          "jailbreak: a cut-off unpack is done again: " + err);
    unsetenv("PURPLISH_APPTAPP_DIR");
}
#endif

int main(int argc, char** argv) {
    signal(SIGPIPE, SIG_DFL);   // the servers must not need it ignored
    setvbuf(stderr, nullptr, _IOLBF, 0);
    if (argc == 4 && !strcmp(argv[1], "--dump")) g_dump = argv[2], g_fix = argv[3];
    else {
        const char* t = getenv("TMPDIR");
        std::string tmpl = std::string(t && *t ? t : "/tmp") + "/servers_test.XXXXXX";
        if (!mkdtemp(&tmpl[0])) { perror("mkdtemp"); return 2; }
        g_fix = tmpl;
    }
    const std::string store = g_fix + "/Store", work = g_fix + "/work", tabs = g_fix + "/tabs";
    for (auto& [name, data] : make_ipas())
        for (const std::string& dir : {work, store}) {
            const std::string p = dir + "/" + name;
            if (slurp(p) != data) put(p, data);
            utimbuf t{1700000000, 1700000000};   // the store shows the file's date
            utime(p.c_str(), &t);
        }
    remove_tree(store + "/cache/ipa");
    remove_tree(store + "/cache/shots");
    put(tabs + "/TopApps.png", png(46, 46, 128, true));
    put(store + "/cache/icons/icon1.png", png(57, 57, 1));
    put(store + "/cache/icons/icon2.png", png(57, 57, 2));
    put(store + "/cache/icons/11.png", png(57, 57, 3));   // the chosen version's own icons
    put(store + "/cache/icons/12.png", png(57, 57, 4));
    setenv("PURPLISH_STORE_TABS", tabs.c_str(), 1);
    unsetenv("PURPLISH_STORE_DB");
    unsetenv("PURPLISH_STORE_DEV");

    const std::string base = ipa_server_start(work);
    CHECK(base.rfind("http://127.0.0.1:", 0) == 0, "start");
    if (base.empty()) return 1;
    CHECK(ipa_server_start(work) == base, "second start");
    g_port = atoi(base.c_str() + base.rfind(':') + 1);
    make_catalog(store + "/catalog.db", base);
    store_set_ipa_dir(store);
    store_set_os("ios6.1.4:n41ap");
    static std::atomic<int> homes{0};
    store_set_home([] { homes++; });

    ipa_requests(base);
    store_requests(base);
    api_checks(base);
    ipa_server_resume();   // the listener is opened again on the same port
    usleep(1500000);
    CHECK(get("after-resume", "/bag.xml").status == 200, "after resume");
    CHECK(homes.load() > 0, "a purchase presses Home");
#ifndef __APPLE__
    hostile(base);
#ifndef __APPLE__
    jailbreak_checks();
#endif
#endif
    if (argc != 4) remove_tree(g_fix);
    fprintf(stderr, "servers_test: %d checks, %d failed\n", g_checks.load(), g_fails.load());
    fflush(nullptr);
    _exit(g_fails.load() ? 1 : 0);   // the server threads are still running
}
