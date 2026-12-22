// Stand-in YQL server for the iOS 6 Weather app (see weather.h). Apple hosts only (NSURLSession,
// NSJSONSerialization). Data: Open-Meteo forecast + geocoding APIs (no key), plus BigDataCloud's
// free reverse geocoder for the local-weather city name.
//
// The XML follows what -[WeatherUpdater processDocument:] and -[WeatherValidator processDocument:]
// (Weather.framework in the 10B329 shared cache) read through libxml2:
//   query (root; else _failed: 1)
//     meta > [A] > weather > units@distanceUnits,tempUnits + yahoo_mobile_url, twc_mobile_url (text)
//          > [B] > weather > units@...   (tempUnits "C": the queries ask unit='c'; a mismatch is the
//                                          "Weather Unit Error" alert)
//     results > results > location@woeid,city,latitude,longitude          (forecast query)
//                           > currently@temp,time24,timezone("GMT+n"),sunrise24,sunset24,moonphase,
//                                       moonfacevisible,windSpeed,windChill,heatIndex > condition@code
//                           > forecast > extended_forecast_url (text)
//                                      > day@dayOfWeek,poP > temp@high,low ; condition@code   (exactly 6
//                                        are counted; fewer and the city is skipped)
//             > results > location@woeid > hourlyforecast > hour@time24 > condition@temp,code,poP
//   City search (WeatherValidator): query > results > location@city,country,countryAbbr,state,
//                                   stateAbbr,locationID,woeid
// The first child of each inner results must be the location element and meta's first child an
// element, so the XML has no whitespace between tags. A location's woeid must equal the woeid the app
// asked for (string compare with the saved City's woeid / locationID).
//
// woeids handed out here encode where they point, so saved cities survive restarts without a table:
//   1000000000 + id            Open-Meteo geocoding (GeoNames) id
//   1300000000 + la*36000 + lo coordinates at 0.01 degree: la = (lat+90)*100, lo = (lon+180)*100
// Yahoo woeids of the stock cities (overlay defaults) are in kYahoo.
#include "net/weather.h"
#include "net/stocks.h"
#include "net/maps.h"
#import <Foundation/Foundation.h>
#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <map>
#include <mutex>
#include <regex>
#include <thread>
#include <vector>

