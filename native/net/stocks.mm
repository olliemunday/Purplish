// Stand-in for the iOS 6 Stocks app's data host (see stocks.h). Apple hosts only (NSURLSession,
// NSJSONSerialization). Data: Yahoo Finance's keyless JSON endpoints (v8 chart: quote + chart,
// v1 search: symbol search + news).
//
// Stocks.framework (10B329 shared cache) POSTs text/xml to http://iphone-wu.apple.com/dgw?imei=..&apptype=finance:
//   <request devtype=.. app="YGoiPhoneClient" api="finance" ..><query id=".." timestamp="0" type="T">..</query></request>
//   T = getquotes  <list><symbol>S</symbol>..</list><parts>..</parts>
//       getsymbol  <phrase>P</phrase><count>N</count><offset>0</offset>
//       getchart   <symbol>S</symbol><range>1d|5d|1m|3m|6m|1y|2y|5y|10y</range>
//       getnews    <list><symbol>S</symbol></list>
// The replies are parsed with libxml2 SAX callbacks that only look at element names (response, result
// and list are skipped), so nesting is loose:
//   getquotes  quote > symbol name sname exchange status(int: market open) price change open high low
//                      volume averagedailyvolume marketcap(n[TBM]) peratio dividendyield
//                      yearrange("lo - hi") link realtimets realtimeprice realtimechange   (child text)
//              marketcap is read with characterAtIndex:(length-1) unguarded: never send it empty.
//              A symbol not in the request list is dropped.
//   getsymbol  quote > symbol name sname exchange
//   getchart   list@count (allocates the points) > meta > marketopen marketclose gmtoffset (text; both
//              open and close or the chart fails) ; point@timestamp,close,volume  (at most count)
//   getnews    feed > list > item > id(number) title("Headline (Source)") summary link timestamp
//              (a state machine: this nesting exactly)
#include "net/stocks.h"
#import <Foundation/Foundation.h>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <map>
#include <mutex>
#include <regex>
#include <vector>

