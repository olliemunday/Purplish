// The Siri stand-in (net/siri.cpp) against what net/siri.mm answers on the Mac: a fake assistantd speaks to
// the server, the other services are fakes in this file, the clock is fixed. No network, no microphone, no
// speech recognition.
//   siri_test             compare with data/siri.expected, then the cases only siri.cpp has
//   siri_test print       print the transcript
//   siri_test damaged [rounds]   broken frames, zlib streams and plists (Linux only, under sanitizers)
// Recording from the .mm (Mac, from native/; -lz and, for the speech case, libspeex):
//   clang++ -std=c++20 -DSIRI_TEST_REFERENCE -fobjc-arc -I. -c plat/tests/siri_test.cpp plat/linux/plist.cpp
//   clang++ -std=c++20 -fobjc-arc -I. -DIOS_USER_SPEEX=1 -I../external-sources/speex/include -c net/siri.mm
//   link with libspeex, -framework Foundation -framework AVFoundation -framework Speech -lz, then
//   TZ=Europe/London ./ref print -AppleLocale en_GB > plat/tests/data/siri.expected
#include <cstdio>
#if defined(__APPLE__) && !defined(SIRI_TEST_REFERENCE) && !defined(SIRI_TEST_PORTABLE_ON_APPLE)
int main() {
    puts("siri_test: Linux only (Apple builds use net/siri.mm)");
    return 0;
}
#else
#include "net/siri.h"
#include "net/knowledge.h"
#include "net/stocks.h"
#include "net/weather.h"
#include "hid/gps.h"
#include "plat/plist.h"
#include "profile/profile.h"
#ifndef SIRI_TEST_REFERENCE
#include "net/net_util.h"
#include "net/siri_speech.h"
#include "plat/hostinfo.h"
#endif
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
#include <cmath>
#include <clocale>
#include <csignal>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <functional>
#include <map>
#include <random>
#include <string>
#include <thread>
#include <vector>

constexpr time_t kNow = 1798000000;   // 2026-12-23, a Wednesday, 04:26 UTC

#ifdef SIRI_TEST_REFERENCE
// The .mm's clock and its choice among easter egg lines: these definitions win over libc's in this program.
extern "C" time_t time(time_t* t) {
    if (t) *t = kNow;
    return kNow;
}
extern "C" uint32_t arc4random_uniform(uint32_t) { return 0; }
#endif

// --- the rest of the program, faked ---------------------------------------------------------------------------
namespace {
bool g_have_fix = false;
const char* g_version = "6.1.3";
bool g_no_text_image = false;
int g_empty_days = 0;
}  // namespace

namespace net::siri {
bool enabled() { return true; }   // net.cpp owns this; the test does not link it
}
namespace profile {
const Profile& current() {
    static Os os{};
    static Profile p;
    os.version = g_version;
    p.os = &os;
    return p;
}
}
namespace gps {
bool get_fix(Fix& out) {
    if (!g_have_fix) return false;
    out.lat = 51.5, out.lon = -0.12;
    return true;
}
}
namespace net::weather {
Report report(const std::string& city, double lat, double lon) {
    Report r;
    if (city == "nowhere") return r;
    r.ok = true;
    r.city = city.empty() ? (lat > 50 ? "London" : "Cupertino") : city;
    r.state = city == "boston" ? "MA" : "";
    r.country = "United Kingdom", r.cc = "GB", r.location_id = "44418";
    r.lat = city.empty() ? lat : 51.5074, r.lon = city.empty() ? lon : -0.1278;
    r.temp = 11, r.feels = 8, r.wind = 17, r.wind_deg = 230, r.humidity = 81;
    r.code = 11, r.sunrise = "08:04", r.sunset = "15:54", r.observed = "21:45", r.tz = "Europe/London";
    if (g_empty_days) return r;
    for (int i = 0; i < 7; i++) r.days.push_back({1 + (2 + i) % 7, 12 - i, 4 - i, city == "dryville" ? 5 : 80 - 12 * i, (12 + 5 * i) % 48});
    for (int i = 0; i < 3; i++) r.hours.push_back({(23 + i) % 24, 10 - i, (i * 23) % 60, (27 + i) % 48});
    return r;
}
}
namespace net::stocks {
Quote lookup(const std::string& phrase) {
    Quote q;
    auto index = [&](const char* sym, const char* name, double chg) {
        q.ok = q.index = true, q.symbol = sym, q.name = name, q.exchange = "IDX", q.price = "44,021.10", q.price_v = 44021.1;
        q.change = "-120.50", q.change_v = chg, q.pct = "-0.27%", q.pct_v = chg < 0 ? -0.27 : chg > 0 ? 0.31 : 0;
    };
    if (phrase == "dow") index("^DJI", "Dow Jones", -120.5);
    else if (phrase == "nasdaq") index("^IXIC", "Nasdaq", 40);
    else if (phrase == "s&p 500") index("^GSPC", "S&P 500", 0);
    else if (phrase == "apple" || phrase == "tesla" || phrase == "bp") {
        q.ok = true, q.open_now = phrase != "tesla";
        q.symbol = phrase == "apple" ? "AAPL" : phrase == "tesla" ? "TSLA" : "BP.L";
        q.name = phrase == "apple" ? "Apple Inc." : phrase == "tesla" ? "Tesla, Inc." : "BP p.l.c.";
        q.exchange = "NMS", q.currency = phrase == "bp" ? "GBp" : "USD";
        q.price = "229.87", q.price_v = 229.87, q.change = "2.75", q.change_v = 2.75, q.pct = "1.21%", q.pct_v = 1.21;
        if (phrase == "apple")
            q.open = "227.00", q.high = "231.10", q.low = "226.40", q.volume = "41000000", q.yearrange = "164.08 - 260.10";
        q.link = "http://finance.example/" + q.symbol;
    }
    return q;
}
}
namespace net::knowledge {
Answer lookup(const std::string& question) {
    Answer a;
    if (question.find("everest") == std::string::npos) return a;
    a.ok = true, a.say = "Mount Everest is 8,849 m tall.";
    a.pods = {{"Height", {"8,849 m"}}, {"About", {"Highest mountain above sea level.", "In the Himalayas."}}};
    a.image = "w1", a.url = "https://en.wikipedia.org/wiki/Mount_Everest";
    return a;
}
Answer convert(const std::string& question) {
    Answer a;
    if (question.find("feet in a mile") == std::string::npos) return a;
    a.ok = true, a.say = "There are 5,280 feet in a mile.";
    a.pods = {{"Input", {"1 mile"}}, {"Result", {"5,280 feet"}}};
    return a;
}
Answer quick(const std::string& question, double lat, double lon, bool have_loc) {
    Answer a;
    if (question.find("in Tokyo") != std::string::npos) a.ok = true, a.say = "It's 6:46 AM in Tokyo.";
    if (question.find("where am i") != std::string::npos) {
        char b[80];
        snprintf(b, sizeof b, "%s %.2f %.2f", have_loc ? "at" : "unknown", lat, lon);
        a.ok = true, a.say = b;
    }
    return a;
}
std::string text_image(const std::string& text, bool) { return g_no_text_image ? "" : "t" + std::to_string(text.size()); }
bool image(const std::string& id, std::string& bytes, std::string& mime) {
    if (id != "w1") return false;
    bytes = "\x89PNG fake picture", mime = "image/png";
    return true;
}
}

