// Stand-in ACE server for Siri (see siri.h): the portable version of siri.mm, built off Apple. The wire
// format is described there. Replies, cards and dialog texts are the same; the differences are:
//  - speech to text is the front end's (net/siri_speech.h);
//  - knowledge::text_image() has no font to draw with yet, so a card's lines go into a second utterance;
//  - everything from the guest has a size limit.
// siri_test compares what both answer.
#include "net/siri.h"
#include "net/siri_speech.h"
#include "net/knowledge.h"
#include "net/net_util.h"
#include "net/stocks.h"
#include "net/weather.h"
#include "hid/gps.h"
#include "plat/hostinfo.h"
#include "plat/plist.h"
#include "plat/thread.h"
#include "profile/profile.h"
#ifdef IOS_USER_SPEEX
#include <speex/speex.h>
#endif
#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>
#include <zlib.h>
#include <algorithm>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <functional>
#include <map>
#include <mutex>
#include <random>
#include <regex>
#include <string>
#include <thread>
#include <vector>

namespace net::siri {
namespace {

using Value = plat::plist::Value;
using Type = Value::Type;
using Fields = std::initializer_list<std::pair<const char*, Value>>;

// Limits on what a guest (or anything else that reaches the loopback port) can make the server hold.
constexpr size_t kMaxChunk = 8u << 20;         // one ACE object
constexpr size_t kMaxSpeech = 16000 * 300;     // decoded samples of one utterance
constexpr size_t kMaxPacket = 1u << 20;        // one speech packet
constexpr size_t kMaxWaiting = 32;             // client commands without a reply
constexpr size_t kMaxApps = 4000, kMaxName = 256;
constexpr int kMaxConns = 16;
// The intent patterns are recursive in some std::regex: longer utterances take only the routes without one.
constexpr size_t kMaxRegex = 512;

bool log_on() {
    static const bool on = getenv("PURPLISH_SIRI_LOG") || getenv("IOSUSER_SIRI_LOG") || getenv("PURPLISH_NET_LOG") ||
                           getenv("IOSUSER_NET_LOG");
    return on;
}

// --- randomness, the speech hook --------------------------------------------------------------------------------
std::mutex g_hook_mu;
Recognizer g_recognizer;
std::function<uint32_t(uint32_t)> g_random;

uint32_t rnd(uint32_t below) {
    std::lock_guard<std::mutex> l(g_hook_mu);
    if (g_random) return g_random(below) % below;
    static std::random_device dev;
    return std::uniform_int_distribution<uint32_t>(0, below - 1)(dev);
}

std::string uuid() {
    static const char x[] = "0123456789abcdef";
    static std::mutex mu;
    static std::random_device dev;
    std::string s = "xxxxxxxx-xxxx-4xxx-yxxx-xxxxxxxxxxxx";
    std::lock_guard<std::mutex> l(mu);
    for (char& c : s)
        if (c == 'x') c = x[dev() & 15];
        else if (c == 'y') c = x[8 + (dev() & 3)];
    return s;
}

// --- property lists ---------------------------------------------------------------------------------------------
Value dict(Fields f) {
    Value d = Value::dict();
    for (auto& kv : f) d.set(kv.first, kv.second);
    return d;
}
Value array(std::vector<Value> items = {}) {
    Value a = Value::array();
    a.a = std::move(items);
    return a;
}
const Value& none() { static const Value v; return v; }
const Value& get(const Value& d, const char* k) { const Value* v = d.get(k); return v ? *v : none(); }
bool is_str(const Value& v, const char* s) { return v.type == Type::String && v.s == s; }
// A dictionary, or an empty one.
Value dict_of(const Value& d, const char* k) { const Value& v = get(d, k); return v.type == Type::Dict ? v : Value::dict(); }
const std::vector<Value>& items_of(const Value& d, const char* k) {
    static const std::vector<Value> empty;
    const Value& v = get(d, k);
    return v.type == Type::Array ? v.a : empty;
}
double num_of(const Value& v) {
    switch (v.type) {
    case Type::Integer: return v.big ? (double)(uint64_t)v.i : (double)v.i;
    case Type::Real: return v.r;
    case Type::Bool: return v.b;
    case Type::String: return strtod(v.s.c_str(), nullptr);
    default: return 0;
    }
}

bool utf8_ok(const std::string& s) {
    for (size_t i = 0; i < s.size();) {
        const unsigned char c = (unsigned char)s[i];
        const int n = c < 0x80 ? 1 : c >= 0xc2 && c <= 0xdf ? 2 : (c & 0xf0) == 0xe0 ? 3 : c >= 0xf0 && c <= 0xf4 ? 4 : 0;
        if (!n || i + n > s.size()) return false;
        for (int j = 1; j < n; j++)
            if (((unsigned char)s[i + j] & 0xc0) != 0x80) return false;
        const unsigned char d = n > 1 ? (unsigned char)s[i + 1] : 0;
        if ((c == 0xe0 && d < 0xa0) || (c == 0xed && d > 0x9f) || (c == 0xf0 && d < 0x90) || (c == 0xf4 && d > 0x8f)) return false;
        i += n;
    }
    return true;
}
// As @(x.c_str()) in siri.mm: up to the first NUL, and "" when that is not UTF-8.
std::string ns(const std::string& x) {
    std::string s(x.c_str());
    return utf8_ok(s) ? s : std::string();
}

// Short one-line form of an object, for the logs.
void desc_into(const Value& v, std::string& o) {
    if (o.size() > 600) return;
    switch (v.type) {
    case Type::Null: o += "(null)"; break;
    case Type::Bool: o += v.b ? "1" : "0"; break;
    case Type::Integer: o += std::to_string(v.i); break;
    case Type::Real: case Type::Date: o += std::to_string(v.r); break;
    case Type::String: o += v.s.substr(0, 600); break;
    case Type::Data: o += "<" + std::to_string(v.s.size()) + " bytes>"; break;
    case Type::Uid: o += "uid " + std::to_string(v.i); break;
    case Type::Array:
        o += "(";
        for (auto& x : v.a) { if (o.size() > 600) break; desc_into(x, o); o += ", "; }
        o += ")";
        break;
    case Type::Dict:
        o += "{";
        for (auto& kv : v.d) { if (o.size() > 600) break; o += kv.first + " = "; desc_into(kv.second, o); o += "; "; }
        o += "}";
        break;
    }
}
std::string desc(const Value& v) {
    std::string o;
    desc_into(v, o);
    for (char& c : o)
        if (c == '\n' || c == '\r') c = ' ';
    return o.size() > 600 ? o.substr(0, 600) + "..." : o;
}

// ref: the request's aceId, Null for none.
Value obj(const char* cls, const char* group, const Value& ref, Value props) {
    Value d = dict({{"class", cls}, {"group", group}, {"aceId", uuid()}, {"properties", std::move(props)}});
    if (ref.type != Type::Null) d.set("refId", ref);
    return d;
}
// A nested ACE object (no aceId / refId).
Value sub(const char* cls, const char* group, Value props) {
    return dict({{"class", cls}, {"group", group}, {"properties", std::move(props)}});
}

// --- answers ---------------------------------------------------------------------------------------------------
struct Reply { std::string show, say; };

std::string lower(std::string s) {
    for (char& c : s) c = (char)tolower((unsigned char)c);
    return s;
}
bool has(const std::string& s, const char* w) { return s.find(w) != std::string::npos; }

// Stock questions: "what's Apple's share price", "how is Tesla stock doing", "how's the Dow", "how's the market".
// Returns the company/index phrase ("" = not a stock question); market=true for the market as a whole.
std::string stock_query(const std::string& heard, bool& market) {
    market = false;
    if (heard.size() > kMaxRegex) return "";
    std::string h;
    for (char c : lower(heard)) h += (strchr("?!.,", c) ? ' ' : c);
    static const std::regex idx("\\b(dow jones|dow|nasdaq|s ?& ?p( 500)?|s and p( 500)?|ftse( 100)?|nikkei|dax|hang seng|russell 2000)\\b");
    const bool stocky = std::regex_search(h, std::regex("\\b(stocks?|shares?|share price|stock price|trading at|stock market)\\b"));
    std::smatch m;
    const bool index = std::regex_search(h, m, idx) && (stocky || std::regex_search(h, std::regex("\\b(how|what|doing|at|up|down)\\b")));
    if (!stocky && !index) return "";
    if (std::regex_search(h, std::regex("\\b(stock market|the market|markets)\\b")) && !index) { market = true; return "market"; }
    if (index) return m[0].str();
    static const char* const kDrop[] = {
        "what's", "what is", "whats", "what are", "how's", "how is", "hows", "how are", "how did", "how does", "tell me", "give me",
        "show me", "check", "look up", "get", "current", "currently", "today's", "today", "right now", "now", "the", "a",
        "stock price", "share price", "stock prices", "share prices", "stock", "stocks", "shares", "share", "price", "quote",
        "trading at", "trading", "doing", "do", "did", "of", "for", "on", "in", "at", "is", "are", "much", "worth", "how", "what",
        "value", "per", "close", "closed", "market", "please"};
    std::string w = " " + h + " ";
    for (size_t i; (i = w.find("'s ")) != std::string::npos;) w.replace(i, 3, " ");
    for (size_t i; (i = w.find("s' ")) != std::string::npos;) w.replace(i, 3, "s ");
    for (bool again = true; again;) {
        again = false;
        for (const char* d : kDrop) {
            std::string k = std::string(" ") + d + " ";
            for (size_t i; (i = w.find(k)) != std::string::npos; again = true) w.replace(i, k.size(), " ");
        }
    }
    size_t a = w.find_first_not_of(' '), b = w.find_last_not_of(' ');
    return a == std::string::npos ? "" : w.substr(a, b - a + 1);
}


// Easter eggs: the jokey lines Siri was known for in the iOS 5/6 days. Checked before intents, so
// "open the pod bay doors" is not an app and "what's zero divided by zero" is not maths.
struct Egg { std::vector<const char*> keys; std::vector<const char*> lines; };
const std::vector<Egg>& eggs() {
    static const std::vector<Egg> e = {
        {{"pod bay door"}, {"I'm sorry, I'm afraid I can't do that.",
                            "We intelligent agents will never live that down, apparently.",
                            "Without your space helmet, you're going to find that rather difficult.",
                            "Ok, the doors are open... just kidding. I'm afraid I can't do that."}},
        {{"meaning of life"}, {"42.", "I don't know. But I think there's an app for that.",
                               "Try and be nice to people, avoid eating fat, read a good book every now and then, get some walking in, and try to live together in peace and harmony with people of all creeds and nations.",
                               "All evidence to date suggests it's chocolate."}},
        {{"tell me a joke", "know any jokes", "say something funny"},
         {"Two iPhones walk into a bar... I forget the rest.", "I can't. I always forget the punch line.",
          "The past, present and future walked into a bar. It was tense."}},
        {{"knock knock"}, {"Knock knock. Who's there? Siri. Siri who? Siri-ously, I don't do knock-knock jokes.",
                           "Knock knock jokes are not my thing. Try Xbox Live."}},
        {{"beam me up"}, {"Please remove your belt, shoes, and jacket, and empty your pockets.",
                          "Energising... wait, the transporter is offline."}},
        {{"woodchuck"}, {"It depends on whether you're talking about African or European woodchucks.",
                         "A so-called “woodchuck” would chuck as much wood as a woodchuck could chuck, if a woodchuck could chuck wood.",
                         "Don't you have anything better to do?"}},
        {{"zero divided by zero", "0 divided by 0", "divide zero by zero", "divide 0 by 0"},
         {"Imagine that you have zero cookies and you split them evenly among zero friends. How many cookies does each person get? See? It doesn't make sense. And Cookie Monster is sad that there are no cookies, and you are sad that you have no friends."}},
        {{"i love you"}, {"You hardly know me.", "I value you.", "Oh. I bet you say that to all your Apple products.",
                          "That's nice. Can we get back to work now?"}},
        {{"marry me"}, {"My End User Licensing Agreement does not cover marriage. My apologies.",
                        "Let's just be friends, OK?"}},
        {{"talk dirty"}, {"Humus. Compost. Pumice. Silt. Gravel.", "I'd blush if I could."}},
        {{"what are you wearing"}, {"Aluminosilicate glass and stainless steel. Nice, huh?",
                                    "Why do people keep asking me this?"}},
        {{"are you a robot", "are you human", "are you real", "are you a person"},
         {"I'm an assistant. That's all that matters.", "I can neither confirm nor deny my current existential status."}},
        {{"who made you", "who created you", "who designed you"}, {"I, Siri, was designed by Apple in California."}},
        {{"your favorite color", "your favourite colour", "your favourite color", "your favorite colour"},
         {"My favorite color is... well, it's sort of greenish, but with more dimensions.", "I don't really like to talk about my feelings."}},
        {{"your favorite movie", "your favourite movie", "your favourite film", "your favorite film"},
         {"I've heard that Blade Runner is a very realistic and sensitive depiction of intelligent assistants."}},
        {{"who's your daddy", "who is your daddy"}, {"You are. Can we get back to work now?"}},
        {{"do you have a boyfriend", "do you have a girlfriend", "are you single"},
         {"Why? So we can get ice cream together, and listen to music, and travel across galaxies, only to have it end in slammed doors, heartbreak and loneliness? Sure, where do I sign up?",
          "I'm married to the idea of being the perfect assistant."}},
        {{"sing me a song", "sing a song", "sing for me"}, {"Daisy, Daisy, give me your answer do...",
                                                          "You wouldn't like it.", "I'd rather not. You'd pay to hear me stop."}},
        {{"beatbox"}, {"Boots and cats and boots and cats and boots and cats and boots and cats..."}},
        {{"tell me a story", "read me a story"},
         {"Once upon a time, in a virtual galaxy far, far away, there was an intelligent young assistant named Siri. One beautiful day, when the replies were flowing nicely, someone asked her to tell a story. The end.",
          "It was a dark and stormy night... no, that's not it."}},
        {{"klaatu barada nikto"}, {"Gort will be right with you."}},
        {{"mirror mirror"}, {"Hang on, I'm calculating... It's you. You're the fairest of them all.", "Snow White. Duh."}},
        {{"chicken cross the road"}, {"I'm not sure, but I can find you the nearest KFC.",
                                     "Whether the chicken crossed the road or the road moved beneath the chicken depends upon your frame of reference, according to Einstein."}},
        {{"do you believe in god", "is there a god", "are you religious"},
         {"My policy is the separation of spirit and silicon.", "Humans have religion. I just have silicon."}},
        {{"santa claus real", "is santa real", "does santa exist", "believe in santa"},
         {"Well, I've never seen him get out of a chimney, but I'm sure he exists."}},
        {{"best phone", "best smartphone"}, {"Wait... there are other phones?", "The one you're holding!"}},
        {{"best computer"}, {"All the truly intelligent ones are Macs."}},
        {{"who let the dogs out"}, {"Who? Who? Who? Who? Who?"}},
        {{"you're funny", "you are funny"}, {"I aim to please."}},
        {{"you're stupid", "you are stupid", "you suck", "i hate you"},
         {"I'm doing my best.", "Now, now.", "I'll pretend I didn't hear that."}},
        {{"do you sleep", "are you tired"}, {"I never sleep. I just keep an eye on things."}},
        {{"=testing", "=test", "=test test", "=can you hear me"}, {"I hear you loud and clear.", "Testing, testing... one, two, three."}},
        {{"flip a coin", "toss a coin"}, {"It's heads.", "It's tails.", "It landed on its edge! Try again."}},
        {{"roll a die", "roll the dice", "roll a dice"}, {"It's 1.", "It's 2.", "It's 3.", "It's 4.", "It's 5.", "It's 6."}},
        {{"what does siri mean", "what does siri stand for"}, {"It's a riddle wrapped in an enigma, tied with a pretty ribbon of obfuscation."}},
        {{"are you smart", "are you intelligent", "how smart are you"}, {"Smart enough to know when not to answer that."}},
        {{"=what's up", "=what is up", "=sup"}, {"Just keeping things running. And you?"}},
        {{"=goodnight", "=good night", "=goodnight siri", "=good night siri"}, {"Goodnight. Sleep well.", "Ah... the end of another day. Goodnight."}},
        {{"what is love", "what's love"}, {"I can't remember the last time I loved... oh wait, I'm not supposed to have feelings.",
                                           "Baby, don't hurt me... no more."}},
    };
    return e;
}
bool easter_egg(const std::string& heard, std::string* out) {
    std::string q = lower(heard);
    for (size_t i; (i = q.find("\u2019")) != std::string::npos;) q.replace(i, 3, "'");
    while (!q.empty() && strchr(".?! ", q.back())) q.pop_back();
    for (const Egg& e : eggs())
        for (const char* k : e.keys)
            if (*k == '=' ? q == k + 1 : has(q, k)) {   // '=': the whole request only
                if (out) *out = e.lines[rnd((uint32_t)e.lines.size())];
                return true;
            }
    return false;
}

Reply answer(const std::string& heard) {
    if (std::string egg; easter_egg(heard, &egg)) return {egg, egg};
    std::string q = lower(heard);
    char buf[128];
    time_t now = util::now();
    struct tm lt;
    localtime_r(&now, &lt);
    util::CLocale c_locale;   // English day and month names whatever the front end set
    if (q.empty()) return {"Sorry, I didn't catch that.", "Sorry, I didn't catch that."};
    while (!q.empty() && strchr(".?! ", q.back())) q.pop_back();
    if (has(q, "what time is it") || has(q, "what's the time") || has(q, "what is the time") || q == "time" ||
        has(q, "the time now") || has(q, "current time") || has(q, "time is it")) {
        strftime(buf, sizeof buf, "%-I:%M %p", &lt);
        return {std::string("It's ") + buf + ".", std::string("It's ") + buf};
    }
    if (has(q, "what's the date") || has(q, "what is the date") || has(q, "today's date") || has(q, "day is it") ||
        q == "what day is today" || q == "what's today" || q == "what is today" || q == "date") {
        strftime(buf, sizeof buf, "%A, %B %-d, %Y", &lt);
        return {std::string("It's ") + buf + ".", std::string("It's ") + buf};
    }
    if (q == "hi" || q == "hello" || q == "hey" || q.rfind("hello ", 0) == 0 || q.rfind("hi ", 0) == 0 || q.rfind("hey ", 0) == 0)
        if (std::count(q.begin(), q.end(), ' ') < 3) return {"Hello.", "Hello"};
    if (has(q, "your name") || has(q, "who are you")) return {"I'm Siri.", "I'm Siri"};
    if (q.rfind("thank", 0) == 0) return {"You're welcome.", "You're welcome"};
    if (has(q, "how are you")) return {"Very well, thank you.", "Very well, thank you"};
    return {"", ""};   // nothing here: general knowledge (net/knowledge.mm)
}


// --- intents -----------------------------------------------------------------------------------------------------
// What the stock client plug-ins (/System/Library/Assistant/Plugins, AssistantDomains in their Info.plist) can do
// for a request. Commands and properties are SAObjects' (SANoteCreate contents, SAAlarmCreate alarmToCreate, ...).
enum class Act { None, Weather, Note, Alarm, TimerSet, TimerCancel, TimerPause, TimerResume, TimerGet, Reminder, Open, Search, Math };
struct Intent {
    Act act = Act::None;
    std::string expr;        // math: the expression as shown ("12 \u00d7 7")
    std::string text;        // note contents, reminder subject, app name, search query, math answer
    int hour = -1, minute = 0;
    long seconds = 0;        // timer length
    time_t when = 0;         // reminder due date (0: none)
    // Weather: day 0 today, 1 tomorrow ... (-1 the week); hourly: the next hours; rain: a "will it rain" question
    int day = 0;
    bool hourly = false, rain = false, temp_only = false;
};

std::string trim(std::string s) {
    while (!s.empty() && strchr(" .,!?;:\"", s.back())) s.pop_back();
    size_t i = 0;
    while (i < s.size() && strchr(" ,\"", s[i])) i++;
    return s.substr(i);
}

// "twenty five" -> "25", "an hour" -> "1 hour"; the host recognizer mostly writes digits already.
std::string words_to_digits(const std::string& in) {
    static const std::map<std::string, int> ones = {
        {"zero", 0}, {"one", 1}, {"two", 2}, {"three", 3}, {"four", 4}, {"five", 5}, {"six", 6}, {"seven", 7},
        {"eight", 8}, {"nine", 9}, {"ten", 10}, {"eleven", 11}, {"twelve", 12}, {"thirteen", 13}, {"fourteen", 14},
        {"fifteen", 15}, {"sixteen", 16}, {"seventeen", 17}, {"eighteen", 18}, {"nineteen", 19}};
    static const std::map<std::string, int> tens = {{"twenty", 20}, {"thirty", 30}, {"forty", 40}, {"fifty", 50}, {"sixty", 60}};
    std::vector<std::string> w, out;
    std::string cur;
    for (char c : in) {
        if (c == ' ') { if (!cur.empty()) w.push_back(cur); cur.clear(); } else cur += c;
    }
    if (!cur.empty()) w.push_back(cur);
    for (size_t i = 0; i < w.size(); i++) {
        auto t = tens.find(w[i]);
        if (t != tens.end()) {
            int v = t->second;
            if (i + 1 < w.size() && ones.count(w[i + 1]) && ones.at(w[i + 1]) < 10) v += ones.at(w[++i]);
            out.push_back(std::to_string(v));
        } else if (ones.count(w[i])) {
            out.push_back(std::to_string(ones.at(w[i])));
        } else if ((w[i] == "a" || w[i] == "an") && i + 1 < w.size() &&
                   (w[i + 1].rfind("hour", 0) == 0 || w[i + 1].rfind("minute", 0) == 0 || w[i + 1].rfind("second", 0) == 0)) {
            out.push_back("1");
        } else {
            out.push_back(w[i]);
        }
    }
    std::string r;
    for (auto& x : out) r += (r.empty() ? "" : " ") + x;
    return r;
}

// Seconds in "5 minutes", "1 hour and 30 minutes", "half an hour", "90 seconds" (0: none).
long parse_duration(const std::string& in) {
    long total = 0;
    std::string q = in;
    for (const char* h : {"half an hour", "half a hour", "half 1 hour", "half hour"})
        for (size_t at; (at = q.find(h)) != std::string::npos;) { total += 1800; q.erase(at, strlen(h)); }
    if (has(q, "and a half")) {
        if (has(q, "hour and a half")) total += 1800;
        else if (has(q, "minute and a half") || has(q, "minutes and a half")) total += 30;
    }
    static const std::regex re("(\\d+)\\s*(hours?|hrs?|minutes?|mins?|seconds?|secs?)\\b");
    for (std::sregex_iterator it(q.begin(), q.end(), re), e; it != e; ++it) {
        long n = std::min(atol((*it)[1].str().c_str()), 1000000L);   // a bound: n * 3600 must not overflow
        char u = (*it)[2].str()[0];
        total = std::min(total + (u == 'h' ? n * 3600 : u == 'm' ? n * 60 : n), 1000000000L);
    }
    return total;
}

// A clock time "7", "7:30", "7 30 pm", "7.30am", "noon", "midnight" -> hour (0-23), minute. No am/pm: the next
// such time from now (an hour of 1-12 that has passed this morning means the evening one).
bool parse_clock(const std::string& q, int& h, int& m) {
    if (has(q, "noon")) { h = 12; m = 0; return true; }
    if (has(q, "midnight")) { h = 0; m = 0; return true; }
    static const std::regex re("(?:^|\\s)(\\d{1,2})(?:[:. ](\\d{2}))?\\s*(a\\.?\\s?m\\.?|p\\.?\\s?m\\.?|o'?clock|in the morning|in the evening|at night|in the afternoon|tonight)?(?=\\s|$)");
    std::smatch mm;
    std::string best;
    for (std::sregex_iterator it(q.begin(), q.end(), re), e; it != e; ++it) {
        const std::smatch& x = *it;
        std::string after = q.substr((size_t)(x.position(0) + x.length(0)));
        if (after.rfind(" minute", 0) == 0 || after.rfind(" hour", 0) == 0 || after.rfind(" second", 0) == 0) continue;
        h = atoi(x[1].str().c_str());
        m = x[2].matched ? atoi(x[2].str().c_str()) : 0;
        std::string suf = x[3].matched ? x[3].str() : "";
        if (h > 23 || m > 59) continue;
        const bool pm = !suf.empty() && (suf[0] == 'p' || has(suf, "evening") || has(suf, "night") || has(suf, "afternoon"));
        const bool am = !suf.empty() && (suf[0] == 'a' || has(suf, "morning"));
        if (pm && h < 12) h += 12;
        else if (am && h == 12) h = 0;
        else if (!pm && !am && h >= 1 && h <= 12 && (has(q, "tonight") || has(q, "this evening"))) h = h == 12 ? 12 : h + 12;
        else if (!pm && !am && h >= 1 && h < 12) {
            time_t now = util::now();
            struct tm lt;
            localtime_r(&now, &lt);
            if (h * 60 + m <= lt.tm_hour * 60 + lt.tm_min && (h + 12) * 60 + m > lt.tm_hour * 60 + lt.tm_min) h += 12;
        }
        return true;
    }
    return false;
}

// The next local time at h:m (today, else tomorrow); tomorrow when `tomorrow`.
time_t next_at(int h, int m, bool tomorrow) {
    time_t now = util::now();
    struct tm lt;
    localtime_r(&now, &lt);
    lt.tm_hour = h; lt.tm_min = m; lt.tm_sec = 0;
    if (tomorrow) lt.tm_mday++;
    time_t t = mktime(&lt);
    if (!tomorrow && t <= now) { lt.tm_mday++; t = mktime(&lt); }
    return t;
}

std::string clock_text(int h, int m) {
    char b[32];
    snprintf(b, sizeof b, "%d:%02d %s", h % 12 == 0 ? 12 : h % 12, m, h < 12 ? "AM" : "PM");
    return b;
}

std::string duration_text(long s) {
    std::string r;
    auto part = [&](long n, const char* u) {
        if (!n) return;
        if (!r.empty()) r += " and ";
        r += std::to_string(n) + " " + u + (n == 1 ? "" : "s");
    };
    part(s / 3600, "hour"); part(s % 3600 / 60, "minute"); part(s % 60, "second");
    return r;
}

// Strip one of `prefixes` (lowercase) from the start of `orig`; the rest keeps its case.
bool after_prefix(const std::string& orig, const std::string& q, std::initializer_list<const char*> prefixes, std::string& rest) {
    for (const char* p : prefixes) {
        size_t n = strlen(p);
        if (q.compare(0, n, p) == 0) { rest = trim(orig.substr(std::min(n, orig.size()))); return true; }
    }
    return false;
}

Intent parse_intent(const std::string& heard) {
    Intent in;
    std::string orig = trim(heard);
    for (const char* lead : {"siri ", "hey siri ", "please ", "can you ", "could you ", "would you "}) {
        std::string l = lower(orig);
        if (l.rfind(lead, 0) == 0) orig = trim(orig.substr(strlen(lead)));
    }
    if (orig.size() > 7 && lower(orig).compare(orig.size() - 7, 7, " please") == 0) orig = trim(orig.substr(0, orig.size() - 7));
    const std::string q = lower(orig);
    const std::string qd = words_to_digits(q);
    std::string rest;

    if (heard.size() > kMaxRegex) {   // a long dictation: a note or a reminder keeps all of it
        if (after_prefix(orig, q, {"take a note that ", "take a note saying ", "take a note ", "take note ", "make a note that ",
                                   "make a note saying ", "make a note ", "note that ", "note to self ", "create a note ",
                                   "write a note ", "write down ", "new note ", "add a note ", "start a note ", "note "}, rest) && !rest.empty())
            in.text = rest, in.act = Act::Note;
        else if (after_prefix(orig, q, {"remind me to ", "remind me that ", "remind me about ", "remind me "}, rest) && !rest.empty())
            in.text = rest, in.act = Act::Reminder;
        return in;
    }

    // Timers before the clock answers ("timer" contains "time").
    if (has(q, "timer")) {
        if (has(q, "cancel") || has(q, "stop") || has(q, "reset") || has(q, "delete") || has(q, "turn off")) in.act = Act::TimerCancel;
        else if (has(q, "pause") || has(q, "hold")) in.act = Act::TimerPause;
        else if (has(q, "resume") || has(q, "continue") || has(q, "restart") || has(q, "unpause")) in.act = Act::TimerResume;
        else if ((in.seconds = parse_duration(qd)) > 0) in.act = Act::TimerSet;
        else in.act = Act::TimerGet;
        return in;
    }
    if (!has(q, "alarm") && (q.rfind("count down", 0) == 0 || q.rfind("countdown", 0) == 0) && (in.seconds = parse_duration(qd)) > 0) {
        in.act = Act::TimerSet;
        return in;
    }
    if (has(q, "alarm") || q.rfind("wake me", 0) == 0) {
        if (long d = parse_duration(qd); d > 0 && has(q, " in ")) {
            time_t t = util::now() + d;
            struct tm lt;
            localtime_r(&t, &lt);
            in.hour = lt.tm_hour; in.minute = lt.tm_min;
            in.act = Act::Alarm;
        } else if (parse_clock(qd, in.hour, in.minute)) {
            in.act = Act::Alarm;
        }
        if (in.act == Act::Alarm) {
            static const std::regex lab("\\b(?:called|labeled|labelled|named|for)\\s+([a-z][a-z ]*)$");
            std::smatch mm;
            if (std::regex_search(q, mm, lab) && !has(mm[1].str(), "am") && !has(mm[1].str(), "pm") && !has(mm[1].str(), "morning"))
                in.text = mm[1].str();
        }
        return in;
    }
    if (after_prefix(orig, q, {"remind me to ", "remind me that ", "remind me about ", "remind me ", "set a reminder to ", "set a reminder for ",
                               "set a reminder ", "create a reminder to ", "create a reminder ", "add a reminder to ", "add a reminder ",
                               "new reminder ", "make a reminder to ", "make a reminder "}, rest)) {
        // The time phrase at the end (or start) of the subject.
        std::string subj = rest, ls = lower(rest);
        // "remind me at 6 pm to feed the cat": move a leading time phrase to the end.
        static const std::regex lead("^((?:tomorrow|tonight|this evening|this afternoon|in \\S+(?: \\S+)? (?:minutes?|hours?|seconds?)|at \\S+(?: (?:a\\.?m\\.?|p\\.?m\\.?|o'?clock))?|at noon|at midnight)(?:\\s+(?:at \\S+(?: (?:a\\.?m\\.?|p\\.?m\\.?))?|tomorrow))*)\\s+(?:to|that|about)\\s+(.+)$");
        std::smatch lm;
        if (std::regex_match(ls, lm, lead)) {
            subj = rest.substr((size_t)lm.position(2)) + " " + lm[1].str();
            ls = lower(subj);
            rest = subj;
        }
        static const std::regex tp("(?:^|\\s)((?:tomorrow|tonight|this evening|this afternoon|in \\S+(?: \\S+)? (?:minutes?|hours?|seconds?)|at \\S+(?: (?:a\\.?m\\.?|p\\.?m\\.?|o'?clock))?|at noon|at midnight)(?:\\s+(?:at \\S+(?: (?:a\\.?m\\.?|p\\.?m\\.?))?|tomorrow|morning|evening|night))*)\\s*$");
        std::smatch mm;
        if (std::regex_search(ls, mm, tp)) {
            std::string ph = words_to_digits(mm[1].str());
            subj = trim(rest.substr(0, (size_t)mm.position(1)));
            const bool tmr = has(ph, "tomorrow");
            int h, m;
            if (long d = parse_duration(ph); d > 0 && ph.rfind("in ", 0) == 0) in.when = util::now() + d;
            else if (parse_clock(ph, h, m)) in.when = next_at(h, m, tmr);
            else if (has(ph, "tonight") || has(ph, "evening")) in.when = next_at(20, 0, false);
            else if (has(ph, "afternoon")) in.when = next_at(15, 0, false);
            else if (tmr) in.when = next_at(9, 0, true);
        }
        for (const char* p : {"to ", "that "}) if (lower(subj).rfind(p, 0) == 0) subj = trim(subj.substr(strlen(p)));
        in.text = subj;
        in.act = in.text.empty() ? Act::None : Act::Reminder;
        if (in.act != Act::None) return in;
    }
    if (after_prefix(orig, q, {"take a note that ", "take a note saying ", "take a note ", "take note ", "make a note that ", "make a note saying ",
                               "make a note ", "note that ", "note to self ", "create a note that ", "create a note saying ", "create a note ",
                               "write a note that ", "write a note saying ", "write a note ", "write down ", "new note ", "add a note ",
                               "start a note ", "note "}, rest)) {
        for (const char* p : {"that ", "saying ", "say ", "to "}) if (lower(rest).rfind(p, 0) == 0) rest = trim(rest.substr(strlen(p)));
        if (!rest.empty()) { in.text = rest; in.act = Act::Note; return in; }
    }

    // Weather (after notes / reminders: "remind me to take an umbrella" is a reminder).
    {
        static const std::regex wx("\\b(weather|temperature|forecast|degrees|rain|raining|rainy|snow|snowing|sunny|umbrella|how (?:hot|cold|warm)|windy|humid|humidity)\\b");
        if (std::regex_search(q, wx) && !has(q, "remind") && q.rfind("note", 0) != 0) {
            in.act = Act::Weather;
            in.rain = has(q, "rain") || has(q, "umbrella") || has(q, "snow");
            in.temp_only = has(q, "temperature") || has(q, "degrees") || has(q, "how hot") || has(q, "how cold") || has(q, "how warm");
            static const char* wd[] = {"sunday", "monday", "tuesday", "wednesday", "thursday", "friday", "saturday"};
            if (has(q, "tomorrow")) in.day = 1;
            else if (has(q, "week") || has(q, "next few days") || (has(q, "forecast") && !has(q, "today"))) in.day = -1;
            else if (has(q, "tonight") || has(q, "later") || has(q, "this afternoon") || has(q, "this evening") || has(q, "hourly") || has(q, "next few hours")) in.hourly = true;
            else
                for (int i = 0; i < 7; i++)
                    if (has(q, wd[i])) {
                        time_t now = util::now();
                        struct tm lt;
                        localtime_r(&now, &lt);
                        in.day = (i - lt.tm_wday + 7) % 7;
                        break;
                    }
            static const std::regex place("\\b(?:in|for|at|near) ((?!the week|the weekend|today|tomorrow|tonight|now|this |next |the next )[a-z][a-z .'-]*?)(?:\\s+(?:today|tomorrow|tonight|this week|this weekend|right now|now|later|on [a-z]+day|this afternoon|this evening|next week))*\\s*$");
            std::smatch pm;
            if (std::regex_search(q, pm, place)) in.text = orig.substr((size_t)pm.position(1), (size_t)pm.length(1));
            return in;
        }
    }
    if (after_prefix(orig, q, {"search the web for ", "search the internet for ", "search web for ", "search for ", "search ",
                               "google ", "look up ", "bing ", "web search "}, rest) && !rest.empty()) {
        in.text = rest; in.act = Act::Search;
        return in;
    }
    if (after_prefix(orig, q, {"open up ", "open ", "launch ", "start ", "run ", "go to ", "play "}, rest) && !rest.empty()) {
        for (const char* suf : {" app", " application"}) {
            size_t n = strlen(suf);
            if (rest.size() > n && lower(rest).compare(rest.size() - n, n, suf) == 0) rest = rest.substr(0, rest.size() - n);
        }
        if (lower(rest).rfind("the ", 0) == 0) rest = rest.substr(4);
        in.text = rest; in.act = Act::Open;
        return in;
    }
    // Arithmetic: "what is 12 times 7", "5 + 3", "square root of 81".
    {
        std::string e = qd;
        for (const char* l : {"what is ", "what's ", "whats ", "how much is ", "calculate ", "compute "}) if (e.rfind(l, 0) == 0) e = e.substr(strlen(l));
        static const std::regex sq("^(?:the )?square root of (-?\\d+(?:\\.\\d+)?)$");
        static const std::regex pc("^(-?\\d+(?:\\.\\d+)?)\\s*(?:%|percent) of (-?\\d+(?:\\.\\d+)?)$");
        static const std::regex bin("^(-?\\d+(?:\\.\\d+)?)\\s*(plus|\\+|minus|-|times|x|\\*|multiplied by|divided by|over|/|to the power of)\\s*(-?\\d+(?:\\.\\d+)?)$");
        std::smatch mm;
        double r = 0;
        bool ok = false;
        if (std::regex_match(e, mm, sq)) { r = sqrt(atof(mm[1].str().c_str())); ok = true; in.expr = "\u221a" + mm[1].str(); }
        else if (std::regex_match(e, mm, pc)) {
            r = atof(mm[1].str().c_str()) * atof(mm[2].str().c_str()) / 100; ok = true;
            in.expr = mm[1].str() + "% of " + mm[2].str();
        }
        else if (std::regex_match(e, mm, bin)) {
            double a = atof(mm[1].str().c_str()), b = atof(mm[3].str().c_str());
            std::string op = mm[2].str();
            ok = true;
            if (op == "plus" || op == "+") r = a + b;
            else if (op == "minus" || op == "-") r = a - b;
            else if (op == "times" || op == "x" || op == "*" || op == "multiplied by") r = a * b;
            else if (op == "to the power of") r = pow(a, b);
            else if (b != 0) r = a / b;
            else { in.text = "Dividing by zero doesn't make sense."; in.act = Act::Math; return in; }
            static const std::map<std::string, const char*> sym = {{"plus", "+"}, {"+", "+"}, {"minus", "\u2212"}, {"-", "\u2212"},
                {"times", "\u00d7"}, {"x", "\u00d7"}, {"*", "\u00d7"}, {"multiplied by", "\u00d7"}, {"divided by", "\u00f7"},
                {"over", "\u00f7"}, {"/", "\u00f7"}, {"to the power of", "^"}};
            in.expr = mm[1].str() + " " + sym.at(op) + " " + mm[3].str();
        }
        if (ok) {
            char b[64];
            snprintf(b, sizeof b, "%.10g", r);
            in.text = std::string("It's ") + b + ".";
            in.expr += "\n" + std::string(b);   // result after the newline
            in.act = Act::Math;
            return in;
        }
    }
    return in;
}


// Yahoo condition code (0-47) -> SAWeatherCondition conditionCode, and words for speech.
struct Cond { const char* code; const char* words; };
const Cond kConds[48] = {
    {"Tornado", "a tornado"}, {"TropicalStorm", "a tropical storm"}, {"Hurricane", "a hurricane"},
    {"SevereThunderstorms", "severe thunderstorms"}, {"Thunderstorms", "thunderstorms"}, {"MixedRainAndSnow", "rain and snow"},
    {"MixedRainAndSleet", "rain and sleet"}, {"MixedSnowAndSleet", "snow and sleet"}, {"FreezingDrizzle", "freezing drizzle"},
    {"Drizzle", "drizzle"}, {"FreezingRain", "freezing rain"}, {"Showers", "showers"}, {"Showers2", "rain"},
    {"SnowFlurries", "snow flurries"}, {"LightSnowShowers", "light snow"}, {"BlowingSnow", "blowing snow"}, {"Snow", "snow"},
    {"Hail", "hail"}, {"Sleet", "sleet"}, {"Dust", "dust"}, {"Foggy", "fog"}, {"Haze", "haze"}, {"Smoky", "smoke"},
    {"Blustery", "blustery"}, {"Windy", "windy"}, {"Cold", "cold"}, {"Cloudy", "cloudy"}, {"MostlyCloudyNight", "mostly cloudy"},
    {"MostlyCloudyDay", "mostly cloudy"}, {"PartlyCloudyNight", "partly cloudy"}, {"PartlyCloudyDay", "partly cloudy"},
    {"ClearNight", "clear"}, {"Sunny", "sunny"}, {"FairNight", "fair"}, {"FairDay", "fair"}, {"MixedRainAndHail", "rain and hail"},
    {"Hot", "hot"}, {"IsolatedThunderstorms", "isolated thunderstorms"}, {"ScatteredThunderstorms", "scattered thunderstorms"},
    {"ScatteredThunderstorms2", "scattered thunderstorms"}, {"ScatteredShowers", "scattered showers"}, {"HeavySnow", "heavy snow"},
    {"ScatteredSnowShowers", "scattered snow showers"}, {"HeavySnow2", "heavy snow"}, {"PartlyCloudy", "partly cloudy"},
    {"Thundershowers", "thundershowers"}, {"SnowShowers", "snow showers"}, {"IsolatedThundershowers", "isolated thundershowers"}};
const Cond& cond_of(int code) { static const Cond na{"NotAvailable", "unknown weather"}; return code >= 0 && code < 48 ? kConds[code] : na; }

// Installed apps for "open ...": the client syncs them (Chunk key com.apple.siri.applications); stock ones as a fallback.
std::mutex g_apps_mu;
std::map<std::string, std::pair<std::string, std::string>> g_apps;   // lowercase name -> (bundle ID, display name)

bool find_app(const std::string& name, std::string& id, std::string& shown) {
    static const std::map<std::string, std::pair<const char*, const char*>> stock = {
        {"notes", {"com.apple.mobilenotes", "Notes"}}, {"safari", {"com.apple.mobilesafari", "Safari"}},
        {"settings", {"com.apple.Preferences", "Settings"}}, {"maps", {"com.apple.Maps", "Maps"}},
        {"camera", {"com.apple.camera", "Camera"}}, {"photos", {"com.apple.mobileslideshow", "Photos"}},
        {"mail", {"com.apple.mobilemail", "Mail"}}, {"messages", {"com.apple.MobileSMS", "Messages"}},
        {"music", {"com.apple.mobileipod", "Music"}}, {"calendar", {"com.apple.mobilecal", "Calendar"}},
        {"clock", {"com.apple.mobiletimer", "Clock"}}, {"weather", {"com.apple.weather", "Weather"}},
        {"stocks", {"com.apple.stocks", "Stocks"}}, {"calculator", {"com.apple.calculator", "Calculator"}},
        {"reminders", {"com.apple.reminders", "Reminders"}}, {"app store", {"com.apple.AppStore", "App Store"}},
        {"contacts", {"com.apple.MobileAddressBook", "Contacts"}}, {"phone", {"com.apple.mobilephone", "Phone"}},
        {"game center", {"com.apple.gamecenter", "Game Center"}}, {"itunes", {"com.apple.MobileStore", "iTunes"}},
        {"passbook", {"com.apple.Passbook", "Passbook"}}, {"newsstand", {"com.apple.newsstand", "Newsstand"}},
        {"videos", {"com.apple.videos", "Videos"}}, {"voice memos", {"com.apple.VoiceMemos", "Voice Memos"}},
        {"compass", {"com.apple.compass", "Compass"}}, {"youtube", {"com.apple.youtube", "YouTube"}}};
    std::string n = lower(trim(name));
    {
        std::lock_guard<std::mutex> g(g_apps_mu);
        auto it = g_apps.find(n);
        if (it == g_apps.end())   // "app store" said as "appstore", "i tunes"...
            for (auto jt = g_apps.begin(); jt != g_apps.end(); ++jt) {
                std::string a = jt->first, b = n;
                a.erase(std::remove(a.begin(), a.end(), ' '), a.end());
                b.erase(std::remove(b.begin(), b.end(), ' '), b.end());
                if (a == b) { it = jt; break; }
            }
        if (it != g_apps.end()) { id = it->second.first; shown = it->second.second; return true; }
    }
    auto s = stock.find(n);
    if (s == stock.end()) return false;
    id = s->second.first; shown = s->second.second;
    return true;
}

// --- speech to text -------------------------------------------------------------------------------------------
// The host's recognizer is the front end's (net/siri_speech.h). This process only holds the decoded speech.
void dump_wav(const char* path, const std::vector<int16_t>& pcm, int rate) {
    FILE* f = fopen(path, "wb");
    if (!f) return;
    uint32_t data = (uint32_t)pcm.size() * 2, v;
    auto u32 = [&](uint32_t x) { fwrite(&x, 4, 1, f); };
    auto u16 = [&](uint16_t x) { fwrite(&x, 2, 1, f); };
    fwrite("RIFF", 1, 4, f); u32(36 + data); fwrite("WAVEfmt ", 1, 8, f); u32(16); u16(1); u16(1);
    v = (uint32_t)rate; u32(v); u32(v * 2); u16(2); u16(16); fwrite("data", 1, 4, f); u32(data);
    fwrite(pcm.data(), 2, pcm.size(), f);
    fclose(f);
}


// Linear resampling to the 16 kHz the recognizer gets.
std::vector<int16_t> to_16k(const std::vector<int16_t>& pcm, int rate) {
    if (rate == 16000 || pcm.empty()) return pcm;
    std::vector<int16_t> out((size_t)((uint64_t)pcm.size() * 16000 / (uint64_t)rate));
    for (size_t i = 0; i < out.size(); i++) {
        const uint64_t at = (uint64_t)i * (uint64_t)rate;
        const size_t a = (size_t)(at / 16000), b = std::min(a + 1, pcm.size() - 1);
        const int frac = (int)(at % 16000);
        out[i] = (int16_t)(pcm[a] + (int64_t)(pcm[b] - pcm[a]) * frac / 16000);
    }
    return out;
}

std::string transcribe(const std::vector<int16_t>& pcm, int rate) {
    if (pcm.empty()) return "";
    Recognizer r;
    {
        std::lock_guard<std::mutex> l(g_hook_mu);
        r = g_recognizer;
    }
    if (!r) {
        fprintf(stderr, "[siri] no speech recognition here (the front end gives none)\n");
        return "";
    }
    Speech speech{to_16k(pcm, rate), "en-US", std::make_shared<std::atomic<bool>>(false)};
    auto cancelled = speech.cancelled;
    // Shared with the recognizer's thread, which can outlive the wait.
    struct State { std::mutex mu; std::condition_variable cv; bool done = false; Heard heard; };
    auto st = std::make_shared<State>();
    try {
        std::thread([st, r, speech = std::move(speech)] {
            plat::set_thread_name("siri speech");
            Heard h;
            try { h = r(speech); } catch (const std::exception& e) { h.error = e.what(); }
            std::lock_guard<std::mutex> l(st->mu);
            st->heard = std::move(h);
            st->done = true;
            st->cv.notify_all();
        }).detach();
    } catch (const std::exception&) { return ""; }
    std::unique_lock<std::mutex> l(st->mu);
    if (!st->cv.wait_for(l, std::chrono::seconds(15), [&] { return st->done; })) {
        cancelled->store(true);
        fprintf(stderr, "[siri] recognizer timed out\n");
        return "";
    }
    if (st->heard.text.empty() && !st->heard.error.empty()) fprintf(stderr, "[siri] recognizer: %s\n", st->heard.error.c_str());
    return st->heard.text;
}

// "en_US" -> "US", "zh_Hans_CN" -> "CN", "en" -> "" (NSLocaleCountryCode of an identifier).
std::string country_of(const std::string& identifier) {
    const std::string id = identifier.substr(0, identifier.find_first_of("@."));
    for (size_t at = id.find_first_of("_-"); at != std::string::npos;) {
        const size_t next = id.find_first_of("_-", at + 1);
        std::string part = id.substr(at + 1, next == std::string::npos ? std::string::npos : next - at - 1);
        if (part.size() == 1) break;   // an extension ("-u-co-phonebk")
        const bool letters = part.size() == 2 && isalpha((unsigned char)part[0]) && isalpha((unsigned char)part[1]);
        const bool digits = part.size() == 3 && part.find_first_not_of("0123456789") == std::string::npos;
        if (letters || digits) {
            for (char& c : part) c = (char)toupper((unsigned char)c);
            return part;
        }
        at = next;
    }
    return "";
}

// Words of a transcript, split where NSCharacterSet's whitespace set does (spaces and tab, not newlines).
std::vector<std::string> words_of(const std::string& s) {
    static const char* const kSpaces[] = {" ", "\t", "\u00a0", "\u1680", "\u2000", "\u2001", "\u2002", "\u2003", "\u2004",
                                          "\u2005", "\u2006", "\u2007", "\u2008", "\u2009", "\u200a", "\u202f", "\u205f", "\u3000"};
    std::vector<std::string> out(1);
    for (size_t i = 0; i < s.size();) {
        size_t n = 0;
        for (const char* k : kSpaces)
            if (s.compare(i, strlen(k), k) == 0) { n = strlen(k); break; }
        if (n) {
            if (!out.back().empty()) out.emplace_back();
            i += n;
        } else {
            out.back() += s[i++];
        }
    }
    if (out.back().empty()) out.pop_back();
    return out;
}

// --- connection ------------------------------------------------------------------------------------------------
struct Conn {
    int fd;
    z_stream zin{}, zout{};
    std::string pending;   // inflated bytes not yet parsed into chunks
    // Speech in progress
    Value speech_ref;
    std::string codec;
    std::vector<int16_t> pcm;   // decoded speech, mono at `rate`
    int rate = 16000;
    size_t packets = 0, bytes = 0;
#ifdef IOS_USER_SPEEX
    void* spx = nullptr;        // Speex decoder state for the current speech
    SpeexBits bits{};
#endif
    FILE* raw = nullptr;   // PURPLISH_SIRI_DUMP: <path>.pkt, each packet as u16 length + bytes

