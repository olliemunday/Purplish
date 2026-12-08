// Overlay seeding for networking: a Wi-Fi service (en0, Manual IPv4, DNS) in SystemConfiguration's
// preferences.plist, merged into an existing file (written by host CoreFoundation, kept apart from
// the kernel headers, whose Mach names clash with CF's).
#include <CoreFoundation/CoreFoundation.h>
#include <sys/stat.h>

#include <cstdio>
#include <string>
#include <vector>

#include "net/net.h"

namespace net {
namespace {
// --- overlay seeding: SystemConfiguration preferences ---------------------------------------
CFStringRef S(const char* s) { return CFStringCreateWithCString(nullptr, s, kCFStringEncodingUTF8); }
CFMutableDictionaryRef D() { return CFDictionaryCreateMutable(nullptr, 0, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks); }
void put(CFMutableDictionaryRef d, const char* k, CFTypeRef v) { CFStringRef ks = S(k); CFDictionarySetValue(d, ks, v); CFRelease(ks); CFRelease(v); }
CFArrayRef A(const std::vector<std::string>& xs) {
    CFMutableArrayRef a = CFArrayCreateMutable(nullptr, 0, &kCFTypeArrayCallBacks);
    for (auto& x : xs) { CFStringRef s = S(x.c_str()); CFArrayAppendValue(a, s); CFRelease(s); }
    return a;
}
std::string ip(uint32_t a) { char b[32]; snprintf(b, sizeof b, "%u.%u.%u.%u", a >> 24, (a >> 16) & 255, (a >> 8) & 255, a & 255); return b; }
}  // namespace

const char* kServiceID = "6F1C55A4-1D2B-4E3A-9C77-105E7A0E0E00";
const char* kSetID = "9B0E4D21-77A8-4F4E-8E52-105E7A0E0E01";

void seed_preferences(const std::string& overlay) {
    const std::string& rel = config().sc_prefs_dir;
    std::string dir = overlay + rel;
    for (size_t i = rel.find('/', 1); ; i = rel.find('/', i + 1)) {   // mkdir -p
        mkdir((overlay + rel.substr(0, i)).c_str(), 0755);
        if (i == std::string::npos) break;
    }
    std::string path = dir + "/preferences.plist";
    CFMutableDictionaryRef prefs = nullptr;
    if (FILE* f = fopen(path.c_str(), "rb")) {
        std::string data;
        char buf[8192];
        size_t n;
        while ((n = fread(buf, 1, sizeof buf, f)) > 0) data.append(buf, n);
        fclose(f);
        CFDataRef cd = CFDataCreate(nullptr, (const UInt8*)data.data(), (CFIndex)data.size());
        CFPropertyListRef pl = CFPropertyListCreateWithData(nullptr, cd, kCFPropertyListMutableContainersAndLeaves, nullptr, nullptr);
        CFRelease(cd);
        if (pl && CFGetTypeID(pl) == CFDictionaryGetTypeID()) prefs = (CFMutableDictionaryRef)pl;
        else if (pl) CFRelease(pl);
    }
    if (!prefs) prefs = D();
    // Ours already (kServiceID; guest Settings edits keep the ID): leave it alone. Anything else is replaced: when
    // configd starts without our service it writes its own default, en0 on DHCP, and with no DHCP server here
    // IPConfiguration never finishes (Wi-Fi spins, no network) and the file stuck that way for good. System/Model
    // and other keys stay.
    CFStringRef ns_key = S("NetworkServices");
    CFDictionaryRef have_ns = (CFDictionaryRef)CFDictionaryGetValue(prefs, ns_key);
    CFRelease(ns_key);
    bool replacing = have_ns && CFGetTypeID(have_ns) == CFDictionaryGetTypeID();
    if (replacing) {
        CFStringRef id = S(kServiceID);
        bool ours = CFDictionaryContainsKey(have_ns, id);
        CFRelease(id);
        if (ours) { CFRelease(prefs); return; }
    }

    const Config& c = config();
    CFMutableDictionaryRef svc = D();
    {
        CFMutableDictionaryRef ifd = D();
        put(ifd, "DeviceName", S("en0"));
        put(ifd, "Hardware", S("AirPort"));
        put(ifd, "Type", S("Ethernet"));
        put(ifd, "UserDefinedName", S("Wi-Fi"));
        put(svc, "Interface", ifd);
        CFMutableDictionaryRef v4 = D();
        put(v4, "ConfigMethod", S("Manual"));
        put(v4, "Addresses", A({ip(c.addr)}));
        put(v4, "SubnetMasks", A({ip(c.mask)}));
        put(v4, "Router", S(ip(c.router).c_str()));
        put(svc, "IPv4", v4);
        CFMutableDictionaryRef dns = D();
        put(dns, "ServerAddresses", A(c.dns));
        put(svc, "DNS", dns);
        CFMutableDictionaryRef px = D();
        put(px, "FTPPassive", CFRetain(kCFBooleanTrue));
        put(svc, "Proxies", px);
        put(svc, "UserDefinedName", S("Wi-Fi"));
    }
    CFMutableDictionaryRef services = D();
    put(services, kServiceID, svc);
    put(prefs, "NetworkServices", services);

    CFMutableDictionaryRef set = D();
    {
        CFMutableDictionaryRef network = D();
        CFMutableDictionaryRef global = D();
        CFMutableDictionaryRef g4 = D();
        put(g4, "ServiceOrder", A({kServiceID}));
        put(global, "IPv4", g4);
        put(network, "Global", global);
        CFMutableDictionaryRef link = D();
        put(link, "__LINK__", S((std::string("/NetworkServices/") + kServiceID).c_str()));
        CFMutableDictionaryRef service = D();
        put(service, kServiceID, link);
        put(network, "Service", service);
        CFMutableDictionaryRef iface = D();
        CFMutableDictionaryRef en0 = D();
        CFMutableDictionaryRef ap = D();
        if (c.airport_join_mode) put(ap, "JoinMode", S("Automatic"));
        put(en0, "AirPort", ap);
        put(iface, "en0", en0);
        put(network, "Interface", iface);
        put(set, "Network", network);
        put(set, "UserDefinedName", S("Automatic"));
    }
    CFMutableDictionaryRef sets = D();
    put(sets, kSetID, set);
    put(prefs, "Sets", sets);
    put(prefs, "CurrentSet", S((std::string("/Sets/") + kSetID).c_str()));

    CFDataRef out = CFPropertyListCreateData(nullptr, prefs, kCFPropertyListXMLFormat_v1_0, 0, nullptr);
    if (out) {
        if (FILE* f = fopen(path.c_str(), "wb")) { fwrite(CFDataGetBytePtr(out), 1, (size_t)CFDataGetLength(out), f); fclose(f); }
        CFRelease(out);
    }
    CFRelease(prefs);
    fprintf(stderr, "[net] seeded %s%s: Wi-Fi service en0 %s/%s router %s dns %s%s\n", path.c_str(), replacing ? " (replaced a foreign config)" : "",
            ip(c.addr).c_str(), ip(c.mask).c_str(), ip(c.router).c_str(), c.dns.empty() ? "-" : c.dns[0].c_str(), c.dns.size() > 1 ? " ..." : "");
}

// iOS 3 WiFiManager ignores the driver's current association and autojoins only networks in its
// "List of known networks" (scan, then Apple80211AssociateAsync); iOS 4 adopts the association.
void seed_known_network(const std::string& overlay) {
    std::string path = overlay + config().sc_prefs_dir + "/com.apple.wifi.plist";
    CFMutableDictionaryRef w = nullptr;
    if (FILE* f = fopen(path.c_str(), "rb")) {
        std::string data;
        char buf[8192];
        size_t n;
        while ((n = fread(buf, 1, sizeof buf, f)) > 0) data.append(buf, n);
        fclose(f);
        CFDataRef cd = CFDataCreate(nullptr, (const UInt8*)data.data(), (CFIndex)data.size());
        CFPropertyListRef pl = CFPropertyListCreateWithData(nullptr, cd, kCFPropertyListMutableContainersAndLeaves, nullptr, nullptr);
        CFRelease(cd);
        if (pl && CFGetTypeID(pl) == CFDictionaryGetTypeID()) w = (CFMutableDictionaryRef)pl;
        else if (pl) CFRelease(pl);
    }
    if (!w) w = D();
    CFStringRef key = S("List of known networks");
    bool have = CFDictionaryContainsKey(w, key);
    CFRelease(key);
    if (have) { CFRelease(w); return; }
    const std::string& ssid = config().ssid;
    auto num = [](int v) { return CFNumberCreate(nullptr, kCFNumberIntType, &v); };
    CFMutableDictionaryRef net = D();
    put(net, "SSID_STR", S(ssid.c_str()));
    put(net, "SSID", CFDataCreate(nullptr, (const UInt8*)ssid.data(), (CFIndex)ssid.size()));
    put(net, "BSSID", S("0:26:8:5a:10:fe"));
    put(net, "AP_MODE", num(2));
    put(net, "CHANNEL", num(6));
    put(net, "CAPABILITIES", num(1));
    put(net, "BEACON_INT", num(100));
    put(net, "RSSI", num(-45));
    put(net, "NOISE", num(-92));
    put(net, "lastJoined", CFDateCreate(nullptr, CFAbsoluteTimeGetCurrent()));
    CFMutableArrayRef list = CFArrayCreateMutable(nullptr, 0, &kCFTypeArrayCallBacks);
    CFArrayAppendValue(list, net);
    CFRelease(net);
    put(w, "List of known networks", list);
    CFDataRef out = CFPropertyListCreateData(nullptr, w, kCFPropertyListXMLFormat_v1_0, 0, nullptr);
    if (out) {
        if (FILE* f = fopen(path.c_str(), "wb")) { fwrite(CFDataGetBytePtr(out), 1, (size_t)CFDataGetLength(out), f); fclose(f); }
        CFRelease(out);
    }
    CFRelease(w);
    fprintf(stderr, "[net] seeded %s: known network \"%s\"\n", path.c_str(), ssid.c_str());
}

}  // namespace net