namespace {

using Value = plat::plist::Value;
using Type = Value::Type;

int g_fail = 0;
void check(bool ok, const char* what) {
    if (!ok) printf("FAIL: %s\n", what), g_fail++;
}

// --- values ----------------------------------------------------------------------------------------------------
Value dict(std::initializer_list<std::pair<const char*, Value>> f) {
    Value d = Value::dict();
    for (auto& kv : f) d.set(kv.first, kv.second);
    return d;
}
Value array(std::vector<Value> v) {
    Value a = Value::array();
    a.a = std::move(v);
    return a;
}
std::string text_of(const Value& v, const char* k) {
    const Value* x = v.get(k);
    return x && x->type == Type::String ? x->s : "";
}

// Canonical text: keys sorted, types visible, ids numbered by first appearance (so links between refId and
// aceId still show).
std::map<std::string, int> g_ids;
bool is_uuid(const std::string& s) {
    if (s.size() != 36) return false;
    for (size_t i = 0; i < 36; i++)
        if (i == 8 || i == 13 || i == 18 || i == 23 ? s[i] != '-' : !isxdigit((unsigned char)s[i])) return false;
    return true;
}
void canon(const Value& v, std::string& o, const std::string& indent) {
    char b[64];
    switch (v.type) {
    case Type::Null: o += "null"; break;
    case Type::Bool: o += v.b ? "true" : "false"; break;
    case Type::Integer: o += std::to_string(v.i); break;
    case Type::Real: snprintf(b, sizeof b, "real %.12g", v.r); o += b; break;
    case Type::Date: snprintf(b, sizeof b, "date %.3f", v.r); o += b; break;
    case Type::String:
        if (is_uuid(v.s)) {
            auto it = g_ids.emplace(v.s, (int)g_ids.size() + 1).first;
            o += "<id" + std::to_string(it->second) + ">";
        } else {
            o += "\"" + v.s + "\"";
        }
        break;
    case Type::Data: o += "data " + std::to_string(v.s.size()); break;
    case Type::Uid: o += "uid " + std::to_string(v.i); break;
    case Type::Array:
        o += "[";
        for (auto& x : v.a) o += "\n" + indent + "  ", canon(x, o, indent + "  ");
        o += "]";
        break;
    case Type::Dict:
        o += "{";
        // class first, then ids in a fixed order, so that numbering does not depend on anything else
        for (const char* k : {"class", "refId", "aceId"})
            if (const Value* x = v.get(k)) o += "\n" + indent + "  " + k + " = ", canon(*x, o, indent + "  ");
        for (auto& kv : v.d)
            if (kv.first != "class" && kv.first != "refId" && kv.first != "aceId")
                o += "\n" + indent + "  " + kv.first + " = ", canon(kv.second, o, indent + "  ");
        o += "}";
        break;
    }
}

// --- the fake assistantd ---------------------------------------------------------------------------------------
struct Client {
    int fd = -1;
    z_stream zin{}, zout{};
    std::string in;        // inflated, unparsed
    std::string out_log;   // the transcript
    uint32_t pings = 0;
    bool closed = false;
    int next_ace = 0;

