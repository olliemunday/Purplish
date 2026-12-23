// plat/plist.h without any library: XML and bplist00, read and written here, and old-style text read. Owner: T11.
// Behaviour follows CoreFoundation as measured on macOS (plat/darwin/plist.cpp is the reference), so that XML
// written here has CoreFoundation's bytes. Not libplist: 2.3.0 crashes on deeply nested binary input, clamps
// dates to 32-bit seconds and accepts junk in XML numbers and dates.
//
// Where it differs from CoreFoundation:
// - Text must be UTF-8, UTF-16 with a BOM or XML declared as ISO-8859-1; old-style text refuses octal escapes
//   above 127 (CoreFoundation reads them as NeXTSTEP characters).
// - Integers are int64: values above INT64_MAX wrap (CoreFoundation keeps them when passing them through).
// - A lone UTF-16 surrogate in a binary string becomes U+FFFD.
// - Dates with a month above 13 are refused.
// - Input is limited to kMaxDepth nesting and, for binary files that share objects, kMaxNodes (or four per
//   input byte) / kMaxBytes.
#include "plat/plist.h"

#include <cerrno>
#include <clocale>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <algorithm>
#include <atomic>
#include <string_view>
#include <unordered_map>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

namespace plat::plist {
namespace {

constexpr int kMaxDepth = 512;
constexpr size_t kMaxNodes = 2'000'000, kMaxBytes = 256u << 20, kMaxFile = 256u << 20;
constexpr double kEpoch2001Days = 11323;   // days from 1970-01-01 to 2001-01-01

bool fail(std::string* err, const char* what) {
    if (err) *err = what;
    return false;
}

// ---- UTF-8 ----

void put_utf8(std::string& o, uint32_t c) {
    if (c < 0x80) o += (char)c;
    else if (c < 0x800) { o += (char)(0xC0 | c >> 6); o += (char)(0x80 | (c & 63)); }
    else if (c < 0x10000) { o += (char)(0xE0 | c >> 12); o += (char)(0x80 | (c >> 6 & 63)); o += (char)(0x80 | (c & 63)); }
    else { o += (char)(0xF0 | c >> 18); o += (char)(0x80 | (c >> 12 & 63)); o += (char)(0x80 | (c >> 6 & 63)); o += (char)(0x80 | (c & 63)); }
}

// The next code point of s at i, or false for anything that is not well-formed UTF-8.
bool get_utf8(std::string_view s, size_t& i, uint32_t& c) {
    const uint8_t b = (uint8_t)s[i];
    int n;
    uint32_t min;
    if (b < 0x80) { c = b; i++; return true; }
    if ((b & 0xE0) == 0xC0) { n = 1; c = b & 31; min = 0x80; }
    else if ((b & 0xF0) == 0xE0) { n = 2; c = b & 15; min = 0x800; }
    else if ((b & 0xF8) == 0xF0) { n = 3; c = b & 7; min = 0x10000; }
    else return false;
    if (s.size() - i <= (size_t)n) return false;
    for (int k = 1; k <= n; k++) {
        const uint8_t t = (uint8_t)s[i + k];
        if ((t & 0xC0) != 0x80) return false;
        c = c << 6 | (t & 63);
    }
    i += n + 1;
    return c >= min && c <= 0x10FFFF && (c < 0xD800 || c > 0xDFFF);
}

bool valid_utf8(std::string_view s) {
    uint32_t c;
    for (size_t i = 0; i < s.size();)
        if (!get_utf8(s, i, c)) return false;
    return true;
}

std::string latin1_to_utf8(std::string_view s) {
    std::string o;
    o.reserve(s.size());
    for (char ch : s) put_utf8(o, (uint8_t)ch);
    return o;
}

std::string utf16_to_utf8(const uint8_t* p, size_t units, bool big) {
    std::string o;
    o.reserve(units);
    auto unit = [&](size_t i) { return (uint32_t)(p[2 * i + (big ? 0 : 1)] << 8 | p[2 * i + (big ? 1 : 0)]); };
    for (size_t i = 0; i < units; i++) {
        uint32_t c = unit(i);
        if (c >= 0xD800 && c < 0xDC00 && i + 1 < units && unit(i + 1) >= 0xDC00 && unit(i + 1) < 0xE000)
            c = 0x10000 + ((c - 0xD800) << 10) + (unit(++i) - 0xDC00);
        else if (c >= 0xD800 && c < 0xE000)
            c = 0xFFFD;
        put_utf8(o, c);
    }
    return o;
}

// ---- dates (proleptic Gregorian, astronomical years) ----

int64_t days_from_civil(int64_t y, unsigned m, unsigned d) {   // days since 1970-01-01
    y -= m <= 2;
    const int64_t era = (y >= 0 ? y : y - 399) / 400;
    const unsigned yoe = (unsigned)(y - era * 400);
    const unsigned doy = (153 * (m > 2 ? m - 3 : m + 9) + 2) / 5 + d - 1;
    const unsigned doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    return era * 146097 + (int64_t)doe - 719468;
}

void civil_from_days(int64_t z, int64_t& y, unsigned& m, unsigned& d) {
    z += 719468;
    const int64_t era = (z >= 0 ? z : z - 146096) / 146097;
    const unsigned doe = (unsigned)(z - era * 146097);
    const unsigned yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
    const unsigned doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
    const unsigned mp = (5 * doy + 2) / 153;
    d = doy - (153 * mp + 2) / 5 + 1;
    m = mp < 10 ? mp + 3 : mp - 9;
    y = (int64_t)yoe + era * 400 + (m <= 2);
}

// "YYYY-MM-DDTHH:MM:SSZ", exactly; out-of-range days and times roll over as in CoreFoundation.
bool parse_date(std::string_view s, double& out) {
    size_t i = 0;
    const bool neg = !s.empty() && s[0] == '-';
    i = neg;
    int64_t year = 0;
    const size_t first = i;
    while (i < s.size() && s[i] >= '0' && s[i] <= '9' && i - first < 9) year = year * 10 + (s[i++] - '0');
    if (i == first || s.size() - i != 16) return false;
    const char* sep = "--T::";
    int f[5];
    for (int k = 0; k < 5; k++, i += 3) {
        if (s[i] != sep[k] || s[i + 1] < '0' || s[i + 1] > '9' || s[i + 2] < '0' || s[i + 2] > '9') return false;
        f[k] = (s[i + 1] - '0') * 10 + (s[i + 2] - '0');
    }
    if (s[i] != 'Z' || f[0] > 13) return false;
    if (neg) year = -year;
    static const int before[14] = {0, 0, 31, 59, 90, 120, 151, 181, 212, 243, 273, 304, 334, 365};
    const bool leap = year % 4 == 0 && (year % 100 != 0 || year % 400 == 0);
    const int64_t days = days_from_civil(year, 1, 1) - (int64_t)kEpoch2001Days + before[f[0]] + (f[0] > 2 && leap) + f[1] - 1;
    out = (double)(days * 86400 + f[2] * 3600 + f[3] * 60 + f[4]);
    return true;
}

bool format_date(double t, std::string& o) {
    if (!std::isfinite(t) || std::fabs(t) > 1e15) return false;
    const int64_t secs = (int64_t)std::floor(t);
    int64_t days = secs / 86400, rem = secs % 86400;
    if (rem < 0) { rem += 86400; days--; }
    int64_t y;
    unsigned m, d;
    civil_from_days(days + (int64_t)kEpoch2001Days, y, m, d);
    char b[64];
    snprintf(b, sizeof b, "%04lld-%02u-%02uT%02d:%02d:%02dZ", (long long)y, m, d, (int)(rem / 3600), (int)(rem / 60 % 60), (int)(rem % 60));
    o += b;
    return true;
}

// ---- XML reader ----

bool is_space(char c) { return c == ' ' || c == '\t' || c == '\r' || c == '\n' || c == '\v' || c == '\f'; }

struct Tag {
    std::string_view name;
    bool close = false, empty = false;
};

struct Xml {
    std::string_view s;
    size_t i = 0;
    const char* why = nullptr;

