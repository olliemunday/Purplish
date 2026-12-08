#pragma once
// Stand-in for the iOS 6 Weather app's data host. Weather.framework (6.1.3, WeatherApp-507.4.2) asks
// Yahoo YQL over plain HTTP: GET http://apple-mobile.query.yahooapis.com/v1/yql?q=... That host is gone
// (NXDOMAIN since 2019), so the app shows "Update failed". The guest's DNS answer for it is rewritten
// to kAddr (net.cpp dns_reply), and connects to kAddr:80 go to a small HTTP server on 127.0.0.1 that
// answers the YQL queries in the app's XML schema with Open-Meteo data (weather.mm, Apple hosts).
//   PURPLISH_WEATHER=0 (Mac: IOSUSER_WEATHER=0)  off: the host stays NXDOMAIN
//   PURPLISH_WEATHER_PORT=<n>                     use a server already listening on 127.0.0.1:<n>
//   PURPLISH_WEATHER_LOG=1                        log each request and reply size
// The same server answers the Stocks app (stocks.h): POST /dgw from iphone-wu.apple.com.
#include <cstdint>
#include <string>
#include <vector>

namespace net::weather {
constexpr uint32_t kAddr = 0xC6120050;   // 198.18.0.80 (RFC 2544 benchmark range: never a real host)
bool is_host(const std::string& name);    // lowercase dotted DNS name
bool enabled();
// Port of the stand-in server on 127.0.0.1 (starts it on first use); 0 if none.
uint16_t port();

// One place's weather for Siri (net/siri.mm), from the same Open-Meteo data. Celsius, km/h; condition codes are
// Yahoo's (0-47), as the Weather app and Siri's snippet use them. Blocking (host HTTPS).
struct Report {
    bool ok = false;
    std::string city, state, country, cc, location_id;   // location_id: this server's woeid for the place
    double lat = 0, lon = 0;
    long temp = 0, feels = 0, wind = 0, wind_deg = 0, humidity = 0;
    int code = 3200;
    bool day = true;
    std::string sunrise, sunset, observed;               // "HH:MM" local
    std::string tz;                                      // IANA zone id
    struct Day { int dow; long hi, lo, pop; int code; };   // dow 1 = Sunday; [0] is today
    struct Hour { int hour; long temp, pop; int code; };
    std::vector<Day> days;
    std::vector<Hour> hours;                             // next 24, from the current hour
};
// city empty: the place at lat / lon.
Report report(const std::string& city, double lat, double lon);
}  // namespace net::weather