    static int dial() {
        int s = socket(AF_INET, SOCK_STREAM, 0);
        sockaddr_in a{};
        a.sin_family = AF_INET;
        a.sin_port = htons(net::siri::port());
        a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        if (s < 0 || connect(s, (sockaddr*)&a, sizeof a) != 0) { perror("connect"); exit(1); }
        const timeval t{40, 0};
        setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, &t, sizeof t);
        return s;
    }
    static void put(int fd, const void* p, size_t n) {
        if (::send(fd, p, n, 0) != (ssize_t)n) { perror("send"); exit(1); }
    }
    std::string head(int f) {
        std::string h;
        char c;
        while (h.find("\r\n\r\n") == std::string::npos && recv(f, &c, 1, 0) == 1) h += c;
        return h;
    }
    void open() {
        fd = dial();
        inflateInit(&zin);
        deflateInit(&zout, Z_DEFAULT_COMPRESSION);
        const std::string req = "ACE /ace HTTP/1.0\r\nHost: guzzoni.apple.com\r\nContent-Length: 2000000000\r\n\r\n\xaa\xcc\xee\x02";
        put(fd, req.data(), req.size());
        out_log += head(fd);
        unsigned char magic[4] = {};
        for (int got = 0; got < 4;) {
            ssize_t n = recv(fd, magic + got, 4 - got, 0);
            if (n <= 0) break;
            got += (int)n;
        }
        check(magic[0] == 0xaa && magic[1] == 0xcc && magic[2] == 0xee && magic[3] == 2, "the server echoes the magic");
    }
    ~Client() {
        if (fd < 0) return;
        inflateEnd(&zin);
        deflateEnd(&zout);
        close(fd);
    }
    static std::string frame(uint8_t type, uint32_t v, const std::string& data = {}) {
        std::string c{(char)type, (char)(v >> 24), (char)(v >> 16), (char)(v >> 8), (char)v};
        return c + data;
    }
    std::string squeeze(const std::string& plain) {
        std::string out;
        zout.next_in = (Bytef*)plain.data();
        zout.avail_in = (uInt)plain.size();
        unsigned char b[4096];
        do {
            zout.next_out = b;
            zout.avail_out = sizeof b;
            deflate(&zout, Z_SYNC_FLUSH);
            out.append((char*)b, sizeof b - zout.avail_out);
        } while (zout.avail_out == 0);
        return out;
    }
    void raw(const std::string& chunks) {
        const std::string z = squeeze(chunks);
        put(fd, z.data(), z.size());
    }
    static std::string encode(const Value& v) {
        std::string d;
        plat::plist::write(v, plat::plist::Format::Binary, &d);
        return d;
    }
    // Everything the server says until it answers a ping: all it had to say about what came before.
    std::vector<Value> drain() {
        const uint32_t seq = ++pings;
        raw(frame(0x03, seq));
        std::vector<Value> got;
        while (!closed) {
            while (in.size() >= 5) {
                const unsigned char* h = (const unsigned char*)in.data();
                const uint32_t v = (uint32_t)h[1] << 24 | (uint32_t)h[2] << 16 | (uint32_t)h[3] << 8 | h[4];
                if (h[0] == 0x04) {
                    in.erase(0, 5);
                    if (v == seq) return got;
                    continue;
                }
                if (h[0] != 0x02 || in.size() < 5 + (size_t)v) break;
                Value o;
                check(plat::plist::parse(in.data() + 5, v, &o), "a reply is a property list");
                got.push_back(std::move(o));
                in.erase(0, 5 + (size_t)v);
            }
            unsigned char b[8192], p[16384];
            ssize_t n = recv(fd, b, sizeof b, 0);
            if (n <= 0) { closed = true; break; }
            zin.next_in = b;
            zin.avail_in = (uInt)n;
            do {
                zin.next_out = p;
                zin.avail_out = sizeof p;
                const int z = inflate(&zin, Z_SYNC_FLUSH);
                if (z != Z_OK && z != Z_BUF_ERROR) break;
                in.append((char*)p, sizeof p - zin.avail_out);
            } while (zin.avail_out == 0);
        }
        return got;
    }
    std::string new_ace() {
        char b[40];
        snprintf(b, sizeof b, "C0000000-0000-4000-8000-%012d", ++next_ace);
        return b;
    }
    std::vector<Value> post(Value o) {
        raw(frame(0x02, (uint32_t)encode(o).size(), encode(o)));
        return drain();
    }
    void show(const std::vector<Value>& got) {
        for (const Value& v : got) {
            out_log += "< ";
            canon(v, out_log, "  ");
            out_log += "\n";
        }
    }
    // Sends one request and logs the answer. Client commands in the answer are completed with `reply`
    // (class "" : left unanswered), which can bring another command.
    std::vector<Value> send(const char* cls, Value props, const std::string& note = {},
                            std::function<Value(const Value&)> reply = {}) {
        const std::string ace = new_ace();
        out_log += "> " + std::string(cls) + (note.empty() ? "" : " \"" + note + "\"") + "\n";
        std::vector<Value> got = post(dict({{"class", cls}, {"aceId", ace}, {"group", "com.apple.ace.system"}, {"properties", props}}));
        show(got);
        std::vector<Value> all = got;
        for (size_t i = 0; i < all.size() && i < 8; i++) {
            const std::string c = text_of(all[i], "class");
            if (c != "Create" && c != "Set" && c != "Get" && c != "Cancel" && c != "Pause" && c != "Resume" &&
                c != "DomainObjectCreate" && c != "DomainObjectCommit" && c != "Search")
                continue;
            const Value r = reply ? reply(all[i]) : completed(all[i]);
            if (text_of(r, "class").empty()) continue;
            out_log += "> " + text_of(r, "class") + "\n";
            std::vector<Value> more = post(r);
            show(more);
            all.insert(all.end(), more.begin(), more.end());
        }
        return all;
    }
    static Value answer(const Value& command, const char* cls, Value props) {
        return dict({{"class", cls}, {"aceId", "D0000000-0000-4000-8000-000000000001"}, {"refId", text_of(command, "aceId")},
                     {"group", "com.apple.ace.system"}, {"properties", props}});
    }
    static Value completed(const Value& c) {
        const std::string cls = text_of(c, "class"), group = text_of(c, "group");
        if (cls == "Create" && group == "com.apple.ace.note") return answer(c, "CreateCompleted", dict({{"identifier", "x-apple-note://7"}}));
        if (cls == "Create") return answer(c, "CreateCompleted", dict({{"alarmId", "alarm-7"}}));
        if (cls == "DomainObjectCreate") return answer(c, "DomainObjectCreateCompleted", dict({{"identifier", "rem-new"}}));
        if (cls == "DomainObjectCommit") return answer(c, "DomainObjectCommitCompleted", dict({{"identifier", "rem-7"}}));
        if (cls == "Search") return answer(c, "SearchStarted", Value::dict());
        return answer(c, "CommandSucceeded", dict({{"timer", dict({{"class", "Object"}, {"group", "com.apple.ace.timer"},
                                                                   {"properties", dict({{"timerValue", 42.5}, {"state", "Paused"}})}})}}));
    }
    std::vector<Value> say(const std::string& utterance, std::function<Value(const Value&)> reply = {}) {
        return send("StartRequest", dict({{"utterance", utterance}}), utterance, std::move(reply));
    }
};