    bool bad(const char* w) { if (!why) why = w; return false; }
    bool at(const char* lit) const { return s.compare(i, strlen(lit), lit) == 0; }
    bool skip_past(const char* lit) {
        const size_t p = s.find(lit, i);
        if (p == std::string_view::npos) return bad("unterminated XML construct");
        i = p + strlen(lit);
        return true;
    }
    // Whitespace, comments and processing instructions; in the prolog also a DOCTYPE without internal subset.
    bool misc(bool prolog = false) {
        for (;;) {
            while (i < s.size() && is_space(s[i])) i++;
            if (at("<!--")) { i += 4; if (!skip_past("-->")) return false; }
            else if (at("<?")) { i += 2; if (!skip_past("?>")) return false; }
            else if (prolog && at("<!DOCTYPE")) {
                const size_t end = s.find('>', i), sub = s.find('[', i);
                if (end == std::string_view::npos || sub < end) return bad("unsupported DOCTYPE");
                i = end + 1;
            } else return true;
        }
    }
    bool tag(Tag& t) {
        if (i >= s.size() || s[i] != '<') return bad("expected an element");
        i++;
        t = {};
        if (i < s.size() && s[i] == '/') { t.close = true; i++; }
        const size_t n = i;
        while (i < s.size() && !is_space(s[i]) && s[i] != '>' && s[i] != '/') i++;
        t.name = s.substr(n, i - n);
        if (t.name.empty()) return bad("bad tag");
        for (char quote = 0; i < s.size(); i++) {   // attributes are ignored
            const char c = s[i];
            if (quote) { if (c == quote) quote = 0; }
            else if (c == '"' || c == '\'') quote = c;
            else if (c == '>') { t.empty = s[i - 1] == '/'; i++; return true; }
            else if (c == '<') break;
        }
        return bad("unterminated tag");
    }
    bool close(std::string_view name) {
        Tag t;
        if (!tag(t)) return false;
        return (t.close && !t.empty && t.name == name) || bad("mismatched closing tag");
    }
    // Contents of a number, date or data element: no markup at all.
    bool plain(std::string_view name, std::string_view& out) {
        const size_t p = s.find('<', i);
        if (p == std::string_view::npos) return bad("unterminated element");
        out = s.substr(i, p - i);
        i = p;
        return close(name);
    }
    bool entity(std::string& o) {   // at '&'
        const size_t end = s.find(';', i);
        if (end == std::string_view::npos || end - i > 12) return bad("bad entity");
        std::string_view e = s.substr(i + 1, end - i - 1);
        i = end + 1;
        if (e == "amp") o += '&';
        else if (e == "lt") o += '<';
        else if (e == "gt") o += '>';
        else if (e == "apos") o += '\'';
        else if (e == "quot") o += '"';
        else if (!e.empty() && e[0] == '#') {
            const bool hex = e.size() > 1 && e[1] == 'x';
            uint32_t c = 0;
            for (size_t k = hex ? 2 : 1; k < e.size(); k++) {
                const char d = e[k];
                int v = d >= '0' && d <= '9' ? d - '0' : -1;
                if (hex && d >= 'a' && d <= 'f') v = d - 'a' + 10;
                if (hex && d >= 'A' && d <= 'F') v = d - 'A' + 10;
                if (v < 0) return bad("bad character reference");
                c = c * (hex ? 16 : 10) + v;
                if (c > 0x10FFFF) return bad("bad character reference");
            }
            if (c >= 0xD800 && c < 0xE000) return bad("bad character reference");
            put_utf8(o, c);
        } else return bad("unknown entity");
        return true;
    }
    bool text(std::string_view name, std::string& o) {   // <string> and <key>: entities and CDATA
        for (;;) {
            const size_t p = s.find_first_of("<&", i);
            if (p == std::string_view::npos) return bad("unterminated string");
            o.append(s.substr(i, p - i));
            i = p;
            if (s[i] == '&') { if (!entity(o)) return false; }
            else if (at("<![CDATA[")) {
                i += 9;
                const size_t end = s.find("]]>", i);
                if (end == std::string_view::npos) return bad("unterminated CDATA");
                o.append(s.substr(i, end - i));
                i = end + 3;
            } else return close(name);
        }
    }

