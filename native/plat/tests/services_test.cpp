// The portable stand-in services (net/weather, stocks, maps, places, knowledge .cpp) against replies.
//   services_test                                   short hand-written replies, then mutated copies of them
//   services_test run <cases> <store> [--record]    print each case's output from saved server replies;
//                                                   --record fetches what <store> lacks (network)
//   services_test mutate <cases> <store> <rounds>   the cases again with damaged copies of the replies
// <cases>: one per line, tab-separated: kind and arguments (see run_case). <store>: a directory with
// "index" lines "status <tab> file <tab> url". Build with -fsanitize=address,undefined for the damaged runs.
#include <cstdio>
#ifdef __APPLE__
int main() {
    puts("services_test: Linux only (Apple builds use the .mm services)");
    return 0;
}
#else
#include "net/knowledge.h"
#include "net/maps.h"
#include "net/net_util.h"
#include "net/stocks.h"
#include "net/weather.h"
#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <map>
#include <mutex>
#include <random>
#include <sstream>
#include <string>
#include <vector>

namespace net::weather {
bool enabled() { return true; }   // net.cpp owns this; the test does not link it
}

namespace {

using net::util::Got;
using net::util::Json;

constexpr time_t kClock = 1798000000;   // the time every run sees, so two runs print the same

std::vector<std::string> split(const std::string& s, char sep) {
    std::vector<std::string> v(1);
    for (char c : s)
        if (c == sep) v.emplace_back();
        else v.back() += c;
    return v;
}
std::string slurp(const std::string& path) {
    std::ifstream f(path, std::ios::binary);
    std::ostringstream o;
    o << f.rdbuf();
    return o.str();
}
std::string to_hex(const std::string& s) {
    static const char* d = "0123456789abcdef";
    std::string o;
    for (unsigned char c : s) o += d[c >> 4], o += d[c & 15];
    return o;
}
std::string from_hex(const std::string& s) {
    std::string o;
    for (size_t i = 0; i + 1 < s.size(); i += 2) o += (char)strtol(s.substr(i, 2).c_str(), nullptr, 16);
    return o;
}

// --- one request to the stand-in server, as the guest makes it ---
std::string http(const std::string& method, const std::string& target, const std::string& body) {
    uint16_t port = net::weather::port();
    int s = socket(AF_INET, SOCK_STREAM, 0);
    sockaddr_in a{};
    a.sin_family = AF_INET;
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    a.sin_port = htons(port);
    std::string reply;
    if (s >= 0 && port && connect(s, (sockaddr*)&a, sizeof a) == 0) {
        std::string out = method + " " + target + " HTTP/1.1\r\nHost: stand-in\r\nContent-Length: " + std::to_string(body.size()) + "\r\n\r\n" + body;
        for (size_t o = 0; o < out.size();) {
            ssize_t n = send(s, out.data() + o, out.size() - o, MSG_NOSIGNAL);
            if (n <= 0) break;
            o += (size_t)n;
        }
        char b[8192];
        for (ssize_t n; (n = recv(s, b, sizeof b, 0)) > 0;) reply.append(b, (size_t)n);
    }
    if (s >= 0) close(s);
    return reply;
}
std::string body_of(const std::string& reply) {
    size_t h = reply.find("\r\n\r\n");
    return h == std::string::npos ? "" : reply.substr(h + 4);
}

std::string show(const net::weather::Report& r) {
    std::ostringstream o;
    char ll[64];
    snprintf(ll, sizeof ll, "%.6f %.6f", r.lat, r.lon);
    o << "ok=" << r.ok << " city=" << r.city << " state=" << r.state << " country=" << r.country << " cc=" << r.cc
      << " id=" << r.location_id << " at=" << ll << " temp=" << r.temp << " feels=" << r.feels << " wind=" << r.wind
      << " deg=" << r.wind_deg << " hum=" << r.humidity << " code=" << r.code << " day=" << r.day << " rise=" << r.sunrise
      << " set=" << r.sunset << " obs=" << r.observed << " tz=" << r.tz << "\ndays:";
    for (auto& d : r.days) o << " " << d.dow << "/" << d.hi << "/" << d.lo << "/" << d.pop << "/" << d.code;
    o << "\nhours:";
    for (auto& h : r.hours) o << " " << h.hour << "/" << h.temp << "/" << h.pop << "/" << h.code;
    return o.str();
}
std::string show(const net::stocks::Quote& q) {
    std::ostringstream o;
    char v[128];
    snprintf(v, sizeof v, "%.6f %.6f %.6f", q.price_v, q.change_v, q.pct_v);
    o << "ok=" << q.ok << " index=" << q.index << " open_now=" << q.open_now << " " << q.symbol << "|" << q.name << "|" << q.exchange
      << "|" << q.currency << "|" << q.price << "|" << q.change << "|" << q.pct << "|" << q.open << "|" << q.high << "|" << q.low
      << "|" << q.volume << "|" << q.yearrange << "|" << q.link << " " << v;
    return o.str();
}

std::string run_case(const std::vector<std::string>& c) {
    const std::string& k = c[0];
    auto arg = [&](size_t i) { return i < c.size() ? c[i] : std::string(); };
    if (k == "yql") return body_of(http("GET", "/v1/yql?q=" + net::util::percent(arg(1)) + "&format=xml", ""));
    if (k == "report") return show(net::weather::report(arg(1), atof(arg(2).c_str()), atof(arg(3).c_str())));
    if (k == "stocks") return net::stocks::answer(arg(1));
    if (k == "dgw") return body_of(http("POST", "/dgw?imei=0&apptype=finance", arg(1)));
    if (k == "quote") return show(net::stocks::lookup(arg(1)));
    fprintf(stderr, "unknown case kind '%s'\n", k.c_str());
    exit(2);
}

std::vector<std::vector<std::string>> read_cases(const std::string& path) {
    std::vector<std::vector<std::string>> v;
    for (auto& line : split(slurp(path), '\n'))
        if (!line.empty() && line[0] != '#') v.push_back(split(line, '\t'));
    return v;
}

// --- replies ---
std::mutex g_mu;
struct Store {
    std::string dir;
    bool record = false;
    std::map<std::string, std::pair<long, std::string>> replies;   // url -> (status, body)
    std::vector<std::string> missing;
    void load() {
        for (auto& line : split(slurp(dir + "/index"), '\n')) {
            auto f = split(line, '\t');
            if (f.size() == 3) replies[f[2]] = {atol(f[0].c_str()), slurp(dir + "/" + f[1])};
        }
    }
    void add(const std::string& url, long status, const std::string& body) {
        std::string name = "r" + std::to_string(replies.size());
        std::ofstream(dir + "/" + name, std::ios::binary) << body;
        std::ofstream(dir + "/index", std::ios::app) << status << "\t" << name << "\t" << url << "\n";
        replies[url] = {status, body};
    }
} g_store;

void use_store() {
    net::util::set_transport([](const std::string& url) -> Got {
        std::lock_guard<std::mutex> l(g_mu);
        auto it = g_store.replies.find(url);
        if (it == g_store.replies.end() && g_store.record) {
            sleep(1);   // be gentle with the servers
            net::util::set_transport({});
            Got live = net::util::get(url, 15, 20);
            use_store();
            fprintf(stderr, "fetched %ld %zu bytes %s %s\n", live.status, live.body.size(), url.c_str(), live.error.c_str());
            if (live.status) g_store.add(url, live.status, live.body);
            return live;
        }
        if (it == g_store.replies.end()) {
            g_store.missing.push_back(url);
            return {404, "", "", ""};
        }
        return {it->second.first, it->second.second, "", ""};
    });
}

// --- damage ---
struct Mutator {
    std::mt19937 rng;
    size_t damaged = 0;
    unsigned pick(unsigned n) { return (unsigned)(rng() % n); }
    Json odd_value() {
        switch (pick(14)) {
            case 0: return nullptr;
            case 1: return "";
            case 2: return "not a number";
            case 3: return 1e308;
            case 4: return -1e308;
            case 5: return 9223372036854775807LL;
            case 6: return 18446744073709551615ULL;
            case 7: return -1;
            case 8: return true;
            case 9: return Json::array();
            case 10: return Json::object();
            case 11: return Json::array({nullptr, "x", 1e300, Json::object()});
            case 12: return std::string(20000, pick(2) ? 'A' : '<');
            default: return std::string("T%T %V\"'<&>\n\0z", 13);
        }
    }
    void walk(Json& j, unsigned rate) {
        if (pick(rate) == 0) { j = odd_value(); return; }
        if (j.is_object()) {
            for (auto it = j.begin(); it != j.end();)
                if (pick(rate) == 0) it = j.erase(it);
                else walk(*it, rate), ++it;
        } else if (j.is_array()) {
            if (!j.empty() && pick(rate) == 0) j.erase(j.begin() + pick((unsigned)j.size()), j.end());
            for (auto& e : j) walk(e, rate);
        }
    }
    std::string operator()(const std::string& body) {
        damaged++;
        Json j = net::util::parse(body);
        unsigned how = pick(10);
        if (how < 6 && !j.is_null()) {
            walk(j, how < 3 ? 40 : how < 5 ? 12 : 4);
            return j.dump(-1, ' ', false, Json::error_handler_t::replace);
        }
        std::string s = body;
        if (s.empty()) return s;
        switch (how) {
            case 6: s.resize(pick((unsigned)s.size())); break;                                   // cut off
            case 7: for (int i = 0; i < 8; i++) s[pick((unsigned)s.size())] = (char)rng(); break;   // noise, bad UTF-8
            case 8: s.insert(pick((unsigned)s.size()), "\xff\xfe\xc0\x80"); break;
            default: s = pick(2) ? std::string(100000, '[') : "{\"results\":1e999999}"; break;
        }
        return s;
    }
};

// Run every case `rounds` times with each reply damaged on the way in. Returns the number of replies damaged.
size_t damaged_runs(const std::vector<std::vector<std::string>>& cases, int rounds) {
    Mutator m{std::mt19937(12345)};
    net::util::set_transport([&](const std::string& url) -> Got {
        std::lock_guard<std::mutex> l(g_mu);
        auto it = g_store.replies.find(url);
        std::string body;
        if (it != g_store.replies.end()) body = it->second.second;
        else   // a URL made from a damaged reply: answer with another reply of the same host
            for (auto& r : g_store.replies)
                if (r.first.compare(0, 24, url, 0, 24) == 0) { body = r.second.second; if (m.pick(3) == 0) break; }
        return {200, m(body), "image/png", ""};
    });
    for (int r = 0; r < rounds; r++)
        for (auto& c : cases) {
            net::util::reset_caches();   // else the damaged replies are never read
            run_case(c);
        }
    return m.damaged;
}

// --- hand-written replies, in the shape the servers send ---
const char* kGeo = R"({"results":[{"id":2643743,"name":"London","latitude":51.50853,"longitude":-0.12574,"country_code":"GB","country":"United Kingdom","admin1":"England","timezone":"Europe/London"}]})";
const char* kForecast = R"({"utc_offset_seconds":32400,"timezone":"Asia/Tokyo",
"current":{"time":"2026-12-23T13:45","temperature_2m":9.4,"apparent_temperature":6.5,"weather_code":2,"wind_speed_10m":11.6,"wind_direction_10m":315,"relative_humidity_2m":48,"is_day":1},
"hourly":{"time":["2026-12-23T13:00","2026-12-23T14:00"],"temperature_2m":[9.5,10.2],"weather_code":[61,3],"precipitation_probability":[80,null],"is_day":[1,0]},
"daily":{"time":["2026-12-23","2026-12-24","2026-12-25","2026-12-26","2026-12-27","2026-12-28","2026-12-29"],"weather_code":[0,1,2,3,45,95,71],
"temperature_2m_max":[10.5,11,12,13,14,15,16],"temperature_2m_min":[-0.5,0,1,2,3,4,5],"precipitation_probability_max":[0,10,20,30,40,50,60],
"sunrise":["2026-12-23T06:49"],"sunset":["2026-12-23T16:34"]}})";
const char* kChart = R"({"chart":{"result":[{"meta":{"currency":"USD","symbol":"AAPL","longName":"Apple Inc.","shortName":"Apple","fullExchangeName":"NasdaqGS","instrumentType":"EQUITY",
"regularMarketPrice":250.5,"previousClose":248.0,"regularMarketDayHigh":251.25,"regularMarketDayLow":247.1,"regularMarketVolume":31000000,"fiftyTwoWeekLow":169.21,"fiftyTwoWeekHigh":288.62,
"priceHint":2,"gmtoffset":-18000,"currentTradingPeriod":{"regular":{"start":1797000000,"end":1799000000}}},
"timestamp":[1797000000,1797000300,1797000600],"indicators":{"quote":[{"open":[null,248.5,249.0],"close":[248.25,null,250.5],"volume":[1000,null,3000]}]}}]}})";
const char* kSearch = R"({"quotes":[{"symbol":"AAPL","longname":"Apple Inc.","shortname":"Apple","exchDisp":"NASDAQ","exchange":"NMS","quoteType":"EQUITY"}],
"news":[{"uuid":"abc","title":"Apple & <friends>","publisher":"Wire","link":"https://example.com/a?b=1&c=2","providerPublishTime":1797000000}]})";

