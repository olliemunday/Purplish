// Stand-in for the iOS 6 Stocks app's data host (see stocks.h), off Apple hosts: the portable form of
// stocks.mm, which documents the request and reply XML. Data: Yahoo Finance's keyless JSON endpoints
// (v8 chart: quote + chart, v1 search: symbol search + news).
#include "net/stocks.h"
#include "net/net_util.h"
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <memory>
#include <mutex>
#include <utility>
#include <vector>

namespace net::stocks {
namespace {

using util::Json;
using util::count;
using util::field;
using util::is_num;
using util::item;
using util::num;
using util::str;
using util::to_ll;

bool log_on() {
    static const bool on = getenv("PURPLISH_WEATHER_LOG") || getenv("IOSUSER_WEATHER_LOG") ||
                           getenv("PURPLISH_NET_LOG") || getenv("IOSUSER_NET_LOG");
    return on;
}

Json fetch_json(const std::string& url) {
    util::Got g = util::get(url, "Mozilla/5.0", 15, 20);
    if (g.status != 200) {
        if (log_on()) fprintf(stderr, "[stocks] fetch %s failed: %s\n", url.c_str(), g.error.c_str());
        return {};
    }
    return util::parse(g.body);
}
std::string enc(const std::string& s) { return util::percent(s.c_str()); }
std::string el(const char* k, const std::string& v) { return std::string("<") + k + ">" + util::xml_escape(v) + "</" + k + ">"; }
std::string fmt(double v, int dp, bool sign = false) {
    char b[64];
    snprintf(b, sizeof b, sign ? "%+.*f" : "%.*f", dp, v);
    return b;
}

// v8 chart result (first entry), cached: quotes 60 s, charts 10 min. Null (never a null pointer) if none.
std::mutex g_mu;
std::map<std::string, std::pair<time_t, std::shared_ptr<const Json>>> g_cache;
const bool g_registered = (util::on_reset([] {
    std::lock_guard<std::mutex> g(g_mu);
    g_cache.clear();
}), true);

std::shared_ptr<const Json> chart(const std::string& sym, const char* range, const char* interval) {
    std::string key = sym + "|" + range + "|" + interval;
    int ttl = strcmp(range, "1d") ? 600 : 60;
    {
        std::lock_guard<std::mutex> g(g_mu);
        auto it = g_cache.find(key);
        if (it != g_cache.end() && util::now() - it->second.first < ttl) return it->second.second;
    }
    Json j = fetch_json("https://query1.finance.yahoo.com/v8/finance/chart/" + enc(sym) + "?range=" + range +
                        "&interval=" + interval + "&includePrePost=false");
    const Json& first = item(field(field(j, "chart"), "result"), 0);
    auto r = std::make_shared<const Json>(first.is_object() ? first : Json());
    if (r->is_object()) { std::lock_guard<std::mutex> g(g_mu); g_cache[key] = {util::now(), r}; }
    return r;
}
Json search(const std::string& q, int quotes, int news) {
    return fetch_json("https://query1.finance.yahoo.com/v1/finance/search?q=" + enc(q) + "&quotesCount=" +
                      std::to_string(quotes) + "&newsCount=" + std::to_string(news) + "&enableFuzzyQuery=false");
}

std::string wrap(const std::string& type, const std::string& list, const std::string& list_attrs = "") {
    return "<?xml version=\"1.0\" encoding=\"utf-8\"?><response><result type=\"" + type + "\" timestamp=\"" +
           std::to_string((long long)util::now()) + "\"><list" + list_attrs + ">" + list + "</list></result></response>";
}

// Element text, XML-unescaped and percent-decoded (getquotes sends "%5EDJI", the other queries "^DJI").
std::string unescape(const std::string& s) {
    std::string o;
    for (size_t i = 0; i < s.size(); i++) {
        if (s[i] == '%' && i + 2 < s.size() && isxdigit((unsigned char)s[i + 1]) && isxdigit((unsigned char)s[i + 2])) {
            o += (char)strtol(s.substr(i + 1, 2).c_str(), nullptr, 16);
            i += 2;
        } else if (s[i] == '&') {
            static const char* const kEnt[][2] = {{"&amp;", "&"}, {"&lt;", "<"}, {"&gt;", ">"}, {"&quot;", "\""}, {"&apos;", "'"}};
            bool hit = false;
            for (auto& e : kEnt)
                if (s.compare(i, strlen(e[0]), e[0]) == 0) { o += e[1]; i += strlen(e[0]) - 1; hit = true; break; }
            if (!hit) o += '&';
        } else o += s[i];
    }
    return o;
}
// Every <tag>text</tag>. By hand: std::regex in libstdc++ can overflow the stack on a long element.
std::vector<std::string> all(const std::string& body, const char* tag) {
    const std::string open = std::string("<") + tag + ">", close = std::string("</") + tag + ">";
    std::vector<std::string> v;
    for (size_t at = body.find(open); at != std::string::npos && v.size() < 200;) {
        size_t from = at + open.size(), lt = body.find('<', from);
        if (lt != std::string::npos && body.compare(lt, close.size(), close) == 0) {
            v.push_back(unescape(body.substr(from, lt - from)));
            at = body.find(open, lt + close.size());
        } else at = body.find(open, at + 1);
    }
    return v;
}
std::string one(const std::string& body, const char* tag) {
    auto v = all(body, tag);
    return v.empty() ? "" : v[0];
}

int places(const Json& meta) {   // decimals the quote is shown with
    const Json& hint = field(meta, "priceHint");
    int dp = is_num(hint) ? util::to_int(num(hint)) : 2;
    return dp < 0 || dp > 6 ? 2 : dp;
}
double previous(const Json& meta, double price) {
    const Json& p = field(meta, "previousClose");
    return is_num(p) ? num(p) : num(field(meta, "chartPreviousClose"), price);
}
bool in_session(const Json& meta) {
    const Json& reg = field(field(meta, "currentTradingPeriod"), "regular");
    double now = (double)util::now();
    return reg.is_object() && now >= num(field(reg, "start")) && now < num(field(reg, "end"));
}
const Json& first_quote(const Json& r) { return item(field(field(r, "indicators"), "quote"), 0); }
std::string first_open(const Json& r, int dp) {
    const Json& opens = field(first_quote(r), "open");
    for (size_t i = 0; i < count(opens); i++)
        if (is_num(item(opens, i))) return fmt(num(item(opens, i)), dp);
    return "";
}
std::string either(const Json& meta, const char* a, const char* b) {
    std::string s = str(field(meta, a));
    return s.empty() ? str(field(meta, b)) : s;
}

std::string quote(const std::string& sym) {
    auto r = chart(sym, "1d", "5m");
    const Json& m = field(*r, "meta");
    if (!m.is_object() || !is_num(field(m, "regularMarketPrice"))) return "";
    int dp = places(m);
    double price = num(field(m, "regularMarketPrice")), prev = previous(m, price);
    std::string name = str(field(m, "longName")), sname = str(field(m, "shortName"));
    if (name.empty()) name = sname.empty() ? sym : sname;
    if (sname.empty()) sname = name;
    std::string x = "<quote>" + el("symbol", sym) + el("name", name) + el("sname", sname) +
                    el("exchange", either(m, "fullExchangeName", "exchangeName")) +
                    el("status", in_session(m) ? "1" : "0") + el("price", fmt(price, dp)) + el("change", fmt(price - prev, dp, true));
    if (std::string open = first_open(*r, dp); !open.empty()) x += el("open", open);
    if (is_num(field(m, "regularMarketDayHigh"))) x += el("high", fmt(num(field(m, "regularMarketDayHigh")), dp));
    if (is_num(field(m, "regularMarketDayLow"))) x += el("low", fmt(num(field(m, "regularMarketDayLow")), dp));
    if (is_num(field(m, "regularMarketVolume"))) x += el("volume", str(field(m, "regularMarketVolume")));
    if (is_num(field(m, "fiftyTwoWeekLow")) && is_num(field(m, "fiftyTwoWeekHigh")))
        x += el("yearrange", fmt(num(field(m, "fiftyTwoWeekLow")), dp) + " - " + fmt(num(field(m, "fiftyTwoWeekHigh")), dp));
    x += el("link", "https://finance.yahoo.com/quote/" + enc(sym));
    return x + "</quote>";
}

std::string getquotes(const std::string& body) {
    std::string x;
    for (auto& s : all(body, "symbol")) x += quote(s);
    return wrap("getquotes", x);
}

std::string getsymbol(const std::string& body) {
    int n = (int)strtol(one(body, "count").c_str(), nullptr, 10);
    if (n <= 0 || n > 25) n = n > 25 ? 25 : 10;
    Json j = search(one(body, "phrase"), n, 0);
    const Json& quotes = field(j, "quotes");
    std::string x;
    for (size_t i = 0; i < count(quotes) && i < 100; i++) {
        const Json& q = item(quotes, i);
        if (str(field(q, "symbol")).empty()) continue;
        std::string ln = str(field(q, "longname")), sn = str(field(q, "shortname"));
        if (ln.empty()) ln = sn;
        if (sn.empty()) sn = ln;
        x += "<quote>" + el("symbol", str(field(q, "symbol"))) + el("name", ln) + el("sname", sn) +
             el("exchange", either(q, "exchDisp", "exchange")) + "</quote>";
    }
    return wrap("getsymbol", x);
}

std::string getchart(const std::string& body) {
    static const std::map<std::string, std::pair<const char*, const char*>> kRange = {
        {"1d", {"1d", "5m"}},  {"5d", {"5d", "15m"}}, {"1m", {"1mo", "1d"}}, {"3m", {"3mo", "1d"}},
        {"6m", {"6mo", "1d"}}, {"1y", {"1y", "1d"}},  {"2y", {"2y", "1wk"}},  {"5y", {"5y", "1wk"}},
        {"10y", {"10y", "1mo"}},
    };
    std::string sym = one(body, "symbol"), range = one(body, "range");
    auto it = kRange.find(range);
    if (it == kRange.end()) it = kRange.find("1d");
    auto r = chart(sym, it->second.first, it->second.second);
    const Json &m = field(*r, "meta"), &ts = field(*r, "timestamp"), &q0 = first_quote(*r);
    const Json &close = field(q0, "close"), &vol = field(q0, "volume");
    if (!m.is_object() || !ts.is_array() || !close.is_array() || !count(ts))
        return wrap("getchart", "", " count=\"0\"");
    std::string pts;
    size_t n = 0;
    for (size_t i = 0; i < count(ts) && i < count(close) && i < 100000; i++) {
        if (!is_num(item(close, i))) continue;
        pts += "<point timestamp=\"" + util::xml_escape(str(item(ts, i))) + "\" close=\"" + fmt(num(item(close, i)), 4) + "\" volume=\"" +
               (is_num(item(vol, i)) ? str(item(vol, i)) : std::string("0")) + "\"/>";
        n++;
    }
    long long open = to_ll(num(item(ts, 0))), shut = to_ll(num(item(ts, count(ts) - 1)));
    const Json& reg = field(field(m, "currentTradingPeriod"), "regular");
    if (range == "1d" && reg.is_object()) { open = to_ll(num(field(reg, "start"))); shut = to_ll(num(field(reg, "end"))); }
    std::string meta = "<meta>" + el("marketopen", std::to_string(open)) + el("marketclose", std::to_string(shut)) +
                       el("gmtoffset", std::to_string(to_ll(num(field(m, "gmtoffset"))))) + "</meta>";
    return wrap("getchart", meta + pts, " count=\"" + std::to_string(n) + "\"");
}

std::string getnews(const std::string& body) {
    std::string x;
    for (auto& s : all(body, "symbol")) {
        Json j = search(s, 0, 10);
        const Json& news = field(j, "news");
        for (size_t i = 0; i < count(news) && i < 100; i++) {
            const Json& n = item(news, i);
            if (str(field(n, "title")).empty()) continue;
            std::string title = str(field(n, "title")), pub = str(field(n, "publisher")), uuid = str(field(n, "uuid"));
            unsigned long long id = 1469598103934665603ULL;   // FNV-1a of the uuid: a stable number
            for (unsigned char c : uuid) id = (id ^ c) * 1099511628211ULL;
            id >>= 1;
            x += "<item>" + el("id", std::to_string(id)) + el("title", pub.empty() ? title : title + " (" + pub + ")") +
                 el("link", str(field(n, "link"))) + el("timestamp", str(field(n, "providerPublishTime"))) + "</item>";
        }
    }
    // NewsUpdater's SAX callbacks are a state machine: feed > list > item (feed outside list).
    return "<?xml version=\"1.0\" encoding=\"utf-8\"?><response><result type=\"getnews\"><feed><list>" + x +
           "</list></feed></result></response>";
}

// type="([a-z]+)"
std::string request_type(const std::string& body) {
    for (size_t at = body.find("type=\""); at != std::string::npos; at = body.find("type=\"", at + 1)) {
        size_t i = at + 6, j = i;
        while (j < body.size() && body[j] >= 'a' && body[j] <= 'z') j++;
        if (j > i && j < body.size() && body[j] == '"') return body.substr(i, j - i);
    }
    return "";
}

}  // namespace

Quote lookup(const std::string& phrase) {
    util::CLocale c_locale;
    Quote out;
    std::string p;
    for (char c : phrase) p += (char)tolower((unsigned char)c);
    static const std::map<std::string, const char*> kIndex = {
        {"dow", "^DJI"}, {"dow jones", "^DJI"}, {"the dow", "^DJI"}, {"nasdaq", "^IXIC"}, {"the nasdaq", "^IXIC"},
        {"s&p", "^GSPC"}, {"s&p 500", "^GSPC"}, {"s and p", "^GSPC"}, {"s and p 500", "^GSPC"}, {"the s&p", "^GSPC"},
        {"ftse", "^FTSE"}, {"ftse 100", "^FTSE"}, {"the ftse", "^FTSE"}, {"nikkei", "^N225"}, {"dax", "^GDAXI"},
        {"hang seng", "^HSI"}, {"russell 2000", "^RUT"}};
    std::string sym;
    auto ix = kIndex.find(p);
    if (ix != kIndex.end()) sym = ix->second;
    else {
        Json j = search(phrase, 6, 0);
        const Json& quotes = field(j, "quotes");
        for (size_t i = 0; i < count(quotes); i++) {
            const Json& q = item(quotes, i);
            if (str(field(q, "symbol")).empty()) continue;
            std::string t = str(field(q, "quoteType"));
            if (t == "EQUITY" || t == "ETF" || t == "INDEX" || t == "MUTUALFUND" || t == "CRYPTOCURRENCY") { sym = str(field(q, "symbol")); break; }
        }
    }
    if (sym.empty()) return out;
    auto r = chart(sym, "1d", "5m");
    const Json& m = field(*r, "meta");
    if (!m.is_object() || !is_num(field(m, "regularMarketPrice"))) return out;
    int dp = places(m);
    double price = num(field(m, "regularMarketPrice")), prev = previous(m, price);
    out.ok = true;
    out.symbol = sym;
    out.index = sym[0] == '^' || str(field(m, "instrumentType")) == "INDEX";
    out.name = either(m, "longName", "shortName");   // shortName: "TESCO PLC ORD 6 1/3P"
    if (out.name.empty()) out.name = sym;
    out.exchange = either(m, "fullExchangeName", "exchangeName");
    out.currency = str(field(m, "currency"));
    out.price_v = price, out.change_v = price - prev, out.pct_v = prev ? (price - prev) / prev * 100 : 0;
    out.price = fmt(price, dp), out.change = fmt(price - prev, dp, true), out.pct = fmt(out.pct_v, 2, true) + "%";
    out.open_now = in_session(m);
    out.open = first_open(*r, dp);
    if (is_num(field(m, "regularMarketDayHigh"))) out.high = fmt(num(field(m, "regularMarketDayHigh")), dp);
    if (is_num(field(m, "regularMarketDayLow"))) out.low = fmt(num(field(m, "regularMarketDayLow")), dp);
    if (is_num(field(m, "regularMarketVolume"))) out.volume = str(field(m, "regularMarketVolume"));
    if (is_num(field(m, "fiftyTwoWeekLow")) && is_num(field(m, "fiftyTwoWeekHigh")))
        out.yearrange = fmt(num(field(m, "fiftyTwoWeekLow")), dp) + " - " + fmt(num(field(m, "fiftyTwoWeekHigh")), dp);
    out.link = "https://finance.yahoo.com/quote/" + enc(sym);
    if (log_on()) fprintf(stderr, "[stocks] siri \"%s\" -> %s %s %s\n", phrase.c_str(), sym.c_str(), out.price.c_str(), out.pct.c_str());
    return out;
}

std::string answer(const std::string& body) {
    util::CLocale c_locale;
    std::string type = request_type(body);
    if (type == "getquotes") return getquotes(body);
    if (type == "getsymbol") return getsymbol(body);
    if (type == "getchart") return getchart(body);
    if (type == "getnews") return getnews(body);
    return wrap(type, "");
}

}  // namespace net::stocks