    bool integer(std::string_view t, Value& v) {
        size_t k = 0;
        auto space = [&] { while (k < t.size() && is_space(t[k])) k++; };
        space();
        bool neg = false;
        if (k < t.size() && (t[k] == '-' || t[k] == '+')) neg = t[k++] == '-';
        space();
        unsigned base = 10;
        if (t.size() - k >= 2 && t[k] == '0' && (t[k + 1] == 'x' || t[k + 1] == 'X')) { base = 16; k += 2; }
        if (k >= t.size()) return bad("empty integer");
        const uint64_t limit = neg ? (uint64_t)1 << 63 : UINT64_MAX;
        uint64_t u = 0;
        for (; k < t.size(); k++) {
            const char c = t[k];
            unsigned d = c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : c >= 'A' && c <= 'F' ? c - 'A' + 10 : 99;
            if (d >= base) return bad("bad integer");
            if (u > (limit - d) / base) return bad("integer out of range");
            u = u * base + d;
        }
        v = Value((int64_t)(neg ? 0 - u : u));
        return true;
    }

    bool real(std::string_view t, Value& v) {
        std::string low(t);
        for (char& c : low) if (c >= 'A' && c <= 'Z') c += 32;
        if (low == "nan") { v = Value((double)NAN); return true; }
        if (low == "inf" || low == "+inf" || low == "infinity" || low == "+infinity") { v = Value((double)INFINITY); return true; }
        if (low == "-inf" || low == "-infinity") { v = Value(-(double)INFINITY); return true; }
        size_t k = 0;
        auto digits = [&] { const size_t a = k; while (k < low.size() && low[k] >= '0' && low[k] <= '9') k++; return k - a; };
        if (k < low.size() && (low[k] == '-' || low[k] == '+')) k++;
        size_t n = digits();
        if (k < low.size() && low[k] == '.') { k++; n += digits(); }
        if (!n) return bad("bad real");
        if (k < low.size() && low[k] == 'e') {
            k++;
            if (k < low.size() && (low[k] == '-' || low[k] == '+')) k++;
            if (!digits()) return bad("bad real");
        }
        if (k != low.size()) return bad("bad real");
        const size_t dot = low.find('.');
        if (dot != std::string::npos) low.replace(dot, 1, localeconv()->decimal_point);
        v = Value(strtod(low.c_str(), nullptr));
        return true;
    }

    // CoreFoundation's base64: other characters are skipped, '=' counts as zero bits, an incomplete group is dropped.
    static std::string base64(std::string_view t) {
        std::string o;
        o.reserve(t.size() / 4 * 3);
        uint32_t acc = 0;
        unsigned n = 0, eq = 0;
        for (char c : t) {
            int v;
            if (c >= 'A' && c <= 'Z') v = c - 'A';
            else if (c >= 'a' && c <= 'z') v = c - 'a' + 26;
            else if (c >= '0' && c <= '9') v = c - '0' + 52;
            else if (c == '+') v = 62;
            else if (c == '/') v = 63;
            else if (c == '=') { v = 0; eq++; }
            else v = -1;
            if (c != '=' && !is_space(c)) eq = 0;
            if (v < 0) continue;
            acc = acc << 6 | v;
            if (++n % 4) continue;
            o += (char)(acc >> 16);
            if (eq < 2) o += (char)(acc >> 8);
            if (eq < 1) o += (char)acc;
        }
        return o;
    }