int g_failures = 0;
void expect(const std::string& what, const std::string& got, const char* want) {
    if (got.find(want) != std::string::npos) return;
    g_failures++;
    printf("FAIL %s: no '%s' in\n%s\n", what.c_str(), want, got.c_str());
}

void add_samples() {
    auto add = [](const std::string& url, const char* body) { g_store.replies[url] = {200, body}; };
    add("https://geocoding-api.open-meteo.com/v1/search?name=London&count=1&language=en&format=json", kGeo);
    add("https://geocoding-api.open-meteo.com/v1/search?name=London&count=10&language=en&format=json", kGeo);
    add("https://api.open-meteo.com/v1/forecast?sample", kForecast);
    add("https://query1.finance.yahoo.com/v8/finance/chart/sample", kChart);
    add("https://query1.finance.yahoo.com/v1/finance/search?sample", kSearch);
}
// The samples are served by host and path, whatever the query says.
void use_samples() {
    net::util::set_transport([](const std::string& url) -> Got {
        auto has = [&](const char* s) { return url.find(s) != std::string::npos; };
        const char* body = has("/v1/forecast?") ? kForecast : has("/finance/chart/") ? kChart : has("/finance/search?") ? kSearch
                           : has("/v1/search?") ? kGeo : has("reverse-geocode") ? R"({"city":"","locality":"Shibuya"})" : nullptr;
        if (!body) return {404, "", "", ""};
        return {200, body, "application/json", ""};
    });
}