namespace net::weather {
namespace {

bool log_on() {
    static const bool on = getenv("PURPLISH_WEATHER_LOG") || getenv("IOSUSER_WEATHER_LOG") ||
                           getenv("PURPLISH_NET_LOG") || getenv("IOSUSER_NET_LOG");
    return on;
}

struct Place { double lat = 0, lon = 0; std::string city, state, country, cc; bool ok = false; };

// Stock-city Yahoo woeids (com.apple.weather defaults and the framework's built-in list).
const struct { const char* woeid; double lat, lon; const char* city; } kYahoo[] = {
    {"2388327", 37.3230, -122.0322, "Cupertino"},  {"12797509", 37.3230, -122.0322, "Cupertino"},
    {"2459115", 40.7143, -74.0060, "New York"},    {"2502265", 37.3688, -122.0363, "Sunnyvale"},
    {"1118370", 35.6895, 139.6917, "Tokyo"},       {"8676", 53.5501, -113.4687, "Edmonton"},
    {"2442047", 34.0522, -118.2437, "Los Angeles"}, {"44418", 51.5085, -0.1257, "London"},
    {"615702", 48.8534, 2.3488, "Paris"},           {"1105779", -33.8679, 151.2073, "Sydney"},
};

// --- host HTTPS (blocking, server thread only) ---
NSData* fetch(NSString* url) {
    static NSURLSession* session = [] {
        NSURLSessionConfiguration* c = [NSURLSessionConfiguration ephemeralSessionConfiguration];
        c.timeoutIntervalForRequest = 15;
        c.HTTPAdditionalHeaders = @{@"User-Agent": @"Purplish-Weather/1.0"};
        return [NSURLSession sessionWithConfiguration:c];
    }();
    __block NSData* out = nil;
    dispatch_semaphore_t sem = dispatch_semaphore_create(0);
    [[session dataTaskWithURL:[NSURL URLWithString:url] completionHandler:^(NSData* d, NSURLResponse* r, NSError* e) {
        if (!e && [(NSHTTPURLResponse*)r statusCode] == 200) out = d;
        else if (log_on()) fprintf(stderr, "[weather] fetch %s failed: %s\n", url.UTF8String,
                                   e ? e.localizedDescription.UTF8String : [NSString stringWithFormat:@"HTTP %ld", (long)[(NSHTTPURLResponse*)r statusCode]].UTF8String);
        dispatch_semaphore_signal(sem);
    }] resume];
    dispatch_semaphore_wait(sem, dispatch_time(DISPATCH_TIME_NOW, 20 * NSEC_PER_SEC));
    return out;
}
id fetch_json(NSString* url) {
    NSData* d = fetch(url);
    return d ? [NSJSONSerialization JSONObjectWithData:d options:0 error:nil] : nil;
}
NSString* enc(const std::string& s) {
    return [@(s.c_str()) stringByAddingPercentEncodingWithAllowedCharacters:NSCharacterSet.URLQueryAllowedCharacterSet];
}
std::string str(id v) {
    if ([v isKindOfClass:NSString.class]) return ((NSString*)v).UTF8String;
    if ([v isKindOfClass:NSNumber.class]) return ((NSNumber*)v).stringValue.UTF8String;
    return "";
}
double num(id v, double d = 0) { return [v respondsToSelector:@selector(doubleValue)] ? [v doubleValue] : d; }

Place from_geo(NSDictionary* r) {
    Place p;
    if (![r isKindOfClass:NSDictionary.class] || !r[@"latitude"]) return p;
    p.lat = num(r[@"latitude"]); p.lon = num(r[@"longitude"]);
    p.city = str(r[@"name"]); p.state = str(r[@"admin1"]); p.country = str(r[@"country"]); p.cc = str(r[@"country_code"]);
    p.ok = true;
    return p;
}

std::mutex g_mu;
std::map<std::string, Place> g_places;   // woeid -> place (lookup cache)

std::string coord_woeid(double lat, double lon) {
    long la = lround((lat + 90) * 100), lo = lround((lon + 180) * 100) % 36000;
    if (la < 0) la = 0; if (la > 18000) la = 18000; if (lo < 0) lo += 36000;
    return std::to_string(1300000000L + la * 36000 + lo);
}

std::string reverse_city(double lat, double lon) {
    NSDictionary* j = fetch_json([NSString stringWithFormat:
        @"https://api.bigdatacloud.net/data/reverse-geocode-client?latitude=%.4f&longitude=%.4f&localityLanguage=en", lat, lon]);
    if (![j isKindOfClass:NSDictionary.class]) return "";
    std::string c = str(j[@"city"]);
    return c.empty() ? str(j[@"locality"]) : c;
}

Place resolve(const std::string& woeid) {
    {
        std::lock_guard<std::mutex> g(g_mu);
        auto it = g_places.find(woeid);
        if (it != g_places.end()) return it->second;
    }
    Place p;
    long long w = atoll(woeid.c_str());
    for (auto& y : kYahoo)
        if (woeid == y.woeid) { p.lat = y.lat; p.lon = y.lon; p.city = y.city; p.ok = true; }
    if (!p.ok && w >= 1300000000LL && w < 2000000000LL) {
        long long v = w - 1300000000LL;
        p.lat = (double)(v / 36000) / 100 - 90; p.lon = (double)(v % 36000) / 100 - 180;
        p.city = reverse_city(p.lat, p.lon); p.ok = true;
    } else if (!p.ok && w > 1000000000LL && w < 1300000000LL) {
        p = from_geo(fetch_json([NSString stringWithFormat:@"https://geocoding-api.open-meteo.com/v1/get?id=%lld", w - 1000000000LL]));
    }
    if (p.ok) { std::lock_guard<std::mutex> g(g_mu); g_places[woeid] = p; }
    else if (log_on()) fprintf(stderr, "[weather] unknown woeid %s\n", woeid.c_str());
    return p;
}

// --- XML ---
std::string esc(const std::string& s) {
    std::string o;
    for (char c : s) switch (c) {
        case '&': o += "&amp;"; break; case '<': o += "&lt;"; break; case '>': o += "&gt;"; break;
        case '"': o += "&quot;"; break; default: o += c;
    }
    return o;
}
std::string attr(const char* k, const std::string& v) { return std::string(" ") + k + "=\"" + esc(v) + "\""; }
std::string attr(const char* k, long v) { return attr(k, std::to_string(v)); }
std::string head() {
    char t[32];
    time_t now = time(nullptr);
    strftime(t, sizeof t, "%Y-%m-%dT%H:%M:%SZ", gmtime(&now));
    return std::string("<?xml version=\"1.0\" encoding=\"UTF-8\"?><query xmlns:yahoo=\"http://www.yahooapis.com/v1/base.rng\"") +
           " yahoo:count=\"1\" yahoo:created=\"" + t + "\" yahoo:lang=\"en-US\">";
}
const char* kUnits = "<weather><units distanceUnits=\"km\" pressureUnits=\"mb\" speedUnits=\"km/h\" tempUnits=\"C\"/>"
                     "<yahoo_mobile_url>http://m.yahoo.com/w/weather</yahoo_mobile_url>"
                     "<twc_mobile_url>http://www.weather.com</twc_mobile_url></weather>";

// WMO weather code (Open-Meteo) -> Yahoo condition code (0-47), which picks the app's icons.
int yahoo_code(int wmo, bool day) {
    switch (wmo) {
        case 0: return day ? 32 : 31;
        case 1: return day ? 34 : 33;
        case 2: return day ? 30 : 29;
        case 3: return 26;
        case 45: case 48: return 20;
        case 51: case 53: case 55: return 9;
        case 56: case 57: return 8;
        case 61: case 80: return 11;
        case 63: case 65: case 81: case 82: return 12;
        case 66: case 67: return 10;
        case 71: return 14;
        case 73: return 16;
        case 75: return 41;
        case 77: return 13;
        case 85: case 86: return 46;
        case 95: return 4;
        case 96: case 99: return 3;
    }
    return 3200;
}
std::string hhmm(id iso) {   // "2026-12-07T13:45" -> "13:45"
    std::string s = str(iso);
    size_t t = s.find('T');
    return t == std::string::npos ? "00:00" : s.substr(t + 1, 5);
}
int moon_phase() {   // 1..24 through the synodic month (new moon 2000-01-06 18:14 UTC)
    double age = fmod((double)time(nullptr) - 947182440.0, 2551442.8);
    if (age < 0) age += 2551442.8;
    return 1 + (int)(age / 2551442.8 * 24) % 24;
}

struct Forecast { std::string loc, hourly; bool ok = false; };

std::map<std::string, std::pair<time_t, NSDictionary*>> g_fc_cache;   // "lat,lon" -> (time, JSON)

NSDictionary* open_meteo(double lat, double lon) {
    char key[64];
    snprintf(key, sizeof key, "%.2f,%.2f", lat, lon);
    {
        std::lock_guard<std::mutex> g(g_mu);
        auto it = g_fc_cache.find(key);
        if (it != g_fc_cache.end() && time(nullptr) - it->second.first < 600) return it->second.second;
    }
    NSDictionary* j = fetch_json([NSString stringWithFormat:
        @"https://api.open-meteo.com/v1/forecast?latitude=%.4f&longitude=%.4f"
         "&current=temperature_2m,apparent_temperature,weather_code,wind_speed_10m,wind_direction_10m,relative_humidity_2m,is_day"
         "&hourly=temperature_2m,weather_code,precipitation_probability,is_day"
         "&daily=weather_code,temperature_2m_max,temperature_2m_min,precipitation_probability_max,sunrise,sunset"
         "&timezone=auto&forecast_days=7&forecast_hours=24", lat, lon]);
    if (![j isKindOfClass:NSDictionary.class] || !j[@"current"] || !j[@"daily"]) return nil;
    std::lock_guard<std::mutex> g(g_mu);
    g_fc_cache[key] = {time(nullptr), j};
    return j;
}

Forecast forecast(const std::string& woeid, const Place& p) {
    Forecast f;
    NSDictionary* j = open_meteo(p.lat, p.lon);
    if (!j) return f;
    NSDictionary *cur = j[@"current"], *daily = j[@"daily"], *hourly = j[@"hourly"];
    long off = lround(num(j[@"utc_offset_seconds"]) / 3600);
    bool day = num(cur[@"is_day"], 1) != 0;
    char tz[16];
    snprintf(tz, sizeof tz, "GMT%+ld", off);
    NSArray *sr = daily[@"sunrise"], *ss = daily[@"sunset"], *dt = daily[@"time"], *dc = daily[@"weather_code"],
            *hi = daily[@"temperature_2m_max"], *lo = daily[@"temperature_2m_min"], *pp = daily[@"precipitation_probability_max"];
    if (dt.count < 6) return f;
    long temp = lround(num(cur[@"temperature_2m"])), feels = lround(num(cur[@"apparent_temperature"]));
    std::string& x = f.loc;
    x = "<location" + attr("woeid", woeid) + attr("locationID", woeid) + attr("city", p.city) + attr("state", p.state) +
        attr("country", p.country);
    char ll[32];
    snprintf(ll, sizeof ll, "%.4f", p.lat); x += attr("latitude", ll);
    snprintf(ll, sizeof ll, "%.4f", p.lon); x += attr("longitude", ll);
    x += "><currently" + attr("temp", temp) + attr("time24", hhmm(cur[@"time"])) + attr("timezone", tz) +
         attr("sunrise24", hhmm(sr.firstObject)) + attr("sunset24", hhmm(ss.firstObject)) + attr("moonphase", moon_phase()) +
         attr("moonfacevisible", day ? "0" : "1") + attr("windSpeed", lround(num(cur[@"wind_speed_10m"]))) +
         attr("windChill", feels) + attr("heatIndex", feels) + "><condition" +
         attr("code", yahoo_code((int)num(cur[@"weather_code"]), day)) + "/></currently>";
    x += "<forecast><extended_forecast_url>http://www.weather.com</extended_forecast_url>";
    NSDateFormatter* df = [NSDateFormatter new];
    df.dateFormat = @"yyyy-MM-dd";
    df.timeZone = [NSTimeZone timeZoneForSecondsFromGMT:0];
    NSCalendar* cal = [[NSCalendar alloc] initWithCalendarIdentifier:NSCalendarIdentifierGregorian];
    cal.timeZone = df.timeZone;
    for (NSUInteger i = 0; i < 6; i++) {
        NSDate* d = [df dateFromString:dt[i]];
        long dow = d ? [cal component:NSCalendarUnitWeekday fromDate:d] : 1;   // 1 = Sunday
        x += "<day" + attr("dayOfWeek", dow) + attr("poP", lround(num(i < pp.count ? pp[i] : nil))) + "><temp" +
             attr("high", lround(num(hi[i]))) + attr("low", lround(num(lo[i]))) + "/><condition" +
             attr("code", yahoo_code((int)num(dc[i]), true)) + "/></day>";
    }
    x += "</forecast><extended_forecast_url>http://www.weather.com</extended_forecast_url></location>";

    std::string& h = f.hourly;
    h = "<location" + attr("woeid", woeid) + "><hourlyforecast>";
    NSArray *ht = hourly[@"time"], *htp = hourly[@"temperature_2m"], *hc = hourly[@"weather_code"],
            *hp = hourly[@"precipitation_probability"], *hd = hourly[@"is_day"];
    for (NSUInteger i = 0; i < ht.count && i < 24; i++) {
        std::string t = hhmm(ht[i]);
        t = t.substr(0, 2) + ":00";
        h += "<hour" + attr("time24", t) + "><condition" + attr("temp", lround(num(htp[i]))) +
             attr("code", yahoo_code((int)num(hc[i]), num(i < hd.count ? hd[i] : nil, 1) != 0)) +
             attr("poP", lround(num(i < hp.count ? hp[i] : nil))) + "/></hour>";
    }
    h += "</hourlyforecast></location>";
    f.ok = true;
    return f;
}


Report report_impl(const std::string& city, double lat, double lon) {
    Report r;
    Place p;
    if (!city.empty()) {
        NSDictionary* j = fetch_json([NSString stringWithFormat:@"https://geocoding-api.open-meteo.com/v1/search?name=%@&count=1&language=en&format=json", enc(city)]);
        NSArray* res = [j isKindOfClass:NSDictionary.class] ? j[@"results"] : nil;
        if (![res isKindOfClass:NSArray.class] || !res.count) return r;
        p = from_geo(res.firstObject);
        if (!p.ok) return r;
        r.location_id = std::to_string(1000000000LL + (long long)num(((NSDictionary*)res.firstObject)[@"id"]));
        std::lock_guard<std::mutex> g(g_mu);
        g_places[r.location_id] = p;
    } else {
        p.lat = lat; p.lon = lon; p.ok = true;
        r.location_id = coord_woeid(lat, lon);
        p.city = resolve(r.location_id).city;
    }
    NSDictionary* j = open_meteo(p.lat, p.lon);
    if (!j) return r;
    NSDictionary *cur = j[@"current"], *daily = j[@"daily"], *hourly = j[@"hourly"];
    r.city = p.city; r.state = p.state; r.country = p.country; r.cc = p.cc; r.lat = p.lat; r.lon = p.lon;
    r.tz = str(j[@"timezone"]);
    r.day = num(cur[@"is_day"], 1) != 0;
    r.temp = lround(num(cur[@"temperature_2m"])); r.feels = lround(num(cur[@"apparent_temperature"]));
    r.wind = lround(num(cur[@"wind_speed_10m"])); r.wind_deg = lround(num(cur[@"wind_direction_10m"]));
    r.humidity = lround(num(cur[@"relative_humidity_2m"]));
    r.code = yahoo_code((int)num(cur[@"weather_code"]), r.day);
    r.observed = hhmm(cur[@"time"]);
    NSArray *sr = daily[@"sunrise"], *ss = daily[@"sunset"], *dt = daily[@"time"], *dc = daily[@"weather_code"],
            *hi = daily[@"temperature_2m_max"], *lo = daily[@"temperature_2m_min"], *pp = daily[@"precipitation_probability_max"];
    r.sunrise = hhmm(sr.firstObject); r.sunset = hhmm(ss.firstObject);
    NSDateFormatter* df = [NSDateFormatter new];
    df.dateFormat = @"yyyy-MM-dd";
    df.timeZone = [NSTimeZone timeZoneForSecondsFromGMT:0];
    NSCalendar* cal = [[NSCalendar alloc] initWithCalendarIdentifier:NSCalendarIdentifierGregorian];
    cal.timeZone = df.timeZone;
    for (NSUInteger i = 0; i < dt.count && i < hi.count && i < lo.count && i < dc.count; i++) {
        NSDate* d = [df dateFromString:dt[i]];
        r.days.push_back({d ? (int)[cal component:NSCalendarUnitWeekday fromDate:d] : 1, lround(num(hi[i])), lround(num(lo[i])),
                          lround(num(i < pp.count ? pp[i] : nil)), yahoo_code((int)num(dc[i]), true)});
    }
    NSArray *ht = hourly[@"time"], *htp = hourly[@"temperature_2m"], *hc = hourly[@"weather_code"],
            *hp = hourly[@"precipitation_probability"], *hd = hourly[@"is_day"];
    for (NSUInteger i = 0; i < ht.count && i < htp.count && i < hc.count && i < 24; i++)
        r.hours.push_back({atoi(hhmm(ht[i]).c_str()), lround(num(htp[i])), lround(num(i < hp.count ? hp[i] : nil)),
                           yahoo_code((int)num(hc[i]), num(i < hd.count ? hd[i] : nil, 1) != 0)});
    r.ok = !r.days.empty();
    return r;
}

// --- YQL queries the app sends (Weather.framework format strings) ---
std::string answer(const std::string& q) {
    std::smatch m;
    static const std::regex re_query("partner\\.weather\\.locations where query=[\"']([^\"']*)[\"']");
    static const std::regex re_latlon("lat=(-?[0-9.]+) and lon=(-?[0-9.]+)");
    static const std::regex re_woeid("woeid ?= ?['\"]?([0-9]+)");
    static const std::regex re_num("[0-9]+");
    static const std::regex re_in("woeid in \\(([^)]*)\\)");
    if (q.find("yql.query.multi") != std::string::npos || q.find("partner.weather.forecasts where (") != std::string::npos) {
        // forecast + hourly for cities (woeid=... or ...) or one location (lat=... and lon=...)
        std::string first = q.substr(0, q.find(';') == std::string::npos ? q.size() : q.find(';'));
        std::vector<std::pair<std::string, Place>> want;
        if (std::regex_search(first, m, re_latlon)) {
            Place p;
            p.lat = atof(m[1].str().c_str()); p.lon = atof(m[2].str().c_str()); p.ok = true;
            std::string w = coord_woeid(p.lat, p.lon);
            p.city = resolve(w).city;
            want.push_back({w, p});
        } else {
            std::vector<std::string> ids;
            for (auto it = std::sregex_iterator(first.begin(), first.end(), re_woeid); it != std::sregex_iterator(); ++it) ids.push_back((*it)[1]);
            if (std::regex_search(first, m, re_in)) {
                std::string l = m[1];
                for (auto it = std::sregex_iterator(l.begin(), l.end(), re_num); it != std::sregex_iterator(); ++it) ids.push_back((*it)[0]);
            }
            for (auto& w : ids) if (Place p = resolve(w); p.ok) want.push_back({w, p});
        }
        std::string loc, hr;
        for (auto& [w, p] : want) {
            Forecast f = forecast(w, p);
            if (f.ok) { loc += f.loc; hr += f.hourly; }
        }
        return head() + "<meta><results>" + kUnits + "</results><results>" + kUnits + "</results></meta>" +
               "<results><results>" + loc + "</results><results>" + hr + "</results></results></query>";
    }
    if (std::regex_search(q, m, re_query)) {   // city search (also the woeid-only "limit 1" lookup)
        bool one = q.find("limit 1") != std::string::npos;
        NSDictionary* j = fetch_json([NSString stringWithFormat:@"https://geocoding-api.open-meteo.com/v1/search?name=%@&count=%d&language=en&format=json",
                                      enc(m[1]), one ? 1 : 10]);
        std::string x;
        if ([j isKindOfClass:NSDictionary.class])
            for (NSDictionary* r in j[@"results"]) {
                Place p = from_geo(r);
                if (!p.ok) continue;
                std::string w = std::to_string(1000000000LL + (long long)num(r[@"id"]));
                { std::lock_guard<std::mutex> g(g_mu); g_places[w] = p; }
                x += "<location" + attr("woeid", w);
                if (!one) x += attr("city", p.city) + attr("country", p.country) + attr("countryAbbr", p.cc) +
                               attr("state", p.state) + attr("stateAbbr", p.state) + attr("locationID", w);
                x += "/>";
            }
        return head() + "<results>" + x + "</results></query>";
    }
    if (q.find("partner.weather.forecasts where lat=") != std::string::npos && std::regex_search(q, m, re_latlon))   // woeid for a location
        return head() + "<results><location" + attr("woeid", coord_woeid(atof(m[1].str().c_str()), atof(m[2].str().c_str()))) + "/></results></query>";
    return head() + "<results/></query>";
}

std::string url_decode(const std::string& s) {
    std::string o;
    for (size_t i = 0; i < s.size(); i++) {
        if (s[i] == '+') o += ' ';
        else if (s[i] == '%' && i + 2 < s.size()) { o += (char)strtol(s.substr(i + 1, 2).c_str(), nullptr, 16); i += 2; }
        else o += s[i];
    }
    return o;
}
std::string param(const std::string& qs, const char* key) {
    size_t k = strlen(key);
    for (size_t i = 0; i < qs.size();) {
        size_t e = qs.find('&', i);
        if (e == std::string::npos) e = qs.size();
        if (qs.compare(i, k, key) == 0 && i + k < qs.size() && qs[i + k] == '=') return url_decode(qs.substr(i + k + 1, e - i - k - 1));
        i = e + 1;
    }
    return "";
}

void serve(int c) {
    @autoreleasepool {
        std::string req;
        char b[8192];
        size_t hdr = std::string::npos, need = 0;
        while (true) {
            ssize_t n = recv(c, b, sizeof b, 0);
            if (n <= 0) break;
            req.append(b, (size_t)n);
            if (hdr == std::string::npos && (hdr = req.find("\r\n\r\n")) != std::string::npos) {
                std::string h = req.substr(0, hdr);
                for (auto& ch : h) ch = (char)tolower(ch);
                size_t cl = h.find("content-length:");
                need = hdr + 4 + (cl == std::string::npos ? 0 : (size_t)atol(h.c_str() + cl + 15));
            }
            if (hdr != std::string::npos && req.size() >= need) break;
            if (req.size() > (1 << 20)) break;
        }
        std::string line = req.substr(0, req.find("\r\n")), qs;
        size_t sp1 = line.find(' '), sp2 = line.rfind(' ');
        std::string target = sp1 != std::string::npos && sp2 > sp1 ? line.substr(sp1 + 1, sp2 - sp1 - 1) : "";
        if (size_t qm = target.find('?'); qm != std::string::npos) qs = target.substr(qm + 1);
        std::string q, body, type = "text/xml;charset=utf-8";
        int status = 200;
        if (target.compare(0, 8, "/config/") == 0 || target.compare(0, 5, "/tile") == 0 ||
            target.find(".arpc") != std::string::npos) {   // Maps (maps.h); .arpc: protobuf POST body
            maps::Reply r = maps::answer(target, hdr != std::string::npos ? req.substr(hdr + 4) : std::string());
            status = r.status;
            body = std::move(r.body);
            if (!r.type.empty()) type = r.type;
            q = "-";
        } else if (target.compare(0, 4, "/dgw") == 0) {   // Stocks (stocks.h): the query is the POST body
            q = hdr != std::string::npos ? req.substr(hdr + 4) : "";
            body = stocks::answer(q);
        } else {
            q = param(qs, "q");
            if (q.empty() && hdr != std::string::npos) q = param(req.substr(hdr + 4), "q");
            body = answer(q);
        }
        if (log_on() && q != "-") fprintf(stderr, "[weather] %s %s q=%s -> %zu bytes\n", line.substr(0, sp1).c_str(), target.substr(0, target.find('?')).c_str(), q.c_str(), body.size());
        if (getenv("PURPLISH_WEATHER_DUMP")) fprintf(stderr, "[weather] reply %s\n", body.c_str());
        std::string out = "HTTP/1.1 " + std::to_string(status) + (status == 200 ? " OK" : status == 404 ? " Not Found" : status == 503 ? " Service Unavailable" : " Error") + "\r\nContent-Type: " + type +
                          "\r\nContent-Length: " + std::to_string(body.size()) +
                          "\r\nConnection: close\r\n\r\n" + body;
        for (size_t o = 0; o < out.size();) {
            ssize_t n = send(c, out.data() + o, out.size() - o, 0);
            if (n <= 0) break;
            o += (size_t)n;
        }
        close(c);
    }
}

uint16_t start() {
    if (const char* e = getenv("PURPLISH_WEATHER_PORT")) return (uint16_t)atoi(e);
    int s = socket(AF_INET, SOCK_STREAM, 0);
    if (s < 0) return 0;
    sockaddr_in a{};
    a.sin_len = sizeof a;
    a.sin_family = AF_INET;
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    socklen_t l = sizeof a;
    if (bind(s, (sockaddr*)&a, sizeof a) < 0 || listen(s, 128) < 0 || getsockname(s, (sockaddr*)&a, &l) < 0) { close(s); return 0; }
    std::thread([s] {
        while (true) {
            int c = accept(s, nullptr, nullptr);
            if (c < 0) { if (errno == EINTR) continue; break; }
            try { std::thread(serve, c).detach(); } catch (const std::exception&) { close(c); }   // no host thread (app cap)
        }
    }).detach();
    uint16_t port = ntohs(a.sin_port);
    fprintf(stderr, "[weather] stand-in server (Weather, Stocks, Maps) on 127.0.0.1:%u\n", port);
    return port;
}

}  // namespace

Report report(const std::string& city, double lat, double lon) { return report_impl(city, lat, lon); }

uint16_t port() {
    static const uint16_t p = enabled() ? start() : 0;
    return p;
}

}  // namespace net::weather
