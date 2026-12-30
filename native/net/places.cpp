// Maps search, completions and geocoding for the stand-in (maps.h), off Apple hosts: the portable form of
// places.mm, which documents the PBRequester framing and the protobuf field numbers. Data: Photon
// (photon.komoot.io, OpenStreetMap, keyless).
#include "net/maps.h"
#include "net/net_util.h"
#include <cmath>
#include <cstdio>
#include <cstring>
#include <map>
#include <mutex>
#include <string>
#include <vector>

namespace net::maps {
namespace {

using util::Json;
using util::field;
using util::item;
using util::num;

struct Field { int tag = 0, wire = 0; uint64_t v = 0; std::string bytes; };
// Top-level fields of one message; false when it does not parse.
bool fields(const std::string& m, std::vector<Field>& out) {
    size_t i = 0;
    auto rv = [&](uint64_t& v) {
        v = 0;
        for (int s = 0; s < 64; s += 7) {
            if (i >= m.size()) return false;
            uint8_t b = (uint8_t)m[i++];
            v |= (uint64_t)(b & 0x7f) << s;
            if (!(b & 0x80)) return true;
        }
        return false;
    };
    while (i < m.size() && out.size() < 4096) {
        uint64_t key;
        if (!rv(key)) return false;
        Field f;
        f.tag = (int)(key >> 3); f.wire = (int)(key & 7);
        switch (f.wire) {
            case 0: if (!rv(f.v)) return false; break;
            case 1: if (m.size() - i < 8) return false; memcpy(&f.v, m.data() + i, 8); i += 8; break;
            case 5: if (m.size() - i < 4) return false; { uint32_t w; memcpy(&w, m.data() + i, 4); f.v = w; } i += 4; break;
            case 2: { uint64_t n; if (!rv(n) || n > m.size() - i) return false; f.bytes = m.substr(i, n); i += n; break; }
            default: return false;
        }
        out.push_back(std::move(f));
    }
    return true;
}
double as_double(const Field& f) { double d; memcpy(&d, &f.v, 8); return d; }

struct Region { double s = 0, w = 0, n = 0, e = 0; bool ok = false; };
Region region(const std::string& m) {
    std::vector<Field> fs;
    Region r;
    if (!fields(m, fs)) return r;
    int got = 0;
    for (auto& f : fs) {
        if (f.wire != 1) continue;
        double d = as_double(f);
        if (f.tag == 5) { r.s = d; got |= 1; } else if (f.tag == 6) { r.w = d; got |= 2; }
        else if (f.tag == 7) { r.n = d; got |= 4; } else if (f.tag == 8) { r.e = d; got |= 8; }
    }
    r.ok = got == 15 && std::isfinite(r.s) && std::isfinite(r.n) && std::isfinite(r.w) && std::isfinite(r.e);
    return r;
}
std::string region_msg(const Region& r) {
    std::string o;
    util::pb_double(o, 5, r.s); util::pb_double(o, 6, r.w); util::pb_double(o, 7, r.n); util::pb_double(o, 8, r.e);
    return o;
}

// The query without surrounding white space, and its length in UTF-16 units, as NSString counts it
// (one kanji is too short to search). Not valid UTF-8: empty.
std::string trimmed_query(const std::string& s, size_t& units) {
    std::vector<std::pair<size_t, uint32_t>> cps;   // byte offset, code point
    units = 0;
    for (size_t i = 0; i < s.size();) {
        uint8_t b = (uint8_t)s[i];
        int n = b < 0x80 ? 1 : b >= 0xc2 && b < 0xe0 ? 2 : (b & 0xf0) == 0xe0 ? 3 : b >= 0xf0 && b < 0xf5 ? 4 : 0;
        if (!n || (size_t)n > s.size() - i) return "";
        uint32_t c = n == 1 ? b : b & (0x3f >> (n - 1));
        for (int k = 1; k < n; k++) {
            if (((uint8_t)s[i + k] & 0xc0) != 0x80) return "";
            c = c << 6 | ((uint8_t)s[i + k] & 0x3f);
        }
        if ((n == 3 && (c < 0x800 || (c >= 0xd800 && c < 0xe000))) || (n == 4 && (c < 0x10000 || c > 0x10ffff))) return "";
        cps.push_back({i, c});
        i += n;
    }
    auto space = [](uint32_t c) {   // whitespaceAndNewlineCharacterSet
        return (c >= 9 && c <= 13) || c == 0x20 || c == 0x85 || c == 0xa0 || c == 0x1680 || (c >= 0x2000 && c <= 0x200b) ||
               c == 0x2028 || c == 0x2029 || c == 0x202f || c == 0x205f || c == 0x3000;
    };
    size_t a = 0, b = cps.size();
    while (a < b && space(cps[a].second)) a++;
    while (b > a && space(cps[b - 1].second)) b--;
    for (size_t k = a; k < b; k++) units += cps[k].second >= 0x10000 ? 2 : 1;
    if (a == b) return "";
    size_t from = cps[a].first, to = b < cps.size() ? cps[b].first : s.size();
    return s.substr(from, to - from);
}

// --- Photon ---
Json get_json(const std::string& url) {
    util::Got g = util::get(url, "Purplish-Maps/1.0 (iOS 6 Maps stand-in)", 10, 12);
    if (g.status != 200) {
        fprintf(stderr, "[maps] places %s failed: %s\n", url.c_str(), g.error.c_str());
        return {};
    }
    Json j = util::parse(g.body);
    return j.is_object() ? j : Json();
}

std::string str(const Json& p, const char* key) {   // "" unless a string
    const Json& v = field(p, key);
    return v.is_string() ? util::str(v) : "";
}
std::string first_of(std::initializer_list<std::string> l) {
    for (auto& s : l)
        if (!s.empty()) return s;
    return "";
}

uint64_t fnv(const std::string& s) {
    uint64_t h = 1469598103934665603ull;
    for (unsigned char c : s) { h ^= c; h *= 1099511628211ull; }
    return h & 0x7fffffffffffffffull;
}

// One Photon feature as a GEOPlaceResult; extends `all` by its region.
std::string place_result(const Json& feat, Region& all, double* plat, double* plng) {
    const Json& p = field(feat, "properties");
    const Json& c = field(field(feat, "geometry"), "coordinates");
    auto coordinate = [](const Json& v) { return util::is_num(v) || v.is_string(); };
    if (util::count(c) < 2 || !coordinate(item(c, 0)) || !coordinate(item(c, 1))) return "";
    double lng = num(item(c, 0)), lat = num(item(c, 1));
    *plat = lat; *plng = lng;
    std::string name = str(p, "name");
    std::string street = str(p, "street"), number = str(p, "housenumber");
    std::string city = first_of({str(p, "city"), str(p, "town"), str(p, "village"), str(p, "locality")});
    std::string district = first_of({str(p, "district"), str(p, "locality")});
    std::string state = str(p, "state"), country = str(p, "country"), cc = str(p, "countrycode");
    std::string post = str(p, "postcode");
    std::string road = street.empty() ? "" : number.empty() ? street : number + " " + street;
    if (name.empty()) name = first_of({road, city, state, country});
    if (name.empty()) return "";

    // Region: Photon's extent [minLon, maxLat, maxLon, minLat] when it has one, else a span by kind.
    Region r;
    const Json& ext = field(p, "extent");
    if (util::count(ext) == 4) {
        r.w = num(item(ext, 0)); r.n = num(item(ext, 1)); r.e = num(item(ext, 2)); r.s = num(item(ext, 3));
    } else {
        std::string t = str(p, "type");
        double d = t == "country" ? 4 : t == "state" ? 1.5 : t == "city" ? 0.08 : t == "district" || t == "locality" ? 0.02 : 0.004;
        r.s = lat - d; r.n = lat + d; r.w = lng - d; r.e = lng + d;
    }
    if (!all.ok) { all = r; all.ok = true; }
    else { all.s = fmin(all.s, r.s); all.n = fmax(all.n, r.n); all.w = fmin(all.w, r.w); all.e = fmax(all.e, r.e); }

    std::string sa, addr, place, ll, res;
    auto put = [&](int tag, const std::string& v) { if (!v.empty()) util::pb_bytes(sa, tag, v); };
    for (char& ch : cc) if (ch >= 'a' && ch <= 'z') ch = (char)(ch - 'a' + 'A');
    put(1, country); put(2, cc); put(3, state); put(6, city); put(7, post);
    if (district != city) put(8, district);
    put(10, street); put(11, number);
    // Maps titles a completion row with the first address line and puts the next ones under it, so the
    // lines start with the place itself (as Apple's did for a town: "London", "England", "United Kingdom").
    std::vector<std::string> lines = {name};
    std::string town = !post.empty() && !city.empty() ? post + " " + city : first_of({city, district});
    for (const std::string& l : {road, town, state, country}) {
        bool seen = false;
        for (auto& had : lines) seen = seen || had == l;
        if (!l.empty() && !seen) lines.push_back(l);
    }
    for (auto& l : lines) util::pb_bytes(addr, 11, l);
    util::pb_bytes(addr, 15, sa);
    util::pb_double(ll, 1, lat); util::pb_double(ll, 2, lng);
    std::string osm = util::str(field(p, "osm_type")) + util::str(field(p, "osm_id"));
    util::pb_varint(place, 1, fnv(!osm.empty() ? osm : name + std::to_string(lat)));
    util::pb_bytes(place, 4, name);
    util::pb_bytes(place, 5, region_msg(r));
    util::pb_bytes(place, 6, addr);
    util::pb_bytes(place, 9, ll);
    util::pb_bytes(res, 1, place);
    util::pb_double(res, 2, 1.0);
    return res;
}

// Recent answers (completions repeat a lot while typing; Photon is fair-use).
std::mutex g_cache_mu;
std::map<std::string, std::pair<time_t, std::string>> g_cache;
const bool g_registered = (util::on_reset([] {
    std::lock_guard<std::mutex> l(g_cache_mu);
    g_cache.clear();
}), true);

std::string search(const std::string& req, const std::string& locale, bool completion) {
    std::vector<Field> fs;
    std::string q;
    Region view;
    long limit = 10;
    double rlat = NAN, rlng = NAN;
    if (fields(req, fs))
        for (auto& f : fs) {
            if (f.tag == 5 && f.wire == 2) q = f.bytes;
            else if (f.tag == 6 && f.wire == 2) view = region(f.bytes);
            else if (f.tag == 9 && f.wire == 0 && f.v > 0 && f.v <= 50) limit = (long)f.v;
            else if (f.tag == 4 && f.wire == 2) {   // GEOLocation (reverse geocoding: a dropped pin, the user's place)
                std::vector<Field> loc, ll;
                if (fields(f.bytes, loc))
                    for (auto& l : loc)
                        if (l.tag == 1 && l.wire == 2 && fields(l.bytes, ll))
                            for (auto& c : ll) {
                                if (c.tag == 1 && c.wire == 1) rlat = as_double(c);
                                if (c.tag == 2 && c.wire == 1) rlng = as_double(c);
                            }
            }
        }
    std::string resp;
    util::pb_varint(resp, 1, 0);   // status: success
    q.resize(strlen(q.c_str()));
    size_t units = 0;
    std::string qs = trimmed_query(q, units);
    std::string u;
    char b[256];
    if (units == 0 && std::isfinite(rlat) && std::isfinite(rlng)) {
        snprintf(b, sizeof b, "https://photon.komoot.io/reverse?lat=%.6f&lon=%.6f&limit=1", rlat, rlng);
        u = b;
        completion = true;   // one answer, as is
    } else {
        if (units < 2) return resp;
        // Everything but letters and digits percent-encoded (& and + would change the query).
        u = "https://photon.komoot.io/api/?q=" + util::percent(qs) + "&limit=" + std::to_string(limit);
        // The viewport centre only biases the ranking: a place far from the current view must still be found.
        if (view.ok) {
            snprintf(b, sizeof b, "&lat=%.3f&lon=%.3f", (view.s + view.n) / 2, (view.w + view.e) / 2);
            u += b;
        }
    }
    std::string lang = locale.substr(0, 2);   // the request's locale (en_US): Photon names places in en, de or fr
    if (lang == "en" || lang == "de" || lang == "fr") u += "&lang=" + lang;
    std::string key = std::string(completion ? "c " : "s ") + u;
    {
        std::lock_guard<std::mutex> l(g_cache_mu);
        auto it = g_cache.find(key);
        if (it != g_cache.end() && util::now() - it->second.first < 600) return it->second.second;
    }
    Json j = get_json(u);
    if (j.is_null()) return resp;   // network trouble: no results, never an error page
    const Json& feats = field(j, "features");
    // Completions list every match. A search shows its results as pins and zooms to all of them, so it keeps
    // only those near the best match (one London, not every London in the world).
    Region all;
    std::string results;
    double lat0 = NAN, lng0 = NAN;
    for (size_t k = 0; k < util::count(feats) && k < 100; k++) {
        Region mine = all;
        double lat = 0, lng = 0;
        std::string r = place_result(item(feats, k), mine, &lat, &lng);
        if (r.empty()) continue;
        if (!completion) {
            if (std::isnan(lat0)) { lat0 = lat; lng0 = lng; }
            double dy = (lat - lat0) * 111.0, dx = (lng - lng0) * 111.0 * cos(lat0 * M_PI / 180);
            if (dx * dx + dy * dy > 50.0 * 50.0) continue;
        }
        all = mine;
        util::pb_bytes(results, 2, r);
    }
    resp += results;
    if (all.ok) util::pb_bytes(resp, 3, region_msg(all));
    std::lock_guard<std::mutex> l(g_cache_mu);
    if (g_cache.size() > 500) g_cache.clear();
    g_cache[key] = {util::now(), resp};
    return resp;
}

uint32_t be32(const std::string& b, size_t i) {
    return (uint32_t)(uint8_t)b[i] << 24 | (uint32_t)(uint8_t)b[i + 1] << 16 | (uint32_t)(uint8_t)b[i + 2] << 8 | (uint8_t)b[i + 3];
}
void put32(std::string& o, uint32_t v) { for (int s = 24; s >= 0; s -= 8) o += (char)(v >> s); }

}  // namespace

Reply arpc(const std::string& path, const std::string& body) {
    util::CLocale c_locale;
    Reply r;
    r.status = 200;
    r.type = "application/x-protobuf";
    r.body = std::string("\0\1", 2);
    // Preamble: version, then three strings.
    size_t i = 2;
    std::string locale;
    for (int k = 0; k < 3 && i + 2 <= body.size(); k++) {
        size_t n = (size_t)(uint8_t)body[i] << 8 | (uint8_t)body[i + 1];
        if (k == 0 && i + 2 + n <= body.size()) locale = body.substr(i + 2, n);
        i += 2 + n;
    }
    for (int requests = 0; i + 8 <= body.size() && requests < 16; requests++) {   // Maps sends one
        uint32_t type = be32(body, i), len = be32(body, i + 4);
        i += 8;
        if (i + len > body.size()) break;
        std::string req = body.substr(i, len), out;
        i += len;
        if (type == 43) out = search(req, locale, path.find("auto_complete") != std::string::npos);
        else fprintf(stderr, "[maps] %s: request type %u not handled (%u bytes)\n", path.c_str(), type, len);
        put32(r.body, type);
        put32(r.body, (uint32_t)out.size());
        r.body += out;
    }
    return r;
}

}  // namespace net::maps
