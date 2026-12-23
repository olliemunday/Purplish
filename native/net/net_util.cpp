// See net_util.h.
#include "net/net_util.h"
#include "plat/http.h"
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

Got fetch_network(const std::string& url, int stall_s, int total_s) {
    plat::http::Request rq;
    rq.url = url;
    rq.headers = {{"User-Agent", kAgent}};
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

Got get(const std::string& url, int stall_s, int total_s) {
    Transport t;
    {
        std::lock_guard<std::mutex> l(g_mu);
        t = g_transport;
    }
    Got g = t ? t(url) : fetch_network(url, stall_s, total_s);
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

Json parse(const std::string& text) {
    Json j = Json::parse(text, nullptr, false);
    return j.is_discarded() ? Json() : j;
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
