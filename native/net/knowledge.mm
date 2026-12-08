// General knowledge for Siri (see knowledge.h). Sources, all keyless:
//   Wikipedia action API: generator=search + extracts|pageimages|pageprops (one call: summary, thumbnail,
//                         Wikidata id)
//   Wikidata action API:  wbgetclaims (one property) + wbgetentities labels (item values, units)
// The question is split into a topic and, for known shapes ("how tall is X", "capital of X"), a Wikidata
// property; anything else gets the page summary.
#include "net/knowledge.h"
#import <Foundation/Foundation.h>
#import <CoreText/CoreText.h>
#import <ImageIO/ImageIO.h>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <algorithm>
#include <ctime>
#include <deque>
#include <map>
#include <mutex>
#include <regex>
#include <utility>

namespace net::knowledge {
namespace {

bool log_on() {
    static const bool on = getenv("PURPLISH_SIRI_LOG") || getenv("IOSUSER_SIRI_LOG") || getenv("PURPLISH_NET_LOG");
    return on;
}

// --- host HTTPS (blocking, server thread only) ---
NSData* fetch(NSString* url) {
    static NSURLSession* session = [] {
        NSURLSessionConfiguration* c = [NSURLSessionConfiguration ephemeralSessionConfiguration];
        c.timeoutIntervalForRequest = 8;
        c.HTTPAdditionalHeaders = @{@"User-Agent": @"Purplish-Siri/1.0 (iOS emulator; keyless knowledge lookups)"};
        return [NSURLSession sessionWithConfiguration:c];
    }();
    __block NSData* out = nil;
    dispatch_semaphore_t sem = dispatch_semaphore_create(0);
    [[session dataTaskWithURL:[NSURL URLWithString:url] completionHandler:^(NSData* d, NSURLResponse* r, NSError* e) {
        if (!e && [(NSHTTPURLResponse*)r statusCode] == 200) out = d;
        else if (log_on()) fprintf(stderr, "[knowledge] fetch %s failed: %s\n", url.UTF8String,
                                   e ? e.localizedDescription.UTF8String : [NSString stringWithFormat:@"HTTP %ld", (long)[(NSHTTPURLResponse*)r statusCode]].UTF8String);
        dispatch_semaphore_signal(sem);
    }] resume];
    dispatch_semaphore_wait(sem, dispatch_time(DISPATCH_TIME_NOW, 10 * NSEC_PER_SEC));
    return out;
}
id fetch_json(NSString* url) {
    NSData* d = fetch(url);
    return d ? [NSJSONSerialization JSONObjectWithData:d options:0 error:nil] : nil;
}
NSString* enc(const std::string& s) {   // query value: everything but unreserved characters escaped
    static NSCharacterSet* ok = [NSCharacterSet characterSetWithCharactersInString:
        @"ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-._~"];
    return [@(s.c_str()) stringByAddingPercentEncodingWithAllowedCharacters:ok] ?: @"";
}
std::string str(id v) {
    if ([v isKindOfClass:NSString.class]) return ((NSString*)v).UTF8String;
    if ([v isKindOfClass:NSNumber.class]) return ((NSNumber*)v).stringValue.UTF8String;
    return "";
}
template <class T> T* as(id v) { return [v isKindOfClass:[T class]] ? (T*)v : nil; }

std::string lower(std::string s) {
    for (char& c : s) c = (char)tolower((unsigned char)c);
    return s;
}
std::string trim(std::string s) {
    while (!s.empty() && strchr(" \t.?!,", s.back())) s.pop_back();
    size_t i = 0;
    while (i < s.size() && s[i] == ' ') i++;
    return s.substr(i);
}

// --- pictures for the card, served by the ACE server (the guest can't do modern TLS) ---
std::mutex g_img_mu;
std::deque<std::pair<std::string, std::pair<std::string, std::string>>> g_imgs;   // id -> (bytes, mime), last 8
unsigned g_img_seq = 0;

std::string keep_bytes(NSData* d);
std::string keep_image(NSString* url) { return keep_bytes(url ? fetch(url) : nil); }
std::string keep_bytes(NSData* d) {
    if (!d || d.length < 8 || d.length > 512 * 1024) return "";
    const uint8_t* b = (const uint8_t*)d.bytes;
    const char* mime = b[0] == 0xff && b[1] == 0xd8 ? "image/jpeg" : b[0] == 0x89 && b[1] == 'P' ? "image/png"
                     : b[0] == 'G' && b[1] == 'I' ? "image/gif" : nullptr;
    if (!mime) return "";
    std::lock_guard<std::mutex> l(g_img_mu);
    std::string id = std::to_string(++g_img_seq) + (mime[6] == 'j' ? ".jpg" : mime[6] == 'p' ? ".png" : ".gif");
    g_imgs.push_back({id, {std::string((const char*)b, d.length), mime}});
    while (g_imgs.size() > 48) g_imgs.pop_front();
    return id;
}

// --- Wikipedia ---
struct Page { bool ok = false; std::string title, extract, url, qid; NSString* thumb = nil; };

std::vector<Page> wiki(const std::string& topic) {
    std::vector<Page> out;
    NSString* u = [NSString stringWithFormat:@"https://en.wikipedia.org/w/api.php?action=query&format=json&formatversion=2"
                   "&redirects=1&generator=search&gsrsearch=%@&gsrlimit=3&prop=extracts|pageimages|pageprops|info&inprop=url"
                   "&exintro=1&explaintext=1&exsentences=3&piprop=thumbnail&pithumbsize=200&ppprop=wikibase_item", enc(topic)];
    NSArray* pages = as<NSArray>(as<NSDictionary>(as<NSDictionary>(fetch_json(u))[@"query"])[@"pages"]);
    pages = [pages sortedArrayUsingComparator:^NSComparisonResult(NSDictionary* a, NSDictionary* b) {
        return [@([a[@"index"] intValue]) compare:@([b[@"index"] intValue])];
    }];
    for (NSDictionary* pg in pages) {
        std::string ex = str(pg[@"extract"]);
        if (ex.empty() || ex.find("may refer to") != std::string::npos) continue;
        Page p;
        p.ok = true;
        p.title = str(pg[@"title"]);
        p.extract = ex;
        p.url = str(pg[@"fullurl"]);
        p.qid = str(as<NSDictionary>(pg[@"pageprops"])[@"wikibase_item"]);
        p.thumb = as<NSString>(as<NSDictionary>(pg[@"thumbnail"])[@"source"]);
        out.push_back(p);
    }
    return out;
}

// Drop "(...)" asides (pronunciations, native names) and keep whole sentences.
std::string tidy(const std::string& s) {
    std::string o;
    int depth = 0;
    for (char c : s) {
        if (c == '(') depth++;
        else if (c == ')' && depth) depth--;
        else if (!depth) o += c;
    }
    std::string r;
    for (size_t i = 0; i < o.size(); i++) {
        if (o[i] == ' ' && (r.empty() || r.back() == ' ')) continue;
        if (o[i] == ' ' && i + 1 < o.size() && strchr(",.;:", o[i + 1])) continue;
        r += o[i];
    }
    return r;
}
std::string first_sentence(const std::string& s) {
    for (size_t i = 0; i + 1 < s.size(); i++)
        if (s[i] == '.' && s[i + 1] == ' ' && i > 20 && !(i >= 2 && s[i - 2] == ' ') && !(isupper((unsigned char)s[i - 1]) && i >= 2 && !isalpha((unsigned char)s[i - 2])))
            return s.substr(0, i + 1);
    return s;
}

// --- Wikidata ---
std::map<std::string, std::string> labels(const std::vector<std::string>& ids) {
    std::map<std::string, std::string> out;
    if (ids.empty()) return out;
    std::string list;
    for (const auto& i : ids) list += (list.empty() ? "" : "|") + i;
    NSDictionary* j = as<NSDictionary>(fetch_json([NSString stringWithFormat:
        @"https://www.wikidata.org/w/api.php?action=wbgetentities&format=json&props=labels&languages=en|mul&ids=%@", enc(list)]));
    NSDictionary* ents = as<NSDictionary>(j[@"entities"]);
    // "mul" = the language-neutral default label; new items (people named since 2025) often have only that.
    for (NSString* k in ents) {
        std::string v = str(ents[k][@"labels"][@"en"][@"value"]);
        out[k.UTF8String] = v.empty() ? str(ents[k][@"labels"][@"mul"][@"value"]) : v;
    }
    return out;
}

std::string commas(double v, int decimals) {
    char b[64];
    snprintf(b, sizeof b, "%.*f", decimals, v);
    std::string s = b, frac;
    size_t dot = s.find('.');
    if (dot != std::string::npos) { frac = s.substr(dot); s = s.substr(0, dot); }
    bool neg = !s.empty() && s[0] == '-';
    if (neg) s = s.substr(1);
    for (int i = (int)s.size() - 3; i > 0; i -= 3) s.insert((size_t)i, ",");
    while (!frac.empty() && (frac.back() == '0' || frac.back() == '.')) { bool d = frac.back() == '.'; frac.pop_back(); if (d) break; }
    return (neg ? "-" : "") + s + frac;
}
std::string number(double v) {
    double a = fabs(v);
    return commas(v, a >= 1000 ? (a == floor(a) ? 0 : 2) : a >= 1 ? 2 : 6);
}

const char* unit_name(const std::string& q) {
    static const std::map<std::string, const char*> u = {
        {"Q11573", "m"}, {"Q828224", "km"}, {"Q174728", "cm"}, {"Q174789", "mm"}, {"Q3710", "ft"}, {"Q218593", "in"},
        {"Q253276", "miles"}, {"Q712226", "km²"}, {"Q25343", "m²"}, {"Q232291", "sq mi"}, {"Q35852", "hectares"},
        {"Q11570", "kg"}, {"Q41803", "g"}, {"Q191118", "tonnes"}, {"Q100995", "lb"}, {"Q1811", "AU"}, {"Q531", "light-years"},
        {"Q12129", "parsecs"}, {"Q11574", "seconds"}, {"Q7727", "minutes"}, {"Q25235", "hours"}, {"Q573", "days"},
        {"Q577", "years"}, {"Q11579", "K"}, {"Q25267", "°C"}, {"Q42289", "°F"}, {"Q182429", "m/s"},
        {"Q180154", "km/h"}, {"Q4243638", "km³"}, {"Q11582", "L"}, {"Q4916", "euros"}, {"Q4917", "US dollars"},
    };
    auto it = u.find(q);
    return it == u.end() ? nullptr : it->second;
}

const char* kMonths[] = {"January", "February", "March", "April", "May", "June", "July", "August", "September",
                         "October", "November", "December"};

struct Value { std::string text; int year = 0, month = 0, day = 0; bool is_time = false; };

// One property's current value(s): preferred rank first; for items, statements without an end time.
std::vector<Value> claims(const std::string& qid, const char* prop, int max_items = 3) {
    std::vector<Value> out;
    NSDictionary* j = as<NSDictionary>(fetch_json([NSString stringWithFormat:
        @"https://www.wikidata.org/w/api.php?action=wbgetclaims&format=json&entity=%@&property=%s", enc(qid), prop]));
    NSArray* cs = as<NSArray>(as<NSDictionary>(j[@"claims"])[@(prop)]);
    if (!cs.count) return out;
    NSMutableArray* pick = [NSMutableArray array];
    for (NSDictionary* c in cs) if ([c[@"rank"] isEqual:@"preferred"]) [pick addObject:c];
    {   // then the rest, as fallbacks for preferred values that don't resolve (no English label)
        NSMutableArray* rest = [NSMutableArray array];
        // Latest by point in time (P585) when the statements are dated (population), else all normal ones.
        NSDictionary* best = nil;
        std::string best_t;
        for (NSDictionary* c in cs) {
            if ([c[@"rank"] isEqual:@"deprecated"]) continue;
            std::string t = str(as<NSArray>(c[@"qualifiers"][@"P585"]).firstObject[@"datavalue"][@"value"][@"time"]);
            if (!t.empty() && (best_t.empty() || t > best_t)) best = c, best_t = t;
            if (t.empty() && ![c[@"rank"] isEqual:@"preferred"]) [rest addObject:c];
        }
        if (best && ![pick containsObject:best]) [pick addObject:best];
        else if (!best) [pick addObjectsFromArray:rest];
    }
    std::vector<std::string> need;
    struct Raw { NSDictionary* v; NSString* type; };
    std::vector<Raw> raws;
    for (NSDictionary* c in pick) {
        if (c[@"qualifiers"][@"P582"]) continue;   // ended (former president, old capital)
        NSDictionary* dv = as<NSDictionary>(c[@"mainsnak"][@"datavalue"]);
        if (!dv) continue;
        raws.push_back({dv, dv[@"type"]});
        if ([dv[@"type"] isEqual:@"wikibase-entityid"]) need.push_back(str(dv[@"value"][@"id"]));
        if ([dv[@"type"] isEqual:@"quantity"]) {
            std::string u = str(dv[@"value"][@"unit"]);
            size_t s = u.rfind('/');
            if (s != std::string::npos && !unit_name(u.substr(s + 1))) need.push_back(u.substr(s + 1));
        }
        if (raws.size() >= 12) break;
    }
    auto names = labels(need);
    for (const auto& r : raws) {
        Value v;
        NSDictionary* val = as<NSDictionary>(r.v[@"value"]);
        if ([r.type isEqual:@"wikibase-entityid"]) v.text = names[str(val[@"id"])];
        else if ([r.type isEqual:@"quantity"]) {
            v.text = number(atof(str(val[@"amount"]).c_str()));
            std::string u = str(val[@"unit"]);
            size_t s = u.rfind('/');
            if (s != std::string::npos) {
                std::string q = u.substr(s + 1);
                const char* n = unit_name(q);
                std::string nm = n ? n : names[q];
                if (!nm.empty()) v.text += " " + nm;
            }
        } else if ([r.type isEqual:@"time"]) {
            std::string t = str(val[@"time"]);
            int prec = [val[@"precision"] intValue];
            int y = 0, m = 0, d = 0;
            bool bce = !t.empty() && t[0] == '-';
            sscanf(t.c_str() + 1, "%d-%d-%d", &y, &m, &d);
            v.is_time = true, v.year = bce ? -y : y, v.month = m, v.day = d;
            std::string ys = std::to_string(y) + (bce ? " BC" : "");
            v.text = prec >= 11 && m >= 1 && m <= 12 ? std::string(kMonths[m - 1]) + " " + std::to_string(d) + ", " + ys
                   : prec == 10 && m >= 1 && m <= 12 ? std::string(kMonths[m - 1]) + " " + ys : ys;
        } else if ([r.type isEqual:@"monolingualtext"]) v.text = str(val[@"text"]);
        else if ([r.type isEqual:@"string"]) v.text = str(val);
        if (!v.text.empty()) out.push_back(v);
        if ((int)out.size() >= max_items) break;
    }
    return out;
}

std::string join(const std::vector<Value>& vs) {
    std::string s;
    for (size_t i = 0; i < vs.size(); i++) s += (i == 0 ? "" : i + 1 == vs.size() ? " and " : ", ") + vs[i].text;
    return s;
}

// Question shapes with a Wikidata property. %T topic (page title), %V value.
struct Shape { const char* re; std::vector<const char*> props; const char* label; const char* say; int items = 1; };
const std::vector<Shape>& shapes() {
    static const std::vector<Shape> s = {
        {"^how (?:tall|high) is (.+)$", {"P2048", "P2044"}, "Height", "%T is %V tall."},
        {"^what is the (?:height|elevation) of (.+)$", {"P2048", "P2044"}, "Height", "%T is %V tall."},
        {"^how old is (.+)$", {"AGE"}, "Age", ""},
        {"^when (?:was|is) (.+?) born$", {"P569"}, "Born", "%T was born on %V."},
        {"^what is (.+?)'s birthday$", {"P569"}, "Born", "%T was born on %V."},
        {"^when did (.+?) die$", {"P570"}, "Died", "%T died on %V."},
        {"^where (?:was|is) (.+?) born$", {"P19"}, "Place of birth", "%T was born in %V."},
        {"^(?:what is )?the population of (.+)$", {"P1082"}, "Population", "The population of %T is %V."},
        {"^how many people (?:live|are there) in (.+)$", {"P1082"}, "Population", "The population of %T is %V."},
        {"^(?:what is )?the capital (?:city )?of (.+)$", {"P36"}, "Capital", "The capital of %T is %V."},
        {"^who is the (?:president|king|queen|monarch|leader|head of state|ruler) of (.+)$", {"P35"}, "Head of state", "%V is the head of state of %T."},
        {"^who is the (?:prime minister|premier|chancellor|head of government|mayor|governor) of (.+)$", {"P6"}, "Head of government", "%V is the head of government of %T."},
        {"^who (?:is the )?(?:ceo|chief executive) of (.+)$", {"P169"}, "CEO", "%V is the CEO of %T."},
        {"^(?:what is )?the currency (?:of|in) (.+)$", {"P38"}, "Currency", "The currency of %T is the %V."},
        {"^what currency (?:does|do) (.+?) use$", {"P38"}, "Currency", "The currency of %T is the %V."},
        {"^how (?:big|large) is (.+)$", {"P2046", "P2386"}, "Area", "%T has an area of %V."},
        {"^(?:what is )?the area of (.+)$", {"P2046"}, "Area", "%T has an area of %V."},
        {"^how long is (.+)$", {"P2043", "P2047"}, "Length", "%T is %V long."},
        {"^how deep is (.+)$", {"P4511"}, "Depth", "%T is %V deep."},
        {"^how (?:heavy is|much does) (.+?)(?: weigh)?$", {"P2067"}, "Mass", "%T weighs %V."},
        {"^how far (?:away )?is (?:it to )?(.+?)(?: from (?:the )?earth)?$", {"P2583"}, "Distance from Earth", "%T is %V from Earth."},
        {"^when (?:was|were) (.+?) (?:founded|built|established|created|made|formed|started|opened)$", {"P571", "P1619"}, "Founded", "%T was founded in %V."},
        {"^when (?:was|did) (.+?) (?:released|come out|published)$", {"P577"}, "Released", "%T was released on %V."},
        {"^when (?:was|did) (.+?) (?:happen|take place|begin)$", {"P585", "P580"}, "Date", "%T was on %V."},
        {"^who (?:founded|started|established) (.+)$", {"P112"}, "Founded by", "%T was founded by %V.", 3},
        {"^who (?:invented|discovered) (.+)$", {"P61"}, "Discovered or invented by", "%T was invented by %V.", 3},
        {"^who (?:wrote|is the author of) (.+)$", {"P50"}, "Author", "%T was written by %V.", 3},
        {"^who (?:painted|created|made|designed|built) (.+)$", {"P170", "P84", "P176"}, "Creator", "%T was created by %V.", 3},
        {"^who directed (.+)$", {"P57"}, "Director", "%T was directed by %V.", 2},
        {"^who (?:sang|sings|performed) (.+)$", {"P175"}, "Performer", "%T is by %V.", 2},
        {"^who is (.+?) married to$", {"P26"}, "Spouse", "%T is married to %V.", 2},
        {"^who is (.+?)'s (?:wife|husband|spouse)$", {"P26"}, "Spouse", "%T is married to %V.", 2},
        {"^what (?:language|languages) (?:is|are) spoken in (.+)$", {"P37"}, "Official language", "In %T they speak %V.", 3},
        {"^(?:what is )?the (?:official )?language of (.+)$", {"P37"}, "Official language", "The official language of %T is %V.", 3},
        {"^what is (.+?)'s (?:real|full|birth) name$", {"P1477"}, "Birth name", "%T's full name is %V."},
        {"^what is the (?:real|full|birth) name of (.+)$", {"P1477"}, "Birth name", "%T's full name is %V."},
        {"^(?:who is|who are) (.+?)'s (?:father|dad)$", {"P22"}, "Father", "%T's father is %V."},
        {"^(?:who is|who are) (.+?)'s (?:mother|mom|mum)$", {"P25"}, "Mother", "%T's mother is %V."},
        {"^who (?:is|was) the (?:father|dad) of (.+)$", {"P22"}, "Father", "%T's father is %V."},
        {"^who (?:is|was) the (?:mother|mom|mum) of (.+)$", {"P25"}, "Mother", "%T's mother is %V."},
        {"^how many children (?:does|did) (.+?) have$", {"P1971"}, "Children", "%T has %V children."},
        {"^what (?:nationality|country) is (.+?)(?: from)?$", {"P27"}, "Citizenship", "%T is a citizen of %V.", 2},
        {"^what is (.+?)'s nationality$", {"P27"}, "Citizenship", "%T is a citizen of %V.", 2},
        {"^what is the (?:national )?anthem of (.+)$", {"P85"}, "Anthem", "The anthem of %T is %V."},
        {"^what is the (?:gdp|gross domestic product) of (.+)$", {"P2131"}, "GDP", "The GDP of %T is %V."},
        {"^what is the life expectancy (?:in|of) (.+)$", {"P2250"}, "Life expectancy", "Life expectancy in %T is %V."},
        {"^what is the (?:highest point|tallest mountain) (?:in|of) (.+)$", {"P610"}, "Highest point", "The highest point in %T is %V."},
        {"^how many (?:people|employees) work (?:at|for) (.+)$", {"P1128"}, "Employees", "%T has %V employees."},
        {"^how many employees (?:does|do) (.+?) have$", {"P1128"}, "Employees", "%T has %V employees."},
        {"^(?:what is )?the (?:boiling point) of (.+)$", {"P2102"}, "Boiling point", "The boiling point of %T is %V."},
        {"^(?:what is )?the (?:melting point|freezing point) of (.+)$", {"P2101"}, "Melting point", "The melting point of %T is %V."},
        {"^at what temperature does (.+?) boil$", {"P2102"}, "Boiling point", "%T boils at %V."},
        {"^at what temperature does (.+?) (?:melt|freeze)$", {"P2101"}, "Melting point", "%T melts at %V."},
        {"^(?:what is )?the atomic number of (.+)$", {"P1086"}, "Atomic number", "The atomic number of %T is %V."},
        {"^(?:what is )?the (?:chemical )?symbol (?:of|for) (.+)$", {"P246"}, "Element symbol", "The symbol for %T is %V."},
        {"^(?:what is )?the (?:headquarters|hq) of (.+)$", {"P159"}, "Headquarters", "%T is headquartered in %V."},
        {"^where (?:is|are) (.+?) (?:headquartered|based)$", {"P159"}, "Headquarters", "%T is headquartered in %V."},
        {"^what (?:time ?zone) is (.+?) in$", {"P421"}, "Time zone", "%T is in %V."},
        {"^(?:what is )?the net worth of (.+)$", {"P2218"}, "Net worth", "%T's net worth is %V."},
        {"^how much is (.+?) worth$", {"P2218"}, "Net worth", "%T's net worth is %V."},
        {"^what (?:sport|position) does (.+?) play$", {"P641", "P413"}, "Sport", "%T plays %V."},
        {"^what team does (.+?) play for$", {"P54"}, "Team", "%T plays for %V."},
        {"^where (?:did|does) (.+?) (?:go to (?:school|college|university)|study)$", {"P69"}, "Educated at", "%T studied at %V.", 2},
        {"^what (?:is|was) (.+?)'s (?:job|occupation|profession)$", {"P106"}, "Occupation", "%T's occupations include %V.", 3},
        {"^where is (.+)$", {"P17", "P131"}, "Location", "%T is in %V."},
    };
    return s;
}

std::string fill(std::string t, const std::string& title, const std::string& v) {
    for (size_t i; (i = t.find("%T")) != std::string::npos;) t.replace(i, 2, title);
    for (size_t i; (i = t.find("%V")) != std::string::npos;) t.replace(i, 2, v);
    return t;
}

// "Hey Siri, can you tell me what's ..." -> "what is ..."
std::string normalize(const std::string& question) {
    std::string q = " " + lower(trim(question)) + " ";
    for (size_t i; (i = q.find("’")) != std::string::npos;) q.replace(i, 3, "'");
    for (const char* p : {" hey siri ", " siri ", " please ", " can you tell me ", " could you tell me ", " tell me ",
                          " do you know ", " i want to know ", " i'd like to know "})
        if (q.compare(0, strlen(p), p) == 0) q = " " + q.substr(strlen(p));
    static const std::vector<std::pair<std::string, std::string>> rep = {
        {" what's ", " what is "}, {" whats ", " what is "}, {" who's ", " who is "}, {" where's ", " where is "},
        {" when's ", " when is "}, {" how's ", " how is "}, {" what are ", " what is "}, {" who are ", " who is "}};
    for (const auto& r : rep)
        for (size_t i; (i = q.find(r.first)) != std::string::npos;) q.replace(i, r.first.size(), r.second);
    return trim(q);
}

std::string strip_article(std::string t) {
    for (const char* a : {"the ", "a ", "an "}) if (t.rfind(a, 0) == 0) return t.substr(strlen(a));
    return t;
}

}  // namespace

Answer lookup(const std::string& question) {
    Answer a;
    std::string q = normalize(question);
    if (q.empty()) return a;

    // Topic + property.
    const Shape* shape = nullptr;
    std::string topic;
    std::smatch m;
    for (const Shape& s : shapes()) {
        if (std::regex_match(q, m, std::regex(s.re))) { shape = &s; topic = m[1].str(); break; }
    }
    if (!shape) {
        static const std::regex about("^(?:who (?:is|was|were)|what (?:is|was)(?: an?)?|define|tell me about|what does (.+) mean|meaning of|definition of)\\s*(.*)$");
        topic = q;
        if (std::regex_match(q, m, about)) topic = m[1].matched ? m[1].str() : m[2].str();
        static const std::regex mean("^(.+?) mean$");
        if (std::regex_match(topic, m, mean)) topic = m[1].str();
    }
    topic = trim(topic);
    if (topic.empty()) return a;

    std::vector<Page> pages = wiki(topic);
    if (pages.empty() && strip_article(topic) != topic) pages = wiki(strip_article(topic));
    if (pages.empty()) { if (log_on()) fprintf(stderr, "[knowledge] \"%s\": no page for \"%s\"\n", q.c_str(), topic.c_str()); return a; }
    // "the Moon", "The telephone": keep the article the question used.
    const bool the = topic.rfind("the ", 0) == 0;
    auto named = [&](const Page& pg) {
        std::string t = pg.title;
        // Common nouns ("Water", "Gold"): lower-case when the article itself writes them so mid-sentence.
        if (t.size() > 1 && isupper((unsigned char)t[0]) && std::none_of(t.begin() + 1, t.end(), [](char c) { return isupper((unsigned char)c); })) {
            std::string lw = lower(t);
            for (size_t i = pg.extract.find(" " + lw); i != std::string::npos; i = pg.extract.find(" " + lw, i + 1)) {
                char nx = i + 1 + lw.size() < pg.extract.size() ? pg.extract[i + 1 + lw.size()] : ' ';
                if (!isalpha((unsigned char)nx)) { t = lw; break; }
            }
        }
        if (the && lower(t).rfind("the ", 0) != 0) t = "the " + t;
        return t;
    };
    std::string fact_label, fact;
    Page p = pages[0];
    // With a property, the first hit that has it ("Apple" the fruit has no founding date; Apple Inc. does).
    for (size_t pi = 0; pi < (shape ? pages.size() : 0) && fact.empty(); pi++) {
        const Page& cand = pages[pi];
        if (cand.qid.empty()) continue;
        std::string title = named(cand);
        if (!strcmp(shape->props[0], "AGE")) {
            auto born = claims(cand.qid, "P569", 1), died = claims(cand.qid, "P570", 1);
            if (!born.empty() && born[0].year) {
                time_t now = time(nullptr);
                struct tm t;
                localtime_r(&now, &t);
                int y = died.empty() ? t.tm_year + 1900 : died[0].year, mo = died.empty() ? t.tm_mon + 1 : died[0].month,
                    d = died.empty() ? t.tm_mday : died[0].day;
                int age = y - born[0].year - ((mo < born[0].month || (mo == born[0].month && d < born[0].day)) ? 1 : 0);
                fact_label = died.empty() ? "Age" : "Age at death";
                fact = std::to_string(age) + " years";
                p = cand;
                a.say = died.empty() ? title + " is " + std::to_string(age) + " years old."
                                     : title + " died in " + std::to_string(died[0].year) + " at the age of " + std::to_string(age) + ".";
            } else {
                // Not a person: inception ("how old is the Eiffel Tower").
                auto made = claims(cand.qid, "P571", 1);
                if (!made.empty() && made[0].year) {
                    time_t now = time(nullptr);
                    struct tm t;
                    localtime_r(&now, &t);
                    int age = t.tm_year + 1900 - made[0].year;
                    fact_label = "Age";
                    fact = std::to_string(age) + " years (" + made[0].text + ")";
                    p = cand;
                    a.say = title + " is about " + std::to_string(age) + " years old. It dates from " + made[0].text + ".";
                }
            }
        } else {
            for (const char* prop : shape->props) {
                auto vs = claims(cand.qid, prop, shape->items);
                if (vs.empty()) continue;
                fact_label = shape->label;
                fact = join(vs);
                std::string say = shape->say;
                if (vs[0].is_time && vs[0].day == 0 && say.find(" on %V") != std::string::npos) say.replace(say.find(" on %V"), 6, " in %V");
                if (vs[0].is_time && vs[0].day != 0 && say.find(" in %V") != std::string::npos) say.replace(say.find(" in %V"), 6, " on %V");
                a.say = fill(say, title, fact);
                for (size_t i; (i = a.say.find("..")) != std::string::npos;) a.say.erase(i, 1);   // "Apple Inc.."
                p = cand;
                break;
            }
        }
    }
    std::string summary = tidy(p.extract);
    a.url = p.url;
    a.image = keep_image(p.thumb);
    if (!a.say.empty()) a.say[0] = (char)toupper((unsigned char)a.say[0]);
    if (a.say.empty() && shape) a.say = "I couldn't find that, but here's what I know about " + p.title + ".";
    if (a.say.empty()) {
        a.say = first_sentence(summary);
        if (a.say.size() > 300) a.say = a.say.substr(0, a.say.rfind(' ', 297)) + "...";
    }

    Answer::Pod head{p.title, {}};
    if (!fact.empty()) head.lines.push_back(fact_label + ": " + fact);
    head.lines.push_back(summary);
    a.pods.push_back(head);
    a.ok = true;
    if (log_on()) fprintf(stderr, "[knowledge] \"%s\" -> %s%s%s (%s)\n", q.c_str(), p.title.c_str(), fact.empty() ? "" : " / ",
                          fact.c_str(), p.qid.c_str());
    return a;
}

// --- unit conversion ---
namespace {
struct Unit { const char* name; char dim; double f; };   // f: base units (m, kg, L, s, m/s); 't' temperature
const Unit kUnits[] = {
    {"millimeter", 'l', 0.001}, {"millimetre", 'l', 0.001}, {"mm", 'l', 0.001}, {"centimeter", 'l', 0.01}, {"centimetre", 'l', 0.01},
    {"cm", 'l', 0.01}, {"meter", 'l', 1}, {"metre", 'l', 1}, {"kilometer", 'l', 1000}, {"kilometre", 'l', 1000}, {"km", 'l', 1000},
    {"inch", 'l', 0.0254}, {"inches", 'l', 0.0254}, {"foot", 'l', 0.3048}, {"feet", 'l', 0.3048}, {"ft", 'l', 0.3048},
    {"yard", 'l', 0.9144}, {"mile", 'l', 1609.344}, {"nautical mile", 'l', 1852}, {"light year", 'l', 9.4607304725808e15},
    {"milligram", 'm', 1e-6}, {"mg", 'm', 1e-6}, {"gram", 'm', 0.001}, {"g", 'm', 0.001}, {"kilogram", 'm', 1}, {"kilo", 'm', 1},
    {"kg", 'm', 1}, {"ounce", 'm', 0.028349523125}, {"oz", 'm', 0.028349523125}, {"pound", 'm', 0.45359237}, {"lb", 'm', 0.45359237},
    {"stone", 'm', 6.35029318}, {"ton", 'm', 907.18474}, {"tonne", 'm', 1000}, {"metric ton", 'm', 1000},
    {"milliliter", 'v', 0.001}, {"millilitre", 'v', 0.001}, {"ml", 'v', 0.001}, {"liter", 'v', 1}, {"litre", 'v', 1}, {"l", 'v', 1},
    {"teaspoon", 'v', 0.00492892159375}, {"tablespoon", 'v', 0.01478676478125}, {"fluid ounce", 'v', 0.0295735295625},
    {"cup", 'v', 0.2365882365}, {"pint", 'v', 0.473176473}, {"quart", 'v', 0.946352946}, {"gallon", 'v', 3.785411784},
    {"second", 's', 1}, {"minute", 's', 60}, {"hour", 's', 3600}, {"day", 's', 86400}, {"week", 's', 604800},
    {"year", 's', 31557600}, {"month", 's', 2629800},
    {"mile per hour", 'p', 0.44704}, {"mph", 'p', 0.44704}, {"kilometer per hour", 'p', 1 / 3.6}, {"kilometre per hour", 'p', 1 / 3.6},
    {"kph", 'p', 1 / 3.6}, {"km/h", 'p', 1 / 3.6}, {"meter per second", 'p', 1}, {"metre per second", 'p', 1}, {"knot", 'p', 0.514444},
    {"celsius", 't', 0}, {"degree celsius", 't', 0}, {"centigrade", 't', 0}, {"fahrenheit", 't', 1}, {"degree fahrenheit", 't', 1},
    {"kelvin", 't', 2},
};
const Unit* unit(std::string w) {
    w = trim(w);
    for (const char* a : {"a ", "an ", "one "}) if (w.rfind(a, 0) == 0) w = w.substr(strlen(a));
    for (size_t i; (i = w.find("degrees ")) != std::string::npos;) w.replace(i, 8, "degree ");
    for (size_t i; (i = w.find("s per ")) != std::string::npos;) w.replace(i, 6, " per ");
    for (int pass = 0; pass < 3; pass++) {
        for (const Unit& u : kUnits) if (w == u.name) return &u;
        if (pass == 0 && w.size() > 2 && w.back() == 's') w.pop_back();              // miles, pounds
        else if (pass == 1 && w.size() > 3 && w.compare(w.size() - 1, 1, "e") == 0) w.pop_back();   // inche(s)
    }
    return nullptr;
}
double to_c(double v, int scale) { return scale == 0 ? v : scale == 1 ? (v - 32) * 5 / 9 : v - 273.15; }
double from_c(double c, int scale) { return scale == 0 ? c : scale == 1 ? c * 9 / 5 + 32 : c + 273.15; }
std::string plural(const Unit* u, double v) {
    std::string n = u->name;
    if (n == "feet" || n == "ft") n = "foot";
    if (n == "inches") n = "inch";
    if (u->dim == 't') return u->f == 2 ? "kelvin" : u->f == 1 ? "degrees Fahrenheit" : "degrees Celsius";
    if (n.size() <= 3 || n == "kph" || n == "mph" || n == "km/h") return n;
    if (fabs(v - 1) < 1e-9) return n;
    if (n == "foot") return "feet";
    if (n == "inch") return "inches";
    if (n.find(" per ") != std::string::npos) return n.substr(0, n.find(" per ")) + "s" + n.substr(n.find(" per "));
    if (n == "stone") return "stone";
    return n + "s";
}
}  // namespace

Answer convert(const std::string& question) {
    Answer a;
    std::string q = normalize(question);
    static const std::regex how("^how many (.+?) (?:are )?(?:in|is|make up|make) (?:a |an |one )?(-?[0-9.]+ )?(.+?)$");
    static const std::regex conv("^(?:convert |what is |how much is |how many is )?(-?[0-9.]+) ?(.+?) (?:in|to|into|in to|as) (.+?)$");
    std::smatch m;
    const Unit *from = nullptr, *to = nullptr;
    double v = 1;
    if (std::regex_match(q, m, how)) {
        to = unit(m[1].str());
        from = unit(m[3].str());
        if (m[2].matched) v = atof(m[2].str().c_str());
    } else if (std::regex_match(q, m, conv)) {
        v = atof(m[1].str().c_str());
        from = unit(m[2].str());
        to = unit(m[3].str());
    }
    if (!from || !to || from->dim != to->dim || from == to) return a;
    double r = from->dim == 't' ? from_c(to_c(v, (int)from->f), (int)to->f) : v * from->f / to->f;
    char vb[64];
    snprintf(vb, sizeof vb, "%.10g", v);
    std::string rs = number(r);
    if (fabs(r) < 1e-3 || fabs(r) >= 1e12) { char b[64]; snprintf(b, sizeof b, "%.6g", r); rs = b; }
    std::string lhs = std::string(vb) + " " + plural(from, v), rhs = rs + " " + plural(to, r);
    a.ok = true;
    a.say = lhs + " is " + rhs + ".";
    a.pods.push_back({"Input interpretation", {"convert " + lhs + " to " + plural(to, 2)}});
    a.pods.push_back({"Result", {rhs}});
    return a;
}

// --- quick answers: time in a city, currency, definitions, days until, distance, sunrise/sunset ---
namespace {
struct Geo { bool ok = false; double lat = 0, lon = 0; std::string name, country, tz; };
Geo geo(const std::string& place) {   // Open-Meteo geocoder (GeoNames), keyless
    Geo g;
    std::string n = trim(place);
    if (n.rfind("the ", 0) == 0) n = n.substr(4);
    if (n.empty()) return g;
    NSDictionary* j = as<NSDictionary>(fetch_json([NSString stringWithFormat:
        @"https://geocoding-api.open-meteo.com/v1/search?count=1&language=en&format=json&name=%@", enc(n)]));
    NSDictionary* r = as<NSDictionary>(as<NSArray>(j[@"results"]).firstObject);
    if (!r) return g;
    g.ok = true;
    g.lat = [r[@"latitude"] doubleValue], g.lon = [r[@"longitude"] doubleValue];
    g.name = str(r[@"name"]), g.country = str(r[@"country"]), g.tz = str(r[@"timezone"]);
    return g;
}
std::string place_name(const Geo& g) { return g.country.empty() || g.country == g.name ? g.name : g.name + ", " + g.country; }
std::string fmt_date(NSDate* d, NSString* fmt, NSString* tz = nil) {
    NSDateFormatter* f = [NSDateFormatter new];
    f.locale = [NSLocale localeWithLocaleIdentifier:@"en_US"];
    f.dateFormat = fmt;
    if (tz) f.timeZone = [NSTimeZone timeZoneWithName:tz];
    return [f stringFromDate:d].UTF8String ?: "";
}

Answer time_in(const std::string& q) {
    static const std::regex re("^(?:what time is it|what is the time|what is the current time|current time|time) (?:right now |now )?in (.+?)(?: right now| now)?$");
    std::smatch m;
    Answer a;
    if (!std::regex_match(q, m, re)) return a;
    Geo g = geo(m[1].str());
    if (!g.ok || g.tz.empty() || ![NSTimeZone timeZoneWithName:@(g.tz.c_str())]) return a;
    NSDate* now = [NSDate date];
    NSString* tz = @(g.tz.c_str());
    std::string t = fmt_date(now, @"h:mm a", tz), day = fmt_date(now, @"EEEE, MMMM d, yyyy", tz),
                ab = fmt_date(now, @"zzz", tz), today = fmt_date(now, @"EEEE");
    std::string dayname = fmt_date(now, @"EEEE", tz);
    a.ok = true;
    a.say = "It's " + t + (dayname != today ? " on " + dayname : "") + " in " + g.name + ".";
    a.pods = {{"Input interpretation", {"current time in " + place_name(g)}}, {"Result", {t + " " + ab, day}}};
    return a;
}

// Currencies the ECB (Frankfurter) quotes. Longest names first so "canadian dollar" beats "dollar".
const char* currency(std::string w) {
    static const std::vector<std::pair<const char*, const char*>> c = {
        {"canadian dollar", "CAD"}, {"australian dollar", "AUD"}, {"new zealand dollar", "NZD"}, {"hong kong dollar", "HKD"},
        {"singapore dollar", "SGD"}, {"us dollar", "USD"}, {"u.s. dollar", "USD"}, {"american dollar", "USD"},
        {"swiss franc", "CHF"}, {"british pound", "GBP"}, {"pound sterling", "GBP"}, {"japanese yen", "JPY"},
        {"chinese yuan", "CNY"}, {"indian rupee", "INR"}, {"mexican peso", "MXN"}, {"south korean won", "KRW"},
        {"korean won", "KRW"}, {"swedish krona", "SEK"}, {"swedish kronor", "SEK"}, {"norwegian krone", "NOK"},
        {"danish krone", "DKK"}, {"south african rand", "ZAR"}, {"brazilian real", "BRL"}, {"polish zloty", "PLN"},
        {"turkish lira", "TRY"}, {"czech koruna", "CZK"}, {"hungarian forint", "HUF"}, {"israeli shekel", "ILS"},
        {"thai baht", "THB"}, {"philippine peso", "PHP"}, {"indonesian rupiah", "IDR"}, {"malaysian ringgit", "MYR"},
        {"dollar", "USD"}, {"buck", "USD"}, {"euro", "EUR"}, {"pound", "GBP"}, {"sterling", "GBP"}, {"quid", "GBP"},
        {"yen", "JPY"}, {"yuan", "CNY"}, {"renminbi", "CNY"}, {"rupee", "INR"}, {"peso", "MXN"}, {"won", "KRW"},
        {"franc", "CHF"}, {"krona", "SEK"}, {"kronor", "SEK"}, {"krone", "NOK"}, {"rand", "ZAR"}, {"real", "BRL"},
        {"reais", "BRL"}, {"zloty", "PLN"}, {"lira", "TRY"}, {"baht", "THB"}, {"shekel", "ILS"}, {"forint", "HUF"},
    };
    w = trim(w);
    for (const char* a : {"a ", "an ", "one ", "the "}) if (w.rfind(a, 0) == 0) w = w.substr(strlen(a));
    if (w.size() == 3) {
        std::string up;
        for (char ch : w) up += (char)toupper((unsigned char)ch);
        for (const auto& p : c) if (up == p.second) return p.second;
    }
    if (w.size() > 3 && w.back() == 's') w.pop_back();
    for (const auto& p : c) if (w == p.first) return p.second;
    return nullptr;
}
const char* currency_name(const std::string& code, bool many) {
    static const std::map<std::string, std::pair<const char*, const char*>> n = {
        {"USD", {"US dollar", "US dollars"}}, {"EUR", {"euro", "euros"}}, {"GBP", {"British pound", "British pounds"}},
        {"JPY", {"Japanese yen", "Japanese yen"}}, {"CNY", {"Chinese yuan", "Chinese yuan"}}, {"INR", {"Indian rupee", "Indian rupees"}},
        {"CAD", {"Canadian dollar", "Canadian dollars"}}, {"AUD", {"Australian dollar", "Australian dollars"}},
        {"CHF", {"Swiss franc", "Swiss francs"}}, {"MXN", {"Mexican peso", "Mexican pesos"}}, {"KRW", {"South Korean won", "South Korean won"}},
    };
    auto it = n.find(code);
    return it == n.end() ? code.c_str() : many ? it->second.second : it->second.first;
}

Answer money(const std::string& q) {
    static const std::regex conv("^(?:convert |what is |how much is |how much are )?([0-9][0-9,]*(?:\\.[0-9]+)?|an?|one) (.+?) (?:in|to|into|in to|as|worth in) (.+?)$");
    static const std::regex how("^how many (.+?) (?:is|are|in|for|to|make|do i get for) ([0-9][0-9,]*(?:\\.[0-9]+)? |an? |one )?(.+?)$");
    static const std::regex rate("^(?:what is )?the exchange rate (?:between|from|for) (?:the )?(.+?) (?:and|to|in) (?:the )?(.+?)$");
    std::smatch m;
    Answer a;
    const char *from = nullptr, *to = nullptr;
    double v = 1;
    auto num = [](std::string s) {
        s = trim(s);
        if (s == "a" || s == "an" || s == "one") return 1.0;
        s.erase(std::remove(s.begin(), s.end(), ','), s.end());
        return atof(s.c_str());
    };
    if (std::regex_match(q, m, conv)) v = num(m[1].str()), from = currency(m[2].str()), to = currency(m[3].str());
    else if (std::regex_match(q, m, how)) { to = currency(m[1].str()); from = currency(m[3].str()); if (m[2].matched) v = num(m[2].str()); }
    else if (std::regex_match(q, m, rate)) from = currency(m[1].str()), to = currency(m[2].str());
    if (!from || !to || !strcmp(from, to)) return a;
    NSDictionary* j = as<NSDictionary>(fetch_json([NSString stringWithFormat:
        @"https://api.frankfurter.dev/v1/latest?base=%s&symbols=%s", from, to]));
    double r = [as<NSDictionary>(j[@"rates"])[@(to)] doubleValue];
    if (r <= 0) return a;
    double out = v * r;
    std::string vs = commas(v, v == floor(v) ? 0 : 2), os = commas(out, out >= 1 ? 2 : 4);
    std::string lhs = vs + " " + currency_name(from, v != 1), rhs = os + " " + currency_name(to, true);
    a.ok = true;
    a.say = lhs + " is about " + rhs + ".";
    a.pods = {{"Input interpretation", {"convert " + lhs + " to " + currency_name(to, true)}},
              {"Result", {rhs}},
              {"Exchange rate", {"1 " + std::string(from) + " = " + commas(r, 4) + " " + to + " (ECB, " + str(j[@"date"]) + ")"}}};
    return a;
}

Answer define(const std::string& q) {
    static const std::regex re("^(?:define|definition of|what is the definition of|what is the meaning of|meaning of|look up) (?:the word )?(.+?)$");
    static const std::regex re2("^what does (?:the word )?(.+?) mean$");
    std::smatch m;
    Answer a;
    std::string w;
    if (std::regex_match(q, m, re) || std::regex_match(q, m, re2)) w = trim(m[1].str());
    if (w.empty() || std::count(w.begin(), w.end(), ' ') > 1) return a;
    NSArray* j = as<NSArray>(fetch_json([NSString stringWithFormat:@"https://api.dictionaryapi.dev/api/v2/entries/en/%@", enc(w)]));
    NSDictionary* e = as<NSDictionary>(j.firstObject);
    if (!e) return a;
    Answer::Pod pod{str(e[@"word"]), {}};
    std::string ph = str(e[@"phonetic"]);
    if (!ph.empty()) pod.lines.push_back(ph);
    for (NSDictionary* mean in as<NSArray>(e[@"meanings"])) {
        std::string pos = str(mean[@"partOfSpeech"]);
        NSArray* defs = as<NSArray>(mean[@"definitions"]);
        for (NSUInteger i = 0; i < defs.count && i < 2; i++) {
            std::string d = str(as<NSDictionary>(defs[i])[@"definition"]);
            if (d.empty()) continue;
            if (a.say.empty()) a.say = pod.title + (pos.empty() ? "" : ", " + pos) + ": " + d;
            pod.lines.push_back(std::to_string(pod.lines.size() + (ph.empty() ? 1 : 0)) + ". " + (pos.empty() ? "" : "(" + pos + ") ") + d);
        }
        if (pod.lines.size() >= 5) break;
    }
    if (a.say.empty()) return a;
    a.say[0] = (char)toupper((unsigned char)a.say[0]);
    a.ok = true;
    a.pods = {pod};
    return a;
}

// Day of year events: fixed dates, Easter, US Thanksgiving.
bool event_date(std::string n, int year, int& mo, int& d, std::string& name) {
    if (n.rfind("the ", 0) == 0) n = n.substr(4);
    static const struct { const char* k; int mo, d; const char* name; } fixed[] = {
        {"christmas eve", 12, 24, "Christmas Eve"}, {"christmas", 12, 25, "Christmas"}, {"christmas day", 12, 25, "Christmas"},
        {"xmas", 12, 25, "Christmas"}, {"boxing day", 12, 26, "Boxing Day"}, {"new year's eve", 12, 31, "New Year's Eve"},
        {"new years eve", 12, 31, "New Year's Eve"}, {"new year", 1, 1, "New Year's Day"}, {"new year's", 1, 1, "New Year's Day"},
        {"new years", 1, 1, "New Year's Day"}, {"new year's day", 1, 1, "New Year's Day"}, {"new years day", 1, 1, "New Year's Day"},
        {"halloween", 10, 31, "Halloween"}, {"valentine's day", 2, 14, "Valentine's Day"}, {"valentines day", 2, 14, "Valentine's Day"},
        {"valentine's", 2, 14, "Valentine's Day"}, {"st patrick's day", 3, 17, "St. Patrick's Day"},
        {"saint patrick's day", 3, 17, "St. Patrick's Day"}, {"st patricks day", 3, 17, "St. Patrick's Day"},
        {"independence day", 7, 4, "Independence Day"}, {"the fourth of july", 7, 4, "Independence Day"},
        {"fourth of july", 7, 4, "Independence Day"}, {"april fools day", 4, 1, "April Fools' Day"},
        {"april fool's day", 4, 1, "April Fools' Day"}, {"guy fawkes night", 11, 5, "Guy Fawkes Night"},
        {"bonfire night", 11, 5, "Bonfire Night"}, {"earth day", 4, 22, "Earth Day"},
    };
    for (const auto& f : fixed) if (n == f.k) { mo = f.mo, d = f.d, name = f.name; return true; }
    if (n == "easter" || n == "easter sunday") {   // anonymous Gregorian algorithm
        int a = year % 19, b = year / 100, c = year % 100, dd = b / 4, e = b % 4, f = (b + 8) / 25, g = (b - f + 1) / 3,
            h = (19 * a + b - dd - g + 15) % 30, i = c / 4, k = c % 4, l = (32 + 2 * e + 2 * i - h - k) % 7, mm = (a + 11 * h + 22 * l) / 451;
        mo = (h + l - 7 * mm + 114) / 31, d = (h + l - 7 * mm + 114) % 31 + 1, name = "Easter";
        return true;
    }
    if (n == "thanksgiving" || n == "thanksgiving day") {   // 4th Thursday of November (US)
        struct tm t = {};
        t.tm_year = year - 1900, t.tm_mon = 10, t.tm_mday = 1, t.tm_hour = 12;
        mktime(&t);
        mo = 11, d = 1 + (4 - t.tm_wday + 7) % 7 + 21, name = "Thanksgiving";
        return true;
    }
    for (int i = 0; i < 12; i++) {   // "march 3", "3 march", "march 3rd"
        std::string mn = lower(kMonths[i]);
        std::smatch m;
        std::regex r1("^" + mn + " ([0-9]{1,2})(?:st|nd|rd|th)?$"), r2("^([0-9]{1,2})(?:st|nd|rd|th)? (?:of )?" + mn + "$");
        if (std::regex_match(n, m, r1) || std::regex_match(n, m, r2)) {
            mo = i + 1, d = atoi(m[1].str().c_str()), name = std::string(kMonths[i]) + " " + std::to_string(d);
            return d >= 1 && d <= 31;
        }
    }
    return false;
}

Answer days_until(const std::string& q) {
    static const std::regex until("^(?:how many (?:days|sleeps) (?:is it )?(?:until|till|til|to|before)|how long (?:is it )?(?:until|till|til|to|before)|days (?:until|till|to)) (.+?)$");
    static const std::regex when("^(?:when is|what day is|what date is|what day does|when does) (.+?)(?: fall| fall on| this year| next year)?$");
    std::smatch m;
    Answer a;
    bool ask_days = std::regex_match(q, m, until);
    if (!ask_days && !std::regex_match(q, m, when)) return a;
    time_t now = time(nullptr);
    struct tm t;
    localtime_r(&now, &t);
    int mo = 0, d = 0;
    std::string name;
    if (!event_date(trim(m[1].str()), t.tm_year + 1900, mo, d, name)) return a;
    int year = t.tm_year + 1900;
    auto days_to = [&](int y) {
        struct tm e = {};
        e.tm_year = y - 1900, e.tm_mon = mo - 1, e.tm_mday = d, e.tm_hour = 12;
        struct tm today = t;
        today.tm_hour = 12, today.tm_min = today.tm_sec = 0;
        return (int)lround(difftime(mktime(&e), mktime(&today)) / 86400);
    };
    int n = days_to(year);
    if (n < 0) { year++; event_date(trim(m[1].str()), year, mo, d, name); n = days_to(year); }
    struct tm e = {};
    e.tm_year = year - 1900, e.tm_mon = mo - 1, e.tm_mday = d, e.tm_hour = 12;
    mktime(&e);
    char buf[64];
    strftime(buf, sizeof buf, "%A, %B %-d, %Y", &e);
    a.ok = true;
    std::string ns = n == 0 ? "today" : n == 1 ? "tomorrow" : "in " + std::to_string(n) + " days";
    a.say = n == 0 ? name + " is today!" : ask_days ? (n == 1 ? name + " is tomorrow." : "There are " + std::to_string(n) + " days until " + name + ".")
                                                  : name + " is on " + buf + ", " + ns + ".";
    a.pods = {{"Input interpretation", {name + " " + std::to_string(year)}}, {"Result", {buf, ns}}};
    return a;
}

Answer distance(const std::string& q) {
    static const std::regex r1("^how far (?:away )?is (.+?) from (.+?)$");
    static const std::regex r2("^(?:what is )?the distance (?:between|from) (.+?) (?:and|to) (.+?)$");
    static const std::regex r3("^how far is it (?:from )?(.+?) to (.+?)$");
    std::smatch m;
    Answer a;
    if (!std::regex_match(q, m, r1) && !std::regex_match(q, m, r2) && !std::regex_match(q, m, r3)) return a;
    std::string x = trim(m[1].str()), y = trim(m[2].str());
    for (const std::string& s : {x, y})
        for (const char* sky : {"earth", "the earth", "the sun", "sun", "the moon", "moon", "here"}) if (s == sky) return a;
    Geo g1 = geo(x), g2 = geo(y);
    if (!g1.ok || !g2.ok) return a;
    const double R = 6371.0088, rad = M_PI / 180;
    double dl = (g2.lat - g1.lat) * rad, dn = (g2.lon - g1.lon) * rad;
    double h = sin(dl / 2) * sin(dl / 2) + cos(g1.lat * rad) * cos(g2.lat * rad) * sin(dn / 2) * sin(dn / 2);
    double km = 2 * R * asin(std::min(1.0, sqrt(h))), mi = km / 1.609344;
    std::string ks = commas(km, km < 10 ? 1 : 0), ms = commas(mi, mi < 10 ? 1 : 0);
    a.ok = true;
    a.say = g1.name + " is about " + ks + " kilometers, or " + ms + " miles, from " + g2.name + " in a straight line.";
    a.pods = {{"Input interpretation", {"distance from " + place_name(g1) + " to " + place_name(g2)}},
              {"Result", {ks + " km  (" + ms + " miles)", "great-circle distance"}}};
    return a;
}

Answer sun(const std::string& q, double lat, double lon, bool have_loc) {
    static const std::regex re("^(?:when is|what time is|when will be|what time will be|when does|what time does) (?:the )?(sunrise|sunset|sun rise|sun set|the sun rise|the sun set|sun come up|sun go down)(?: today| tonight)?(?: (tomorrow))?(?: in (.+?))?(?: (tomorrow|today|tonight))?$");
    std::smatch m;
    Answer a;
    if (!std::regex_match(q, m, re)) return a;
    std::string what = m[1].str();
    bool rise = what.find("rise") != std::string::npos || what.find("up") != std::string::npos;
    bool tomorrow = m[2].matched || (m[4].matched && m[4].str() == "tomorrow");
    std::string where;
    if (m[3].matched) {
        Geo g = geo(m[3].str());
        if (!g.ok) return a;
        lat = g.lat, lon = g.lon, where = g.name, have_loc = true;
    }
    if (!have_loc) { a.ok = true; a.say = "I don't know where you are. Try asking for a city, like 'when is sunset in London'."; return a; }
    NSDictionary* j = as<NSDictionary>(fetch_json([NSString stringWithFormat:
        @"https://api.open-meteo.com/v1/forecast?latitude=%.4f&longitude=%.4f&daily=sunrise,sunset&timezone=auto&forecast_days=2", lat, lon]));
    NSArray* list = as<NSArray>(as<NSDictionary>(j[@"daily"])[rise ? @"sunrise" : @"sunset"]);
    if (list.count < 2) return a;
    std::string iso = str(list[tomorrow ? 1 : 0]);   // "2026-12-08T07:51" local
    int hh = 0, mm = 0;
    if (iso.size() < 16 || sscanf(iso.c_str() + 11, "%d:%d", &hh, &mm) != 2) return a;
    char tb[16];
    snprintf(tb, sizeof tb, "%d:%02d %s", hh % 12 ? hh % 12 : 12, mm, hh < 12 ? "AM" : "PM");
    std::string ev = rise ? "sunrise" : "sunset", day = tomorrow ? "tomorrow" : "today";
    a.ok = true;
    a.say = std::string(rise ? "The sun rises" : "The sun sets") + " at " + tb + " " + day + (where.empty() ? "" : " in " + where) + ".";
    a.pods = {{"Input interpretation", {ev + " " + day + (where.empty() ? "" : " in " + where)}}, {"Result", {std::string(tb) + " local time"}}};
    return a;
}
}  // namespace

Answer quick(const std::string& question, double lat, double lon, bool have_loc) {
    std::string q = normalize(question);
    if (q.empty()) return {};
    for (auto f : {time_in, money, define, days_until, distance}) {
        Answer a = f(q);
        if (a.ok) return a;
    }
    return sun(q, lat, lon, have_loc);
}

std::string text_image(const std::string& text, bool bold) {
    const CGFloat scale = 2, width = 268, pad = 4;   // points: the card's inner width on a 320 pt screen
    CTFontRef font = CTFontCreateWithName(bold ? CFSTR("Helvetica-Bold") : CFSTR("Helvetica"), 16 * scale, nullptr);
    CGColorSpaceRef rgb = CGColorSpaceCreateDeviceRGB();
    const CGFloat ink[] = {0.2, 0.2, 0.2, 1};
    CGColorRef color = CGColorCreate(rgb, ink);
    NSDictionary* attrs = @{(__bridge id)kCTFontAttributeName: (__bridge id)font, (__bridge id)kCTForegroundColorAttributeName: (__bridge id)color};
    NSAttributedString* as = [[NSAttributedString alloc] initWithString:@(text.c_str()) ?: @"" attributes:attrs];
    CTFramesetterRef fs = CTFramesetterCreateWithAttributedString((__bridge CFAttributedStringRef)as);
    const CGFloat w = (width - 2 * pad) * scale;
    CGSize sz = CTFramesetterSuggestFrameSizeWithConstraints(fs, CFRangeMake(0, 0), nullptr, CGSizeMake(w, CGFLOAT_MAX), nullptr);
    size_t W = (size_t)(width * scale), H = (size_t)ceil(sz.height + 2 * pad * scale);
    CGContextRef cg = CGBitmapContextCreate(nullptr, W, H, 8, 0, rgb, kCGImageAlphaPremultipliedLast);
    CGMutablePathRef path = CGPathCreateMutable();
    CGPathAddRect(path, nullptr, CGRectMake(pad * scale, pad * scale, w, ceil(sz.height)));
    CTFrameRef frame = CTFramesetterCreateFrame(fs, CFRangeMake(0, 0), path, nullptr);
    CTFrameDraw(frame, cg);
    CGImageRef img = CGBitmapContextCreateImage(cg);
    NSMutableData* png = [NSMutableData data];
    CGImageDestinationRef dst = CGImageDestinationCreateWithData((__bridge CFMutableDataRef)png, CFSTR("public.png"), 1, nullptr);
    CGImageDestinationAddImage(dst, img, nullptr);
    CGImageDestinationFinalize(dst);
    CFRelease(dst); CGImageRelease(img); CFRelease(frame); CGPathRelease(path); CGContextRelease(cg);
    CFRelease(fs); CGColorRelease(color); CGColorSpaceRelease(rgb); CFRelease(font);
    return keep_bytes(png);
}

bool image(const std::string& id, std::string& bytes, std::string& mime) {
    std::lock_guard<std::mutex> l(g_img_mu);
    for (const auto& i : g_imgs)
        if (i.first == id) { bytes = i.second.first; mime = i.second.second; return true; }
    return false;
}

}  // namespace net::knowledge
