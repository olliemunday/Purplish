// Stand-in for the iOS 6 Maps manifest and tiles (see maps.h). Apple hosts only (NSURLSession).
//
// GEOResources (field numbers from -writeTo: in the 10B329 GeoServices):
//   1 tileGroup (msg)  2 tileSet (msg)  3 styleSheet  4 texture  5 font  6 icon (strings)
//   8 regionalResource (msg)  9 xml  10 attributionBadge (strings)  11 attribution (msg)
//   30 authToken  31 resourcesURL (strings)
// GEOTileGroup: 1 identifier  2 tileSet (msg: 1 = struct+4, 2 = struct+0: a tile set index and that
//   set's version identifier; every set here uses its index as its version, so the order does not matter)
//   3.. styleSheet/texture/font/icon/regionalResource/xml indexes, 9 attributionBadgeIndex, 10 attributionIndex
// GEOTileSet: 1 baseURL  2 multiTileURL  3 style  5 validVersion (msg)  6 scale  7 size
//   9 localizationURL  10 supportedLanguage  11 multiTileURLUsesStatusCodes
// GEOTileSetVersion: 1 identifier  2 availableTiles (msg)  3 timeToLiveSeconds  4 genericTile
//   5 supportedLanguagesVersion
// GEOTileSetRegion: 1 minX  2 minY  3 maxX  4 maxY  5 minZ  6 maxZ
// GEOTileSetStyle: 0 RASTER_STANDARD  1 VECTOR_STANDARD  5 RASTER_STANDARD_BACKGROUND  6 RASTER_HYBRID
//   7 RASTER_SATELLITE ... (GEOTileSetStyleAsString). VectorKit's standard map type puts its raster model
//   on map layer 0x10 (VKStandardRasterTileSource, style 0), satellite on 0x20 (style 7), hybrid on
//   0x40 (style 7 under a style 6 overlay).
// Tiles are requested as baseURL + "style=%d&size=%d&scale=%d&v=%d&z=%d&x=%d&y=%d" (GEOVoltaire tile
// loader). The scale/size enums are not named in the binary, so every style is listed for scale and
// size 0..2.
#include "net/maps.h"
#import <Foundation/Foundation.h>
#import <CoreGraphics/CoreGraphics.h>
#import <ImageIO/ImageIO.h>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <atomic>
#include <map>
#include <mutex>
#include <set>
#include <ctime>

