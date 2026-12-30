// Stand-in YQL server for the iOS 6 Weather app (see weather.h), off Apple hosts: the portable form of
// weather.mm, which documents the XML schema and the woeid scheme. Data: Open-Meteo forecast + geocoding
// APIs (no key), plus BigDataCloud's free reverse geocoder for the local-weather city name.
// net.cpp owns is_host() and enabled().
#include "net/weather.h"
#include "net/maps.h"
#include "net/net_util.h"
#include "net/stocks.h"
#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>
#include <cerrno>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <memory>
#include <mutex>
#include <thread>
#include <utility>
#include <vector>

namespace net::weather {
namespace {

using util::Json;
using util::field;
using util::item;
using util::num;
using util::str;
using util::round_long;
using util::to_int;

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

Json fetch_json(const std::string& url) {
    util::Got g = util::get(url, "Purplish-Weather/1.0", 15, 20);
    if (g.status != 200) {
        if (log_on()) fprintf(stderr, "[weather] fetch %s failed: %s\n", url.c_str(), g.error.c_str());
        return {};
    }
    return util::parse(g.body);
}
// As URLQueryAllowedCharacterSet, but '&' and '+' are escaped too (they would change the query).
std::string enc(const std::string& s) { return util::percent(s.c_str(), "!$'()*,-./:;=?@_~"); }

Place from_geo(const Json& r) {
    Place p;
    if (!util::has_field(r, "latitude")) return p;
    p.lat = num(field(r, "latitude")); p.lon = num(field(r, "longitude"));
    p.city = str(field(r, "name")); p.state = str(field(r, "admin1"));
    p.country = str(field(r, "country")); p.cc = str(field(r, "country_code"));
    p.ok = true;
    return p;
}
std::string geo_woeid(const Json& id) {
    long long n = util::to_ll(num(id));
    if (n > 1000000000000000000LL) n = 1000000000000000000LL;   // a nonsense id must not overflow
    return std::to_string(1000000000LL + n);
}

std::mutex g_mu;
std::map<std::string, Place> g_places;   // woeid -> place (lookup cache)
std::map<std::string, std::pair<time_t, std::shared_ptr<const Json>>> g_fc_cache;   // "lat,lon" -> (time, JSON)

const bool g_registered = (util::on_reset([] {
    std::lock_guard<std::mutex> g(g_mu);
    g_places.clear();
    g_fc_cache.clear();
}), true);

std::string coord_woeid(double lat, double lon) {
    long la = round_long((lat + 90) * 100), lo = round_long((lon + 180) * 100) % 36000;
    if (la < 0) la = 0;
    if (la > 18000) la = 18000;
    if (lo < 0) lo += 36000;
    return std::to_string(1300000000L + la * 36000 + lo);
}

std::string reverse_city(double lat, double lon) {
    char u[1024];
    snprintf(u, sizeof u, "https://api.bigdatacloud.net/data/reverse-geocode-client?latitude=%.4f&longitude=%.4f&localityLanguage=en", lat, lon);
    Json j = fetch_json(u);
    std::string c = str(field(j, "city"));
    return c.empty() ? str(field(j, "locality")) : c;
}

Place resolve(const std::string& woeid) {
    {
        std::lock_guard<std::mutex> g(g_mu);
        auto it = g_places.find(woeid);
        if (it != g_places.end()) return it->second;
    }
    Place p;
    long long w = strtoll(woeid.c_str(), nullptr, 10);
    for (auto& y : kYahoo)
        if (woeid == y.woeid) { p.lat = y.lat; p.lon = y.lon; p.city = y.city; p.ok = true; }
    if (!p.ok && w >= 1300000000LL && w < 2000000000LL) {
        long long v = w - 1300000000LL;
        p.lat = (double)(v / 36000) / 100 - 90; p.lon = (double)(v % 36000) / 100 - 180;
        p.city = reverse_city(p.lat, p.lon); p.ok = true;
    } else if (!p.ok && w > 1000000000LL && w < 1300000000LL) {
        p = from_geo(fetch_json("https://geocoding-api.open-meteo.com/v1/get?id=" + std::to_string(w - 1000000000LL)));
    }
    if (p.ok) { std::lock_guard<std::mutex> g(g_mu); g_places[woeid] = p; }
    else if (log_on()) fprintf(stderr, "[weather] unknown woeid %s\n", woeid.c_str());
    return p;
}

// --- XML ---
std::string attr(const char* k, const std::string& v) { return std::string(" ") + k + "=\"" + util::xml_escape(v) + "\""; }
std::string attr(const char* k, long v) { return attr(k, std::to_string(v)); }
std::string head() {
    char t[32];
    time_t now = util::now();
    struct tm tm = {};
    gmtime_r(&now, &tm);
    strftime(t, sizeof t, "%Y-%m-%dT%H:%M:%SZ", &tm);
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
std::string hhmm(const Json& iso) {   // "2026-12-07T13:45" -> "13:45"
    std::string s = str(iso);
    size_t t = s.find('T');
    return t == std::string::npos ? "00:00" : s.substr(t + 1, 5);
}
int moon_phase() {   // 1..24 through the synodic month (new moon 2000-01-06 18:14 UTC)
    double age = fmod((double)util::now() - 947182440.0, 2551442.8);
    if (age < 0) age += 2551442.8;
    return 1 + (int)(age / 2551442.8 * 24) % 24;
}
// "yyyy-MM-dd" -> 1 (Sunday) .. 7; 1 when it is not a date.
int weekday(const Json& v) {
    const std::string s = str(v);
    if (s.size() != 10 || s[4] != '-' || s[7] != '-') return 1;
    for (int i : {0, 1, 2, 3, 5, 6, 8, 9}) if (s[i] < '0' || s[i] > '9') return 1;
    int y = atoi(s.c_str()), m = atoi(s.c_str() + 5), d = atoi(s.c_str() + 8);
    static const int len[] = {31, 29, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31};
    if (y < 1 || m < 1 || m > 12 || d < 1 || d > len[m - 1]) return 1;
    if (m == 2 && d == 29 && (y % 4 || (y % 100 == 0 && y % 400))) return 1;
    y -= m <= 2;   // days since 1970-01-01 (Howard Hinnant's days_from_civil)
    int era = y / 400, yoe = y - era * 400, doy = (153 * (m + (m > 2 ? -3 : 9)) + 2) / 5 + d - 1;
    long days = era * 146097L + yoe * 365 + yoe / 4 - yoe / 100 + doy - 719468;
    return (int)(((days + 4) % 7 + 7) % 7) + 1;
}

struct Forecast { std::string loc, hourly; bool ok = false; };

std::shared_ptr<const Json> open_meteo(double lat, double lon) {
    char key[64];
    snprintf(key, sizeof key, "%.2f,%.2f", lat, lon);
    {
        std::lock_guard<std::mutex> g(g_mu);
        auto it = g_fc_cache.find(key);
        if (it != g_fc_cache.end() && util::now() - it->second.first < 600) return it->second.second;
    }
    char u[2048];
    snprintf(u, sizeof u,
             "https://api.open-meteo.com/v1/forecast?latitude=%.4f&longitude=%.4f"
             "&current=temperature_2m,apparent_temperature,weather_code,wind_speed_10m,wind_direction_10m,relative_humidity_2m,is_day"
             "&hourly=temperature_2m,weather_code,precipitation_probability,is_day"
             "&daily=weather_code,temperature_2m_max,temperature_2m_min,precipitation_probability_max,sunrise,sunset"
             "&timezone=auto&forecast_days=7&forecast_hours=24", lat, lon);
    auto j = std::make_shared<const Json>(fetch_json(u));
    if (!util::has_field(*j, "current") || !util::has_field(*j, "daily")) return nullptr;
    std::lock_guard<std::mutex> g(g_mu);
    g_fc_cache[key] = {util::now(), j};
    return j;
}

Forecast forecast(const std::string& woeid, const Place& p) {
    Forecast f;
    auto j = open_meteo(p.lat, p.lon);
    if (!j) return f;
    const Json &cur = field(*j, "current"), &daily = field(*j, "daily"), &hourly = field(*j, "hourly");
    long off = round_long(num(field(*j, "utc_offset_seconds")) / 3600);
    bool day = num(field(cur, "is_day"), 1) != 0;
    char tz[16];
    snprintf(tz, sizeof tz, "GMT%+ld", off);
    const Json &sr = field(daily, "sunrise"), &ss = field(daily, "sunset"), &dt = field(daily, "time"),
               &dc = field(daily, "weather_code"), &hi = field(daily, "temperature_2m_max"),
               &lo = field(daily, "temperature_2m_min"), &pp = field(daily, "precipitation_probability_max");
    if (util::count(dt) < 6) return f;
    long temp = round_long(num(field(cur, "temperature_2m"))), feels = round_long(num(field(cur, "apparent_temperature")));
    std::string& x = f.loc;
    x = "<location" + attr("woeid", woeid) + attr("locationID", woeid) + attr("city", p.city) + attr("state", p.state) +
        attr("country", p.country);
    char ll[32];
    snprintf(ll, sizeof ll, "%.4f", p.lat); x += attr("latitude", ll);
    snprintf(ll, sizeof ll, "%.4f", p.lon); x += attr("longitude", ll);
    x += "><currently" + attr("temp", temp) + attr("time24", hhmm(field(cur, "time"))) + attr("timezone", tz) +
         attr("sunrise24", hhmm(item(sr, 0))) + attr("sunset24", hhmm(item(ss, 0))) + attr("moonphase", moon_phase()) +
         attr("moonfacevisible", day ? "0" : "1") + attr("windSpeed", round_long(num(field(cur, "wind_speed_10m")))) +
         attr("windChill", feels) + attr("heatIndex", feels) + "><condition" +
         attr("code", yahoo_code(to_int(num(field(cur, "weather_code"))), day)) + "/></currently>";
    x += "<forecast><extended_forecast_url>http://www.weather.com</extended_forecast_url>";
    for (size_t i = 0; i < 6; i++) {
        x += "<day" + attr("dayOfWeek", weekday(item(dt, i))) + attr("poP", round_long(num(item(pp, i)))) + "><temp" +
             attr("high", round_long(num(item(hi, i)))) + attr("low", round_long(num(item(lo, i)))) + "/><condition" +
             attr("code", yahoo_code(to_int(num(item(dc, i))), true)) + "/></day>";
    }
    x += "</forecast><extended_forecast_url>http://www.weather.com</extended_forecast_url></location>";

    std::string& h = f.hourly;
    h = "<location" + attr("woeid", woeid) + "><hourlyforecast>";
    const Json &ht = field(hourly, "time"), &htp = field(hourly, "temperature_2m"), &hc = field(hourly, "weather_code"),
               &hp = field(hourly, "precipitation_probability"), &hd = field(hourly, "is_day");
    for (size_t i = 0; i < util::count(ht) && i < 24; i++) {
        std::string t = hhmm(item(ht, i));
        t = t.substr(0, 2) + ":00";
        h += "<hour" + attr("time24", t) + "><condition" + attr("temp", round_long(num(item(htp, i)))) +
             attr("code", yahoo_code(to_int(num(item(hc, i))), num(item(hd, i), 1) != 0)) +
             attr("poP", round_long(num(item(hp, i)))) + "/></hour>";
    }
    h += "</hourlyforecast></location>";
    f.ok = true;
    return f;
}

Report report_impl(const std::string& city, double lat, double lon) {
    Report r;
    Place p;
    if (!city.empty()) {
        Json j = fetch_json("https://geocoding-api.open-meteo.com/v1/search?name=" + enc(city) + "&count=1&language=en&format=json");
        const Json& res = field(j, "results");
        if (!util::count(res)) return r;
        p = from_geo(item(res, 0));
        if (!p.ok) return r;
        r.location_id = geo_woeid(field(item(res, 0), "id"));
        std::lock_guard<std::mutex> g(g_mu);
        g_places[r.location_id] = p;
    } else {
        p.lat = lat; p.lon = lon; p.ok = true;
        r.location_id = coord_woeid(lat, lon);
        p.city = resolve(r.location_id).city;
    }
    auto j = open_meteo(p.lat, p.lon);
    if (!j) return r;
    const Json &cur = field(*j, "current"), &daily = field(*j, "daily"), &hourly = field(*j, "hourly");
    r.city = p.city; r.state = p.state; r.country = p.country; r.cc = p.cc; r.lat = p.lat; r.lon = p.lon;
    r.tz = str(field(*j, "timezone"));
    r.day = num(field(cur, "is_day"), 1) != 0;
    r.temp = round_long(num(field(cur, "temperature_2m"))); r.feels = round_long(num(field(cur, "apparent_temperature")));
    r.wind = round_long(num(field(cur, "wind_speed_10m"))); r.wind_deg = round_long(num(field(cur, "wind_direction_10m")));
    r.humidity = round_long(num(field(cur, "relative_humidity_2m")));
    r.code = yahoo_code(to_int(num(field(cur, "weather_code"))), r.day);
    r.observed = hhmm(field(cur, "time"));
    const Json &sr = field(daily, "sunrise"), &ss = field(daily, "sunset"), &dt = field(daily, "time"),
               &dc = field(daily, "weather_code"), &hi = field(daily, "temperature_2m_max"),
               &lo = field(daily, "temperature_2m_min"), &pp = field(daily, "precipitation_probability_max");
    r.sunrise = hhmm(item(sr, 0)); r.sunset = hhmm(item(ss, 0));
    using util::count;
    for (size_t i = 0; i < count(dt) && i < count(hi) && i < count(lo) && i < count(dc) && i < 32; i++)
        r.days.push_back({weekday(item(dt, i)), round_long(num(item(hi, i))), round_long(num(item(lo, i))),
                          round_long(num(item(pp, i))), yahoo_code(to_int(num(item(dc, i))), true)});
    const Json &ht = field(hourly, "time"), &htp = field(hourly, "temperature_2m"), &hc = field(hourly, "weather_code"),
               &hp = field(hourly, "precipitation_probability"), &hd = field(hourly, "is_day");
    for (size_t i = 0; i < count(ht) && i < count(htp) && i < count(hc) && i < 24; i++)
        r.hours.push_back({atoi(hhmm(item(ht, i)).c_str()), round_long(num(item(htp, i))), round_long(num(item(hp, i))),
                           yahoo_code(to_int(num(item(hc, i))), num(item(hd, i), 1) != 0)});
    r.ok = !r.days.empty();
    return r;
}

// --- YQL queries the app sends (Weather.framework format strings) ---
// Scanned by hand: weather.mm uses std::regex, which in libstdc++ can overflow the stack on a long request.
bool digit(char c) { return c >= '0' && c <= '9'; }
std::vector<std::string> digit_runs(const std::string& s) {
    std::vector<std::string> v;
    for (size_t i = 0; i < s.size();) {
        if (!digit(s[i])) { i++; continue; }
        size_t j = i;
        while (j < s.size() && digit(s[j])) j++;
        v.push_back(s.substr(i, j - i));
        i = j;
    }
    return v;
}
// lat=(-?[0-9.]+) and lon=(-?[0-9.]+)
bool find_latlon(const std::string& s, double& lat, double& lon) {
    auto number = [&](size_t& i, std::string& out) {
        size_t j = i + (i < s.size() && s[i] == '-'), k = j;
        while (k < s.size() && (digit(s[k]) || s[k] == '.')) k++;
        if (k == j) return false;
        out = s.substr(i, k - i);
        i = k;
        return true;
    };
    for (size_t at = s.find("lat="); at != std::string::npos; at = s.find("lat=", at + 1)) {
        size_t i = at + 4;
        std::string a, b;
        if (!number(i, a) || s.compare(i, 9, " and lon=") != 0) continue;
        i += 9;
        if (!number(i, b)) continue;
        lat = strtod(a.c_str(), nullptr); lon = strtod(b.c_str(), nullptr);
        return true;
    }
    return false;
}
// woeid ?= ?['"]?([0-9]+), all of them
std::vector<std::string> find_woeids(const std::string& s) {
    std::vector<std::string> v;
    for (size_t at = s.find("woeid"); at != std::string::npos; at = s.find("woeid", at + 1)) {
        size_t i = at + 5;
        if (i < s.size() && s[i] == ' ') i++;
        if (i >= s.size() || s[i] != '=') continue;
        i++;
        if (i < s.size() && s[i] == ' ') i++;
        if (i < s.size() && (s[i] == '\'' || s[i] == '"')) i++;
        size_t j = i;
        while (j < s.size() && digit(s[j])) j++;
        if (j > i) v.push_back(s.substr(i, j - i));
    }
    return v;
}
// partner\.weather\.locations where query=["']([^"']*)["']
bool find_city_query(const std::string& s, std::string& city) {
    static const char kHead[] = "partner.weather.locations where query=";
    for (size_t at = s.find(kHead); at != std::string::npos; at = s.find(kHead, at + 1)) {
        size_t i = at + sizeof kHead - 1;
        if (i >= s.size() || (s[i] != '"' && s[i] != '\'')) continue;
        size_t e = s.find_first_of("\"'", i + 1);
        if (e == std::string::npos) continue;
        city = s.substr(i + 1, e - i - 1);
        return true;
    }
    return false;
}

std::string answer(const std::string& q) {
    util::CLocale c_locale;
    double lat = 0, lon = 0;
    std::string city;
    if (q.find("yql.query.multi") != std::string::npos || q.find("partner.weather.forecasts where (") != std::string::npos) {
        // forecast + hourly for cities (woeid=... or ...) or one location (lat=... and lon=...)
        std::string first = q.substr(0, q.find(';') == std::string::npos ? q.size() : q.find(';'));
        std::vector<std::pair<std::string, Place>> want;
        if (find_latlon(first, lat, lon)) {
            Place p;
            p.lat = lat; p.lon = lon; p.ok = true;
            std::string w = coord_woeid(p.lat, p.lon);
            p.city = resolve(w).city;
            want.push_back({w, p});
        } else {
            std::vector<std::string> ids = find_woeids(first);
            if (size_t at = first.find("woeid in ("); at != std::string::npos) {
                size_t from = at + 10, to = first.find(')', from);
                if (to != std::string::npos)
                    for (auto& n : digit_runs(first.substr(from, to - from))) ids.push_back(n);
            }
            if (ids.size() > 100) ids.resize(100);   // each one can mean a fetch; the app keeps a few cities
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
    if (find_city_query(q, city)) {   // city search (also the woeid-only "limit 1" lookup)
        bool one = q.find("limit 1") != std::string::npos;
        Json j = fetch_json("https://geocoding-api.open-meteo.com/v1/search?name=" + enc(city) + "&count=" +
                            std::to_string(one ? 1 : 10) + "&language=en&format=json");
        const Json& results = field(j, "results");
        std::string x;
        for (size_t i = 0; i < util::count(results) && i < 100; i++) {
            const Json& r = item(results, i);
            Place p = from_geo(r);
            if (!p.ok) continue;
            std::string w = geo_woeid(field(r, "id"));
            { std::lock_guard<std::mutex> g(g_mu); g_places[w] = p; }
            x += "<location" + attr("woeid", w);
            if (!one) x += attr("city", p.city) + attr("country", p.country) + attr("countryAbbr", p.cc) +
                           attr("state", p.state) + attr("stateAbbr", p.state) + attr("locationID", w);
            x += "/>";
        }
        return head() + "<results>" + x + "</results></query>";
    }
    if (q.find("partner.weather.forecasts where lat=") != std::string::npos && find_latlon(q, lat, lon))   // woeid for a location
        return head() + "<results><location" + attr("woeid", coord_woeid(lat, lon)) + "/></results></query>";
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

void handle(int c) {
    std::string req;
    char b[8192];
    size_t hdr = std::string::npos, need = 0;
    while (true) {
        ssize_t n = recv(c, b, sizeof b, 0);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) break;
        req.append(b, (size_t)n);
        if (hdr == std::string::npos && (hdr = req.find("\r\n\r\n")) != std::string::npos) {
            std::string h = req.substr(0, hdr);
            for (auto& ch : h) if (ch >= 'A' && ch <= 'Z') ch = (char)(ch - 'A' + 'a');
            size_t cl = h.find("content-length:");
            need = hdr + 4 + (cl == std::string::npos ? 0 : (size_t)strtol(h.c_str() + cl + 15, nullptr, 10));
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
        ssize_t n = send(c, out.data() + o, out.size() - o, MSG_NOSIGNAL);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) break;
        o += (size_t)n;
    }
}
void serve(int c) {
    try {
        handle(c);
    } catch (const std::exception& e) {   // out of memory, or a fault in a service: drop this request only
        fprintf(stderr, "[weather] request failed: %s\n", e.what());
    }
    close(c);
}

uint16_t start() {
    if (const char* e = getenv("PURPLISH_WEATHER_PORT")) return (uint16_t)atoi(e);
    int s = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (s < 0) return 0;
    sockaddr_in a{};
    a.sin_family = AF_INET;
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    socklen_t l = sizeof a;
    if (bind(s, (sockaddr*)&a, sizeof a) < 0 || listen(s, 128) < 0 || getsockname(s, (sockaddr*)&a, &l) < 0) { close(s); return 0; }
    try {
        std::thread([s] {
            while (true) {
                int c = accept4(s, nullptr, nullptr, SOCK_CLOEXEC);
                if (c < 0) { if (errno == EINTR || errno == ECONNABORTED) continue; break; }
                try { std::thread(serve, c).detach(); } catch (const std::exception&) { close(c); }   // no host thread (app cap)
            }
        }).detach();
    } catch (const std::exception&) { close(s); return 0; }
    uint16_t port = ntohs(a.sin_port);
    fprintf(stderr, "[weather] stand-in server (Weather, Stocks, Maps) on 127.0.0.1:%u\n", port);
    return port;
}

}  // namespace

Report report(const std::string& city, double lat, double lon) {
    util::CLocale c_locale;
    return report_impl(city, lat, lon);
}

uint16_t port() {
    static const uint16_t p = enabled() ? start() : 0;
    return p;
}

}  // namespace net::weather