    bool element(const Tag& t, Value& v, int depth) {
        if (t.close) return bad("unexpected closing tag");
        const std::string_view n = t.name;
        if (n == "string" || n == "key") {
            v = Value("");
            return t.empty || text(n, v.s);
        }
        if (n == "dict" || n == "array") {
            if (depth >= kMaxDepth) return bad("nested too deeply");
            const bool dict = n == "dict";
            v = dict ? Value::dict() : Value::array();
            if (t.empty) return true;
            for (;;) {
                if (!misc()) return false;
                Tag c;
                if (!tag(c)) return false;
                if (c.close) {
                    if (c.name != n || c.empty) return bad("mismatched closing tag");
                    break;
                }
                if (!dict) {
                    Value item;
                    if (!element(c, item, depth + 1)) return false;
                    v.a.push_back(std::move(item));
                    continue;
                }
                if (c.name != "key") return bad("expected <key> in dict");
                std::string key;
                if (!c.empty && !text("key", key)) return false;
                Tag val;
                Value item;
                if (!misc() || !tag(val)) return false;
                if (val.name == "key") return bad("key without a value");
                if (!element(val, item, depth + 1)) return false;
                v.d[std::move(key)] = std::move(item);
            }
            if (dict && v.d.size() == 1) {
                const auto& [k, u] = *v.d.begin();
                if (k == "CF$UID" && u.type == Value::Type::Integer) v = Value::uid((uint32_t)u.i);
            }
            return true;
        }
        if (n == "true" || n == "false") {
            v = Value(n == "true");
            return t.empty || close(n);
        }
        if (n == "integer" || n == "real" || n == "date" || n == "data") {
            if (t.empty) return bad("empty element");
            std::string_view body;
            if (!plain(n, body)) return false;
            if (n == "integer") return integer(body, v);
            if (n == "real") return real(body, v);
            if (n == "data") { v.type = Value::Type::Data; v.s = base64(body); return true; }
            double d;
            if (!parse_date(body, d)) return bad("bad date");
            v = Value::date(d);
            return true;
        }
        return bad("unknown element");
    }

    bool document(Value& v) {   // whatever follows the root element is ignored, as CoreFoundation does
        Tag t;
        if (!misc(true) || !tag(t)) return false;
        if (t.name != "plist" || t.close) return element(t, v, 0);
        if (t.empty) return bad("empty plist");
        Tag root;
        if (!misc() || !tag(root) || !element(root, v, 0) || !misc()) return false;
        return close("plist");
    }
};

// ---- old-style (OpenStep) text: `{ k = v; }`, `(a, b)`, `<hex>`, strings, and .strings files without braces ----

struct Old {
    std::string_view s;
    size_t i = 0;
    const char* why = nullptr;

    bool bad(const char* w) { if (!why) why = w; return false; }
    bool end() const { return i >= s.size(); }
    bool is(char c) const { return !end() && s[i] == c; }
    void skip() {   // white space and comments; an unterminated /* runs to the end
        for (;;) {
            if (!end() && is_space(s[i])) i++;
            else if (s.compare(i, 3, "\xe2\x80\xa8") == 0 || s.compare(i, 3, "\xe2\x80\xa9") == 0) i += 3;
            else if (s.compare(i, 2, "//") == 0) while (!end() && s[i] != '\n' && s[i] != '\r') i++;
            else if (s.compare(i, 2, "/*") == 0) { const size_t p = s.find("*/", i + 2); i = p == std::string_view::npos ? s.size() : p + 2; }
            else return;
        }
    }
    static bool bare(char c) { return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || (c && strchr("_$/:.-", c)); }
    static int hex(char c) { return c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : c >= 'A' && c <= 'F' ? c - 'A' + 10 : -1; }
    bool starts_string() const { return !end() && (s[i] == '"' || s[i] == '\'' || bare(s[i])); }