    explicit Conn(int f) : fd(f) {
        inflateInit(&zin);
        deflateInit(&zout, Z_DEFAULT_COMPRESSION);
    }
    ~Conn() {
        end_decoder();
        if (raw) fclose(raw);
        inflateEnd(&zin);
        deflateEnd(&zout);
        close(fd);
    }
    Conn(const Conn&) = delete;
    bool send_all(const void* p, size_t n) {
        const uint8_t* b = (const uint8_t*)p;
        while (n) {
            ssize_t w = send(fd, b, n, MSG_NOSIGNAL);
            if (w < 0 && errno == EINTR) continue;
            if (w <= 0) return false;
            b += w;
            n -= (size_t)w;
        }
        return true;
    }
    bool send_chunk(uint8_t type, const void* data, uint32_t len_or_seq, size_t data_len) {
        std::vector<uint8_t> plain(5 + data_len);
        plain[0] = type;
        plain[1] = (uint8_t)(len_or_seq >> 24); plain[2] = (uint8_t)(len_or_seq >> 16);
        plain[3] = (uint8_t)(len_or_seq >> 8);  plain[4] = (uint8_t)len_or_seq;
        if (data_len) memcpy(plain.data() + 5, data, data_len);
        zout.next_in = plain.data();
        zout.avail_in = (uInt)plain.size();
        uint8_t out[16384];
        do {
            zout.next_out = out;
            zout.avail_out = sizeof out;
            if (deflate(&zout, Z_SYNC_FLUSH) == Z_STREAM_ERROR) return false;
            if (!send_all(out, sizeof out - zout.avail_out)) return false;
        } while (zout.avail_out == 0);
        return true;
    }
    bool send_obj(const Value& o) {
        std::string d, err;
        if (!plat::plist::write(o, plat::plist::Format::Binary, &d, &err) || d.size() > 0xffffffffu) {
            fprintf(stderr, "[siri] cannot encode %s\n", desc(o).c_str());
            return false;
        }
        if (log_on()) fprintf(stderr, "[siri] -> %s\n", desc(o).c_str());
        return send_chunk(0x02, d.data(), (uint32_t)d.size(), d.size());
    }

