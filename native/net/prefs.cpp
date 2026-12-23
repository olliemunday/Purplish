// Overlay seeding for networking: a Wi-Fi service (en0, Manual IPv4, DNS) in SystemConfiguration's
// preferences.plist, merged into an existing file (plat/plist.h; CoreFoundation reads and writes it on Apple).
#ifdef __APPLE__
#include <CoreFoundation/CoreFoundation.h>   // the host's region (plat/hostinfo.h has no Apple side)
#endif
#include <sys/stat.h>

#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <ctime>
#include <string>
#include <vector>

#include "plat/hostinfo.h"
#include "plat/plist_file.h"
#include "net/net.h"

namespace net {
namespace {
namespace plist = plat::plist;
using plist::Format;
using plist::Value;
using Type = Value::Type;
const char* kServiceID = "6F1C55A4-1D2B-4E3A-9C77-105E7A0E0E00";
// --- overlay seeding: SystemConfiguration preferences ---------------------------------------
Value D(Value::Dict d = {}) { Value v = Value::dict(); v.d = std::move(d); return v; }
Value A(const std::vector<std::string>& xs) {
    Value a = Value::array();
    for (auto& x : xs) a.a.push_back(x);
    return a;
}
Value bytes(const std::string& s) { return Value::data(s.data(), s.size()); }
Value now() {   // a date: seconds since 2001-01-01
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    return Value::date((double)ts.tv_sec - 978307200 + ts.tv_nsec * 1e-9);
}
std::string ip(uint32_t a) { char b[32]; snprintf(b, sizeof b, "%u.%u.%u.%u", a >> 24, (a >> 16) & 255, (a >> 8) & 255, a & 255); return b; }
// The dictionary in the plist at path, or an empty one when there is none or it is damaged or something else.
// false: there is a file that cannot be read, so leave it.
bool load_dict(const std::string& path, Value* v) {
    bool unreadable = false;
    if (plist::load(path, v, &unreadable) && v->type == Type::Dict) return true;
    *v = D();
    return !unreadable;
}
// Our seeded service keeps the host's DNS servers of the boot that wrote it. After a network change those no
// longer answer, and they are not in this boot's list, so net.cpp does not redirect them either: every lookup
// hangs. Refresh them, unless the user changed them in the guest's Settings (they differ from what was seeded).
// Overlays seeded before the PurplishDNS key count as unchanged.
bool follow_dns(Value& services) {
    const std::vector<std::string>& want = config().dns;
    Value* svc = services.get(kServiceID);
    if (want.empty() || !svc || svc->type != Type::Dict) return false;
    Value* dns = svc->get("DNS");
    if (!dns || dns->type != Type::Dict) return false;
    const Value* have = dns->get("ServerAddresses");
    const Value* seeded = svc->get("PurplishDNS");
    if (seeded && have && !(*seeded == *have)) return false;   // the user's own servers
    const Value now = A(want);
    bool changed = !have || !(*have == now);
    if (!changed && seeded) return false;   // no key yet (older overlay): write it, so a later change in Settings counts
    dns->set("ServerAddresses", now);
    svc->set("PurplishDNS", now);
    fprintf(stderr, "[net] saved Wi-Fi DNS updated to %s\n", want[0].c_str());
    return true;
}
}  // namespace

const char* kSetID = "9B0E4D21-77A8-4F4E-8E52-105E7A0E0E01";

void seed_preferences(const std::string& overlay) {
    const std::string& rel = config().sc_prefs_dir;
    std::string dir = overlay + rel;
    for (size_t i = rel.find('/', 1); ; i = rel.find('/', i + 1)) {   // mkdir -p
        mkdir((overlay + rel.substr(0, i)).c_str(), 0755);
        if (i == std::string::npos) break;
    }
    std::string path = dir + "/preferences.plist";
    Value prefs;
    if (!load_dict(path, &prefs)) return;
    // Ours already (kServiceID; guest Settings edits keep the ID): leave it alone. Anything else is replaced: when
    // configd starts without our service it writes its own default, en0 on DHCP, and with no DHCP server here
    // IPConfiguration never finishes (Wi-Fi spins, no network) and the file stuck that way for good. System/Model
    // and other keys stay.
    Value* have_ns = prefs.get("NetworkServices");
    bool replacing = have_ns && have_ns->type == Type::Dict;
    if (replacing && have_ns->get(kServiceID)) {
        if (follow_dns(*have_ns)) plist::save(path, prefs, Format::Xml);
        return;
    }

    const Config& c = config();
    const Value svc = D({
        {"Interface", D({{"DeviceName", "en0"}, {"Hardware", "AirPort"}, {"Type", "Ethernet"}, {"UserDefinedName", "Wi-Fi"}})},
        {"IPv4", D({{"ConfigMethod", "Manual"}, {"Addresses", A({ip(c.addr)})}, {"SubnetMasks", A({ip(c.mask)})},
                    {"Router", ip(c.router)}})},
        {"DNS", D({{"ServerAddresses", A(c.dns)}})},
        {"PurplishDNS", A(c.dns)},   // what we seeded (follow_dns)
        {"Proxies", D({{"FTPPassive", true}})},
        {"UserDefinedName", "Wi-Fi"}});
    prefs.set("NetworkServices", D({{kServiceID, svc}}));

    Value ap = D();
    if (c.airport_join_mode) ap.set("JoinMode", "Automatic");
    const Value network = D({
        {"Global", D({{"IPv4", D({{"ServiceOrder", A({kServiceID})}})}})},
        {"Service", D({{kServiceID, D({{"__LINK__", std::string("/NetworkServices/") + kServiceID}})}})},
        {"Interface", D({{"en0", D({{"AirPort", ap}})}})}});
    prefs.set("Sets", D({{kSetID, D({{"Network", network}, {"UserDefinedName", "Automatic"}})}}));
    prefs.set("CurrentSet", std::string("/Sets/") + kSetID);

    plist::save(path, prefs, Format::Xml);
    fprintf(stderr, "[net] seeded %s%s: Wi-Fi service en0 %s/%s router %s dns %s%s\n", path.c_str(), replacing ? " (replaced a foreign config)" : "",
            ip(c.addr).c_str(), ip(c.mask).c_str(), ip(c.router).c_str(), c.dns.empty() ? "-" : c.dns[0].c_str(), c.dns.size() > 1 ? " ..." : "");
}

// iOS 3 WiFiManager ignores the driver's current association and autojoins only networks in its
// "List of known networks" (scan, then Apple80211AssociateAsync); iOS 4 adopts the association.
void seed_known_network(const std::string& overlay) {
    std::string path = overlay + config().sc_prefs_dir + "/com.apple.wifi.plist";
    Value w;
    if (!load_dict(path, &w)) return;
    Value* list = w.get("List of known networks");
    bool have = list != nullptr;
    if (have && !config().known_network) {   // iOS 7+: wifid writes an empty list; an empty one counts as absent
        if (list->type == Type::Array && list->a.empty()) have = false;
    }
    const std::string& ssid = config().ssid;
    if (have) {
        // Existing setup: the seeded network was called "ios-user" before. iOS 3 autojoins only a known network it sees in
        // the scan, so rename our own old entry to the current SSID (user-added networks are left alone).
        bool changed = false;
        if (list->type == Type::Array) {
            for (Value& e : list->a) {
                const Value* cur = e.get("SSID_STR");
                if (!cur || cur->type != Type::String || cur->s != "ios-user" || ssid == "ios-user") continue;
                e.set("SSID_STR", ssid);
                e.set("SSID", bytes(ssid));
                changed = true;
            }
        }
        if (changed) {
            plist::save(path, w, Format::Xml);
            fprintf(stderr, "[net] renamed seeded known network ios-user -> \"%s\" in %s\n", ssid.c_str(), path.c_str());
        }
        return;
    }
    Value nets = Value::array();
    nets.a.push_back(D({{"SSID_STR", ssid}, {"SSID", bytes(ssid)}, {"BSSID", "0:26:8:5a:10:fe"}, {"AP_MODE", 2}, {"CHANNEL", 6},
                        {"CAPABILITIES", 1}, {"BEACON_INT", 100}, {"RSSI", -30}, {"NOISE", -92}, {"lastJoined", now()}}));
    w.set("List of known networks", nets);
    plist::save(path, w, Format::Xml);
    fprintf(stderr, "[net] seeded %s: known network \"%s\"\n", path.c_str(), ssid.c_str());
}

// Setup Assistant's "Select Your Country or Region" lists a guessed country first (on a real phone the SIM or the
// sale region). Without one the list is all countries alphabetical. Seed purplebuddy's GuessedCountry from the host
// region (PURPLISH_REGION=<ISO code> overrides) until Setup is done; Setup reads it at launch and ignores it once stale.
void seed_region(const std::string& overlay) {
    std::string cc;
    if (const char* e = getenv("PURPLISH_REGION")) cc = e;
#ifndef __APPLE__
    else cc = plat::country_code();
#else
    else if (CFLocaleRef loc = CFLocaleCopyCurrent()) {
        if (CFStringRef c = (CFStringRef)CFLocaleGetValue(loc, kCFLocaleCountryCode)) {
            char b[16];
            if (CFStringGetCString(c, b, sizeof b, kCFStringEncodingUTF8)) cc = b;
        }
        CFRelease(loc);
    }
#endif
    if (cc.size() != 2) return;
    for (auto& ch : cc) ch = (char)toupper((unsigned char)ch);
    std::string dir = overlay + "/private/var/mobile/Library/Preferences";
    std::string path = dir + "/com.apple.purplebuddy.plist";
    Value pb;
    if (!load_dict(path, &pb)) return;
    const Value* done = pb.get("SetupDone");
    if (done && done->type == Type::Bool && done->b) return;
    pb.set("GuessedCountry", D({{"countries", A({cc})}, {"at", now()}}));
    mkdir((overlay + "/private/var/mobile/Library").c_str(), 0755);
    mkdir(dir.c_str(), 0755);
    plist::save(path, pb, Format::Xml, 0600);
    fprintf(stderr, "[net] seeded %s: GuessedCountry %s\n", path.c_str(), cc.c_str());
}

}  // namespace net