    bool quoted(std::string& o) {
        const char q = s[i++];
        uint32_t high = 0;   // a \U high surrogate waiting for its other half
        auto flush = [&] { if (high) put_utf8(o, 0xFFFD); high = 0; };
        while (!end()) {
            char c = s[i++];
            if (c == q) { flush(); return true; }
            if (c != '\\') { flush(); o += c; continue; }
            if (end()) break;
            c = s[i++];
            uint32_t u = 0;
            if (c == 'U') {
                for (int k = 0; k < 4 && !end() && hex(s[i]) >= 0; k++) u = u * 16 + hex(s[i++]);
            } else if (c >= '0' && c <= '7') {
                u = c - '0';
                for (int k = 0; k < 2 && !end() && s[i] >= '0' && s[i] <= '7'; k++) u = u * 8 + (s[i++] - '0');
                if (u >= 128) return bad("octal escape above 127 is not supported");
            } else {
                const char* names = "abfnrtv";
                const char* at = c ? strchr(names, c) : nullptr;
                flush();
                o += at ? "\a\b\f\n\r\t\v"[at - names] : c;
                continue;
            }
            if (u >= 0xDC00 && u < 0xE000 && high) { put_utf8(o, 0x10000 + ((high - 0xD800) << 10) + (u - 0xDC00)); high = 0; continue; }
            flush();
            if (u >= 0xD800 && u < 0xDC00) high = u;
            else put_utf8(o, u >= 0xDC00 && u < 0xE000 ? 0xFFFD : u);
        }
        return bad("unterminated string");
    }
    bool string(std::string& o) {
        if (!starts_string()) return bad("expected a string");
        if (s[i] == '"' || s[i] == '\'') return quoted(o);
        const size_t a = i;
        while (!end() && bare(s[i])) i++;
        o.assign(s.substr(a, i - a));
        return true;
    }
    // `key = value;` or `key;` (the value is the key) while a key follows. The last of two equal keys wins.
    bool pairs(Value& v, int depth) {
        v = Value::dict();
        for (;;) {
            skip();
            if (!starts_string()) return true;
            std::string key;
            Value item;
            if (!string(key)) return false;
            skip();
            if (is(';')) item = Value(key);
            else if (is('=')) { i++; if (!value(item, depth + 1)) return false; skip(); }
            else return bad("expected = or ;");
            if (!is(';')) return bad("expected ;");
            i++;
            v.d[std::move(key)] = std::move(item);
        }
    }
    bool value(Value& v, int depth) {
        skip();
        if (is('{')) {
            if (depth >= kMaxDepth) return bad("nested too deeply");
            i++;
            if (!pairs(v, depth)) return false;
            if (!is('}')) return bad("expected }");
            i++;
            return true;
        }
        if (is('(')) {
            if (depth >= kMaxDepth) return bad("nested too deeply");
            i++;
            v = Value::array();
            for (;;) {
                skip();
                if (is(')')) break;
                Value item;
                if (!value(item, depth + 1)) return false;
                v.a.push_back(std::move(item));
                skip();
                if (is(',')) i++;
                else if (!is(')')) return bad("expected , or )");
            }
            i++;
            return true;
        }
        if (is('<')) {
            i++;
            v = Value::data(nullptr, 0);
            for (;;) {
                while (!end() && is_space(s[i])) i++;
                if (is('>')) break;
                if (s.size() - i < 2 || hex(s[i]) < 0 || hex(s[i + 1]) < 0) return bad("bad data");
                v.s += (char)(hex(s[i]) << 4 | hex(s[i + 1]));
                i += 2;
            }
            i++;
            return true;
        }
        v = Value("");
        return string(v.s);
    }
    bool document(Value& v) {
        skip();
        if (end()) { v = Value::dict(); return true; }
        const size_t start = i;
        const bool scalar = starts_string();
        if (!value(v, 0)) return false;
        skip();
        if (end()) return true;
        if (!scalar || (s[i] != '=' && s[i] != ';')) return bad("text after the property list");
        i = start;
        return pairs(v, 0);   // a .strings file; what follows the last pair is ignored, as in CoreFoundation
    }
};

// UTF-8, or UTF-16 with a byte order mark, or a declared ISO-8859-1 XML file, to UTF-8 text.
bool decode(const uint8_t* p, size_t n, std::string& conv, std::string_view& s, std::string* err) {
    s = std::string_view((const char*)p, n);
    if (n >= 2 && ((p[0] == 0xFF && p[1] == 0xFE) || (p[0] == 0xFE && p[1] == 0xFF))) {
        if (n & 1) return fail(err, "odd-length UTF-16");
        conv = utf16_to_utf8(p + 2, (n - 2) / 2, p[0] == 0xFE);
        s = conv;
    } else {
        if (s.substr(0, 3) == "\xEF\xBB\xBF") s.remove_prefix(3);
        size_t a = 0;
        while (a < s.size() && is_space(s[a])) a++;
        if (s.compare(a, 5, "<?xml") == 0) {
            const std::string_view decl = s.substr(a, s.find("?>", a) - a);
            const size_t e = decl.find("encoding=");
            if (e != std::string_view::npos && e + 10 < decl.size()) {
                std::string name;
                for (size_t k = e + 10; k < decl.size() && decl[k] != decl[e + 9]; k++)
                    name += (char)(decl[k] >= 'a' && decl[k] <= 'z' ? decl[k] - 32 : decl[k]);
                if (name == "ISO-8859-1") { conv = latin1_to_utf8(s); s = conv; }
                else if (name != "UTF-8" && name != "US-ASCII") return fail(err, "unsupported XML encoding");
            }
        }
    }
    if (!valid_utf8(s)) return fail(err, "text is not valid UTF-8");
    return true;
}

bool parse_text(const uint8_t* p, size_t n, Value& v, std::string* err) {
    std::string conv;
    std::string_view s;
    if (!decode(p, n, conv, s, err)) return false;
    size_t a = 0;
    while (a < s.size() && is_space(s[a])) a++;
    const bool angled = a < s.size() && s[a] == '<';   // XML, or old-style data
    Value out;
    Xml x{s};
    if (angled && x.document(out)) { v = std::move(out); return true; }
    Old o{s};
    out = Value();
    if (!o.document(out)) return fail(err, angled ? (x.why ? x.why : "bad XML") : o.why ? o.why : "not a property list");
    v = std::move(out);
    return true;
}

// ---- bplist00 reader ----

uint64_t be(const uint8_t* p, unsigned n) {
    uint64_t v = 0;
    while (n--) v = v << 8 | *p++;
    return v;
}

struct Bin {
    const uint8_t* d;
    uint64_t count = 0, table = 0;   // objects; offset of the offset table
    unsigned osize = 0, rsize = 0;
    size_t nodes = 0, bytes = 0, max_nodes = 0;
    std::vector<uint64_t> open = {};   // the containers being read
    const char* why = nullptr;

    bool bad(const char* w) { if (!why) why = w; return false; }