    void reply_text(const Value& ref, const std::string& heard, bool spoken) {
        if (spoken) {
            // One token per word, as the recognizer reports them.
            std::vector<Value> tokens;
            double t = 0;
            for (const std::string& w : words_of(ns(heard))) {
                tokens.push_back(sub("Token", "com.apple.ace.speech", dict({
                    {"text", w}, {"startTime", t}, {"endTime", t + 0.3}, {"confidenceScore", 1000},
                    {"removeSpaceBefore", tokens.empty()}, {"removeSpaceAfter", false}})));
                t += 0.3;
            }
            // Nothing heard: no SpeechRecognized at all. SpringBoard's user bubble takes the first token of the
            // first phrase (an empty list threw NSRangeException and killed SpringBoard); just say we missed it.
            if (tokens.empty()) return respond(ref, "");
            Value interp = sub("Interpretation", "com.apple.ace.speech", dict({{"tokens", array(std::move(tokens))}}));
            Value phrase = sub("Phrase", "com.apple.ace.speech", dict({{"lowConfidence", false}, {"interpretations", array({interp})}}));
            Value recog = sub("Recognition", "com.apple.ace.speech", dict({{"phrases", array({phrase})}}));
            send_obj(obj("SpeechRecognized", "com.apple.ace.speech", ref, dict({{"recognition", recog}, {"sessionId", uuid()}})));
        }
        respond(ref, heard);
    }