std::vector<std::vector<std::string>> sample_cases() {
    return {
        {"yql", "select * from partner.weather.locations where query=\"London\" and lang=\"en-GB\""},
        {"yql", "select * from partner.weather.locations where query='London' limit 1"},
        {"yql", "select * from yql.query.multi where queries=\"select * from partner.weather.forecasts where woeid=1118370 or woeid = '44418'; x\""},
        {"yql", "select * from yql.query.multi where queries=\"select * from partner.weather.forecasts where lat=35.69 and lon=139.69; x\""},
        {"yql", "select * from partner.weather.forecasts where (woeid in (2388327, 2459115)) and unit='c'"},
        {"yql", "select * from partner.weather.forecasts where lat=-33.45 and lon=-70.67"},
        {"yql", "nonsense"},
        {"report", "London", "0", "0"},
        {"report", "", "35.69", "139.69"},
        {"stocks", "<request><query type=\"getquotes\"><list><symbol>AAPL</symbol><symbol>%5EDJI</symbol></list></query></request>"},
        {"stocks", "<request><query type=\"getsymbol\"><phrase>app&amp;le</phrase><count>5</count></query></request>"},
        {"stocks", "<request><query type=\"getchart\"><symbol>AAPL</symbol><range>1d</range></query></request>"},
        {"stocks", "<request><query type=\"getchart\"><symbol>AAPL</symbol><range>1y</range></query></request>"},
        {"stocks", "<request><query type=\"getnews\"><list><symbol>AAPL</symbol></list></query></request>"},
        {"dgw", "<request><query type=\"getquotes\"><list><symbol>AAPL</symbol></list></query></request>"},
        {"quote", "apple"},
        {"quote", "The Dow"},
    };
}