    bool object(uint64_t ref, Value& v, int depth) {
        if (ref >= count) return bad("object reference out of range");
        if (++nodes > max_nodes) return bad("too many objects");
        uint64_t p = be(d + table + ref * osize, osize);
        if (p < 8 || p >= table) return bad("object offset out of range");
        const uint8_t marker = d[p++];
        const unsigned kind = marker >> 4, low = marker & 15;
        const uint64_t room = table - p;   // every object lies before the offset table
        if (kind == 0) {
            if (low == 0) v = Value();
            else if (low == 8 || low == 9) v = Value(low == 9);
            else return bad("unsupported object");
            return true;
        }
        if (kind == 1) {
            if (low > 4 || (1u << low) > room) return bad("bad integer");
            const unsigned n = 1u << low;
            v = Value((int64_t)(n == 16 ? be(d + p + 8, 8) : be(d + p, n)));
            return true;
        }
        if (kind == 2 || kind == 3) {
            const unsigned n = 1u << low;
            if ((kind == 3 ? low != 3 : (low != 2 && low != 3)) || n > room) return bad("bad real or date");
            double r;
            if (n == 4) { const uint32_t u = (uint32_t)be(d + p, 4); float f; memcpy(&f, &u, 4); r = f; }
            else { const uint64_t u = be(d + p, 8); memcpy(&r, &u, 8); }
            v = kind == 2 ? Value(r) : Value::date(r);
            return true;
        }
        if (kind == 8) {
            const unsigned n = low + 1;
            if (n > 8 || n > room || be(d + p, n) > UINT32_MAX) return bad("bad UID");
            v = Value::uid(be(d + p, n));
            return true;
        }
        if (kind != 4 && kind != 5 && kind != 6 && kind != 10 && kind != 13) return bad("unsupported object");
        uint64_t n = low;
        if (low == 15) {
            if (p >= table || (d[p] >> 4) != 1 || (d[p] & 15) > 3) return bad("bad length");
            const unsigned w = 1u << (d[p] & 15);
            if (w > table - p - 1) return bad("bad length");
            n = be(d + p + 1, w);
            p += 1 + w;
        }
        const uint64_t left = table - p;
        if (kind == 4 || kind == 5 || kind == 6) {
            if (n > (kind == 6 ? left / 2 : left)) return bad("string or data past the end");
            if ((bytes += n) > kMaxBytes) return bad("too much data");
            if (kind == 4) { v = Value::data(d + p, n); return true; }
            v = Value("");
            v.s = kind == 6 ? utf16_to_utf8(d + p, n, true) : latin1_to_utf8({(const char*)d + p, (size_t)n});
            return true;
        }
        if (depth >= kMaxDepth) return bad("nested too deeply");
        const bool dict = kind == 13;
        if (n > left / rsize / (dict ? 2 : 1)) return bad("container past the end");
        if (std::find(open.begin(), open.end(), ref) != open.end()) return bad("a container holds itself");
        open.push_back(ref);
        if (!dict) {
            v = Value::array();
            for (uint64_t k = 0; k < n; k++) {
                Value item;
                if (!object(be(d + p + k * rsize, rsize), item, depth + 1)) return false;
                v.a.push_back(std::move(item));
            }
            open.pop_back();
            return true;
        }
        v = Value::dict();
        for (uint64_t k = 0; k < n; k++) {
            Value key, item;
            if (!object(be(d + p + k * rsize, rsize), key, depth + 1)) return false;
            if (key.type != Value::Type::String) return bad("dict key is not a string");
            if (!object(be(d + p + (n + k) * rsize, rsize), item, depth + 1)) return false;
            v.d.emplace(std::move(key.s), std::move(item));   // the first of two equal keys wins
        }
        open.pop_back();
        return true;
    }
};

bool parse_binary(const uint8_t* d, size_t n, Value& v, std::string* err) {
    if (n < 8 + 1 + 1 + 32) return fail(err, "binary plist too short");
    const uint8_t* t = d + n - 32;
    Bin b{d};
    b.osize = t[6];
    b.rsize = t[7];
    b.count = be(t + 8, 8);
    const uint64_t top = be(t + 16, 8);
    b.table = be(t + 24, 8);
    if (b.osize < 1 || b.osize > 8 || b.rsize < 1 || b.rsize > 8 || b.table < 9 || b.table > n - 32 || !b.count ||
        b.count > (n - 32 - b.table) / b.osize || top >= b.count)
        return fail(err, "bad binary plist trailer");
    // Writers share equal scalars but not containers, so a real file expands to fewer nodes than it has bytes.
    b.max_nodes = std::min(kMaxNodes, 4 * n);
    Value out;
    if (!b.object(top, out, 0)) return fail(err, b.why ? b.why : "bad binary plist");
    v = std::move(out);
    return true;
}

// ---- XML writer ----

// CoreFoundation orders keys by UTF-16 code units. That is byte order in UTF-8 except that characters above
// U+FFFF (lead bytes F0..F4) come before U+E000..U+FFFF (lead bytes EE, EF).
bool key_less(const std::string& a, const std::string& b) {
    const size_t n = std::min(a.size(), b.size());
    for (size_t i = 0; i < n; i++) {
        const uint8_t x = a[i], y = b[i];
        if (x == y) continue;
        if (x >= 0xEE && y >= 0xEE && (x >= 0xF0) != (y >= 0xF0)) return x >= 0xF0;
        return x < y;
    }
    return a.size() < b.size();
}

struct XmlOut {
    std::string o;
    const char* why = nullptr;