std::string http(const std::string& request) {
    int s = Client::dial();
    Client::put(s, request.data(), request.size());
    std::string reply;
    char b[4096];
    for (ssize_t n; (n = recv(s, b, sizeof b, 0)) > 0;) reply.append(b, (size_t)n);
    close(s);
    return reply;
}

void speak(Client& c, const char* cls, const char* heard) {
    if (heard) setenv("IOSUSER_SIRI_HEARD", heard, 1);
    c.send(cls, dict({{"codec", "Speex_WB_Quality8"}, {"audioSource", "BuiltInMic"}}));
    c.send("SpeechPacket", dict({{"packets", array({Value::data("\x00\x00", 2)})}}));
    c.send("FinishSpeech", Value::dict(), heard ? heard : "");
    unsetenv("IOSUSER_SIRI_HEARD");
}

// One utterance of a 440 Hz tone through the Speex decoder; the number of samples it came out as.
void speex_case(Client& c) {
#ifdef IOS_USER_SPEEX
    for (int wide = 1; wide >= 0; wide--) {
        void* enc = speex_encoder_init(speex_lib_get_mode(wide ? SPEEX_MODEID_WB : SPEEX_MODEID_NB));
        int quality = wide ? 8 : 7, frame = 0;
        speex_encoder_ctl(enc, SPEEX_SET_QUALITY, &quality);
        speex_encoder_ctl(enc, SPEEX_GET_FRAME_SIZE, &frame);
        SpeexBits bits;
        speex_bits_init(&bits);
        std::vector<Value> packets;
        std::vector<spx_int16_t> pcm(frame);
        for (int f = 0; f < 25; f++) {
            for (int i = 0; i < frame; i++) pcm[i] = (spx_int16_t)(9000 * sin(2 * M_PI * 440 * (f * frame + i) / (wide ? 16000.0 : 8000.0)));
            speex_bits_reset(&bits);
            speex_encode_int(enc, pcm.data(), &bits);
            char out[400];
            const int n = speex_bits_write(&bits, out, sizeof out);
            packets.push_back(Value::data(out, (size_t)n));
        }
        speex_bits_destroy(&bits);
        speex_encoder_destroy(enc);
        const std::string dump = std::string(getenv("SIRI_TEST_DIR")) + (wide ? "/wide.wav" : "/narrow.wav");
        setenv("PURPLISH_SIRI_DUMP", dump.c_str(), 1);
        c.send("StartSpeechRequest", dict({{"codec", wide ? "Speex_WB_Quality8" : "Speex_NB_Quality7"}}));
        c.send("SpeechPacket", dict({{"packets", array(packets)}}));
        c.send("FinishSpeech", Value::dict());
        unsetenv("PURPLISH_SIRI_DUMP");
        long samples = -1;
        if (FILE* f = fopen(dump.c_str(), "rb")) {
            fseek(f, 0, SEEK_END);
            samples = (ftell(f) - 44) / 2;
            fclose(f);
        }
        c.out_log += "speex " + std::string(wide ? "wide" : "narrow") + ": " + std::to_string(samples) + " samples\n";
    }
#else
    (void)c;
#endif
}

constexpr const char* kSpeexMark = "== speex\n";

