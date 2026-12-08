// Maps search, completions and geocoding for the stand-in (maps.h): the ".arpc" POSTs of GeoServices'
// PBRequester (ProtocolBuffer-130), answered from Photon (photon.komoot.io, OpenStreetMap data, keyless).
//
// PBRequester framing (big-endian), from -[PBRequester readResponsePreamble:] / tryReadResponseData:...:
//   request:  u16 version (1), then u16-length strings locale, app id, OS build; then per request
//             u32 type code, u32 length, protobuf
//   response: u16 version (1); then per request u32 type code (must equal the request's, else PBRequester
//             cancels with 6001), u32 length, protobuf
// Any non-200 HTTP status makes Maps say it "cannot connect to the internet", so every .arpc gets a 200 reply;
// a failed lookup is a successful search with no results.
//
// GEOPlaceSearchRequest (type 43; search and completions alike): 5 query, 6 mapRegion (viewport), 9 max results.
// GEOPlaceSearchResponse: 1 status (0 = success), 2 placeResult*, 3 mapRegion (what Maps zooms to)
// GEOPlaceResult: 1 place, 2 confidence (double)
// GEOPlace: 1 uID (int64), 4 name, 5 mapRegion, 6 address, 9 center
// GEOAddress: 11 formattedAddressLine*, 15 structuredAddress
// GEOStructuredAddress: 1 country, 2 countryCode, 3 administrativeArea, 6 locality, 7 postCode, 8 subLocality,
//   10 thoroughfare, 11 subThoroughfare
// GEOMapRegion: 5 southLat, 6 westLng, 7 northLat, 8 eastLng (doubles)   GEOLatLng: 1 lat, 2 lng
// (Tags from -writeTo: in the 10B329 GeoServices.)
#include "net/maps.h"
#import <Foundation/Foundation.h>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <mutex>
#include <string>
#include <vector>