    bool bad(const char* w) { why = w; return false; }
    void indent(int depth) { o.append(depth, '\t'); }
    bool text(const char* name, const std::string& s) {
        if (s.find('\0') != std::string::npos) return bad("XML cannot hold a NUL character");
        if (!valid_utf8(s)) return bad("string is not valid UTF-8");
        o += '<'; o += name; o += '>';
        for (char c : s) {
            if (c == '&') o += "&amp;";
            else if (c == '<') o += "&lt;";
            else if (c == '>') o += "&gt;";
            else o += c;
        }
        o += "</"; o += name; o += ">\n";
        return true;
    }
    void data(const std::string& s, int depth) {
        static const char tab[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
        o += "<data>\n";
        const int in = std::min(depth, 8);
        const size_t width = 76 - 8 * in;
        std::string line;
        auto flush = [&] { indent(in); o += line; o += '\n'; line.clear(); };
        for (size_t i = 0; i < s.size(); i += 3) {
            const size_t left = s.size() - i;
            const uint32_t v = (uint8_t)s[i] << 16 | (left > 1 ? (uint8_t)s[i + 1] << 8 : 0) | (left > 2 ? (uint8_t)s[i + 2] : 0);
            line += tab[v >> 18];
            line += tab[v >> 12 & 63];
            line += left > 1 ? tab[v >> 6 & 63] : '=';
            line += left > 2 ? tab[v & 63] : '=';
            if (line.size() >= width) flush();
        }
        if (!line.empty()) flush();
        indent(depth);
        o += "</data>\n";
    }
    bool value(const Value& v, int depth) {
        indent(depth);
        switch (v.type) {
        case Value::Type::Null: return bad("a null value cannot be written");
        case Value::Type::Bool: o += v.b ? "<true/>\n" : "<false/>\n"; return true;
        case Value::Type::Integer: o += "<integer>" + std::to_string(v.i) + "</integer>\n"; return true;
        case Value::Type::Real: {
            char b[40];
            if (std::isnan(v.r)) snprintf(b, sizeof b, "nan");
            else if (std::isinf(v.r)) snprintf(b, sizeof b, "%cinfinity", v.r < 0 ? '-' : '+');
            else if (v.r == 0) snprintf(b, sizeof b, "0.0");
            else snprintf(b, sizeof b, "%.17g", v.r);
            std::string s = b;
            const char* point = localeconv()->decimal_point;
            const size_t at = s.find(point);
            if (at != std::string::npos) s.replace(at, strlen(point), ".");
            o += "<real>" + s + "</real>\n";
            return true;
        }
        case Value::Type::Date:
            o += "<date>";
            if (!format_date(v.r, o)) return bad("date out of range");
            o += "</date>\n";
            return true;
        case Value::Type::String: return text("string", v.s);
        case Value::Type::Data: data(v.s, depth); return true;
        case Value::Type::Uid:
            if (v.i < 0 || v.i > (int64_t)UINT32_MAX) return bad("UID out of range");
            o += "<dict>\n";
            indent(depth + 1);
            o += "<key>CF$UID</key>\n";
            indent(depth + 1);
            o += "<integer>" + std::to_string(v.i) + "</integer>\n";
            indent(depth);
            o += "</dict>\n";
            return true;
        case Value::Type::Array:
            if (depth >= kMaxDepth) return bad("nested too deeply");
            if (v.a.empty()) { o += "<array/>\n"; return true; }
            o += "<array>\n";
            for (const Value& c : v.a) if (!value(c, depth + 1)) return false;
            indent(depth);
            o += "</array>\n";
            return true;
        case Value::Type::Dict: {
            if (depth >= kMaxDepth) return bad("nested too deeply");
            if (v.d.empty()) { o += "<dict/>\n"; return true; }
            std::vector<const Value::Dict::value_type*> keys;
            keys.reserve(v.d.size());
            for (const auto& kv : v.d) keys.push_back(&kv);
            std::sort(keys.begin(), keys.end(), [](auto* a, auto* b) { return key_less(a->first, b->first); });
            o += "<dict>\n";
            for (const auto* kv : keys) {
                indent(depth + 1);
                if (!text("key", kv->first) || !value(kv->second, depth + 1)) return false;
            }
            indent(depth);
            o += "</dict>\n";
            return true;
        }
        }
        return bad("unknown value type");
    }
};

// ---- bplist00 writer ----

void put_be(std::string& o, uint64_t v, unsigned n) {
    while (n--) o += (char)(v >> (8 * n));
}

unsigned width_of(uint64_t v) { return v <= 0xFF ? 1 : v <= 0xFFFF ? 2 : v <= 0xFFFFFFFF ? 4 : 8; }

void put_int(std::string& o, uint64_t v) {
    const unsigned w = width_of(v);
    o += (char)(0x10 | (w == 1 ? 0 : w == 2 ? 1 : w == 4 ? 2 : 3));
    put_be(o, v, w);
}

void put_marker(std::string& o, unsigned kind, size_t n) {
    o += (char)(kind << 4 | (n < 15 ? n : 15));
    if (n >= 15) put_int(o, n);
}

struct BinOut {
    struct Obj {
        std::string head;
        std::vector<uint32_t> refs;
    };
    std::vector<Obj> objs;
    std::unordered_map<std::string, uint32_t> scalars;   // equal values are stored once
    const char* why = nullptr;