std::string transcript() {
    Client c;
    c.open();
    c.send("CreateAssistant", Value::dict());
    c.send("LoadAssistant", dict({{"assistantId", "11111111-2222-4333-8444-555555555555"}}));
    c.send("DestroyAssistant", dict({{"assistantId", "11111111-2222-4333-8444-555555555555"}}));
    c.send("DestroyAssistant", Value::dict());
    c.send("CreateSessionInfoRequest", Value::dict());
    c.send("GetSessionCertificate", Value::dict());
    c.send("SomethingElse", dict({{"a", 1}}));
    c.send("CancelRequest", Value::dict());
    c.send("CancelSpeech", Value::dict());

    for (const char* u : {"", "What time is it?", "What's the date?", "what day is it", "Hello Siri", "What's your name", "Thank you",
                          "How are you?", "Open the pod bay doors", "Tell me a joke.", "testing", "roll a die",
                          "what is zero divided by zero?", "I love you", "what\u2019s up"})
        c.say(u);

    // Timers, alarms, reminders, notes
    for (const char* u : {"set a timer for 5 minutes", "set a timer for an hour and a half", "set timer for twenty five seconds",
                          "countdown half an hour", "cancel the timer", "pause the timer", "resume my timer", "show the timer",
                          "set an alarm for 7 am", "set an alarm for 7", "wake me at 7:30 pm", "set an alarm in 5 minutes",
                          "set an alarm for noon called lunch", "set an alarm for 9 tonight", "delete my alarm",
                          "remind me to buy milk at 6 pm", "remind me to call Mum tomorrow", "remind me in 10 minutes to stretch",
                          "remind me at 6 pm to feed the cat", "remind me to take out the bins tonight", "Remind me to Water the plants.",
                          "take a note that the gate code is 1234", "note to self: buy bread", "please take a note saying hello there",
                          "Hey Siri can you make a note that Zo\u00eb is away please"})
        c.say(u);
    c.say("take a note first failure", [](const Value& x) { return Client::answer(x, "CommandFailed", dict({{"reason", "no"}})); });
    c.say("set an alarm for 8 am", [](const Value& x) { return Client::answer(x, "CommandIgnored", Value::dict()); });
    c.say("set a timer for 1 minute", [](const Value& x) { return Client::answer(x, "CommandFailed", Value::dict()); });
    c.say("show the timer", [](const Value& x) { return Client::answer(x, "CommandSucceeded", Value::dict()); });
    c.say("remind me to fail", [](const Value& x) { return Client::answer(x, "DomainObjectCreateCompleted", Value::dict()); });
    c.say("remind me to fail twice", [](const Value& x) {
        return text_of(x, "class") == "DomainObjectCreate" ? Client::completed(x) : Client::answer(x, "CommandFailed", Value::dict());
    });

    // Search, open
    c.say("search the web for Red Pandas");
    c.say("google weather radar", [](const Value& x) { return Client::answer(x, "CommandFailed", Value::dict()); });
    for (const char* u : {"open safari", "launch the App Store app", "open appstore", "open Flappy Bird", "play youtube"}) c.say(u);
    c.send("Chunk", dict({{"key", "com.apple.siri.applications"},
                          {"toAdd", array({dict({{"properties", dict({{"appId", "com.dotgears.flap"}, {"appName", "Flappy Bird"},
                                                                       {"spotlightName", "Flap"}})}}),
                                           dict({{"properties", dict({{"appId", "com.x.pad"}, {"appName", "pad"},
                                                                       {"displayAppName", "Note Pad"}})}}),
                                           dict({{"properties", dict({{"appName", "no id"}})}}), Value("junk")})}}));
    for (const char* u : {"open Flappy Bird", "open flap", "open notepad", "open no id"}) c.say(u);
    g_version = "5.1.1";
    c.say("open safari");
    g_version = "6.1.3";

    // Math, quick, convert, lookup, unknown
    for (const char* u : {"what is 12 times 7", "5 + 3", "what's twenty five minus five", "square root of 81", "15% of 80",
                          "10 divided by 4", "2.5 times 2", "12.5 percent of 80", "2 to the power of 10", "5 divided by 0", "what time is it in Tokyo",
                          "how many feet in a mile", "how tall is mount everest", "why is the sky like that"})
        c.say(u);

    // Stocks
    for (const char* u : {"what's Apple's share price?", "how is Tesla stock doing", "BP share price", "how's the Dow",
                          "what is the nasdaq at", "how's the market", "what's Nothing's stock price"})
        c.say(u);

    // Weather: no location, then GPS, then the client's location
    c.say("what's the weather");
    g_have_fix = true;
    c.say("what's the weather");
    c.say("where am i");
    c.send("SetRequestOrigin", dict({{"latitude", 37.33}, {"longitude", -122.03}, {"status", "Available"}}));
    c.say("what's the weather");
    c.say("where am i");
    c.send("SetRequestOrigin", dict({{"latitude", "37.33"}, {"longitude", "-122.03"}}));
    c.say("where am i");
    c.send("SetRequestOrigin", dict({{"latitude", 37.33}, {"longitude", -122.03}, {"status", "Denied"}}));
    c.say("where am i");
    g_have_fix = false;
    c.say("where am i");
    for (const char* u : {"what's the weather in London?", "what is the weather in boston tomorrow", "weather in Paris this week",
                          "will it rain in london today", "will it rain tonight in london", "do I need an umbrella in dryville",
                          "what's the temperature in london", "weather in london on Friday", "will it snow in london tomorrow",
                          "what's the forecast for london", "weather in london later", "how cold is it in nowhere"})
        c.say(u);
    for (Value d : {dict({{"temperatureUnit", "Fahrenheit"}}), dict({{"temperatureUnit", "Celsius"}}), dict({{"region", "en_US"}}),
                    dict({{"region", "zh_Hans_CN"}}), dict({{"region", "US"}}), dict({{"region", "en_LR@calendar=gregorian"}}),
                    dict({{"region", ""}})}) {
        c.send("SetAssistantData", d, text_of(d, "region") + text_of(d, "temperatureUnit"));
        c.say("what's the temperature in london");
    }
    c.send("SetAssistantData", dict({{"temperatureUnit", "Fahrenheit"}}));
    c.say("weather in london tomorrow");

    // A second client at the same time has its own state.
    {
        Client d;
        d.open();
        c.out_log += "-- second connection\n" + d.out_log;
        d.out_log.clear();
        d.say("what's the temperature in london");
        d.say("set a timer for 2 minutes", [](const Value&) { return Value(); });   // left waiting
        c.say("what's the temperature in london");
        c.out_log += d.out_log;
        c.out_log += "-- end of second connection\n";
    }

    // Speech
    speak(c, "StartSpeechRequest", "what is 6 times 7");
    speak(c, "StartSpeechDictation", "  hello\u00a0there\tfriend ");
    speak(c, "StartSpeechRequest", "");
    speak(c, "StartSpeechRequest", nullptr);   // no recognizer
    c.send("StartCorrectedSpeechRequest", dict({{"utterance", "what is your name"}}));
    c.send("StartSpeechRequest", dict({{"codec", "PCM_Mono_16Bit_8000Hz"}}));
    c.send("SpeechPacket", dict({{"packets", array({Value::data("\x01\x00\x02\x00", 4), Value("not data")})}}));
    c.send("FinishSpeech", Value::dict());

    for (const char* r : {"HEAD /ace HTTP/1.0\r\n\r\n", "GET /salt HTTP/1.0\r\n\r\n", "GET /img/w1 HTTP/1.1\r\n\r\n",
                          "GET /img/none HTTP/1.1\r\n\r\n", "HEAD /img/w1 HTTP/1.1\r\n\r\n"})
        c.out_log += "http " + std::string(r).substr(0, std::string(r).find(" HTTP")) + "\n" + http(r) + "\n";
    c.out_log += kSpeexMark;
    speex_case(c);   // last: the only part that depends on libspeex
    return c.out_log;
}