void sample_checks() {
    use_samples();
    auto one = [](std::vector<std::string> c) { net::util::reset_caches(); return run_case(c); };
    auto cases = sample_cases();
    expect("city search", one(cases[0]), "<location woeid=\"1002643743\" city=\"London\" country=\"United Kingdom\" countryAbbr=\"GB\" state=\"England\"");
    expect("city search, limit 1", one(cases[1]), "<results><location woeid=\"1002643743\"/></results></query>");
    std::string f = one(cases[2]);
    expect("forecast", f, "<currently temp=\"9\" time24=\"13:45\" timezone=\"GMT+9\" sunrise24=\"06:49\" sunset24=\"16:34\"");
    expect("forecast days", f, "<day dayOfWeek=\"4\" poP=\"0\"><temp high=\"11\" low=\"-1\"/><condition code=\"32\"/></day>");
    expect("forecast hours", f, "<hour time24=\"14:00\"><condition temp=\"10\" code=\"26\" poP=\"0\"/></hour>");
    expect("forecast city", f, "city=\"London\"");
    expect("local forecast", one(cases[3]), "woeid=\"1");
    expect("woeid in", one(cases[4]), "city=\"New York\"");
    expect("woeid for a location", one(cases[5]), "<location woeid=\"1");
    expect("unknown query", one(cases[6]), "<results/></query>");
    expect("report", one(cases[7]), "ok=1 city=London state=England country=United Kingdom cc=GB id=1002643743");
    expect("report days", one(cases[7]), "days: 4/11/-1/0/32 5/11/0/10/34");
    expect("report here", one(cases[8]), "city=Shibuya");
    std::string q = one(cases[9]);
    expect("quotes", q, "<symbol>AAPL</symbol><name>Apple Inc.</name><sname>Apple</sname><exchange>NasdaqGS</exchange><status>1</status><price>250.50</price><change>+2.50</change>");
    expect("quotes open, volume", q, "<open>248.50</open><high>251.25</high><low>247.10</low><volume>31000000</volume><yearrange>169.21 - 288.62</yearrange>");
    expect("percent-decoded symbol", q, "<link>https://finance.yahoo.com/quote/%5EDJI</link>");
    expect("symbol search", one(cases[10]), "<quote><symbol>AAPL</symbol><name>Apple Inc.</name><sname>Apple</sname><exchange>NASDAQ</exchange></quote>");
    expect("day chart", one(cases[11]), "<list count=\"2\"><meta><marketopen>1797000000</marketopen><marketclose>1799000000</marketclose><gmtoffset>-18000</gmtoffset></meta><point timestamp=\"1797000000\" close=\"248.2500\" volume=\"1000\"/>");
    expect("year chart", one(cases[12]), "<marketclose>1797000600</marketclose>");
    expect("news", one(cases[13]), "<title>Apple &amp; &lt;friends&gt; (Wire)</title>");
    expect("server POST", one(cases[14]), "<result type=\"getquotes\"");
    expect("quote", one(cases[15]), "ok=1 index=0 open_now=1 AAPL|Apple Inc.|NasdaqGS|USD|250.50|+2.50|+1.01%");
    expect("index quote", one(cases[16]), "ok=1 index=1 open_now=1 ^DJI|");

    // Failed and empty replies take the fallbacks.
    net::util::set_transport([](const std::string&) -> Got { return {500, "", "", ""}; });
    expect("no forecast", one(cases[2]), "<results><results></results><results></results></results>");
    expect("no search", one(cases[0]), "<results></results></query>");
    expect("no report", one(cases[7]), "ok=0 ");
    expect("no quotes", one(cases[9]), "<list></list>");
    expect("no chart", one(cases[11]), "<list count=\"0\"></list>");
    expect("no quote", one(cases[15]), "ok=0 ");

    // A megabyte of request must not exhaust a stack.
    use_samples();
    const std::string big(1 << 20, 'a');
    one({"stocks", "<request><query type=\"getquotes\"><list><symbol>" + big + "</symbol></list></query></request>"});
    one({"stocks", "type=\"" + big});
    one({"yql", "select * from partner.weather.locations where query=\"" + big + "\""});
    net::util::reset_caches();
    http("GET", "/v1/yql?q=woeid=" + std::string(300000, '9'), "");
    http("POST", "/v1/yql", "q=" + std::string(2 << 20, '%'));
    expect("server alive", one(cases[6]), "<results/></query>");
}