namespace net::maps {
namespace {

// --- protobuf ---
void varint(std::string& o, uint64_t v) {
    while (v >= 0x80) { o += (char)(v | 0x80); v >>= 7; }
    o += (char)v;
}
void f_varint(std::string& o, int f, uint64_t v) { varint(o, (uint64_t)f << 3); varint(o, v); }
void f_bytes(std::string& o, int f, const std::string& v) { varint(o, ((uint64_t)f << 3) | 2); varint(o, v.size()); o += v; }
void f_double(std::string& o, int f, double d) {
    varint(o, ((uint64_t)f << 3) | 1);
    uint64_t u; memcpy(&u, &d, 8);
    for (int i = 0; i < 8; i++) o += (char)(u >> (8 * i));
}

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
    while (i < m.size()) {
        uint64_t key;
        if (!rv(key)) return false;
        Field f;
        f.tag = (int)(key >> 3); f.wire = (int)(key & 7);
        switch (f.wire) {
            case 0: if (!rv(f.v)) return false; break;
            case 1: if (i + 8 > m.size()) return false; memcpy(&f.v, m.data() + i, 8); i += 8; break;
            case 5: if (i + 4 > m.size()) return false; { uint32_t w; memcpy(&w, m.data() + i, 4); f.v = w; } i += 4; break;
            case 2: { uint64_t n; if (!rv(n) || i + n > m.size()) return false; f.bytes = m.substr(i, n); i += n; break; }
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
    f_double(o, 5, r.s); f_double(o, 6, r.w); f_double(o, 7, r.n); f_double(o, 8, r.e);
    return o;
}

// --- Photon ---
NSURLSession* session() {
    static NSURLSession* s = [] {
        NSURLSessionConfiguration* c = [NSURLSessionConfiguration ephemeralSessionConfiguration];
        c.timeoutIntervalForRequest = 10;
        c.HTTPAdditionalHeaders = @{@"User-Agent": @"Purplish-Maps/1.0 (iOS 6 Maps stand-in)"};
        return [NSURLSession sessionWithConfiguration:c];
    }();
    return s;
}

NSDictionary* get_json(NSString* url) {
    __block NSDictionary* out = nil;
    dispatch_semaphore_t sem = dispatch_semaphore_create(0);
    [[session() dataTaskWithURL:[NSURL URLWithString:url] completionHandler:^(NSData* d, NSURLResponse* resp, NSError* e) {
        NSInteger code = [resp isKindOfClass:NSHTTPURLResponse.class] ? [(NSHTTPURLResponse*)resp statusCode] : 0;
        if (!e && code == 200 && d) {
            id j = [NSJSONSerialization JSONObjectWithData:d options:0 error:nil];
            if ([j isKindOfClass:NSDictionary.class]) out = j;
        } else {
            fprintf(stderr, "[maps] places %s failed: %s\n", url.UTF8String,
                    e ? e.localizedDescription.UTF8String : [NSString stringWithFormat:@"HTTP %ld", (long)code].UTF8String);
        }
        dispatch_semaphore_signal(sem);
    }] resume];
    dispatch_semaphore_wait(sem, dispatch_time(DISPATCH_TIME_NOW, 12 * NSEC_PER_SEC));
    return out;
}

NSString* str(NSDictionary* p, NSString* k) {
    id v = p[k];
    return [v isKindOfClass:NSString.class] && [v length] ? v : nil;
}

uint64_t fnv(const std::string& s) {
    uint64_t h = 1469598103934665603ull;
    for (unsigned char c : s) { h ^= c; h *= 1099511628211ull; }
    return h & 0x7fffffffffffffffull;
}

// One Photon feature as a GEOPlaceResult; extends `all` by its region.
std::string place_result(NSDictionary* feat, Region& all, double* plat, double* plng) {
    NSDictionary* p = [feat[@"properties"] isKindOfClass:NSDictionary.class] ? feat[@"properties"] : @{};
    NSArray* c = [feat[@"geometry"] isKindOfClass:NSDictionary.class] ? feat[@"geometry"][@"coordinates"] : nil;
    if (![c isKindOfClass:NSArray.class] || c.count < 2) return "";
    double lng = [c[0] doubleValue], lat = [c[1] doubleValue];
    *plat = lat; *plng = lng;
    NSString* name = str(p, @"name");
    NSString* street = str(p, @"street"), *num = str(p, @"housenumber");
    NSString* city = str(p, @"city") ?: str(p, @"town") ?: str(p, @"village") ?: str(p, @"locality");
    NSString* district = str(p, @"district") ?: str(p, @"locality");
    NSString* state = str(p, @"state"), *country = str(p, @"country"), *cc = str(p, @"countrycode");
    NSString* post = str(p, @"postcode");
    NSString* road = street ? (num ? [NSString stringWithFormat:@"%@ %@", num, street] : street) : nil;
    if (!name) name = road ?: city ?: state ?: country;
    if (!name) return "";

    // Region: Photon's extent [minLon, maxLat, maxLon, minLat] when it has one, else a span by kind.
    Region r;
    NSArray* ext = p[@"extent"];
    if ([ext isKindOfClass:NSArray.class] && ext.count == 4) {
        r.w = [ext[0] doubleValue]; r.n = [ext[1] doubleValue]; r.e = [ext[2] doubleValue]; r.s = [ext[3] doubleValue];
    } else {
        NSString* t = str(p, @"type") ?: @"";
        double d = [t isEqual:@"country"] ? 4 : [t isEqual:@"state"] ? 1.5 : [t isEqual:@"city"] ? 0.08 :
                   [t isEqual:@"district"] || [t isEqual:@"locality"] ? 0.02 : 0.004;
        r.s = lat - d; r.n = lat + d; r.w = lng - d; r.e = lng + d;
    }
    if (!all.ok) { all = r; all.ok = true; }
    else { all.s = fmin(all.s, r.s); all.n = fmax(all.n, r.n); all.w = fmin(all.w, r.w); all.e = fmax(all.e, r.e); }

    std::string sa, addr, place, ll, res;
    auto put = [&](int tag, NSString* v) { if (v) f_bytes(sa, tag, v.UTF8String); };
    put(1, country); put(2, cc.uppercaseString); put(3, state); put(6, city); put(7, post);
    if (district && ![district isEqual:city]) put(8, district);
    put(10, street); put(11, num);
    // Maps titles a completion row with the first address line and puts the next ones under it, so the
    // lines start with the place itself (as Apple's did for a town: "London", "England", "United Kingdom").
    NSMutableArray* lines = [NSMutableArray arrayWithObject:name];
    NSString* town = post && city ? [NSString stringWithFormat:@"%@ %@", post, city] : city ?: district;
    for (NSString* l in @[road ?: @"", town ?: @"", state ?: @"", country ?: @""])
        if (l.length && ![lines containsObject:l]) [lines addObject:l];
    for (NSString* l in lines) f_bytes(addr, 11, l.UTF8String);
    f_bytes(addr, 15, sa);
    f_double(ll, 1, lat); f_double(ll, 2, lng);
    NSString* osm = [NSString stringWithFormat:@"%@%@", p[@"osm_type"] ?: @"", p[@"osm_id"] ?: @""];
    f_varint(place, 1, fnv(osm.length > 0 ? osm.UTF8String : (std::string(name.UTF8String) + std::to_string(lat))));
    f_bytes(place, 4, name.UTF8String);
    f_bytes(place, 5, region_msg(r));
    f_bytes(place, 6, addr);
    f_bytes(place, 9, ll);
    f_bytes(res, 1, place);
    f_double(res, 2, 1.0);
    return res;
}

// Recent answers (completions repeat a lot while typing; Photon is fair-use).
std::mutex g_cache_mu;
std::map<std::string, std::pair<time_t, std::string>> g_cache;

std::string search(const std::string& req, const std::string& locale, bool completion, bool* had_query) {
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
    *had_query = !q.empty();
    std::string resp;
    f_varint(resp, 1, 0);   // status: success
    NSString* qs = [@(q.c_str()) stringByTrimmingCharactersInSet:NSCharacterSet.whitespaceAndNewlineCharacterSet];
    NSMutableString* u;
    if (qs.length == 0 && std::isfinite(rlat) && std::isfinite(rlng)) {
        u = [NSMutableString stringWithFormat:@"https://photon.komoot.io/reverse?lat=%.6f&lon=%.6f&limit=1", rlat, rlng];
        completion = true;   // one answer, as is
    } else {
        if (qs.length < 2) return resp;
        // Everything but letters and digits percent-encoded (URLQueryAllowedCharacterSet keeps & and + as they are).
        NSString* enc = [qs stringByAddingPercentEncodingWithAllowedCharacters:NSCharacterSet.alphanumericCharacterSet];
        u = [NSMutableString stringWithFormat:@"https://photon.komoot.io/api/?q=%@&limit=%ld", enc, limit];
        // The viewport centre only biases the ranking: a place far from the current view must still be found.
        if (view.ok) [u appendFormat:@"&lat=%.3f&lon=%.3f", (view.s + view.n) / 2, (view.w + view.e) / 2];
    }
    std::string lang = locale.substr(0, 2);   // the request's locale (en_US): Photon names places in en, de or fr
    if (lang == "en" || lang == "de" || lang == "fr") [u appendFormat:@"&lang=%s", lang.c_str()];
    std::string key = std::string(completion ? "c " : "s ") + u.UTF8String;
    {
        std::lock_guard<std::mutex> l(g_cache_mu);
        auto it = g_cache.find(key);
        if (it != g_cache.end() && time(nullptr) - it->second.first < 600) return it->second.second;
    }
    NSDictionary* j = get_json(u);
    if (!j) return resp;   // network trouble: no results, never an error page
    NSArray* feats = [j[@"features"] isKindOfClass:NSArray.class] ? j[@"features"] : @[];
    // Completions list every match. A search shows its results as pins and zooms to all of them, so it keeps
    // only those near the best match (one London, not every London in the world).
    Region all;
    std::string results;
    double lat0 = NAN, lng0 = NAN;
    for (NSDictionary* f in feats)
        if ([f isKindOfClass:NSDictionary.class]) {
            Region mine = all;
            double lat = 0, lng = 0;
            std::string r = place_result(f, mine, &lat, &lng);
            if (r.empty()) continue;
            if (!completion) {
                if (std::isnan(lat0)) { lat0 = lat; lng0 = lng; }
                double dy = (lat - lat0) * 111.0, dx = (lng - lng0) * 111.0 * cos(lat0 * M_PI / 180);
                if (dx * dx + dy * dy > 50.0 * 50.0) continue;
            }
            all = mine;
            f_bytes(results, 2, r);
        }
    resp += results;
    if (all.ok) f_bytes(resp, 3, region_msg(all));
    std::lock_guard<std::mutex> l(g_cache_mu);
    if (g_cache.size() > 500) g_cache.clear();
    g_cache[key] = {time(nullptr), resp};
    return resp;
}

uint32_t be32(const std::string& b, size_t i) {
    return (uint32_t)(uint8_t)b[i] << 24 | (uint32_t)(uint8_t)b[i + 1] << 16 | (uint32_t)(uint8_t)b[i + 2] << 8 | (uint8_t)b[i + 3];
}
void put32(std::string& o, uint32_t v) { for (int s = 24; s >= 0; s -= 8) o += (char)(v >> s); }

}  // namespace

Reply arpc(const std::string& path, const std::string& body) {
    Reply r;
    r.status = 200;
    r.type = "application/x-protobuf";
    r.body = std::string("\0\1", 2);
    // Preamble: version, then three strings.
    size_t i = 2;
    std::string locale;
    for (int k = 0; k < 3 && i + 2 <= body.size(); k++) {
        size_t n = (uint8_t)body[i] << 8 | (uint8_t)body[i + 1];
        if (k == 0 && i + 2 + n <= body.size()) locale = body.substr(i + 2, n);
        i += 2 + n;
    }
    while (i + 8 <= body.size()) {
        uint32_t type = be32(body, i), len = be32(body, i + 4);
        i += 8;
        if (i + len > body.size()) break;
        std::string req = body.substr(i, len), out;
        i += len;
        bool had_query = false;
        if (type == 43) out = search(req, locale, path.find("auto_complete") != std::string::npos, &had_query);
        else fprintf(stderr, "[maps] %s: request type %u not handled (%u bytes)\n", path.c_str(), type, len);
        put32(r.body, type);
        put32(r.body, (uint32_t)out.size());
        r.body += out;
    }
    return r;
}

}  // namespace net::maps