std::string slurp(const std::string& path) {
    std::string out;
    if (FILE* f = fopen(path.c_str(), "rb")) {
        char b[4096];
        for (size_t n; (n = fread(b, 1, sizeof b, f)) > 0;) out.append(b, n);
        fclose(f);
    }
    return out;
}

#ifndef SIRI_TEST_REFERENCE
std::string bubbles(const std::vector<Value>& got) {
    std::string s;
    for (const Value& v : got) canon(v, s, "");
    return s;
}
bool has(const std::string& s, const std::string& w) { return s.find(w) != std::string::npos; }

// What siri.mm does not have: cards without pictures, the recognizer, limits, easter eggs at random.
void own_cases() {
    Client c;
    c.open();

    g_no_text_image = true;
    std::string s = bubbles(c.say("how tall is mount everest"));
    check(has(s, "Height\n8,849 m\n\nAbout\nHighest mountain above sea level.\nIn the Himalayas."), "card text without pictures");
    check(has(s, "speakableText = \"\""), "which is not spoken again");
    check(has(s, "img/w1\"") && !has(s, "img/\""), "the card keeps only the real picture");
    check(has(s, "answerPunchOut"), "and its source");
    s = bubbles(c.say("how many feet in a mile"));
    check(has(s, "Input\n1 mile\n\nResult\n5,280 feet") && !has(s, "Snippet"), "no picture: no card");
    g_no_text_image = false;

    g_empty_days = 1;
    s = bubbles(c.say("weather in london on friday"));
    check(has(s, "Sorry, I couldn't get the weather."), "a later day of a forecast with no days");
    check(has(bubbles(c.say("will it rain in london")), "RequestCompleted"), "rain with no days");
    g_empty_days = 0;

    const std::string longer(3000, 'a');
    s = bubbles(c.say("take a note that " + longer, [](const Value& x) { return Client::completed(x); }));
    check(has(s, longer) && has(s, "Here's your note:"), "a long note keeps all of it");
    check(has(bubbles(c.say("what is " + longer)), "I'm not sure about that."), "a long question is answered");
    s = bubbles(c.say("Create a note that the timer " + longer, [](const Value& x) { return Client::completed(x); }));
    check(has(s, "contents = \"the timer " + longer), "a long note that says timer is still a note");
    s = bubbles(c.say("set a reminder to " + longer + " tomorrow", [](const Value& x) { return Client::completed(x); }));
    check(has(s, "subject = \"" + longer + "\"") && has(s, "tomorrow at 9:00 AM."), "a long reminder keeps its time");
    check(has(bubbles(c.say("set an alarm for " + std::string(600, '1'))), "RequestCompleted"), "a long alarm request");
    check(has(bubbles(c.say("set a timer for 99999999999999999999 hours")), "RequestCompleted"), "a huge number");

    net::siri::set_random([](uint32_t n) { return n - 1; });
    check(has(bubbles(c.say("tell me a joke")), "walked into a bar"), "the last easter egg line");
    net::siri::set_random([](uint32_t) { return 0u; });

    // The recognizer: what it gets, and what each outcome says.
    static size_t samples = 0;
    static std::string language;
    auto utter = [&](int rate, size_t n) {
        std::string pcm(n * 2, '\x11');
        c.send("StartSpeechRequest", dict({{"codec", "PCM_Mono_16Bit_" + std::to_string(rate) + "Hz"}}));
        c.send("SpeechPacket", dict({{"packets", array({Value::data(pcm.data(), pcm.size())})}}));
        return bubbles(c.send("FinishSpeech", Value::dict()));
    };
    net::siri::set_recognizer([](const net::siri::Speech& sp) {
        samples = sp.pcm.size(), language = sp.language;
        return net::siri::Heard{"what is your name", ""};
    });
    s = utter(8000, 800);
    check(samples == 1600 && language == "en-US", "8 kHz arrives as 16 kHz, en-US");
    check(has(s, "SpeechRecognized") && has(s, "I'm Siri."), "the recognizer's text is answered");
    utter(16000, 320);
    check(samples == 320, "16 kHz arrives as it is");
    net::siri::set_recognizer([](const net::siri::Speech&) { return net::siri::Heard{"", "not allowed"}; });
    s = utter(16000, 320);
    check(!has(s, "SpeechRecognized") && has(s, "Sorry, I didn't catch that."), "an error: didn't catch that");
    static std::atomic<bool> told{false};
    net::siri::set_recognizer([](const net::siri::Speech& sp) {
        for (int i = 0; i < 400 && !sp.cancelled->load(); i++) usleep(50000);
        told = sp.cancelled->load();
        return net::siri::Heard{"too late", ""};
    });
    const time_t before = ::time(nullptr);
    s = utter(16000, 320);
    check(has(s, "Sorry, I didn't catch that.") && ::time(nullptr) - before >= 14, "a silent recognizer is given 15 s");
    for (int i = 0; i < 50 && !told; i++) usleep(50000);
    check(told, "and then told to stop");
    net::siri::set_recognizer({});
}