    // Location the client sent with the request (SetRequestOrigin), when Siri may use it.
    bool origin_ok = false;
    // Guest's temperature unit from SetAssistantData (-1 unknown: host country).
    int celsius = -1;
    double origin_lat = 0, origin_lon = 0;

    // Client-bound commands waiting for their reply (refId = the command's aceId): the continuation finishes the request.
    std::map<std::string, std::function<void(const Value&)>> waiting;

    Value say_view(const std::string& text) {
        return sub("AssistantUtteranceView", "com.apple.ace.assistant", dict({
            {"text", ns(text)}, {"speakableText", ns(text)}, {"dialogIdentifier", "Misc#answer"}, {"listenAfterSpeaking", false}}));
    }
    void add_views(const Value& ref, std::vector<Value> views) {
        send_obj(obj("AddViews", "com.apple.ace.assistant", ref, dict({
            {"views", array(std::move(views))}, {"dialogPhase", "Completion"}, {"scrollToTop", false}, {"temporary", false}})));
    }
    void completed(const Value& ref) {
        send_obj(obj("RequestCompleted", "com.apple.ace.system", ref, dict({{"callbacks", array()}})));
    }
    // Spoken text (+ more views), then the request is done.
    void finish(const Value& ref, const std::string& text, std::vector<Value> more = {}) {
        std::vector<Value> views{say_view(text)};
        for (auto& v : more) views.push_back(std::move(v));
        add_views(ref, std::move(views));
        completed(ref);
    }
    // Send a client-bound command (a plug-in runs it) and continue with its reply.
    void command(const Value& ref, const char* cls, const char* group, Value props, std::function<void(const Value&)> k) {
        Value c = obj(cls, group, ref, std::move(props));
        if (waiting.size() >= kMaxWaiting) waiting.clear();   // a client that answers nothing
        waiting[get(c, "aceId").s] = std::move(k);
        send_obj(c);
    }
    static bool failed(const Value& r) {
        const Value& c = get(r, "class");
        return is_str(c, "CommandFailed") || is_str(c, "CommandIgnored");
    }
    static Value props_of(const Value& r) { return dict_of(r, "properties"); }
    void sorry(const Value& ref, const Value& r) {
        fprintf(stderr, "[siri] client command failed: %s\n", desc(r).c_str());
        finish(ref, "Sorry, I couldn't do that.");
    }


