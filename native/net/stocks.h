#pragma once
// Stand-in for the iOS 6 Stocks app's data host. Stocks.framework (6.1.3) POSTs XML queries to
// http://iphone-wu.apple.com/dgw?imei=..&apptype=finance (Yahoo's old "dgw" finance gateway). The host
// still resolves but no longer answers, so the app never loads quotes. Its DNS answer is rewritten to
// the Weather stand-in's address (weather.h, same server; /dgw requests come here) and the queries are
// answered from Yahoo Finance's keyless JSON endpoints (stocks.mm, Apple hosts).
//   PURPLISH_STOCKS=0 (Mac: IOSUSER_STOCKS=0)  off: the real host is used
#include <string>

namespace net::stocks {
// XML reply for one POSTed <request> body.
std::string answer(const std::string& body);

// One quote for Siri ("Apple's share price", "how's the Dow"): phrase -> Yahoo symbol search -> v8 chart meta.
// Strings are formatted the way Stocks shows them; ok=false when nothing matched.
struct Quote {
    bool ok = false, index = false, open_now = false;
    std::string symbol, name, exchange, currency, price, change, pct, open, high, low, volume, yearrange, link;
    double price_v = 0, change_v = 0, pct_v = 0;
};
Quote lookup(const std::string& phrase);
}  // namespace net::stocks
