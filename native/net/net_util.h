// Helpers shared by the portable stand-in services (weather, stocks, maps, places, knowledge: the .cpp files,
// built off Apple). Fetching goes through plat/http.h and can be replaced by a test, as can the clock.
#pragma once
#include <nlohmann/json.hpp>
#include <clocale>
#include <cstdint>
#include <ctime>
#include <functional>
#include <string>
#if defined(__APPLE__)
#include <xlocale.h>
#endif

namespace net::util {

// --- fetching ---
// What the services send: no user, project or contact details.
inline constexpr const char* kAgent = "Mozilla/5.0";

struct Got {
    long status = 0;   // 0: no reply (transport failure, deadline, too large)
    std::string body, type, error;
};
// GET. stall_s: give up without progress; total_s: give up on the whole transfer. type: the media type
// without parameters. error: empty for a 200.
Got get(const std::string& url, int stall_s, int total_s);

using Transport = std::function<Got(const std::string& url)>;
void set_transport(Transport t);   // tests: replaces the network; {} restores it

// --- clock and caches ---
time_t now();
void set_clock(time_t fixed);      // tests: 0 restores the real clock
void on_reset(std::function<void()> clear);
void reset_caches();               // tests: forget every remembered reply

// --- JSON ---
// Servers are not trusted: nothing here throws on a missing field or a wrong type.
using Json = nlohmann::json;
Json parse(const std::string& text);                 // null when it is not valid JSON
const Json& field(const Json& obj, const char* key);  // null unless obj is an object with that key
const Json& item(const Json& arr, size_t i);          // null unless arr is an array that long
bool has_field(const Json& obj, const char* key);     // present, even when null
size_t count(const Json& arr);                        // 0 unless an array
std::string str(const Json& v);   // a string (up to any NUL) or a number as text; else ""
double num(const Json& v, double fallback = 0);       // number, boolean or a numeric string
bool is_num(const Json& v);                           // number or boolean

// Conversions that saturate (NaN: 0), as arm64 does, instead of being undefined.
long round_long(double v);
int to_int(double v);
long long to_ll(double v);

// --- time zones ---
// Read from the zone files, not through TZ: that is one setting for the whole process. The source is a
// directory of TZif files (default /usr/share/zoneinfo) or Android's one-file "tzdata" bundle.
void set_zone_source(const std::string& path);
struct Zone { long offset = 0; std::string abbr; };   // seconds east of UTC, "EST" or "+09"
// false for a name that is not a zone (it comes from a server).
bool zone_at(const std::string& name, time_t t, Zone& out);

// --- text ---
// Percent-encodes every byte that is not an ASCII letter, digit or one of `keep`.
std::string percent(const std::string& s, const char* keep = "");
std::string xml_escape(const std::string& s);

// Holds the calling thread in the "C" locale, so number and date formatting do not follow the host's.
class CLocale {
public:
    CLocale();
    ~CLocale();
    CLocale(const CLocale&) = delete;
private:
    locale_t old;
};

// --- protobuf wire format (maps, places) ---
void varint(std::string& o, uint64_t v);
void pb_varint(std::string& o, int field, uint64_t v);
void pb_bytes(std::string& o, int field, const std::string& v);
void pb_double(std::string& o, int field, double v);

}  // namespace net::util