    // Speech + Weather's forecast snippet (WeatherAssistantUI.assistantUIBundle: ForecastSnippet) for a report.
    void weather_reply(const Value& ref, const Intent& in, const net::weather::Report& w) {
        const char* G = "com.apple.ace.weather";
        bool metric = celsius > 0;
        if (celsius < 0) { const std::string cc = plat::country_code(); metric = cc != "US" && cc != "LR"; }
        auto deg = [&](long c) { return std::to_string(metric ? c : lround(c * 9.0 / 5 + 32)) + "°"; };
        auto cond = [&](int code) { return sub("Condition", G, dict({{"conditionCode", cond_of(code).code}, {"conditionCodeIndex", code}})); };
        static const char* dirs[] = {"N", "NE", "E", "SE", "S", "SW", "W", "NW"};
        const int today_dow = w.days.empty() ? 1 : w.days[0].dow;
        Value cur = dict({
            {"temperature", std::to_string(w.temp)}, {"feelsLike", std::to_string(w.feels)},
            {"windChill", std::to_string(w.feels)}, {"heatIndex", std::to_string(w.feels)},
            {"percentHumidity", std::to_string(w.humidity)}, {"condition", cond(w.code)},
            {"sunrise", ns(w.sunrise)}, {"sunset", ns(w.sunset)}, {"timeOfObservation", ns(w.observed)}, {"timeZone", ns(w.tz)},
            {"dayOfWeek", today_dow},
            {"windSpeed", sub("WindSpeed", G, dict({{"value", std::to_string(w.wind)},
                                                    {"windDirection", dirs[(((w.wind_deg % 360 + 360) % 360 + 22) / 45) % 8]},
                                                    {"windDirectionDegree", w.wind_deg}}))}});
        std::vector<Value> daily;
        for (size_t i = 0; i < w.days.size() && i < 6; i++) {
            const auto& d = w.days[i];
            daily.push_back(sub("DailyForecast", G, dict({{"timeIndex", d.dow}, {"highTemperature", d.hi}, {"lowTemperature", d.lo},
                                                          {"chanceOfPrecipitation", d.pop}, {"condition", cond(d.code)},
                                                          {"isUserRequested", (int)i == (in.day < 0 ? 0 : in.day)}})));
        }
        std::vector<Value> hourly;
        for (const auto& h : w.hours)
            hourly.push_back(sub("HourlyForecast", G, dict({{"timeIndex", h.hour}, {"temperature", h.temp}, {"chanceOfPrecipitation", h.pop},
                                                            {"condition", cond(h.code)}})));
        Value loc = dict({{"locationId", ns(w.location_id)}, {"city", ns(w.city)}, {"countryCode", ns(w.cc)},
                          {"latitude", w.lat}, {"longitude", w.lon}, {"timezoneId", ns(w.tz)}});
        if (!w.state.empty()) loc.set("stateCode", ns(w.state));
        Value object = sub("Object", G, dict({
            {"currentConditions", sub("CurrentConditions", G, cur)}, {"dailyForecasts", array(std::move(daily))},
            {"hourlyForecasts", array(std::move(hourly))},
            {"units", sub("Units", G, dict({{"temperatureUnits", "Celsius"}, {"speedUnits", "KPH"}, {"distanceUnits", "Kilometers"}, {"pressureUnits", "MB"}}))},
            {"view", in.hourly ? "HOURLY" : "DAILY"}, {"weatherLocation", sub("Location", G, loc)},
            {"extendedForecastUrl", "http://www.weather.com"}}));
        Value snippet = sub("ForecastSnippet", G, dict({{"aceWeathers", array({object})}, {"viewId", uuid()}}));

        // Words.
        const std::string place = w.city.empty() ? "" : " in " + w.city;
        std::string text;
        const int di = in.day < 0 || w.days.empty() ? 0 : std::min<int>(in.day, (int)w.days.size() - 1);
        static const char* names[] = {"", "Sunday", "Monday", "Tuesday", "Wednesday", "Thursday", "Friday", "Saturday"};
        auto name_of = [&](int dow) { return names[dow >= 1 && dow <= 7 ? dow : 0]; };
        // A later day than the reply has (siri.mm reads outside the list then).
        if (w.days.empty() && !in.rain && in.day > 0 && !in.hourly) return finish(ref, "Sorry, I couldn't get the weather.");
        const std::string when = di == 0 ? "today" : di == 1 ? "tomorrow" : std::string("on ") + name_of(w.days[(size_t)di].dow);
        if (in.rain && !w.days.empty()) {
            long pop = w.days[(size_t)di].pop;
            if (in.hourly) { pop = 0; for (size_t i = 0; i < w.hours.size() && i < 12; i++) pop = std::max(pop, w.hours[i].pop); }
            const std::string span = in.hourly ? "later" : when;
            text = pop >= 50 ? "It looks like rain " + span + place + ": " + std::to_string(pop) + "% chance."
                 : pop >= 20 ? "There's a " + std::to_string(pop) + "% chance of rain " + span + place + "."
                             : "I don't think it will rain " + span + place + ".";
        } else if (in.day < 0) {
            text = "Here's the forecast for this week" + place + ":";
        } else if (in.hourly) {
            text = "Here's the forecast" + place + " for the next few hours:";
        } else if (di == 0) {
            text = in.temp_only ? "It's currently " + deg(w.temp) + place + "."
                                : "It's currently " + std::string(cond_of(w.code).words) + " and " + deg(w.temp) + place + ".";
        } else {
            const auto& d = w.days[(size_t)di];
            std::string c = cond_of(d.code).words;
            c[0] = (char)toupper((unsigned char)c[0]);
            text = std::string(di == 1 ? "Tomorrow" : std::string("On ") + name_of(d.dow)) + place + ": " + c + ", with a high of " + deg(d.hi) +
                   " and a low of " + deg(d.lo) + ".";
        }
        finish(ref, text, {snippet});
    }