// Broken input: the server must survive it and still answer a good client. Sanitizers do the looking.
void damaged(int rounds) {
    std::mt19937 rng(12345);
    auto pick = [&](size_t n) { return (size_t)(rng() % n); };
    const std::string good = Client::encode(dict({{"class", "StartRequest"}, {"aceId", "C0000000-0000-4000-8000-000000000001"},
        {"properties", dict({{"utterance", "weather in london tomorrow"}, {"packets", array({Value::data("abcd", 4), Value(1.5)})}})}}));
    const char* const classes[] = {"SetAssistantData", "SetRequestOrigin", "Chunk", "SpeechPacket", "StartSpeechRequest",
                                   "FinishSpeech", "StartRequest", "DestroyAssistant", "CancelRequest"};
    const char* const keys[] = {"utterance", "codec", "packets", "latitude", "longitude", "status", "region", "temperatureUnit", "key", "toAdd"};
    std::function<Value(int)> junk = [&](int depth) -> Value {
        switch (pick(depth < 3 ? 8 : 6)) {
        case 0: return Value(true);
        case 1: return Value((int64_t)rng() - (int64_t)rng());
        case 2: return Value(std::ldexp((double)rng(), (int)pick(2000) - 1000));
        case 3: return Value(std::string(pick(3) ? "Speex_WB_Quality8" : "PCM_Mono_16Bit_-1Hz"));
        case 4: { std::string d(pick(600), 0); for (char& b : d) b = (char)rng(); return Value::data(d.data(), d.size()); }
        case 5: return Value(std::string(pick(5000), (char)(32 + pick(90))));
        case 6: return array({junk(depth + 1), junk(depth + 1)});
        default: { Value d = Value::dict(); for (int i = 0; i < 4; i++) d.set(keys[pick(10)], junk(depth + 1)); return d; }
        }
    };
    for (int round = 0; round < rounds; round++) {
        Client c;
        c.open();
        for (int i = 0; i < 20 && !c.closed; i++) {
            const size_t how = pick(6);
            std::string chunk;
            if (how == 0) {   // damaged plist bytes
                std::string p = good;
                for (size_t n = 1 + pick(8); n; n--) p[pick(p.size())] = (char)rng();
                if (!pick(4)) p.resize(pick(p.size()));
                chunk = Client::frame(0x02, (uint32_t)p.size(), p);
            } else if (how == 1) {   // good plists with odd values
                Value props = Value::dict();
                for (int k = 0; k < 5; k++) props.set(keys[pick(10)], junk(0));
                const std::string p = Client::encode(dict({{"class", classes[pick(9)]}, {"aceId", junk(2)}, {"refId", junk(2)}, {"properties", props}}));
                chunk = Client::frame(0x02, (uint32_t)p.size(), p);
            } else if (how == 2) {
                chunk = Client::frame((uint8_t)rng(), rng(), std::string(pick(40), 'x'));
            } else if (how == 3) {   // a length that is a lie
                chunk = Client::frame(0x02, pick(2) ? 0xffffffffu : (uint32_t)pick(100), good.substr(0, pick(good.size())));
            } else if (how == 4) {   // bytes that are not zlib
                std::string b(1 + pick(200), 0);
                for (char& x : b) x = (char)rng();
                send(c.fd, b.data(), b.size(), MSG_NOSIGNAL);
                c.closed = true;
                break;
            } else {
                chunk = Client::frame(0x02, (uint32_t)good.size(), good);
            }
            const std::string z = c.squeeze(chunk);
            if (send(c.fd, z.data(), z.size(), MSG_NOSIGNAL) != (ssize_t)z.size()) break;
        }
        shutdown(c.fd, SHUT_WR);
        char b[4096];
        while (recv(c.fd, b, sizeof b, 0) > 0) {}
        if (pick(2)) {
            std::string req = pick(2) ? "GET /img/" : "ACE /ace HTTP/1.0\r\n";
            for (size_t n = pick(300); n; n--) req += (char)rng();
            int s = Client::dial();
            send(s, req.data(), req.size(), MSG_NOSIGNAL);
            shutdown(s, SHUT_WR);
            while (recv(s, b, sizeof b, 0) > 0) {}
            close(s);
        }
    }
    // A bomb: 64 MB of zeros in a few kilobytes, and an object larger than allowed.
    for (const std::string& chunk : {std::string(64u << 20, '\0'), Client::frame(0x02, 0x7fffffffu, std::string(32u << 20, 'x'))}) {
        Client c;
        c.open();
        const std::string z = c.squeeze(chunk);
        ::send(c.fd, z.data(), z.size(), MSG_NOSIGNAL);
        char b[4096];
        check(recv(c.fd, b, sizeof b, 0) <= 0, "the connection is dropped");
    }
    Client c;
    c.open();
    check(has(bubbles(c.say("what is your name")), "I'm Siri."), "the server still answers");
}
#endif

}  // namespace