namespace net::stocks {
namespace {

bool log_on() {
    static const bool on = getenv("PURPLISH_WEATHER_LOG") || getenv("IOSUSER_WEATHER_LOG") ||
                           getenv("PURPLISH_NET_LOG") || getenv("IOSUSER_NET_LOG");
    return on;
}

NSData* fetch(NSString* url) {
    static NSURLSession* session = [] {
        NSURLSessionConfiguration* c = [NSURLSessionConfiguration ephemeralSessionConfiguration];
        c.timeoutIntervalForRequest = 15;
        c.HTTPAdditionalHeaders = @{@"User-Agent": @"Mozilla/5.0"};   // Yahoo refuses unknown agents
        return [NSURLSession sessionWithConfiguration:c];
    }();
    __block NSData* out = nil;
    dispatch_semaphore_t sem = dispatch_semaphore_create(0);
    [[session dataTaskWithURL:[NSURL URLWithString:url] completionHandler:^(NSData* d, NSURLResponse* r, NSError* e) {
        if (!e && [(NSHTTPURLResponse*)r statusCode] == 200) out = d;
        else if (log_on()) fprintf(stderr, "[stocks] fetch %s failed: %s\n", url.UTF8String,
                                   e ? e.localizedDescription.UTF8String : [NSString stringWithFormat:@"HTTP %ld", (long)[(NSHTTPURLResponse*)r statusCode]].UTF8String);
        dispatch_semaphore_signal(sem);
    }] resume];
    dispatch_semaphore_wait(sem, dispatch_time(DISPATCH_TIME_NOW, 20 * NSEC_PER_SEC));
    return out;
}
NSString* enc(const std::string& s) {
    return [@(s.c_str()) stringByAddingPercentEncodingWithAllowedCharacters:NSCharacterSet.alphanumericCharacterSet];
}
std::string str(id v) {
    if ([v isKindOfClass:NSString.class]) return ((NSString*)v).UTF8String;
    if ([v isKindOfClass:NSNumber.class]) return ((NSNumber*)v).stringValue.UTF8String;
    return "";
}
bool has(id v) { return [v isKindOfClass:NSNumber.class]; }
double num(id v, double d = 0) { return [v respondsToSelector:@selector(doubleValue)] ? [v doubleValue] : d; }
std::string esc(const std::string& s) {
    std::string o;
    for (char c : s) {
        if (c == '&') o += "&amp;"; else if (c == '<') o += "&lt;"; else if (c == '>') o += "&gt;";
        else if (c == '"') o += "&quot;"; else o += c;
    }
    return o;
}
std::string el(const char* k, const std::string& v) { return std::string("<") + k + ">" + esc(v) + "</" + k + ">"; }
std::string fmt(double v, int dp, bool sign = false) {
    char b[64];
    snprintf(b, sizeof b, sign ? "%+.*f" : "%.*f", dp, v);
    return b;
}

// v8 chart result (first entry), cached: quotes 60 s, charts 10 min.
std::mutex g_mu;
std::map<std::string, std::pair<time_t, NSDictionary*>> g_cache;
NSDictionary* chart(const std::string& sym, const char* range, const char* interval) {
    std::string key = sym + "|" + range + "|" + interval;
    int ttl = strcmp(range, "1d") ? 600 : 60;
    {
        std::lock_guard<std::mutex> g(g_mu);
        auto it = g_cache.find(key);
        if (it != g_cache.end() && time(nullptr) - it->second.first < ttl) return it->second.second;
    }
    NSData* d = fetch([NSString stringWithFormat:@"https://query1.finance.yahoo.com/v8/finance/chart/%@?range=%s&interval=%s&includePrePost=false",
                                                 enc(sym), range, interval]);
    NSDictionary* j = d ? [NSJSONSerialization JSONObjectWithData:d options:0 error:nil] : nil;
    NSDictionary* r = nil;
    if ([j isKindOfClass:NSDictionary.class]) {
        NSArray* a = j[@"chart"][@"result"];
        if ([a isKindOfClass:NSArray.class] && a.count && [a[0] isKindOfClass:NSDictionary.class]) r = a[0];
    }
    if (r) { std::lock_guard<std::mutex> g(g_mu); g_cache[key] = {time(nullptr), r}; }
    return r;
}
NSDictionary* search(const std::string& q, int quotes, int news) {
    NSData* d = fetch([NSString stringWithFormat:@"https://query1.finance.yahoo.com/v1/finance/search?q=%@&quotesCount=%d&newsCount=%d&enableFuzzyQuery=false",
                                                 enc(q), quotes, news]);
    NSDictionary* j = d ? [NSJSONSerialization JSONObjectWithData:d options:0 error:nil] : nil;
    return [j isKindOfClass:NSDictionary.class] ? j : nil;
}

std::string wrap(const std::string& type, const std::string& list, const std::string& list_attrs = "") {
    return "<?xml version=\"1.0\" encoding=\"utf-8\"?><response><result type=\"" + type + "\" timestamp=\"" +
           std::to_string((long long)time(nullptr)) + "\"><list" + list_attrs + ">" + list + "</list></result></response>";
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
std::vector<std::string> all(const std::string& body, const char* tag) {
    std::vector<std::string> v;
    std::regex re(std::string("<") + tag + ">([^<]*)</" + tag + ">");
    for (auto it = std::sregex_iterator(body.begin(), body.end(), re); it != std::sregex_iterator(); ++it) v.push_back(unescape((*it)[1]));
    return v;
}
std::string one(const std::string& body, const char* tag) {
    auto v = all(body, tag);
    return v.empty() ? "" : v[0];
}

std::string quote(const std::string& sym) {
    NSDictionary* r = chart(sym, "1d", "5m");
    NSDictionary* m = r[@"meta"];
    if (![m isKindOfClass:NSDictionary.class] || !has(m[@"regularMarketPrice"])) return "";
    int dp = has(m[@"priceHint"]) ? [m[@"priceHint"] intValue] : 2;
    if (dp < 0 || dp > 6) dp = 2;
    double price = num(m[@"regularMarketPrice"]);
    double prev = has(m[@"previousClose"]) ? num(m[@"previousClose"]) : num(m[@"chartPreviousClose"], price);
    std::string name = str(m[@"longName"]), sname = str(m[@"shortName"]);
    if (name.empty()) name = sname.empty() ? sym : sname;
    if (sname.empty()) sname = name;
    NSDictionary* reg = m[@"currentTradingPeriod"][@"regular"];
    double now = (double)time(nullptr);
    bool open = [reg isKindOfClass:NSDictionary.class] && now >= num(reg[@"start"]) && now < num(reg[@"end"]);
    std::string x = "<quote>" + el("symbol", sym) + el("name", name) + el("sname", sname) +
                    el("exchange", str(m[@"fullExchangeName"]).empty() ? str(m[@"exchangeName"]) : str(m[@"fullExchangeName"])) +
                    el("status", open ? "1" : "0") + el("price", fmt(price, dp)) + el("change", fmt(price - prev, dp, true));
    NSArray* opens = nil;
    NSArray* q = r[@"indicators"][@"quote"];
    if ([q isKindOfClass:NSArray.class] && q.count) opens = q[0][@"open"];
    if ([opens isKindOfClass:NSArray.class])
        for (id o in opens) if (has(o)) { x += el("open", fmt(num(o), dp)); break; }
    if (has(m[@"regularMarketDayHigh"])) x += el("high", fmt(num(m[@"regularMarketDayHigh"]), dp));
    if (has(m[@"regularMarketDayLow"])) x += el("low", fmt(num(m[@"regularMarketDayLow"]), dp));
    if (has(m[@"regularMarketVolume"])) x += el("volume", str(m[@"regularMarketVolume"]));
    if (has(m[@"fiftyTwoWeekLow"]) && has(m[@"fiftyTwoWeekHigh"]))
        x += el("yearrange", fmt(num(m[@"fiftyTwoWeekLow"]), dp) + " - " + fmt(num(m[@"fiftyTwoWeekHigh"]), dp));
    x += el("link", "https://finance.yahoo.com/quote/" + std::string(enc(sym).UTF8String));
    return x + "</quote>";
}

std::string getquotes(const std::string& body) {
    std::string x;
    for (auto& s : all(body, "symbol")) x += quote(s);
    return wrap("getquotes", x);
}

std::string getsymbol(const std::string& body) {
    int n = atoi(one(body, "count").c_str());
    if (n <= 0 || n > 25) n = n > 25 ? 25 : 10;
    NSDictionary* j = search(one(body, "phrase"), n, 0);
    std::string x;
    for (NSDictionary* q in j[@"quotes"]) {
        if (![q isKindOfClass:NSDictionary.class] || str(q[@"symbol"]).empty()) continue;
        std::string ln = str(q[@"longname"]), sn = str(q[@"shortname"]);
        if (ln.empty()) ln = sn;
        if (sn.empty()) sn = ln;
        x += "<quote>" + el("symbol", str(q[@"symbol"])) + el("name", ln) + el("sname", sn) +
             el("exchange", str(q[@"exchDisp"]).empty() ? str(q[@"exchange"]) : str(q[@"exchDisp"])) + "</quote>";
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
    NSDictionary* r = chart(sym, it->second.first, it->second.second);
    NSDictionary* m = r[@"meta"];
    NSArray* ts = r[@"timestamp"];
    NSArray* q = r[@"indicators"][@"quote"];
    NSDictionary* q0 = [q isKindOfClass:NSArray.class] && q.count ? q[0] : nil;
    NSArray* close = q0[@"close"];
    NSArray* vol = q0[@"volume"];
    if (![m isKindOfClass:NSDictionary.class] || ![ts isKindOfClass:NSArray.class] || ![close isKindOfClass:NSArray.class] || !ts.count)
        return wrap("getchart", "", " count=\"0\"");
    std::string pts;
    size_t n = 0;
    for (NSUInteger i = 0; i < ts.count && i < close.count; i++) {
        if (!has(close[i])) continue;
        pts += "<point timestamp=\"" + str(ts[i]) + "\" close=\"" + fmt(num(close[i]), 4) + "\" volume=\"" +
               ([vol isKindOfClass:NSArray.class] && i < vol.count && has(vol[i]) ? str(vol[i]) : std::string("0")) + "\"/>";
        n++;
    }
    long long open = (long long)num(ts.firstObject), shut = (long long)num(ts.lastObject);
    NSDictionary* reg = m[@"currentTradingPeriod"][@"regular"];
    if (range == "1d" && [reg isKindOfClass:NSDictionary.class]) { open = (long long)num(reg[@"start"]); shut = (long long)num(reg[@"end"]); }
    std::string meta = "<meta>" + el("marketopen", std::to_string(open)) + el("marketclose", std::to_string(shut)) +
                       el("gmtoffset", std::to_string((long long)num(m[@"gmtoffset"]))) + "</meta>";
    return wrap("getchart", meta + pts, " count=\"" + std::to_string(n) + "\"");
}

std::string getnews(const std::string& body) {
    std::string x;
    for (auto& s : all(body, "symbol")) {
        NSDictionary* j = search(s, 0, 10);
        for (NSDictionary* n in j[@"news"]) {
            if (![n isKindOfClass:NSDictionary.class] || str(n[@"title"]).empty()) continue;
            std::string title = str(n[@"title"]), pub = str(n[@"publisher"]), uuid = str(n[@"uuid"]);
            unsigned long long id = 1469598103934665603ULL;   // FNV-1a of the uuid: a stable number
            for (unsigned char c : uuid) id = (id ^ c) * 1099511628211ULL;
            id >>= 1;
            x += "<item>" + el("id", std::to_string(id)) + el("title", pub.empty() ? title : title + " (" + pub + ")") +
                 el("link", str(n[@"link"])) + el("timestamp", str(n[@"providerPublishTime"])) + "</item>";
        }
    }
    // NewsUpdater's SAX callbacks are a state machine: feed > list > item (feed outside list).
    return "<?xml version=\"1.0\" encoding=\"utf-8\"?><response><result type=\"getnews\"><feed><list>" + x +
           "</list></feed></result></response>";
}

}  // namespace

Quote lookup(const std::string& phrase) {
    Quote out;
    @autoreleasepool {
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
            NSDictionary* j = search(phrase, 6, 0);
            for (NSDictionary* q in j[@"quotes"]) {
                if (![q isKindOfClass:NSDictionary.class] || str(q[@"symbol"]).empty()) continue;
                std::string t = str(q[@"quoteType"]);
                if (t == "EQUITY" || t == "ETF" || t == "INDEX" || t == "MUTUALFUND" || t == "CRYPTOCURRENCY") { sym = str(q[@"symbol"]); break; }
            }
        }
        if (sym.empty()) return out;
        NSDictionary* r = chart(sym, "1d", "5m");
        NSDictionary* m = r[@"meta"];
        if (![m isKindOfClass:NSDictionary.class] || !has(m[@"regularMarketPrice"])) return out;
        int dp = has(m[@"priceHint"]) ? [m[@"priceHint"] intValue] : 2;
        if (dp < 0 || dp > 6) dp = 2;
        double price = num(m[@"regularMarketPrice"]);
        double prev = has(m[@"previousClose"]) ? num(m[@"previousClose"]) : num(m[@"chartPreviousClose"], price);
        out.ok = true;
        out.symbol = sym;
        out.index = sym[0] == '^' || str(m[@"instrumentType"]) == "INDEX";
        out.name = str(m[@"longName"]).empty() ? str(m[@"shortName"]) : str(m[@"longName"]);   // shortName: "TESCO PLC ORD 6 1/3P"
        if (out.name.empty()) out.name = sym;
        out.exchange = str(m[@"fullExchangeName"]).empty() ? str(m[@"exchangeName"]) : str(m[@"fullExchangeName"]);
        out.currency = str(m[@"currency"]);
        out.price_v = price, out.change_v = price - prev, out.pct_v = prev ? (price - prev) / prev * 100 : 0;
        out.price = fmt(price, dp), out.change = fmt(price - prev, dp, true), out.pct = fmt(out.pct_v, 2, true) + "%";
        NSDictionary* reg = m[@"currentTradingPeriod"][@"regular"];
        double now = (double)time(nullptr);
        out.open_now = [reg isKindOfClass:NSDictionary.class] && now >= num(reg[@"start"]) && now < num(reg[@"end"]);
        NSArray* q = r[@"indicators"][@"quote"];
        NSArray* opens = [q isKindOfClass:NSArray.class] && q.count ? q[0][@"open"] : nil;
        if ([opens isKindOfClass:NSArray.class])
            for (id o in opens) if (has(o)) { out.open = fmt(num(o), dp); break; }
        if (has(m[@"regularMarketDayHigh"])) out.high = fmt(num(m[@"regularMarketDayHigh"]), dp);
        if (has(m[@"regularMarketDayLow"])) out.low = fmt(num(m[@"regularMarketDayLow"]), dp);
        if (has(m[@"regularMarketVolume"])) out.volume = str(m[@"regularMarketVolume"]);
        if (has(m[@"fiftyTwoWeekLow"]) && has(m[@"fiftyTwoWeekHigh"]))
            out.yearrange = fmt(num(m[@"fiftyTwoWeekLow"]), dp) + " - " + fmt(num(m[@"fiftyTwoWeekHigh"]), dp);
        out.link = "https://finance.yahoo.com/quote/" + std::string(enc(sym).UTF8String);
        if (log_on()) fprintf(stderr, "[stocks] siri \"%s\" -> %s %s %s\n", phrase.c_str(), sym.c_str(), out.price.c_str(), out.pct.c_str());
    }
    return out;
}

std::string answer(const std::string& body) {
    static const std::regex re_type("type=\"([a-z]+)\"");
    std::smatch m;
    std::string type = std::regex_search(body, m, re_type) ? m[1].str() : "";
    @autoreleasepool {
        if (type == "getquotes") return getquotes(body);
        if (type == "getsymbol") return getsymbol(body);
        if (type == "getchart") return getchart(body);
        if (type == "getnews") return getnews(body);
    }
    return wrap(type, "");
}

}  // namespace net::stocks