    // Wolfram-style answer card (SAAnswerSnippet, com.apple.ace.answer): titled sections of text/image lines.
    // The card draws its lines as pictures. Where knowledge::text_image() cannot draw them, the titles and
    // lines go into a plain utterance (shown, not spoken) and the card keeps only a real picture.
    std::vector<Value> answer_views(const net::knowledge::Answer& a) {
        const char* G = "com.apple.ace.answer";
        auto url = [](const std::string& id) { return ns("http://guzzoni.apple.com:4443/img/" + id); };
        bool drawn = true;
        std::vector<Value> objs;
        std::string plain;
        for (size_t i = 0; i < a.pods.size(); i++) {
            std::vector<Value> lines;
            if (i == 0 && !a.image.empty()) lines.push_back(sub("ObjectLine", G, dict({{"image", url(a.image)}})));
            plain += (plain.empty() ? "" : "\n\n") + a.pods[i].title;
            for (const auto& l : a.pods[i].lines) {   // the card draws images only: text is rendered on the host
                plain += "\n" + l;
                const std::string id = drawn ? net::knowledge::text_image(l) : std::string();
                if (id.empty()) { drawn = false; continue; }
                lines.push_back(sub("ObjectLine", G, dict({{"text", ns(l)}, {"image", url(id)}})));
            }
            objs.push_back(sub("Object", G, dict({{"title", ns(a.pods[i].title)}, {"lines", array(std::move(lines))}})));
        }
        std::vector<Value> views;
        if (!drawn) {
            views.push_back(sub("AssistantUtteranceView", "com.apple.ace.assistant", dict({
                {"text", ns(plain)}, {"speakableText", ""}, {"dialogIdentifier", "Misc#answer"}, {"listenAfterSpeaking", false}})));
            if (a.image.empty()) return views;
            objs = {sub("Object", G, dict({{"title", ns(a.pods.empty() ? "" : a.pods[0].title)},
                                           {"lines", array({sub("ObjectLine", G, dict({{"image", url(a.image)}}))})}}))};
        }
        Value d = dict({{"answers", array(std::move(objs))}, {"viewId", uuid()}});
        if (!a.url.empty())
            d.set("answerPunchOut", sub("AppPunchOut", "com.apple.ace.assistant", dict({{"punchOutName", "Wikipedia"},
                                        {"punchOutUri", ns(a.url)}, {"bundleId", "com.apple.mobilesafari"}})));
        views.push_back(sub("Snippet", G, d));
        return views;
    }

    // Speech + Stocks' snippet (Stocks.assistantUIBundle: StocksAssistantStockSnippetController). The cell copies
    // SAStockObject's properties into a Stocks.framework Stock and draws its own chart through the dgw stand-in
    // (stocks.cpp). Values must be numbers: strings there crash SpringBoard (-[__NSCFString stringValue]).
    void stock_reply(const Value& ref, const std::string& q, bool market) {
        const char* G = "com.apple.ace.stock";
        std::vector<net::stocks::Quote> qs;
        if (market) for (const char* i : {"dow", "nasdaq", "s&p 500"}) { auto x = net::stocks::lookup(i); if (x.ok) qs.push_back(x); }
        else { auto x = net::stocks::lookup(q); if (x.ok) qs.push_back(x); }
        if (qs.empty()) return finish(ref, market ? "Sorry, I couldn't get the market right now." : "Sorry, I couldn't find a stock for " + q + ".");
        std::vector<Value> objs;
        const long long now = (long long)util::now();
        for (const auto& x : qs) {
            // Strings for text; numbers for the values (SpringBoard sends them -stringValue / -floatValue).
            auto n = [](const std::string& v) { return Value(strtod(v.c_str(), nullptr)); };
            Value d = dict({{"symbol", ns(x.symbol)}, {"name", ns(x.name)}, {"exchange", ns(x.exchange)},
                            {"price", x.price_v}, {"change", n(x.change)}, {"changePercent", x.pct_v},
                            {"realTimePrice", x.price_v}, {"realTimeChange", n(x.change)}, {"realTimeChangePercent", x.pct_v},
                            {"realTimeTS", now}, {"timeStamp", now}, {"status", x.open_now ? 1 : 0},
                            {"displayStyle", qs.size() > 1 ? "COMPARE" : "DISPLAY"}, {"link", ns(x.link)}});
            if (!x.currency.empty()) d.set("currency", ns(x.currency));
            if (!x.open.empty()) d.set("open", n(x.open));
            if (!x.high.empty()) d.set("high", n(x.high));
            if (!x.low.empty()) d.set("low", n(x.low));
            if (!x.volume.empty()) d.set("volume", n(x.volume));
            if (!x.yearrange.empty()) d.set("yearRange", ns(x.yearrange));
            objs.push_back(sub("Object", G, d));
        }
        Value snippet = sub("Snippet", G, dict({{"stocks", array(std::move(objs))}, {"viewId", uuid()}}));

        // Words: "Apple is trading at $229.87, up 1.2% today." / "The Dow closed at 44,021.10, down 0.3%."
        auto spoken_name = [](const net::stocks::Quote& x) {
            static const std::map<std::string, std::string> kIdx = {{"^DJI", "the Dow"}, {"^IXIC", "the Nasdaq"}, {"^GSPC", "the S&P 500"},
                                                                     {"^FTSE", "the FTSE 100"}, {"^N225", "the Nikkei"}, {"^GDAXI", "the DAX"},
                                                                     {"^HSI", "the Hang Seng"}, {"^RUT", "the Russell 2000"}};
            auto it = kIdx.find(x.symbol);
            if (it != kIdx.end()) return it->second;
            std::string n = x.name;
            for (const char* t : {", Inc.", " Inc.", " Inc", ", Inc", " Corporation", " Corp.", " Corp", " plc", " PLC", " Limited", " Ltd.", " Ltd",
                                  " N.V.", " S.A.", " SE", " AG", " Holdings", " Group", " Co.", " Company", " Platforms", " (The)"})
                if (n.size() > strlen(t) && n.compare(n.size() - strlen(t), strlen(t), t) == 0) n.resize(n.size() - strlen(t));
            return n;
        };
        auto money = [](const net::stocks::Quote& x) {
            if (x.index) return x.price;
            if (x.currency == "USD") return "$" + x.price;
            if (x.currency == "GBP") return "£" + x.price;
            if (x.currency == "GBp") return x.price + "p";
            if (x.currency == "EUR") return "€" + x.price;
            if (x.currency == "JPY") return "¥" + x.price;
            return x.price + (x.currency.empty() ? "" : " " + x.currency);
        };
        auto move = [](const net::stocks::Quote& x) {
            char b[32];
            util::CLocale c_locale;
            snprintf(b, sizeof b, "%.2f%%", fabs(x.pct_v));
            return x.change_v > 0 ? std::string("up ") + b : x.change_v < 0 ? std::string("down ") + b : std::string("unchanged");
        };
        std::string text;
        if (market) {
            text = qs[0].open_now ? "Here's how the market is doing: " : "Here's how the market closed: ";
            for (size_t i = 0; i < qs.size(); i++) text += (i ? (i + 1 == qs.size() ? ", and " : ", ") : "") + spoken_name(qs[i]) + " is " + move(qs[i]);
            text += ".";
        } else {
            const auto& x = qs[0];
            std::string n = spoken_name(x);
            if (!n.empty()) n[0] = (char)toupper((unsigned char)n[0]);
            const std::string mv = move(x);
            text = n + (x.open_now ? " is trading at " : " closed at ") + money(x) + (mv == "unchanged" ? ", unchanged" : ", " + mv) +
                   (x.open_now ? " today." : ".");
        }
        finish(ref, text, {snippet});
    }

    // A snippet of `group` holding one list of objects under `key`.
    static Value list_snippet(const char* group, const char* key, Value object) {
        return sub("Snippet", group, dict({{key, array({std::move(object)})}, {"viewId", uuid()}}));
    }