namespace net::maps {
namespace {

bool log_on() {
    static const bool on = getenv("PURPLISH_WEATHER_LOG") || getenv("IOSUSER_WEATHER_LOG") ||
                           getenv("PURPLISH_NET_LOG") || getenv("IOSUSER_NET_LOG");
    return on;
}

// --- protobuf writer ---
void varint(std::string& o, uint64_t v) {
    while (v >= 0x80) { o += (char)(v | 0x80); v >>= 7; }
    o += (char)v;
}
void field_varint(std::string& o, int f, uint64_t v) { varint(o, (uint64_t)f << 3); varint(o, v); }
void field_bytes(std::string& o, int f, const std::string& v) { varint(o, ((uint64_t)f << 3) | 2); varint(o, v.size()); o += v; }

constexpr int kStyles[] = {0, 6, 7};   // RASTER_STANDARD, RASTER_HYBRID, RASTER_SATELLITE
// Added to every tile set's version (the v= of each tile URL). geod keeps tiles on disk per version, so a
// change here drops tiles cached by an older stand-in (before 12-07 deep-zoom tiles were Esri's "Map data not
// yet available" placeholder, kept for a day).
constexpr int kVersionBase = 100;

std::string manifest() {
    std::string res, group;
    field_varint(group, 1, 1);   // identifier
    // Index 0 is a placeholder (no style VectorKit asks for) so real sets have nonzero versions.
    std::string base = "http://gspa21.ls.apple.com/tile?";
    int idx = 0;
    auto add_set = [&](int style, int scale, int size, bool in_group) {
        std::string region, ver, set, ts;
        field_varint(region, 1, 0); field_varint(region, 2, 0);
        field_varint(region, 3, (1u << 20) - 1); field_varint(region, 4, (1u << 20) - 1);
        field_varint(region, 5, 0); field_varint(region, 6, 20);
        field_varint(ver, 1, (uint64_t)(idx + kVersionBase));
        field_bytes(ver, 2, region);
        field_varint(ver, 3, 86400);
        field_bytes(set, 1, base);
        field_varint(set, 3, (uint64_t)style);
        field_bytes(set, 5, ver);
        field_varint(set, 6, (uint64_t)scale);
        field_varint(set, 7, (uint64_t)size);
        field_bytes(res, 2, set);
        if (in_group) {
            field_varint(ts, 1, (uint64_t)idx);
            field_varint(ts, 2, (uint64_t)(idx + kVersionBase));
            field_bytes(group, 2, ts);
        }
        idx++;
    };
    add_set(26, 0, 0, false);
    for (int style : kStyles)
        for (int scale = 0; scale < 3; scale++)
            for (int size = 0; size < 3; size++) add_set(style, scale, size, true);
    std::string out;
    field_bytes(out, 1, group);
    return out + res;
}

// --- tiles ---
const char* tmpl(int style) {
    const char* e = nullptr;
    const char* d = nullptr;
    switch (style) {
        case 0: e = getenv("PURPLISH_MAPS_STANDARD_URL"); d = "https://server.arcgisonline.com/ArcGIS/rest/services/World_Street_Map/MapServer/tile/{z}/{y}/{x}"; break;
        case 6: e = getenv("PURPLISH_MAPS_HYBRID_URL"); d = "https://server.arcgisonline.com/ArcGIS/rest/services/Reference/World_Boundaries_and_Places/MapServer/tile/{z}/{y}/{x}"; break;
        case 7: e = getenv("PURPLISH_MAPS_SATELLITE_URL"); d = "https://server.arcgisonline.com/ArcGIS/rest/services/World_Imagery/MapServer/tile/{z}/{y}/{x}"; break;
        default: return nullptr;
    }
    return e ? e : d;
}

NSURLSession* session() {
    static NSURLSession* s = [] {
        NSURLSessionConfiguration* c = [NSURLSessionConfiguration defaultSessionConfiguration];
        c.timeoutIntervalForRequest = 15;
        c.HTTPAdditionalHeaders = @{@"User-Agent": @"Purplish-Maps/1.0"};
        NSString* dir = [NSSearchPathForDirectoriesInDomains(NSCachesDirectory, NSUserDomainMask, YES).firstObject
                            stringByAppendingPathComponent:@"Purplish-Maps"];
        c.URLCache = [[NSURLCache alloc] initWithMemoryCapacity:16 << 20 diskCapacity:256 << 20 diskPath:dir];
        c.requestCachePolicy = NSURLRequestReturnCacheDataElseLoad;
        return [NSURLSession sessionWithConfiguration:c];
    }();
    return s;
}

// One GET. status: 200 with the body, 404 when the server has no tile there (Esri, with blankTile=false,
// answers 404 instead of its "Map data not yet available" placeholder), 503 on a network error or other
// status (one retry first).
Reply fetch(NSString* url) {
    for (int attempt = 0;; attempt++) {
        __block Reply r;
        __block NSInteger code = 0;
        __block NSError* err = nil;
        dispatch_semaphore_t sem = dispatch_semaphore_create(0);
        [[session() dataTaskWithURL:[NSURL URLWithString:url] completionHandler:^(NSData* d, NSURLResponse* resp, NSError* e) {
            code = [resp isKindOfClass:NSHTTPURLResponse.class] ? [(NSHTTPURLResponse*)resp statusCode] : 0;
            err = e;
            if (!e && code == 200 && d.length) {
                r.status = 200;
                r.type = resp.MIMEType.length ? resp.MIMEType.UTF8String : "image/png";
                r.body.assign((const char*)d.bytes, d.length);
            }
            dispatch_semaphore_signal(sem);
        }] resume];
        if (dispatch_semaphore_wait(sem, dispatch_time(DISPATCH_TIME_NOW, 20 * NSEC_PER_SEC)) != 0) code = -1;
        if (r.status == 200) return r;
        if (code == 404) { r.status = 404; return r; }
        if (attempt == 0) continue;
        fprintf(stderr, "[maps] fetch %s failed: %s\n", url.UTF8String,
                err ? err.localizedDescription.UTF8String : code < 0 ? "timeout" : [NSString stringWithFormat:@"HTTP %ld", (long)code].UTF8String);
        r.status = 503;
        return r;
    }
}

long qnum(const std::string& qs, const char* key, long dflt = -1) {
    std::string k = std::string(key) + "=";
    for (size_t i = 0; i < qs.size();) {
        size_t e = qs.find('&', i);
        if (e == std::string::npos) e = qs.size();
        if (qs.compare(i, k.size(), k) == 0) return atol(qs.c_str() + i + k.size());
        i = e + 1;
    }
    return dflt;
}

std::string url(const char* t, long z, long x, long y) {
    std::string u = t;
    auto sub = [&](const char* k, long v) {
        for (size_t p; (p = u.find(k)) != std::string::npos;) u.replace(p, strlen(k), std::to_string(v));
    };
    sub("{z}", z); sub("{x}", x); sub("{y}", y);
    // ArcGIS tile endpoints answer a missing tile with a placeholder image unless told not to.
    if (u.find("/MapServer/tile/") != std::string::npos && u.find("blankTile") == std::string::npos)
        u += u.find('?') == std::string::npos ? "?blankTile=false" : "&blankTile=false";
    return u;
}

CGImageRef decode(const std::string& b) {
    CFDataRef d = CFDataCreate(nullptr, (const UInt8*)b.data(), (CFIndex)b.size());
    CGImageSourceRef src = CGImageSourceCreateWithData(d, nullptr);
    CGImageRef img = src ? CGImageSourceCreateImageAtIndex(src, 0, nullptr) : nullptr;
    if (src) CFRelease(src);
    CFRelease(d);
    return img;
}

constexpr int kTile = 256;          // Esri tile size; geod scales what it gets
constexpr int kMaxOverzoom = 8;     // levels to climb for a parent tile where the source has none

// One layer of tile z/x/y as an image: the tile itself, or, where the source has none at that zoom (deep
// zoom in sparse areas), the matching part of the nearest ancestor scaled up. status as fetch().
struct Layer { int status = 404; CGImageRef img = nullptr; std::string raw, type; };
// URLs the source answered 404 for (no tile there): asked again on every pan otherwise, and overzoom climbs
// through them. Bounded; cleared when full.
std::mutex g_miss_mu;
std::set<std::string> g_miss;
Reply fetch_tile(const std::string& u) {
    {
        std::lock_guard<std::mutex> l(g_miss_mu);
        if (g_miss.count(u)) { Reply r; r.status = 404; return r; }
    }
    Reply r = fetch(@(u.c_str()));
    if (r.status == 404) {
        std::lock_guard<std::mutex> l(g_miss_mu);
        if (g_miss.size() > 20000) g_miss.clear();
        g_miss.insert(u);
    }
    return r;
}

// overzoom = false (overlays: roads, labels): no tile at that zoom means nothing to draw there.
Layer layer(const char* t, long z, long x, long y, bool overzoom = true) {
    Layer L;
    for (int k = 0; k <= (overzoom ? kMaxOverzoom : 0) && k <= z; k++) {
        Reply r = fetch_tile(url(t, z - k, x >> k, y >> k));
        if (r.status == 503) { L.status = 503; return L; }
        if (r.status != 200) continue;
        if (k == 0) { L.status = 200; L.raw = std::move(r.body); L.type = r.type; return L; }
        CGImageRef p = decode(r.body);
        if (!p) continue;
        double w = (double)CGImageGetWidth(p) / (1 << k), h = (double)CGImageGetHeight(p) / (1 << k);
        CGRect part = CGRectMake((x & ((1 << k) - 1)) * w, (y & ((1 << k) - 1)) * h, w, h);   // top-left origin
        CGImageRef sub = CGImageCreateWithImageInRect(p, part);
        CGImageRelease(p);
        if (!sub) continue;
        CGColorSpaceRef cs = CGColorSpaceCreateDeviceRGB();
        CGContextRef ctx = CGBitmapContextCreate(nullptr, kTile, kTile, 8, 0, cs, kCGImageAlphaPremultipliedLast);
        CGColorSpaceRelease(cs);
        CGContextSetInterpolationQuality(ctx, kCGInterpolationHigh);
        CGContextDrawImage(ctx, CGRectMake(0, 0, kTile, kTile), sub);
        CGImageRelease(sub);
        L.img = CGBitmapContextCreateImage(ctx);
        CGContextRelease(ctx);
        L.status = 200;
        return L;
    }
    return L;
}
CGImageRef layer_image(Layer& L) {
    if (!L.img && !L.raw.empty()) L.img = decode(L.raw);
    return L.img;
}

Reply encode(CGImageRef img, bool alpha) {
    Reply r;
    NSMutableData* out = [NSMutableData data];
    CFStringRef uti = alpha ? CFSTR("public.png") : CFSTR("public.jpeg");
    CGImageDestinationRef dst = CGImageDestinationCreateWithData((__bridge CFMutableDataRef)out, uti, 1, nullptr);
    if (!dst) { r.status = 503; return r; }
    CGImageDestinationAddImage(dst, img, alpha ? nullptr : (__bridge CFDictionaryRef)@{(__bridge NSString*)kCGImageDestinationLossyCompressionQuality: @0.85});
    bool ok = CGImageDestinationFinalize(dst);
    CFRelease(dst);
    if (!ok) { r.status = 503; return r; }
    r.status = 200;
    r.type = alpha ? "image/png" : "image/jpeg";
    r.body.assign((const char*)out.bytes, out.length);
    return r;
}

// RASTER_HYBRID is drawn alone (no satellite layer under it), so a hybrid tile is the satellite image
// with the road and label overlays drawn on top. The three layers are fetched in parallel.
Reply hybrid(long z, long x, long y) {
    const char* srcs[3] = {tmpl(7),
                           "https://server.arcgisonline.com/ArcGIS/rest/services/Reference/World_Transportation/MapServer/tile/{z}/{y}/{x}",
                           tmpl(6)};
    Layer L[3];
    Layer* lp = L;
    const char* const* sp = srcs;
    dispatch_apply(3, dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^(size_t i) {
        @autoreleasepool { lp[i] = layer(sp[i], z, x, y, i == 0); }
    });
    Reply r;
    if (L[0].status != 200 || !layer_image(L[0])) {
        r.status = L[0].status == 503 ? 503 : 404;
    } else {
        CGColorSpaceRef cs = CGColorSpaceCreateDeviceRGB();
        CGContextRef ctx = CGBitmapContextCreate(nullptr, kTile, kTile, 8, 0, cs, kCGImageAlphaPremultipliedLast);
        CGColorSpaceRelease(cs);
        CGContextSetInterpolationQuality(ctx, kCGInterpolationHigh);
        for (auto& l : L)
            if (l.status == 200 && layer_image(l)) CGContextDrawImage(ctx, CGRectMake(0, 0, kTile, kTile), l.img);
        CGImageRef out = CGBitmapContextCreateImage(ctx);
        CGContextRelease(ctx);
        r = encode(out, false);
        CGImageRelease(out);
    }
    for (auto& l : L) if (l.img) CGImageRelease(l.img);
    return r;
}

Reply tile(const std::string& qs) {
    long style = qnum(qs, "style"), z = qnum(qs, "z"), x = qnum(qs, "x"), y = qnum(qs, "y");
    const char* t = tmpl((int)style);
    if (!t || z < 0 || x < 0 || y < 0 || z > 22 || x >= (1L << z) || y >= (1L << z)) return {};
    @autoreleasepool {
        if (style == 6) return hybrid(z, x, y);
        Layer l = layer(t, z, x, y);
        Reply r;
        if (l.status != 200) { r.status = l.status; }
        else if (!l.img) { r.status = 200; r.body = std::move(l.raw); r.type = l.type; }
        else r = encode(l.img, false);
        if (l.img) CGImageRelease(l.img);
        return r;
    }
}

}  // namespace

Reply answer(const std::string& target, const std::string& body) {
    std::string path = target.substr(0, target.find('?'));
    std::string qs = path.size() < target.size() ? target.substr(path.size() + 1) : "";
    Reply r;
    if (path.compare(0, 23, "/config/prod-resources-") == 0) {
        static const std::string m = manifest();
        r.status = 200;
        r.type = "application/octet-stream";
        r.body = m;
    } else if (path == "/tile") {
        r = tile(qs);
    } else if (path.size() > 5 && path.compare(path.size() - 5, 5, ".arpc") == 0) {
        if (const char* d = getenv("PURPLISH_MAPS_DUMP")) {
            std::string f = std::string(d) + path + "." + std::to_string(time(nullptr)) + ".bin";
            if (FILE* o = fopen(f.c_str(), "wb")) { fwrite(body.data(), 1, body.size(), o); fclose(o); }
        }
        r = arpc(path, body);
        fprintf(stderr, "[maps] POST %s %zu bytes -> %zu bytes\n", path.c_str(), body.size(), r.body.size());
    }
    // Always logged, sparsely (the phone's run.log is the only way to see it there): the manifest, the
    // first tiles and every failure, then one line per 200 tiles.
    static std::atomic<unsigned> n_tiles{0}, n_fail{0};
    bool is_tile = path == "/tile";
    unsigned n = is_tile ? ++n_tiles : 0;
    if (is_tile && r.status != 200) n_fail++;
    if (log_on() || !is_tile || n <= 3 || r.status != 200 || n % 200 == 0)
        fprintf(stderr, "[maps] GET %s -> %d %zu bytes (tiles %u, failed %u)\n", target.c_str(), r.status, r.body.size(),
                n_tiles.load(), n_fail.load());
    return r;
}

}  // namespace net::maps