int self_test() {
    sample_checks();
    printf("samples: %s\n", g_failures ? "FAILED" : "pass");
    add_samples();
    size_t n = damaged_runs(sample_cases(), 100);
    printf("damaged replies read: %zu, none fatal\n", n);
    return g_failures ? 1 : 0;
}

}  // namespace

int main(int argc, char** argv) {
    unsetenv("PURPLISH_WEATHER_PORT");
    net::util::set_clock(kClock);
    setvbuf(stdout, nullptr, _IOLBF, 0);
    std::string mode = argc > 1 ? argv[1] : "";
    if (mode.empty()) return self_test();
    if (argc < 4) { fprintf(stderr, "usage: services_test [run <cases> <store> [--record] | mutate <cases> <store> <rounds>]\n"); return 2; }
    auto cases = read_cases(argv[2]);
    g_store.dir = argv[3];
    mkdir(g_store.dir.c_str(), 0700);
    g_store.load();
    if (mode == "mutate") {
        size_t n = damaged_runs(cases, argc > 4 ? atoi(argv[4]) : 100);
        printf("%zu cases, damaged replies read: %zu, none fatal\n", cases.size(), n);
        return 0;
    }
    g_store.record = argc > 4 && !strcmp(argv[4], "--record");
    use_store();
    for (size_t i = 0; i < cases.size(); i++) {
        net::util::reset_caches();
        std::string out = run_case(cases[i]);
        printf("### %zu %s %s\n", i, cases[i][0].c_str(), cases[i].size() > 1 ? cases[i][1].substr(0, 100).c_str() : "");
        fwrite(out.data(), 1, out.size(), stdout);
        printf("\n");
    }
    for (auto& u : g_store.missing) fprintf(stderr, "no saved reply for %s\n", u.c_str());
    return 0;
}
#endif