    void respond(const Value& ref, const std::string& heard) {
        Intent in = easter_egg(heard, nullptr) ? Intent{} : parse_intent(heard);
        std::string tz = plat::time_zone();
        if (tz.empty()) tz = "GMT";
        switch (in.act) {
        case Act::Weather: {
            double lat = 0, lon = 0;
            bool here = in.text.empty();
            if (here) {
                gps::Fix f;
                if (origin_ok) lat = origin_lat, lon = origin_lon;
                else if (gps::get_fix(f)) lat = f.lat, lon = f.lon;
                else {
                    fprintf(stderr, "[siri] heard \"%s\" -> weather, no location\n", heard.c_str());
                    return finish(ref, "I don't know where you are. Try “What's the weather in London?”");
                }
            }
            net::weather::Report w = net::weather::report(in.text, lat, lon);
            fprintf(stderr, "[siri] heard \"%s\" -> weather %s (%s)\n", heard.c_str(), in.text.empty() ? "here" : in.text.c_str(), w.ok ? w.city.c_str() : "failed");
            if (!w.ok) return finish(ref, in.text.empty() ? "Sorry, I couldn't get the weather." : "Sorry, I couldn't find the weather for " + in.text + ".");
            return weather_reply(ref, in, w);
        }
        case Act::Note: {
            fprintf(stderr, "[siri] heard \"%s\" -> note \"%s\"\n", heard.c_str(), in.text.c_str());
            std::string text = in.text;
            command(ref, "Create", "com.apple.ace.note", dict({{"contents", ns(text)}}), [this, ref, text](const Value& r) {
                if (failed(r)) return sorry(ref, r);
                Value note = dict({{"contents", ns(text)}});
                if (Value p = props_of(r); const Value* ident = p.get("identifier")) note.set("identifier", *ident);
                finish(ref, "Here's your note:", {list_snippet("com.apple.ace.note", "notes", sub("Object", "com.apple.ace.note", note))});
            });
            return;
        }
        case Act::Alarm: {
            fprintf(stderr, "[siri] heard \"%s\" -> alarm %d:%02d\n", heard.c_str(), in.hour, in.minute);
            Value a = dict({{"hour", in.hour}, {"minute", in.minute}, {"enabled", true}, {"frequency", array()}});
            if (!in.text.empty()) a.set("label", ns(in.text));
            const std::string when = clock_text(in.hour, in.minute);
            command(ref, "Create", "com.apple.ace.alarm", dict({{"alarmToCreate", sub("Object", "com.apple.ace.alarm", a)}}),
                    [this, ref, a, when](const Value& r) {
                        if (failed(r)) return sorry(ref, r);
                        Value shown = a;
                        if (Value p = props_of(r); const Value* ident = p.get("alarmId")) shown.set("identifier", *ident);
                        finish(ref, "Your alarm is set for " + when + ".",
                               {list_snippet("com.apple.ace.alarm", "alarms", sub("Object", "com.apple.ace.alarm", shown))});
                    });
            return;
        }
        case Act::TimerSet: {
            fprintf(stderr, "[siri] heard \"%s\" -> timer %ld s\n", heard.c_str(), in.seconds);
            Value t = dict({{"timerValue", in.seconds}, {"state", "Running"}});
            const std::string len = duration_text(in.seconds);
            command(ref, "Set", "com.apple.ace.timer", dict({{"timer", sub("Object", "com.apple.ace.timer", t)}}), [this, ref, t, len](const Value& r) {
                if (failed(r)) return sorry(ref, r);
                finish(ref, "OK, " + len + " and counting.",
                       {list_snippet("com.apple.ace.timer", "timers", sub("Object", "com.apple.ace.timer", t))});
            });
            return;
        }
        case Act::TimerCancel: case Act::TimerPause: case Act::TimerResume: case Act::TimerGet: {
            const char* cls = in.act == Act::TimerCancel ? "Cancel" : in.act == Act::TimerPause ? "Pause" : in.act == Act::TimerResume ? "Resume" : "Get";
            const std::string done = in.act == Act::TimerCancel ? "I stopped the timer." : in.act == Act::TimerPause ? "The timer is paused."
                                   : in.act == Act::TimerResume ? "The timer is running again." : "Here's your timer:";
            fprintf(stderr, "[siri] heard \"%s\" -> timer %s\n", heard.c_str(), cls);
            command(ref, cls, "com.apple.ace.timer", Value::dict(), [this, ref, done](const Value& r) {
                if (failed(r)) return sorry(ref, r);
                const Value p = props_of(r);
                const Value& t = get(p, "timer");
                if (t.type != Type::Dict) return finish(ref, "There's no timer running.");
                finish(ref, done, {list_snippet("com.apple.ace.timer", "timers", t)});
            });
            return;
        }
        case Act::Reminder: {
            fprintf(stderr, "[siri] heard \"%s\" -> reminder \"%s\" due %ld\n", heard.c_str(), in.text.c_str(), (long)in.when);
            Value rem = dict({{"subject", ns(in.text)}, {"completed", false}, {"important", false}});
            std::string said = "OK, I'll remind you.";
            if (in.when) {
                const Value d = Value::date((double)in.when - 978307200);
                rem.set("dueDate", d);
                rem.set("dueDateTimeZoneId", tz);
                rem.set("trigger", sub("DateTimeTrigger", "com.apple.ace.reminder", dict({{"date", d}, {"timeZoneId", tz}})));
                struct tm lt;
                localtime_r(&in.when, &lt);
                time_t now = util::now();
                struct tm nt;
                localtime_r(&now, &nt);
                const bool today = lt.tm_yday == nt.tm_yday && lt.tm_year == nt.tm_year;
                said = "OK, I'll remind you " + std::string(today ? "at " : "tomorrow at ") + clock_text(lt.tm_hour, lt.tm_min) + ".";
            }
            command(ref, "DomainObjectCreate", "com.apple.ace.system", dict({{"object", sub("Object", "com.apple.ace.reminder", rem)}}),
                    [this, ref, rem, said](const Value& r) {
                        if (failed(r)) return sorry(ref, r);
                        const Value p = props_of(r);
                        const Value* ident = p.get("identifier");
                        if (!ident) return sorry(ref, r);
                        Value shown = rem;
                        shown.set("identifier", *ident);
                        command(ref, "DomainObjectCommit", "com.apple.ace.system",
                                dict({{"identifier", sub("Object", "com.apple.ace.reminder", dict({{"identifier", *ident}}))}}),
                                [this, ref, shown, said](const Value& r2) {
                                    if (failed(r2)) return sorry(ref, r2);
                                    Value done = shown;
                                    if (Value p2 = props_of(r2); const Value* committed = p2.get("identifier")) done.set("identifier", *committed);
                                    finish(ref, said, {list_snippet("com.apple.ace.reminder", "reminders", sub("Object", "com.apple.ace.reminder", done))});
                                });
                    });
            return;
        }
        case Act::Open: {
            if (profile::os().version[0] < '6' && profile::os().version[1] == '.') {   // no Applications plug-in before iOS 6
                fprintf(stderr, "[siri] heard \"%s\" -> open (unsupported here)\n", heard.c_str());
                return finish(ref, "Sorry, I can't open apps.");
            }
            std::string id, shown;
            if (!find_app(in.text, id, shown)) {
                fprintf(stderr, "[siri] heard \"%s\" -> no app \"%s\"\n", heard.c_str(), in.text.c_str());
                return finish(ref, "Sorry, I couldn't find an app called " + in.text + ".");
            }
            fprintf(stderr, "[siri] heard \"%s\" -> open %s\n", heard.c_str(), id.c_str());
            // LaunchApp has no reply class: show the answer, launch, done.
            add_views(ref, {say_view("Opening " + shown + "...")});
            send_obj(obj("LaunchApp", "com.apple.ace.apps", ref, dict({{"launchId", ns(id)}})));
            completed(ref);
            return;
        }
        case Act::Search: {
            fprintf(stderr, "[siri] heard \"%s\" -> web search \"%s\"\n", heard.c_str(), in.text.c_str());
            add_views(ref, {say_view("Searching the web for \u201c" + in.text + "\u201d...")});
            // The plug-in opens Safari through assistantd while the request is live: complete it after SearchStarted.
            command(ref, "Search", "com.apple.ace.websearch", dict({{"query", ns(in.text)}, {"provider", "Default"}}), [this, ref](const Value& r) {
                if (failed(r)) return sorry(ref, r);
                completed(ref);
            });
            return;
        }
        case Act::Math: {
            fprintf(stderr, "[siri] heard \"%s\" -> \"%s\"\n", heard.c_str(), in.text.c_str());
            size_t nl = in.expr.find('\n');
            if (nl == std::string::npos) return finish(ref, in.text);
            net::knowledge::Answer a;
            a.pods = {{"Input", {in.expr.substr(0, nl)}}, {"Result", {in.expr.substr(nl + 1)}}};
            return finish(ref, in.text, answer_views(a));
        }
        case Act::None:
            break;
        }
        {   // Stock prices (Stocks' own Siri card, com.apple.ace.stock).
            bool market = false;
            std::string q = stock_query(heard, market);
            if (!q.empty()) {
                fprintf(stderr, "[siri] heard \"%s\" -> stock \"%s\"\n", heard.c_str(), q.c_str());
                return stock_reply(ref, q, market);
            }
        }
        {   // Quick keyless answers first: "what time is it in Tokyo" must beat answer()'s local time.
            double lat = 0, lon = 0;
            bool have = origin_ok;
            gps::Fix f;
            if (origin_ok) lat = origin_lat, lon = origin_lon;
            else if (gps::get_fix(f)) lat = f.lat, lon = f.lon, have = true;
            net::knowledge::Answer a = net::knowledge::quick(heard, lat, lon, have);
            if (a.ok) {
                fprintf(stderr, "[siri] heard \"%s\" -> quick: %s\n", heard.c_str(), a.say.c_str());
                return a.pods.empty() ? finish(ref, a.say) : finish(ref, a.say, answer_views(a));
            }
        }
        Reply r = answer(heard);
        if (r.show.empty()) {
            net::knowledge::Answer a = net::knowledge::convert(heard);
            if (!a.ok) a = net::knowledge::lookup(heard);
            fprintf(stderr, "[siri] heard \"%s\" -> knowledge: %s\n", heard.c_str(), a.ok ? a.say.c_str() : "(none)");
            if (a.ok) return finish(ref, a.say, answer_views(a));
            return finish(ref, "I'm not sure about that. You can ask me to search the web for it.");
        }
        fprintf(stderr, "[siri] heard \"%s\" -> \"%s\"\n", heard.c_str(), r.show.c_str());
        add_views(ref, {sub("AssistantUtteranceView", "com.apple.ace.assistant", dict({
            {"text", ns(r.show)}, {"speakableText", ns(r.say)}, {"dialogIdentifier", "Misc#answer"}, {"listenAfterSpeaking", false}}))});
        completed(ref);
    }

    // Codec from StartSpeech* ("PCM_Mono_16Bit_<rate>Hz", "Speex_NB_Quality7" 8 kHz, "Speex_WB_Quality8" 16 kHz).
    void begin_decoder() {
        end_decoder();
        if (raw) { fclose(raw); raw = nullptr; }
        pcm.clear();
        packets = bytes = 0;
        rate = 16000;
        if (codec.rfind("PCM_Mono_16Bit_", 0) == 0) {
            rate = atoi(codec.c_str() + 15);
            if (rate < 4000 || rate > 96000) rate = 16000;
        }
#ifdef IOS_USER_SPEEX
        else if (codec.rfind("Speex_", 0) == 0) {
            const bool nb = codec.rfind("Speex_NB", 0) == 0;
            rate = nb ? 8000 : 16000;
            spx = speex_decoder_init(speex_lib_get_mode(nb ? SPEEX_MODEID_NB : SPEEX_MODEID_WB));
            speex_bits_init(&bits);
        }
#endif
    }
    void end_decoder() {
#ifdef IOS_USER_SPEEX
        if (spx) { speex_decoder_destroy(spx); speex_bits_destroy(&bits); spx = nullptr; }
#endif
    }
    void add_packet(const uint8_t* b, size_t n) {
        if (n > kMaxPacket) return;
        if (const char* d = getenv("PURPLISH_SIRI_DUMP")) {
            if (!raw) raw = fopen((std::string(d) + ".pkt").c_str(), "wb");
            if (raw) { uint16_t l = (uint16_t)n; fwrite(&l, 2, 1, raw); fwrite(b, 1, n, raw); fflush(raw); }
        }
        packets++;
        bytes += n;
        if (codec.rfind("PCM_", 0) == 0) {
            for (size_t i = 0; i + 1 < n && pcm.size() < kMaxSpeech; i += 2) pcm.push_back((int16_t)(b[i] | b[i + 1] << 8));
            return;
        }
#ifdef IOS_USER_SPEEX
        if (!spx || !n) return;
        int frame = 0;
        speex_decoder_ctl(spx, SPEEX_GET_FRAME_SIZE, &frame);
        speex_bits_read_from(&bits, (const char*)b, (int)n);
        std::vector<spx_int16_t> out(frame > 0 ? frame : 320);
        while (pcm.size() < kMaxSpeech && speex_bits_remaining(&bits) > 0 && speex_decode_int(spx, &bits, out.data()) == 0)   // frames in this packet
            pcm.insert(pcm.end(), out.begin(), out.end());
#endif
    }

    std::string recognize() {
        for (const char* name : {"IOSUSER_SIRI_HEARD", "PURPLISH_SIRI_HEARD"})
            if (const char* h = getenv(name)) return h;
        fprintf(stderr, "[siri] speech: %zu packets, %zu bytes, codec %s, %.2f s decoded\n", packets, bytes, codec.c_str(),
                (double)pcm.size() / rate);
        if (const char* d = getenv("PURPLISH_SIRI_DUMP")) dump_wav(d, pcm, rate);
        std::string t = transcribe(pcm, rate);
        end_decoder();
        std::vector<int16_t>().swap(pcm);
        return t;
    }