int main(int argc, char** argv) {
    signal(SIGPIPE, SIG_IGN);
    const char* base = getenv("TMPDIR");   // Android has no /tmp
    std::string name = std::string(base && *base ? base : "/tmp") + "/siri_test.XXXXXX";
    char* tmp = name.data();
    if (!mkdtemp(tmp)) { perror("mkdtemp"); return 1; }
    setenv("SIRI_TEST_DIR", tmp, 1);
    setenv("TZ", "Europe/London", 1);
    tzset();
    for (const char* v : {"IOSUSER_SIRI_HEARD", "PURPLISH_SIRI_HEARD", "PURPLISH_SIRI_DUMP"}) unsetenv(v);
    setenv("PURPLISH_SIRI_STT", "0", 1);   // the .mm never asks the Mac's recognizer
#ifndef SIRI_TEST_REFERENCE
    plat::set_time_zone("Europe/London");
    plat::set_country_code("GB");
    net::util::set_clock(kNow);
    net::siri::set_random([](uint32_t) { return 0u; });
    // A front end may set the host's locale; the replies must not follow it. This thread (the fake
    // assistantd, which prints numbers) stays in "C"; the server's threads see the process's locale.
    if (!setlocale(LC_ALL, "de_DE.UTF-8")) puts("(no de_DE.UTF-8 locale: the host-locale check is skipped)");
    const net::util::CLocale c_locale;
#endif
    const char* mode = argc > 1 ? argv[1] : "";
    if (!strcmp(mode, "print")) {
        const std::string got = transcript();
        fwrite(got.data(), 1, got.size(), stdout);
    } else if (!strcmp(mode, "damaged")) {
#if defined(__APPLE__) || defined(SIRI_TEST_REFERENCE)
        puts("siri_test: damaged input runs on Linux only");
        g_fail++;
#else
        damaged(argc > 2 ? atoi(argv[2]) : 300);
        printf(g_fail ? "siri_test damaged: %d FAILED\n" : "siri_test damaged: survived\n", g_fail);
#endif
    } else {
        std::string here = __FILE__;
        here.resize(here.rfind('/'));
        std::string want = slurp(here + "/data/siri.expected");
        std::string got = transcript();
#ifndef IOS_USER_SPEEX
        puts("(built without libspeex: speech decoding not compared)");
        if (want.find(kSpeexMark) != std::string::npos) want.resize(want.find(kSpeexMark) + strlen(kSpeexMark));
#endif
        check(!want.empty(), "data/siri.expected is there");
        check(got == want, "same replies as net/siri.mm");
        if (got != want) {
            size_t i = 0;
            while (i < got.size() && i < want.size() && got[i] == want[i]) i++;
            const size_t from_at = i > 400 ? i - 400 : 0;
            printf("first difference at byte %zu\n--- got\n%s\n--- want\n%s\n", i, got.substr(from_at, 600).c_str(),
                   want.substr(std::min(from_at, want.size()), 600).c_str());
        }
#ifndef SIRI_TEST_REFERENCE
        own_cases();
#endif
        printf(g_fail ? "siri_test: %d FAILED\n" : "siri_test: all passed\n", g_fail);
    }
    if (getenv("SIRI_TEST_KEEP")) {
        fprintf(stderr, "kept %s\n", tmp);   // the decoded speech, to compare between builds
    } else {
        for (const char* f : {"/wide.wav", "/narrow.wav", "/wide.wav.pkt", "/narrow.wav.pkt"}) unlink((std::string(tmp) + f).c_str());
        rmdir(tmp);
    }
    return g_fail != 0;
}
#endif