    bool bad(const char* w) { why = w; return false; }
    uint32_t scalar(std::string head) {
        const auto [it, fresh] = scalars.emplace(head, (uint32_t)objs.size());
        if (fresh) objs.push_back({std::move(head), {}});
        return it->second;
    }
    bool string(const std::string& s, uint32_t& ref) {
        std::string units;   // UTF-16BE
        bool ascii = true;
        uint32_t c;
        for (size_t i = 0; i < s.size();) {
            if (!get_utf8(s, i, c)) return bad("string is not valid UTF-8");
            if (c >= 0x80) ascii = false;
            if (c >= 0x10000) {
                put_be(units, 0xD800 + ((c - 0x10000) >> 10), 2);
                put_be(units, 0xDC00 + ((c - 0x10000) & 0x3FF), 2);
            } else put_be(units, c, 2);
        }
        std::string h;
        if (ascii) { put_marker(h, 5, s.size()); h += s; }
        else { put_marker(h, 6, units.size() / 2); h += units; }
        ref = scalar(std::move(h));
        return true;
    }
    bool add(const Value& v, int depth, uint32_t& ref) {
        std::string h;
        switch (v.type) {
        case Value::Type::Null: return bad("a null value cannot be written");
        case Value::Type::Bool: h += (char)(v.b ? 0x09 : 0x08); break;
        case Value::Type::Integer:
            if (v.i < 0) { h += (char)0x13; put_be(h, (uint64_t)v.i, 8); }
            else put_int(h, (uint64_t)v.i);
            break;
        case Value::Type::Real:
        case Value::Type::Date: {
            uint64_t u;
            memcpy(&u, &v.r, 8);
            h += (char)(v.type == Value::Type::Real ? 0x23 : 0x33);
            put_be(h, u, 8);
            break;
        }
        case Value::Type::String: return string(v.s, ref);
        case Value::Type::Data: put_marker(h, 4, v.s.size()); h += v.s; break;
        case Value::Type::Uid: {
            if (v.i < 0 || v.i > (int64_t)UINT32_MAX) return bad("UID out of range");
            const unsigned w = width_of((uint64_t)v.i);
            h += (char)(0x80 | (w - 1));
            put_be(h, (uint64_t)v.i, w);
            break;
        }
        case Value::Type::Array:
        case Value::Type::Dict: {
            if (depth >= kMaxDepth) return bad("nested too deeply");
            const bool dict = v.type == Value::Type::Dict;
            ref = (uint32_t)objs.size();
            objs.push_back({});
            put_marker(objs[ref].head, dict ? 13 : 10, dict ? v.d.size() : v.a.size());
            std::vector<uint32_t> refs;
            uint32_t r = 0;
            if (dict) {
                for (const auto& kv : v.d) { if (!string(kv.first, r)) return false; refs.push_back(r); }
                for (const auto& kv : v.d) { if (!add(kv.second, depth + 1, r)) return false; refs.push_back(r); }
            } else
                for (const Value& c : v.a) { if (!add(c, depth + 1, r)) return false; refs.push_back(r); }
            objs[ref].refs = std::move(refs);
            return true;
        }
        default: return bad("unknown value type");
        }
        ref = scalar(std::move(h));
        return true;
    }
    void emit(std::string& o) const {
        o = "bplist00";
        const unsigned rsize = width_of(objs.size() - 1);
        std::vector<uint64_t> off;
        off.reserve(objs.size());
        for (const Obj& b : objs) {
            off.push_back(o.size());
            o += b.head;
            for (uint32_t r : b.refs) put_be(o, r, rsize);
        }
        const uint64_t table = o.size();
        const unsigned osize = width_of(table);
        for (uint64_t p : off) put_be(o, p, osize);
        o.append(6, '\0');
        o += (char)osize;
        o += (char)rsize;
        put_be(o, objs.size(), 8);
        put_be(o, 0, 8);
        put_be(o, table, 8);
    }
};

} // namespace

bool parse(const void* data, size_t n, Value* out, std::string* err) {
    if (!data || !n) return fail(err, "empty input");
    if (n > kMaxFile) return fail(err, "plist too large");
    const uint8_t* p = (const uint8_t*)data;
    if (n >= 8 && !memcmp(p, "bplist0", 7)) return parse_binary(p, n, *out, err);
    return parse_text(p, n, *out, err);
}

bool write(const Value& v, Format f, std::string* out, std::string* err) {
    if (f == Format::Xml) {
        XmlOut x;
        x.o = "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n"
              "<!DOCTYPE plist PUBLIC \"-//Apple//DTD PLIST 1.0//EN\" \"http://www.apple.com/DTDs/PropertyList-1.0.dtd\">\n"
              "<plist version=\"1.0\">\n";
        if (!x.value(v, 0)) return fail(err, x.why);
        x.o += "</plist>\n";
        *out = std::move(x.o);
        return true;
    }
    BinOut b;
    uint32_t root = 0;
    if (!b.add(v, 0, root)) return fail(err, b.why);
    b.emit(*out);
    return true;
}

bool read_file(const std::string& path, Value* out, std::string* err) {
    FILE* f = fopen(path.c_str(), "rb");
    if (!f) return fail(err, strerror(errno));
    std::string buf;
    char chunk[65536];
    size_t n;
    while ((n = fread(chunk, 1, sizeof chunk, f)) > 0 && buf.size() <= kMaxFile) buf.append(chunk, n);
    const bool ok = !ferror(f);
    fclose(f);
    if (!ok) return fail(err, "read failed");
    return parse(buf.data(), buf.size(), out, err);
}

bool write_file(const std::string& path, const Value& v, Format f, std::string* err) {
    std::string bytes;
    if (!write(v, f, &bytes, err)) return false;
    static std::atomic<unsigned> serial;
    const std::string tmp = path + ".tmp" + std::to_string(getpid()) + "." + std::to_string(serial++);
    const int fd = open(tmp.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0666);
    if (fd < 0) return fail(err, strerror(errno));
    struct stat st;
    if (!stat(path.c_str(), &st)) fchmod(fd, st.st_mode & 07777);   // a replaced file keeps its mode
    bool ok = true;
    for (size_t at = 0; ok && at < bytes.size();) {
        const ssize_t w = ::write(fd, bytes.data() + at, bytes.size() - at);
        if (w > 0) at += (size_t)w;
        else ok = w < 0 && errno == EINTR;
    }
    ok = !close(fd) && ok;
    if (ok && !rename(tmp.c_str(), path.c_str())) return true;
    const int e = errno;
    unlink(tmp.c_str());
    return fail(err, strerror(e));
}

} // namespace plat::plist