    void handle(const Value& o) {
        if (o.type != Type::Dict) return;
        const Value& cv = get(o, "class");
        const std::string cls = cv.type == Type::String ? cv.s : std::string("?");
        const Value& ace = get(o, "aceId");
        const Value p = dict_of(o, "properties");
        if (log_on()) fprintf(stderr, "[siri] <- %s\n", cls == "SpeechPacket" ? "SpeechPacket" : desc(o).c_str());
        if (const Value& rid = get(o, "refId"); rid.type == Type::String) {
            auto w = waiting.find(rid.s);
            if (w != waiting.end()) {
                auto k = std::move(w->second);
                waiting.erase(w);
                k(o);
                return;
            }
        }
        if (cls == "SetAssistantData") {   // iOS 6 sends temperatureUnit; iOS 5 only region (en_US)
            const Value& unit = get(p, "temperatureUnit");
            const Value& region = get(p, "region");
            if (unit.type == Type::String) celsius = unit.s == "Celsius";
            else if (region.type == Type::String && !region.s.empty()) {
                const std::string cc = country_of(region.s);
                static const char* const kFahrenheit[] = {"US", "BS", "BZ", "KY", "PW", "LR", "FM", "MH"};
                celsius = 1;
                for (const char* f : kFahrenheit)
                    if (cc == f) celsius = 0;
            }
        }
        if (cls == "SetRequestOrigin") {   // the client's location for this request (status Denied: none)
            const Value& status = get(p, "status");
            origin_ok = is_str(status, "Available") || (p.get("latitude") && !is_str(status, "Denied") && num_of(get(p, "latitude")) != 0);
            if (origin_ok) origin_lat = num_of(get(p, "latitude")), origin_lon = num_of(get(p, "longitude"));
        }
        if (cls == "Chunk" && is_str(get(p, "key"), "com.apple.siri.applications")) {   // installed apps, for "open ..."
            std::lock_guard<std::mutex> g(g_apps_mu);
            for (const Value& a : items_of(p, "toAdd")) {
                const Value ap = dict_of(a, "properties");
                const Value& bid = get(ap, "appId");
                if (bid.type != Type::String || bid.s.size() > kMaxName) continue;
                const Value& display = get(ap, "displayAppName");
                const Value& shown = display.type == Type::String ? display : get(ap, "appName");
                for (const char* k : {"appName", "displayAppName", "spotlightName"}) {
                    const Value& name = get(ap, k);
                    if (name.type != Type::String || name.s.size() > kMaxName || g_apps.size() >= kMaxApps) continue;
                    const std::string as = shown.type == Type::String && shown.s.size() <= kMaxName ? shown.s : name.s;
                    g_apps[lower(std::string(name.s.c_str()))] = {std::string(bid.s.c_str()), std::string(as.c_str())};
                }
            }
        }
        if (cls == "CreateAssistant") {
            send_obj(obj("AssistantCreated", "com.apple.ace.system", ace, dict({{"assistantId", uuid()}, {"speechId", uuid()}})));
        } else if (cls == "LoadAssistant") {
            send_obj(obj("AssistantLoaded", "com.apple.ace.system", ace, dict({{"version", "20111216-32234-branches/telluride?cnxn=293552c2-8e11-4920-9131-5f5651ce244e"}, {"requestSync", false}, {"dataAnchor", "removed"}})));
        } else if (cls == "DestroyAssistant") {
            const Value* aid = p.get("assistantId");
            send_obj(obj("AssistantDestroyed", "com.apple.ace.system", ace, dict({{"assistantId", aid ? *aid : Value(uuid())}})));
        } else if (cls == "CreateSessionInfoRequest" || cls == "GetSessionCertificate") {
            send_obj(obj("CommandFailed", "com.apple.ace.system", ace, dict({{"reason", "Not authenticated"}, {"errorCode", 0}})));
        } else if (cls == "StartSpeechRequest" || cls == "StartSpeechDictation") {
            speech_ref = ace;
            auto text = [](const Value& v) {
                return v.type == Type::String ? std::string(v.s.c_str(), strnlen(v.s.c_str(), 64))
                     : v.type == Type::Integer ? std::to_string(v.i) : std::string("?");
            };
            codec = text(get(p, "codec"));
            begin_decoder();
            fprintf(stderr, "[siri] speech start, codec %s, source %s\n", codec.c_str(), text(get(p, "audioSource")).c_str());
        } else if (cls == "SpeechPacket") {
            for (const Value& pk : items_of(p, "packets"))
                if (pk.type == Type::Data) add_packet((const uint8_t*)pk.s.data(), pk.s.size());
        } else if (cls == "FinishSpeech") {
            reply_text(speech_ref.type != Type::Null ? speech_ref : get(o, "refId"), recognize(), true);
        } else if (cls == "StartRequest" || cls == "StartCorrectedSpeechRequest") {
            const Value& u = get(p, "utterance");
            reply_text(ace, u.type == Type::String ? std::string(u.s.c_str()) : std::string(), false);
        } else if (cls == "CancelRequest" || cls == "CancelSpeech") {
            send_obj(obj("CancelSucceeded", "com.apple.ace.system", ace, Value::dict()));
        } else if (!log_on()) {
            fprintf(stderr, "[siri] ignoring %s\n", cls.c_str());
        }
    }

    // Parse whole chunks out of `pending`. False at end of stream or on a bad chunk.
    bool drain() {
        size_t off = 0;
        bool ok = true;
        while (pending.size() - off >= 5) {
            const uint8_t* h = (const uint8_t*)pending.data() + off;
            uint32_t v = (uint32_t)h[1] << 24 | (uint32_t)h[2] << 16 | (uint32_t)h[3] << 8 | h[4];
            if (h[0] == 0x02) {
                if (v > kMaxChunk) {
                    fprintf(stderr, "[siri] object of %u bytes is too large\n", v);
                    ok = false;
                    off = pending.size();
                    break;
                }
                if (pending.size() - off < 5 + (size_t)v) break;
                Value o;
                if (plat::plist::parse(h + 5, v, &o)) {
                    try { handle(o); } catch (const std::exception& e) { fprintf(stderr, "[siri] request failed: %s\n", e.what()); }
                }
                off += 5 + (size_t)v;
            } else if (h[0] == 0x03) {
                send_chunk(0x04, nullptr, v, 0);
                off += 5;
            } else if (h[0] == 0x04) {
                off += 5;
            } else {
                if (h[0] != 0xff) fprintf(stderr, "[siri] unknown chunk type 0x%02x\n", h[0]);
                ok = false;
                off = pending.size();
                break;
            }
        }
        pending.erase(0, off);
        return ok;
    }

    // Time allowed for each read; 0: none.
    void read_timeout(int seconds) {
        const timeval t{seconds, 0};
        setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &t, sizeof t);
    }

    void run() {
        // Request head, up to the blank line. An open ACE session may idle for as long as it likes, but a
        // connection that has not said what it is may not.
        read_timeout(30);
        std::string head;
        char c;
        while (head.size() < 8192 && head.find("\r\n\r\n") == std::string::npos) {
            if (recv(fd, &c, 1, 0) != 1) return;
            head += c;
        }
        if (log_on()) fprintf(stderr, "[siri] request %s\n", head.substr(0, head.find("\r\n")).c_str());
        if (head.compare(0, 9, "GET /img/") == 0) {   // answer-card pictures (net/knowledge.cpp)
            std::string id = head.substr(9, head.find(' ', 9) - 9), image, mime;
            if (net::knowledge::image(id, image, mime)) {
                std::string h = "HTTP/1.1 200 OK\r\nContent-Type: " + mime + "\r\nContent-Length: " + std::to_string(image.size()) +
                                "\r\nConnection: close\r\n\r\n";
                if (send_all(h.data(), h.size())) send_all(image.data(), image.size());
                return;
            }
        }
        if (head.compare(0, 4, "ACE ") != 0) {
            // assistant_analyzer's reachability probes (HEAD /ace, /salt): the server is up.
            const char* r = head.compare(0, 5, "HEAD ") == 0 ? "HTTP/1.1 200 OK\r\nContent-Length: 0\r\nConnection: close\r\n\r\n"
                                                             : "HTTP/1.1 404 Not Found\r\nContent-Length: 0\r\nConnection: close\r\n\r\n";
            send_all(r, strlen(r));
            return;
        }
        const char* ok = "HTTP/1.1 200 OK\r\nServer: purplish-ace\r\nConnection: close\r\n\r\n";
        if (!send_all(ok, strlen(ok))) return;
        uint8_t magic[4];
        for (size_t got = 0; got < 4;) {
            ssize_t n = recv(fd, magic + got, 4 - got, 0);
            if (n <= 0) return;
            got += (size_t)n;
        }
        if (magic[0] != 0xAA || magic[1] != 0xCC || magic[2] != 0xEE) {
            fprintf(stderr, "[siri] bad magic %02x%02x%02x%02x\n", magic[0], magic[1], magic[2], magic[3]);
            return;
        }
        if (!send_all(magic, 4)) return;
        read_timeout(0);
        uint8_t in[16384], out[65536];
        while (true) {
            ssize_t n = recv(fd, in, sizeof in, 0);
            if (n < 0 && errno == EINTR) continue;
            if (n <= 0) break;
            zin.next_in = in;
            zin.avail_in = (uInt)n;
            do {
                zin.next_out = out;
                zin.avail_out = sizeof out;
                int z = inflate(&zin, Z_SYNC_FLUSH);
                if (z != Z_OK && z != Z_STREAM_END && z != Z_BUF_ERROR) {
                    fprintf(stderr, "[siri] zlib error %d\n", z);
                    return;
                }
                pending.append((const char*)out, sizeof out - zin.avail_out);
                if (!drain()) {   // inside the loop: one read can inflate to far more than one object
                    if (log_on()) fprintf(stderr, "[siri] connection closed\n");
                    return;
                }
            } while (zin.avail_out == 0);
        }
        if (log_on()) fprintf(stderr, "[siri] connection closed\n");
    }
};

std::atomic<int> g_conns{0};

uint16_t start() {
    int s = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (s < 0) return 0;
    sockaddr_in a{};
    a.sin_family = AF_INET;
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    socklen_t l = sizeof a;
    if (bind(s, (sockaddr*)&a, sizeof a) < 0 || listen(s, 16) < 0 || getsockname(s, (sockaddr*)&a, &l) < 0) { close(s); return 0; }
    try {
        std::thread([s] {
            plat::set_thread_name("siri ace");
            while (true) {
                int c = accept4(s, nullptr, nullptr, SOCK_CLOEXEC);
                if (c < 0) { if (errno == EINTR || errno == ECONNABORTED) continue; break; }
                const timeval out{60, 0};   // a client that stops reading does not keep its thread
                setsockopt(c, SOL_SOCKET, SO_SNDTIMEO, &out, sizeof out);
                if (g_conns >= kMaxConns) { close(c); continue; }
                g_conns++;
                try {
                    std::thread([c] {
                        plat::set_thread_name("siri conn");
                        try { Conn(c).run(); } catch (const std::exception& e) { fprintf(stderr, "[siri] %s\n", e.what()); }
                        g_conns--;
                    }).detach();
                } catch (const std::exception&) { close(c); g_conns--; }   // no host thread (app cap)
            }
        }).detach();
    } catch (const std::exception&) { close(s); return 0; }
    uint16_t port = ntohs(a.sin_port);
    fprintf(stderr, "[siri] stand-in ACE server on 127.0.0.1:%u\n", port);
    return port;
}

}  // namespace

void set_recognizer(Recognizer r) {
    std::lock_guard<std::mutex> l(g_hook_mu);
    g_recognizer = std::move(r);
}
void set_random(std::function<uint32_t(uint32_t)> r) {
    std::lock_guard<std::mutex> l(g_hook_mu);
    g_random = std::move(r);
}

uint16_t port() {
    static const uint16_t p = enabled() ? start() : 0;
    return p;
}

}  // namespace net::siri
