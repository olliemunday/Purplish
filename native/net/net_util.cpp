// See net_util.h.
#include "net/net_util.h"
#include "plat/http.h"
#include <algorithm>
#include <atomic>
#include <chrono>
#include <climits>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <mutex>
#include <vector>

namespace net::util {
namespace {

constexpr size_t kMaxReply = 16u << 20;

std::mutex g_mu;
Transport g_transport;
std::vector<std::unique_ptr<plat::http::Client>> g_idle;   // kept for their connections (a map is many tiles)
std::atomic<time_t> g_clock{0};

std::vector<std::function<void()>>& resets() {
    static std::vector<std::function<void()>> r;
    return r;
}

Got fetch_network(const std::string& url, const char* agent, int stall_s, int total_s) {
    plat::http::Request rq;
    rq.url = url;
    rq.headers = {{"User-Agent", agent}};
    rq.timeout_s = stall_s;
    rq.compressed = true;
    const auto end = std::chrono::steady_clock::now() + std::chrono::seconds(total_s);
    rq.cancel = [end] { return std::chrono::steady_clock::now() >= end; };

    std::unique_ptr<plat::http::Client> c;
    {
        std::lock_guard<std::mutex> l(g_mu);
        if (!g_idle.empty()) c = std::move(g_idle.back()), g_idle.pop_back();
    }
    if (!c) c = std::make_unique<plat::http::Client>();
    Got out;
    bool too_big = false;
    plat::http::Response r = c->fetch(rq, [&](const void* d, size_t n) {
        if (n > kMaxReply - out.body.size()) { too_big = true; return false; }
        out.body.append((const char*)d, n);
        return true;
    });
    {
        std::lock_guard<std::mutex> l(g_mu);
        if (g_idle.size() < 8) g_idle.push_back(std::move(c));
    }
    out.status = too_big ? 0 : r.status;
    out.error = too_big ? "reply too large" : r.error;
    out.type = r.header("content-type");
    if (size_t semi = out.type.find(';'); semi != std::string::npos) out.type.resize(semi);
    while (!out.type.empty() && out.type.back() == ' ') out.type.pop_back();
    return out;
}

const Json kNull;

}  // namespace

Got get(const std::string& url, const char* agent, int stall_s, int total_s) {
    Transport t;
    {
        std::lock_guard<std::mutex> l(g_mu);
        t = g_transport;
    }
    Got g = t ? t(url) : fetch_network(url, agent, stall_s, total_s);
    if (g.status == 200) g.error.clear();
    else {
        g.body.clear();
        if (g.error.empty()) g.error = "HTTP " + std::to_string(g.status);
    }
    return g;
}

void set_transport(Transport t) {
    std::lock_guard<std::mutex> l(g_mu);
    g_transport = std::move(t);
}

time_t now() {
    time_t t = g_clock.load();
    return t ? t : time(nullptr);
}
void set_clock(time_t fixed) { g_clock = fixed; }

void on_reset(std::function<void()> clear) { resets().push_back(std::move(clear)); }
void reset_caches() {
    for (auto& f : resets()) f();
}

// Nested deeper than NSJSONSerialization allows: nlohmann copies a tree by recursion and would run out of stack.
static bool too_deep(const std::string& text) {
    int depth = 0;
    for (size_t i = 0; i < text.size(); i++) {
        const char c = text[i];
        if (c == '"') {
            for (i++; i < text.size() && text[i] != '"'; i++)
                if (text[i] == '\\') i++;
        } else if (c == '[' || c == '{') {
            if (++depth > 513) return true;
        } else if (c == ']' || c == '}') depth--;
    }
    return false;
}
Json parse(const std::string& text) {
    if (too_deep(text)) return {};
    Json j = Json::parse(text, nullptr, false);
    if (j.is_discarded()) return {};
    return j;
}
const Json& field(const Json& obj, const char* key) {
    if (!obj.is_object()) return kNull;
    auto it = obj.find(key);
    return it == obj.end() ? kNull : *it;
}
const Json& item(const Json& arr, size_t i) { return arr.is_array() && i < arr.size() ? arr[i] : kNull; }
bool has_field(const Json& obj, const char* key) { return obj.is_object() && obj.contains(key); }
size_t count(const Json& arr) { return arr.is_array() ? arr.size() : 0; }

std::string str(const Json& v) {
    if (v.is_string()) return std::string(v.get_ref<const std::string&>().c_str());
    if (v.is_boolean()) return v.get<bool>() ? "1" : "0";
    if (v.is_number_unsigned()) return std::to_string(v.get<uint64_t>());
    if (v.is_number_integer()) return std::to_string(v.get<int64_t>());
    if (v.is_number_float()) {
        char b[40];
        snprintf(b, sizeof b, "%.16g", v.get<double>());
        return b;
    }
    return "";
}
double num(const Json& v, double fallback) {
    if (v.is_boolean()) return v.get<bool>() ? 1 : 0;
    if (v.is_number()) return v.get<double>();
    if (v.is_string()) {   // as -[NSString doubleValue]: a leading decimal number, else 0
        const char* p = v.get_ref<const std::string&>().c_str();
        while (*p == ' ' || *p == '\t' || *p == '\n' || *p == '\r') p++;
        const char* d = p + (*p == '+' || *p == '-');
        if (!(*d >= '0' && *d <= '9') && *d != '.') return 0;   // no "inf", "nan"
        if (d[0] == '0' && (d[1] == 'x' || d[1] == 'X')) return 0;
        return strtod(p, nullptr);
    }
    return fallback;
}
bool is_num(const Json& v) { return v.is_number() || v.is_boolean(); }

long long to_ll(double v) {
    if (std::isnan(v)) return 0;
    if (v >= 9223372036854775807.0) return LLONG_MAX;
    if (v <= -9223372036854775808.0) return LLONG_MIN;
    return (long long)v;
}
long round_long(double v) { return (long)to_ll(std::round(v)); }
int to_int(double v) {
    long long n = to_ll(v);
    return n > INT_MAX ? INT_MAX : n < INT_MIN ? INT_MIN : (int)n;
}

namespace {

std::mutex g_zone_mu;
std::string g_zone_source = "/usr/share/zoneinfo";

std::string read_file(const std::string& path, long at = 0, size_t n = 1u << 20) {
    std::string s;
    FILE* f = fopen(path.c_str(), "rbe");
    if (!f) return s;
    if (fseek(f, at, SEEK_SET) == 0) {
        char b[4096];
        for (size_t got; s.size() < n && (got = fread(b, 1, std::min(sizeof b, n - s.size()), f)) > 0;) s.append(b, got);
    }
    fclose(f);
    return s;
}
int64_t be(const std::string& s, size_t at, int bytes) {
    uint64_t v = 0;
    for (int i = 0; i < bytes; i++) v = v << 8 | (uint8_t)s[at + i];
    return bytes == 4 ? (int64_t)(int32_t)v : (int64_t)v;
}

// The TZif data of one zone, from the directory or from Android's bundle.
std::string zone_data(const std::string& name) {
    std::string source;
    {
        std::lock_guard<std::mutex> l(g_zone_mu);
        source = g_zone_source;
    }
    std::string head = read_file(source, 0, 24);
    if (head.compare(0, 6, "tzdata") != 0) return read_file(source + "/" + name);
    if (head.size() < 24) return "";
    long index = (long)be(head, 12, 4), data = (long)be(head, 16, 4);
    if (index < 24 || data < index) return "";
    std::string entries = read_file(source, index, (size_t)(data - index));
    for (size_t at = 0; at + 52 <= entries.size(); at += 52)
        if (strncmp(entries.c_str() + at, name.c_str(), 40) == 0) {
            long start = (long)be(entries, at + 40, 4), length = (long)be(entries, at + 44, 4);
            return start < 0 || length <= 0 || length > (1 << 20) ? "" : read_file(source, data + start, (size_t)length);
        }
    return "";
}

// --- the POSIX rule at the end of a TZif file: "EST5EDT,M3.2.0,M11.1.0" ---
struct Rule { char kind = 0; int month = 0, week = 0, day = 0; long at = 7200; };
struct Text {
    const char* p;
    bool eat(char c) { return *p == c ? (p++, true) : false; }
    int number() {
        int v = 0;
        while (*p >= '0' && *p <= '9') { if (v < 100000) v = v * 10 + (*p - '0'); p++; }
        return v;
    }
    long hms() {
        long sign = eat('-') ? -1 : (eat('+'), 1);
        long v = number() * 3600L;
        if (eat(':')) v += number() * 60L;
        if (eat(':')) v += number();
        return sign * v;
    }
    std::string name() {
        const char* from = p;
        if (eat('<')) {
            from = p;
            while (*p && *p != '>') p++;
            std::string s(from, p);
            eat('>');
            return s;
        }
        while ((*p >= 'A' && *p <= 'Z') || (*p >= 'a' && *p <= 'z')) p++;
        return std::string(from, p);
    }
    Rule rule() {
        Rule r;
        if (eat('M')) { r.kind = 'M', r.month = number(); eat('.'); r.week = number(); eat('.'); r.day = number(); }
        else if (eat('J')) r.kind = 'J', r.day = number();
        else r.kind = 'D', r.day = number();
        if (eat('/')) r.at = hms();
        return r;
    }
};
int64_t days_to_year(int y) {   // 1970-01-01 to 1 January of year y
    y -= 1;
    return 365LL * (y - 1969) + (y / 4 - 1969 / 4) - (y / 100 - 1969 / 100) + (y / 400 - 1969 / 400);
}
// Local time of the change, in seconds since the epoch as if local time were UTC.
int64_t change(const Rule& r, int year) {
    static const int len[] = {31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31};
    const bool leap = year % 4 == 0 && (year % 100 != 0 || year % 400 == 0);
    int64_t jan1 = days_to_year(year), d = 0;
    if (r.kind == 'J') d = r.day - 1 + (leap && r.day >= 60);
    else if (r.kind == 'D') d = r.day;
    else {
        if (r.month < 1 || r.month > 12) return 0;
        for (int m = 1; m < r.month; m++) d += len[m - 1] + (m == 2 && leap);
        int first = (int)(((jan1 + d + 4) % 7 + 7) % 7);   // weekday of the 1st
        int day = 1 + (r.day - first + 7) % 7 + (r.week - 1) * 7;
        if (day > len[r.month - 1] + (r.month == 2 && leap)) day -= 7;
        d += day - 1;
    }
    return (jan1 + d) * 86400 + r.at;
}
bool from_rule(const std::string& tz, time_t t, Zone& out) {
    Text x{tz.c_str()};
    std::string std_name = x.name();
    if (std_name.empty()) return false;
    long std_off = -x.hms();
    out = {std_off, std_name};
    std::string dst_name = x.name();
    if (dst_name.empty()) return true;
    long dst_off = std_off + 3600;
    if (*x.p && *x.p != ',') dst_off = -x.hms();
    if (!x.eat(',')) return true;
    Rule start = x.rule();
    if (!x.eat(',')) return true;
    Rule end = x.rule();
    time_t local = t + std_off;
    struct tm tm = {};
    if (!gmtime_r(&local, &tm)) return false;
    int year = tm.tm_year + 1900;
    int64_t a = change(start, year) - std_off, b = change(end, year) - dst_off;
    if (a < b ? t >= a && t < b : t >= a || t < b) out = {dst_off, dst_name};
    return true;
}

}  // namespace

void set_zone_source(const std::string& path) {
    std::lock_guard<std::mutex> l(g_zone_mu);
    g_zone_source = path;
}

bool zone_at(const std::string& name, time_t t, Zone& out) {
    if (name.empty() || name.size() >= 40 || name[0] == '/' || name.find("..") != std::string::npos) return false;
    for (char c : name)
        if (!((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || (c && strchr("_+-/", c)))) return false;
    const std::string d = zone_data(name);
    // Header: "TZif", version, 15 unused, six counts. Version 2 on repeats it all with 64-bit times.
    size_t at = 0;
    int size = 4;
    int64_t isut = 0, isstd = 0, leap = 0, times = 0, types = 0, chars = 0;
    for (;;) {
        if (d.size() < at + 44 || d.compare(at, 4, "TZif") != 0) return false;
        isut = be(d, at + 20, 4), isstd = be(d, at + 24, 4), leap = be(d, at + 28, 4);
        times = be(d, at + 32, 4), types = be(d, at + 36, 4), chars = be(d, at + 40, 4);
        for (int64_t n : {isut, isstd, leap, times, types, chars})
            if (n < 0 || n > (int64_t)d.size()) return false;
        const bool newer = d[4] >= '2' && size == 4;
        const size_t body = (size_t)(times * size + times + types * 6 + chars + leap * (size + 4) + isstd + isut);
        if (d.size() - (at + 44) < body) return false;
        if (!newer) break;
        at += 44 + body, size = 8;
    }
    at += 44;
    const size_t index = at + (size_t)(times * size), info = index + (size_t)times, names = info + (size_t)(types * 6);
    int64_t n = 0;   // transitions up to t
    while (n < times && be(d, at + (size_t)(n * size), size) <= (int64_t)t) n++;
    if (n == times && size == 8) {
        size_t foot = names + (size_t)(chars + leap * 12 + isstd + isut);
        if (foot < d.size() && d[foot] == '\n') {
            size_t end = d.find('\n', foot + 1);
            if (end != std::string::npos && from_rule(d.substr(foot + 1, end - foot - 1), t, out)) return true;
        }
    }
    const int type = n ? (uint8_t)d[index + (size_t)n - 1] : 0;
    if (type >= types) return false;
    out.offset = (long)be(d, info + (size_t)type * 6, 4);
    const int from = (uint8_t)d[info + (size_t)type * 6 + 5];
    out.abbr = from < chars ? std::string(d.c_str() + names + from, strnlen(d.c_str() + names + from, (size_t)(chars - from))) : "";
    return out.offset > -100000 && out.offset < 100000;
}

std::string percent(const std::string& s, const char* keep) {
    static const char* const hex = "0123456789ABCDEF";
    std::string o;
    for (unsigned char c : s) {
        if ((c >= '0' && c <= '9') || (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c && c < 0x80 && strchr(keep, c))) o += (char)c;
        else o += '%', o += hex[c >> 4], o += hex[c & 15];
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

CLocale::CLocale() {
    static const locale_t c = newlocale(LC_ALL_MASK, "C", (locale_t)0);
    old = c ? uselocale(c) : (locale_t)0;
}
CLocale::~CLocale() {
    if (old) uselocale(old);
}

void varint(std::string& o, uint64_t v) {
    while (v >= 0x80) { o += (char)(v | 0x80); v >>= 7; }
    o += (char)v;
}
void pb_varint(std::string& o, int f, uint64_t v) { varint(o, (uint64_t)f << 3); varint(o, v); }
void pb_bytes(std::string& o, int f, const std::string& v) { varint(o, ((uint64_t)f << 3) | 2); varint(o, v.size()); o += v; }
void pb_double(std::string& o, int f, double d) {
    varint(o, ((uint64_t)f << 3) | 1);
    uint64_t u;
    memcpy(&u, &d, 8);
    for (int i = 0; i < 8; i++) o += (char)(u >> (8 * i));
}

}  // namespace net::util
