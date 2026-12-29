// Fake 802.11 driver (see wifi.h). The interface is powered on and associated with one open network
// (config().ssid, channel 6, -45 dBm) from boot, as after a configd restart on a device: WiFiManager
// adopts the current association instead of scanning.
//
// apple80211req (ILP32): {char ifname[16]; int type; int val; uint32 len; void* data} = 32 bytes.
// LP64 (64-bit wifid, iPhone 5s): data is a u64 at 32 (40 bytes); apple80211_scan_result's ie_data
// pointer moves from 0x8c to 0x90 (u64).
// GET results go to `data` (up to len, len updated) and/or `val`. Struct layouts are the
// version-prefixed apple80211_*_data records of IO80211Family (all fields 32-bit).
#include <chrono>
#include "profile/profile.h"
#include "net/wifi.h"
#include "kern/abi64.h"

#include <atomic>
#include <cerrno>
#include <cstdio>
#include <cstring>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

#include "kern/iokit/user_client.h"
#include "kern/kernel.h"
#include "net/net.h"

namespace net::wifi {

namespace {

const uint8_t kBssid[6] = {0x00, 0x26, 0x08, 0x5a, 0x10, 0xfe};

// User client type 'WiFi' (wifiFirmwareLoader, AppleBCMWLANV2 FirmwareLoader/WiFiUserClient.c): 0 open, 1 close,
// 2 PrepareMapping (in: 8-byte struct; out: 36-byte mapping: u64 firmware buffer, u64 its length, u32 flags,
// u64 NVRAM buffer, u64 its length, buffers mapped into the caller), 3 CompleteMapping (in: that struct back; the
// driver would now push the firmware to the chip). There is no chip: the buffers are accepted and dropped, and the
// loader exits 0 instead of failing and being respawned by launchd every 10 s.
struct WlanClient : kern::iokit::UserClient {
    uint32_t fw = 0, nv = 0;
    static constexpr uint32_t kFwLen = 4u << 20, kNvLen = 64u << 10;
    int externalMethod(uint32_t sel, const uint64_t*, uint32_t nin, const void*, size_t sin, uint64_t*, uint32_t* nout, void* so,
                       size_t* sout) override {
        if (config().trace) fprintf(stderr, "[wifi] AppleBCMWLANCore externalMethod(selector %u, %u scalars, %zu struct bytes) -> ok\n", sel, nin, sin);
        if (nout) *nout = 0;
        if (sel == 2 && so && sout && *sout >= 36 && host && host->map_anywhere) {
            if (!fw) fw = host->map_anywhere(kFwLen);
            if (!nv) nv = host->map_anywhere(kNvLen);
            if (!fw || !nv) { *sout = 0; return (int)0xe00002bd; }   // kIOReturnNoMemory
            // A 64-bit loader (iOS 7 arm64) asks for a 40-byte, naturally aligned struct: NVRAM buffer at 24, its length at 32.
            // Writing it at 20/28 handed it a garbage destination (0x0001000000000000) and it died in memcpy, which left wifid
            // waiting ~30 s for the firmware before it showed the Wi-Fi icon.
            const bool wide = *sout >= 40;
            const size_t nvo = wide ? 24 : 20, total = wide ? 40 : 36;
            uint8_t m[40] = {};
            const uint64_t f = host->is64 ? kern::abi64::va_or_null(fw) : fw, fl = kFwLen, n = host->is64 ? kern::abi64::va_or_null(nv) : nv, nl = kNvLen;   // 64-bit task: window address (offset + 4 GB)
            memcpy(m + 0, &f, 8); memcpy(m + 8, &fl, 8); memcpy(m + nvo, &n, 8); memcpy(m + nvo + 8, &nl, 8);
            memcpy(so, m, total);
            *sout = total;
            return kern::iokit::kIOReturnSuccess;
        }
        if (sout) *sout = 0;
        return kern::iokit::kIOReturnSuccess;
    }
};

const char* type_name(int t) {
    static const char* n[] = {"?", "SSID", "AUTH_TYPE", "CIPHER_KEY", "CHANNEL", "POWERSAVE", "PROTMODE", "TXPOWER", "RATE", "BSSID",
                              "SCAN_REQ", "SCAN_RESULT", "CARD_CAPABILITIES", "STATE", "PHY_MODE", "OP_MODE", "RSSI", "NOISE",
                              "INT_MIT", "POWER", "ASSOCIATE", "ASSOCIATE_RESULT", "DISASSOCIATE", "STATUS_DEV_NAME", "IBSS_MODE",
                              "HOST_AP_MODE", "AP_MODE", "SUPPORTED_CHANNELS", "LOCALE", "DEAUTH", "COUNTERMEASURES",
                              "FRAG_THRESHOLD", "RATE_SET", "SHORT_SLOT", "MULTICAST_RATE", "SHORT_RETRY_LIMIT",
                              "LONG_RETRY_LIMIT", "TX_ANTENNA", "RX_ANTENNA", "ANTENNA_DIVERSITY", "ROM", "DTIM_INT",
                              "STATION_LIST", "DRIVER_VERSION", "HARDWARE_VERSION", "RAND", "RSN_IE", "BACKGROUND_SCAN",
                              "AP_IE_LIST", "STATS", "ASSOCIATION_STATUS", "COUNTRY_CODE"};
    return t >= 0 && t < (int)(sizeof n / sizeof *n) ? n[t] : "?";
}

uint32_t be32(const uint8_t* p) { return (uint32_t)p[0] << 24 | p[1] << 16 | p[2] << 8 | p[3]; }

// A code signature blob of a Mach-O file (big endian, header included) by slot type and magic, or empty:
// entitlements (5, 0xfade7171), CodeDirectory (0, 0xfade0c02).
std::vector<uint8_t> sig_blob_of(const std::string& host_path, uint32_t want_type, uint32_t want_magic);
std::vector<uint8_t> entitlements_of(const std::string& host_path) { return sig_blob_of(host_path, 5, 0xfade7171); }
std::vector<uint8_t> sig_blob_of(const std::string& host_path, uint32_t want_type, uint32_t want_magic) {
    std::vector<uint8_t> none;
    FILE* f = fopen(host_path.c_str(), "rb");
    if (!f) return none;
    auto rd = [&](long off, void* dst, size_t n) { return fseek(f, off, SEEK_SET) == 0 && fread(dst, 1, n, f) == n; };
    uint8_t h[32];
    long base = 0;
    if (!rd(0, h, 8)) { fclose(f); return none; }
    // A 64-bit device runs the arm64 slice when there is one (Kernel::load_image), so its entitlements apply.
    const bool want64 = profile::dev().arm64 && !getenv("PURPLISH_FORCE32");   // per call: the app may boot several devices
    if (be32(h) == 0xcafebabe) {   // fat: the armv7 slice (else the first ARM one); arm64 on a 64-bit device
        uint32_t n = be32(h + 4);
        long pick = -1, pick64 = -1;
        for (uint32_t i = 0; i < n && i < 16; i++) {
            uint8_t fa[20];
            if (!rd(8 + 20 * i, fa, 20)) break;
            if (be32(fa) == 12 && (pick < 0 || be32(fa + 4) == 9)) pick = be32(fa + 8);
            if (be32(fa) == 0x0100000c && pick64 < 0) pick64 = be32(fa + 8);
        }
        if (want64 && pick64 >= 0) pick = pick64;
        if (pick < 0) { fclose(f); return none; }
        base = pick;
    }
    uint32_t mh[7];
    if (!rd(base, mh, 28) || (mh[0] != 0xfeedface && mh[0] != 0xfeedfacf)) { fclose(f); return none; }
    long hsz = mh[0] == 0xfeedfacf ? 32 : 28;   // mach_header_64 has a reserved word
    long off = base + hsz;
    for (uint32_t i = 0; i < mh[4]; i++) {
        uint32_t lc[4];
        if (!rd(off, lc, 16)) break;
        if (lc[0] == 0x1d /* LC_CODE_SIGNATURE */) {
            std::vector<uint8_t> sig(lc[3]);
            if (lc[3] < 12 || lc[3] > (1u << 24) || !rd(base + lc[2], sig.data(), sig.size()) || be32(sig.data()) != 0xfade0cc0) break;
            uint32_t count = be32(sig.data() + 8);
            for (uint32_t j = 0; j < count && 12 + 8 * j + 8 <= sig.size(); j++) {
                uint32_t type = be32(sig.data() + 12 + 8 * j), bo = be32(sig.data() + 16 + 8 * j);
                if (type != want_type || bo + 8 > sig.size() || be32(sig.data() + bo) != want_magic) continue;
                uint32_t bl = be32(sig.data() + bo + 4);
                if (bo + bl > sig.size()) break;
                fclose(f);
                return std::vector<uint8_t>(sig.begin() + bo, sig.begin() + bo + bl);
            }
            break;
        }
        off += lc[1];
    }
    fclose(f);
    return none;
}

kern::Kernel* g_k = nullptr;
std::atomic<int> g_scan_next{0};
// iOS 3 (config().known_network): the card starts unassociated; WiFiManager's autojoin scans,
// finds the known network and associates (SET ASSOCIATE), which links at once.
std::atomic<bool> g_assoc{false};
// Signal every version reports: strongest the scale allows. Bars derive from it (iOS 6: ceil(3 * (rssi-min)/(max-min)),
// clamped), so it sits at the RSSI bounds' max (-30 dBm) and all versions draw full bars.
constexpr int32_t kRssiMax = -30;
std::atomic<bool> g_user_join{false};   // a SET ASSOCIATE has been seen (iOS 4/6/9 join flow)
std::atomic<int64_t> g_link_t0{0}, g_link_last{0};   // link-up repeats (ioctl80211), ms: first poll, last post
bool associated() { return !config().known_network || g_assoc.load(); }

// The entitlements dictionary as IOKit XML (<dict>...</dict>, what IOCFUnserialize reads), or "".
std::string entitlements_xml(const std::string& exe) {
    if (!g_k || exe.empty()) return "";
    std::vector<uint8_t> blob = entitlements_of(g_k->vfs.resolve(exe, "/"));
    if (blob.size() <= 8) return "";
    std::string x((const char*)blob.data() + 8, blob.size() - 8);
    size_t a = x.find("<dict>"), b = x.rfind("</dict>");
    if (a == std::string::npos || b == std::string::npos || b < a) return "";
    return x.substr(a, b + 7 - a);
}

// AppleMobileFileIntegrity: Security's SecTaskLoadEntitlements opens it and calls selector 1 with
// the client's audit token (32 bytes, pid at word 5); the reply is the entitlements as IOKit XML.
// WiFiManager (com.apple.wifi.manager-access) and others check clients this way.
struct AmfiClient : kern::iokit::UserClient {
    int externalMethod(uint32_t sel, const uint64_t*, uint32_t, const void* in, size_t insz, uint64_t*, uint32_t* nout, void* out,
                       size_t* outsz) override {
        if (nout) *nout = 0;
        if (sel != 1 || insz < 32 || !out || !outsz) {
            if (outsz) *outsz = 0;
            return kern::iokit::kIOReturnSuccess;
        }
        uint32_t pid;
        memcpy(&pid, (const uint8_t*)in + 20, 4);
        std::string exe;
        if (g_k)
            if (kern::Task* t = g_k->find_task((int)pid)) exe = t->exe;   // externalMethod runs with Ipc::mu held
        std::string x = entitlements_xml(exe);
        if (config().trace) fprintf(stderr, "[wifi] AMFI entitlements(pid %u %s) -> %zu bytes\n", pid, exe.c_str(), x.size());
        if (x.empty() || x.size() + 1 > *outsz) { *outsz = 0; return kern::iokit::kIOReturnSuccess; }
        memcpy(out, x.c_str(), x.size() + 1);
        *outsz = x.size() + 1;
        return kern::iokit::kIOReturnSuccess;
    }
};

}  // namespace

void attach(kern::Kernel& k) { g_k = &k; }

kern::Ret csops_entitlements(kern::Kernel& k, const uint32_t* a) {
    int pid = (int)a[0];
    std::string exe;
    if (pid == 0 || pid == k.task().pid) exe = k.task().exe;
    else {
        std::lock_guard<std::mutex> g(k.ipc.mu);
        if (kern::Task* t = k.find_task(pid)) exe = t->exe;
        else return kern::Ret::fail(ESRCH);
    }
    std::vector<uint8_t> blob = entitlements_of(k.vfs.resolve(exe, "/"));
    uint8_t fake[8] = {0xfa, 0xde, 0x71, 0x71, 0, 0, 0, 8};
    if (blob.empty()) blob.assign(fake, fake + 8);
    uint32_t usize = a[3];
    if (config().trace) fprintf(stderr, "[wifi] csops(%d %s, ENTITLEMENTS_BLOB, %u) -> %zu bytes\n", pid, exe.c_str(), usize, blob.size());
    if (usize < 8) return kern::Ret::fail(ERANGE);
    if (blob.size() > usize) { k.mem().write(a[2], blob.data(), 8); return kern::Ret::fail(ERANGE); }
    k.mem().write(a[2], blob.data(), blob.size());
    return kern::Ret::ok(0);
}

// CS_OPS_IDENTITY (xnu-2422+ csops_internal): an 8-byte fake blob header (length big endian, header included), then
// the CodeDirectory identifier with its NUL. ERANGE (header written) when the buffer is short. containermanagerd
// takes a caller's container identity from it (iOS 9 lsd: "Failed to copy signing ID", no system container).
kern::Ret csops_identity(kern::Kernel& k, const uint32_t* a) {
    int pid = (int)a[0];
    std::string exe;
    uint32_t csflags;
    if (pid == 0 || pid == k.task().pid) exe = k.task().exe, csflags = k.task().csflags;
    else {
        std::lock_guard<std::mutex> g(k.ipc.mu);
        kern::Task* t = k.find_task(pid);
        if (!t) return kern::Ret::fail(ESRCH);
        exe = t->exe, csflags = t->csflags;
    }
    if (!(csflags & (1 | 0x10000000))) return kern::Ret::fail(EINVAL);   // CS_VALID | CS_DEBUGGED
    std::vector<uint8_t> cd = sig_blob_of(k.vfs.resolve(exe, "/"), 0, 0xfade0c02);
    std::string id;
    if (cd.size() >= 24) {
        uint32_t io = be32(cd.data() + 20);   // identOffset
        if (io < cd.size()) id.assign((const char*)cd.data() + io, strnlen((const char*)cd.data() + io, cd.size() - io));
    }
    if (config().trace) fprintf(stderr, "[wifi] csops(%d %s, IDENTITY) -> \"%s\"\n", pid, exe.c_str(), id.c_str());
    if (id.empty()) return kern::Ret::fail(ENOENT);
    uint32_t usize = a[3], len = (uint32_t)id.size() + 1 + 8;
    if (usize < 8) return kern::Ret::fail(ERANGE);
    uint8_t hdr[8] = {0, 0, 0, 0, uint8_t(len >> 24), uint8_t(len >> 16), uint8_t(len >> 8), uint8_t(len)};
    if (!k.mem().write(a[2], hdr, 8)) return kern::Ret::fail(EFAULT);
    if (usize < len) return kern::Ret::fail(ERANGE);
    return k.mem().write(a[2] + 8, id.c_str(), id.size() + 1) ? kern::Ret::ok(0) : kern::Ret::fail(EFAULT);
}

void register_iokit() {
    kern::iokit::register_user_client("AppleBCMWLANCore", [](const std::string&, uint32_t) { return std::make_unique<WlanClient>(); });
}

// Not networking: SecTask entitlement checks need it with --net off too (without it backboardd
// refuses SpringBoard's check-in and kills it).
void register_amfi() {
    kern::iokit::register_service("AppleMobileFileIntegrity", {"AppleMobileFileIntegrity"}, "<dict></dict>");
    kern::iokit::register_user_client("AppleMobileFileIntegrity", [](const std::string&, uint32_t) { return std::make_unique<AmfiClient>(); });
}

void link_listener_added() {
    if (config().known_network) return;   // iOS 3 posts its own events
    uint8_t ev[48] = {'e', 'n', '0'};
    int32_t down = 0, rssi = kRssiMax;
    memcpy(ev + 16, &down, 4);
    memcpy(ev + 20, &rssi, 4);
    // iOS 7 wifid showed no Wi-Fi icon for ~30 s, until its first scan: replay the whole association a driver posts
    // (SSID, BSSID, ASSOC_DONE status 0, then link up) so wifid starts out associated with a signal.
    if (profile::ios7plus()) {   // iOS 4-6 keep their existing behaviour: link up only
        post_kev(1, 6, 1, 2, ev, 16);          // SSID_CHANGED
        post_kev(1, 6, 1, 3, ev, 16);          // BSSID_CHANGED
        uint8_t ad[48] = {'e', 'n', '0'};
        post_kev(1, 6, 1, 9, ad, sizeof ad);   // ASSOC_DONE: status 0 at 16
    }
    post_kev(1, 6, 1, 4, ev, sizeof ev);   // LINK_CHANGED: up, rssi at 20
}

kern::Ret ioctl80211(kern::Kernel& k, const char* ifname, bool get, uint32_t a) {
    int32_t type = (int32_t)k.mem().r32(a + 16), val = (int32_t)k.mem().r32(a + 20);
    const bool lp64 = k.mem().is64;
    uint32_t len = k.mem().r32(a + 24);
    uint32_t data = lp64 ? (uint32_t)kern::abi64::win(k.mem().r64(a + 32)) : k.mem().r32(a + 28);
    if (strncmp(ifname, "en0", 16) != 0) return kern::Ret::fail(ENXIO);
    const std::string& ssid = config().ssid;
    if (!get) {   // SET: power, scan, associate, ... all accepted
        if (config().trace) fprintf(stderr, "[wifi] %d SET %s (%d) val %d len %u\n", k.task().pid, type_name(type), type, val, len);
        if (type == 10) {   // SCAN_REQ: results are ready at once; APPLE80211_M_SCAN_DONE (10) on KEV_IEEE80211_CLASS (6) / subclass 1
            g_scan_next = 0;
            uint8_t ev[16] = {'e', 'n', '0'};   // interface name
            post_kev(1, 6, 1, 10, ev, sizeof ev);
            if (config().known_network) post_wifi_status(10, nullptr, 0);
        }
        if (type == 20 && config().known_network) {   // ASSOCIATE: done at once (ASSOCIATE_RESULT reads success)
            g_assoc = true;
            post_wifi_status(9, nullptr, 0);    // ASSOC_DONE
            post_wifi_status(2, nullptr, 0);    // SSID_CHANGED
            post_wifi_status(3, nullptr, 0);    // BSSID_CHANGED
            post_wifi_status(4, nullptr, 0);    // LINK_CHANGED
        }
        if (type == 22 && config().known_network && g_assoc.exchange(false)) {   // DISASSOCIATE
            post_wifi_status(4, nullptr, 0);
        }
        // iOS 4/6 (wifid adopts the boot association): a user join ("Other...", Setup, a rejoin after a
        // drop) is DISASSOCIATE then ASSOCIATE, and wifid waits for the driver's kernel events. Without
        // them the join sat at "Joining..." forever. The card never really leaves the network, so post
        // what a real driver posts: link down on DISASSOCIATE; on ASSOCIATE, SSID/BSSID changed,
        // ASSOC_DONE (status 0) and link up at -45 dBm.
        if (!config().known_network && (type == 22 || type == 20)) {
            uint8_t ev[48] = {'e', 'n', '0'};
            int32_t rssi = kRssiMax;
            if (type == 22 && profile::ios7plus() && !g_user_join.load()) {
                // iOS 7+ wifid resets the radio once at start-up (DISASSOCIATE, no join after it: the boot association is
                // adopted). A real card keeps its association through that; posting link down here left wifid's link
                // state (and so the status bar Wi-Fi bars) at the 1-bar floor until a later poll.
            } else if (type == 22) {
                uint32_t down = 1;
                memcpy(ev + 16, &down, 4);
                post_kev(1, 6, 1, 4, ev, sizeof ev);    // LINK_CHANGED: down
                // Not always a join: iOS 6 wifid also resets the radio when Setup ends, twice, then adopts the network it
                // polls. No link-up followed once the 2 minutes below were over, and the bars stayed at 1: start them again.
                g_link_last = 0;
                g_link_t0 = 0;
            } else {
                g_user_join = true;
                post_kev(1, 6, 1, 2, ev, 16);           // SSID_CHANGED
                post_kev(1, 6, 1, 3, ev, 16);           // BSSID_CHANGED
                post_kev(1, 6, 1, 9, ev, sizeof ev);    // ASSOC_DONE: status 0 (success) at 16
                memcpy(ev + 20, &rssi, 4);
                post_kev(1, 6, 1, 4, ev, sizeof ev);    // LINK_CHANGED: up, rssi at 20
            }
        }
        return kern::Ret::ok(0);
    }
    if (!associated() && (type == 201 || type == 103 || type == 1 || type == 9 || type == 50)) {   // not associated: no current network
        if (config().trace) fprintf(stderr, "[wifi] %d GET %s (%d) len %u -> ENXIO (not associated)\n", k.task().pid, type_name(type), type, len);
        return kern::Ret::fail(ENXIO);
    }
    // 201 (iOS 4) / 103 (iOS 6 wifid, polled with a 140-byte buffer): the associated network as one
    // apple80211_scan_result (Apple80211CopyCurrentNetwork).
    if (type == 201 || type == 103) g_scan_next = 0;
    // iOS 6 wifid takes the link's RSSI only from APPLE80211_M_LINK_CHANGED (4): payload ifname[16],
    // is_linkdown (u32) at 16, rssi (i32) at 20 (__WiFiDeviceProcessLinkEvent: "Initializing lqm rssi
    // value"); it computes SCALED_RSSI from it and SpringBoard draws ceil(3 * scaled) Wi-Fi bars.
    // en0 is associated from boot here, so no link event ever came and the bars sat at the 1-bar
    // floor. Post one link-up at the first current-network poll, as the driver does on association.
    // The one-shot post is lost when wifid is not yet taking events (iOS 7/9 showed no Wi-Fi icon until some later poll
    // ended up doing it), so repeat it, at most every 3 s, for the first 2 minutes after the first poll, or the first
    // after a link-down. A link-up event repeated while up is what a roaming driver posts anyway. Types: current
    // network (103/201), scan list (11), RSSI (16).
    if (!config().known_network && (type == 103 || type == 201 || type == 11 || type == 16)) {
        using clk = std::chrono::steady_clock;
        const int64_t now = std::chrono::duration_cast<std::chrono::milliseconds>(clk::now().time_since_epoch()).count();
        int64_t z = 0;
        g_link_t0.compare_exchange_strong(z, now);
        if (now - g_link_t0.load() < 120000 && now - g_link_last.load() >= 3000) {
            g_link_last = now;
            uint8_t ev[48] = {'e', 'n', '0'};
            int32_t down = 0, rssi = kRssiMax;
            memcpy(ev + 16, &down, 4);
            memcpy(ev + 20, &rssi, 4);
            post_kev(1, 6, 1, 4, ev, sizeof ev);
        }
    }
    if (type == 11 || type == 201 || type == 103) {   // SCAN_RESULT: one apple80211_scan_result (140 bytes; ie_len/ie_data at 134/136 left 0) per call,
                        // then EIO ends the list (Apple80211 treats any other errno as a failed scan)
        if (type == 11 && g_scan_next++ > 0) {
            if (config().trace) fprintf(stderr, "[wifi] %d GET SCAN_RESULT len %u -> end\n", k.task().pid, len);
            return kern::Ret::fail(EIO);
        }
        uint8_t r[140] = {};
        auto put32 = [&](int o, uint32_t v) { memcpy(r + o, &v, 4); };
        auto put16 = [&](int o, int16_t v) { memcpy(r + o, &v, 2); };
        put32(0, 1);
        put32(4, 1); put32(8, 6); put32(12, 0x2 | 0x8);    // channel 6, 20 MHz, 2.4 GHz
        // iOS 4 layout (from Apple80211's parser): noise 16, rssi 18, beacon 20, cap 22, bssid 24,
        // rate count 30, rates[15] 32, ssid_len 92, ssid 93.
        put16(16, -92); put16(18, (int16_t)kRssiMax);                     // noise, rssi (dBm)
        // iPhone OS 2.x reports RSSI on a positive scale, not dBm: Apple80211 `_addScanResultToList` drops a result
        // below the caller's minimum (Preferences passes 0, so -45 gave -3), and AirPortSettings
        // `_scanCompletedWithResults:` lists only RSSI >= SignalStrengthThreshold (default 10); its bars are
        // <=10 one, <=35 two, else three.
        if (config().apple80211_v2) put16(18, 60);
        put16(20, 100); put16(22, 0x1);                     // beacon interval, cap ESS (open)
        memcpy(r + 24, kBssid, 6);
        r[30] = 8;
        const uint32_t rates[8] = {1, 2, 5, 11, 6, 12, 24, 54};
        memcpy(r + 32, rates, sizeof rates);
        const uint8_t ssid_n = (uint8_t)std::min<size_t>(ssid.size(), 32);
        r[92] = ssid_n;
        memcpy(r + 93, ssid.data(), ssid_n);
        // iOS 7+ (iOS 9: 144-byte record): the rate table has one more entry, so ssid_len is at 96 and the SSID at 97
        // (the 4-byte shift showed the Wi-Fi list "user" for "ios-user").
        if (profile::ios7plus()) {   // scan list and current network (types 11/201/103); iOS 7 asks for 152 bytes (iOS 6: 140), the shifted layout
            // The same 4-byte shift sits before the rate table: the record gained an snr field (iOS 9 log: the old
            // placement read noise = our rssi, snr = beacon, rssi = cap, and a garbage cap, so the network counted as
            // ad hoc and Setup's list dropped it). iOS 7+: noise 18, snr 20, rssi 22, beacon 24, cap 26, bssid 28,
            // rate count 34, rates 36.
            const int16_t noise = -92, rssi = (int16_t)(config().apple80211_v2 ? 60 : kRssiMax);
            memset(r + 16, 0, 92 - 16);
            put16(18, noise); put16(20, (int16_t)(rssi - noise)); put16(22, rssi);
            put16(24, 100); put16(26, 0x1);
            memcpy(r + 28, kBssid, 6);
            r[34] = 8;
            memcpy(r + 36, rates, sizeof rates);
            memset(r + 92, 0, 5 + 32);
            r[96] = ssid_n;
            memcpy(r + 97, ssid.data(), ssid_n);
        }
        // iOS 3 layout: same fields to 0x80 (age), then ie_len (u16) at 0x88 and the caller's IE
        // buffer pointer at 0x8c (capacity in ie_len). iPhone OS 1.x: the same 4 bytes earlier (ie_len
        // 0x84, pointer 0x88, 140-byte record); its Apple80211Parse80211dIE fails on a NULL buffer.
        const uint32_t ie_off = config().scan_ie_v1 ? 0x84 : 0x88;
        const uint32_t ptr_off = lp64 ? (ie_off + 8) & ~7u : ie_off + 4;
        if (data && len >= ptr_off + (lp64 ? 8 : 4) && config().known_network) {
            // Fill the IEs (SSID, rates, DS channel): the parser drops a result whose IE parsers fail
            // on an empty buffer.
            uint16_t cap = (uint16_t)k.mem().r32(data + ie_off);
            uint32_t ie_ptr = lp64 ? (uint32_t)kern::abi64::win(k.mem().r64(data + ptr_off)) : k.mem().r32(data + ie_off + 4);
            std::vector<uint8_t> ie = {0, ssid_n};
            ie.insert(ie.end(), ssid.begin(), ssid.begin() + ssid_n);
            for (uint8_t b : {1, 8, 0x82, 0x84, 0x8b, 0x96, 0x0c, 0x18, 0x30, 0x6c, 3, 1, 6}) ie.push_back(b);
            k.mem().write(data, r, ie_off);
            if (ie_ptr && cap >= ie.size()) {
                k.mem().write(ie_ptr, ie.data(), ie.size());
                { uint16_t n = (uint16_t)ie.size(); k.mem().write(data + ie_off, &n, 2); }
            } else { uint16_t z = 0; k.mem().write(data + ie_off, &z, 2); }
        } else if (data && len) {
            std::vector<uint8_t> buf(len, 0);
            memcpy(buf.data(), r, std::min<size_t>(len, sizeof r));
            k.mem().write(data, buf.data(), len);
        }
        if (config().trace) fprintf(stderr, "[wifi] %d GET %s len %u -> \"%s\"\n", k.task().pid, type == 11 ? "SCAN_RESULT" : "CURRENT_NETWORK", len, ssid.c_str());
        return kern::Ret::ok(0);
    }
    std::vector<uint32_t> w;       // a version-prefixed record, as 32-bit words
    bool raw = false;
    std::vector<uint8_t> bytes;    // raw data (SSID, BSSID)
    int32_t oval = 0;
    bool err = false;
    switch (type) {
    case 1: raw = true; bytes.assign(ssid.begin(), ssid.end()); break;                          // SSID
    case 2: w = {1, 1 /* OPEN */, 0 /* NONE */}; break;                                       // AUTH_TYPE
    case 4: w = {1, 1, 6, 0x2 | 0x8 /* 20 MHz, 2.4 GHz */}; break;                              // CHANNEL
    case 5: w = {1, 0}; break;                                                                // POWERSAVE
    case 7: w = {1, 0, 15}; break;                                                            // TXPOWER
    case 8: if (config().apple80211_v2) oval = 54; w = {1, 1, 54, 0, 0, 0}; break;             // RATE
    case 9:                                                                                   // BSSID
        if (len == 6) { raw = true; bytes.assign(kBssid, kBssid + 6); }
        else { w = {1}; bytes.assign(kBssid, kBssid + 6); }
        break;
    case 12: w = {1}; break;                                                                  // CARD_CAPABILITIES
    case 13: oval = associated() ? 4 : 0; w = {1, (uint32_t)oval}; break;                     // STATE: RUN (INIT before associating)
    case 14: w = {1, 0x2 | 0x4 | 0x8 | 0x10, 0x8}; break;                                     // PHY_MODE: a/b/g/n, active g
    case 15: oval = 1; w = {1, 1}; break;                                                     // OP_MODE: STA
    case 16:                                                                                  // RSSI (dBm)
        // 2.x: {version, num_radios, unit, rssi[4], aggregate, ext[4], ext aggregate}, positive scale
        if (config().apple80211_v2) w = {1, 1, 0, 60, 0, 0, 0, 60, 0, 0, 0, 0, 0};
        else if (len >= 52)   // iOS 7+ asks for 52 bytes: the same 13-word record in dBm (the short form below left rssi[0] 0)
            w = {1, 1, 0, (uint32_t)kRssiMax, 0, 0, 0, (uint32_t)kRssiMax, 0, 0, 0, 0, 0};
        else w = {1, 1, (uint32_t)kRssiMax, 0, 0, 0, (uint32_t)kRssiMax, 0};
        break;
    case 17: if (len >= 52) w = {1, 1, 0, (uint32_t)-92, 0, 0, 0, (uint32_t)-92, 0, 0, 0, 0, 0};
             else w = {1, 1, (uint32_t)-92, 0, 0, 0, (uint32_t)-92, 0}; break;                     // NOISE
    case 19: oval = 1; w = {1, 1, 1, 0, 0, 0}; break;                                         // POWER: on
    case 27: {                                                                                // SUPPORTED_CHANNELS
        w = {1, 11};
        for (uint32_t c = 1; c <= 11; c++) { w.push_back(1); w.push_back(c); w.push_back(0x2 | 0x8); }
        break;
    }
    case 28: oval = 1; w = {1, 1}; break;                                                     // LOCALE: FCC
    case 41: w = {1, 1}; break;                                                               // DTIM_INT
    case 43: case 44: {                                                                       // DRIVER / HARDWARE_VERSION
        const char* s = type == 43 ? "ios-user wlan 1.0" : "BCM4329";
        w = {1, (uint32_t)strlen(s)};
        bytes.assign(s, s + strlen(s) + 1);
        break;
    }
    case 50: oval = 0; w = {1, 0}; break;                                                     // ASSOCIATION_STATUS: success
    case 51: w = {1}; bytes = {'U', 'S', 0, 0}; break;                                        // COUNTRY_CODE
    case 10: case 20: err = true; break;                                                      // scan / associate requests: not gettable
    case 21: oval = 1; w = {1, (uint32_t)oval}; break;   // ASSOCIATE_RESULT: SUCCESS (1; 0 is UNAVAILABLE, which iOS 6 wifid polls until its join times out)
    case 106:   // RSSI bounds {min, max, threshold}: iOS 6 wifid logs them as "Device RSSI bounds" (RSSI_MIN/MAX);
                // real-driver-like values instead of zeros (the Wi-Fi bars come from the link event, not these)
        w = {1, (uint32_t)-90, (uint32_t)kRssiMax, (uint32_t)-80};
        break;
    case 204:                                                                                 // RSSI bounds {min, max, threshold}: iOS 3
        if (config().known_network) w = {1, (uint32_t)-90, (uint32_t)kRssiMax, (uint32_t)-80};      // scans drop networks below the threshold
        else w = {1};
        break;
    case 23:                                                                                  // STATUS_DEV_NAME (iOS 3 event device)
        if (config().known_network) { raw = true; bytes.assign(kWifiStatusDev, kWifiStatusDev + strlen(kWifiStatusDev) + 1); }
        else w = {1};
        break;
    default: w = {1}; break;
    }
    if (config().trace) fprintf(stderr, "[wifi] %d GET %s (%d) len %u -> %s\n", k.task().pid, type_name(type), type, len, err ? "EOPNOTSUPP" : "ok");
    if (err) return kern::Ret::fail(EOPNOTSUPP);
    std::vector<uint8_t> out;
    if (raw) out = bytes;
    else {
        out.resize(w.size() * 4);
        memcpy(out.data(), w.data(), out.size());
        out.insert(out.end(), bytes.begin(), bytes.end());
    }
    if (data && len) {
        std::vector<uint8_t> buf(len, 0);
        memcpy(buf.data(), out.data(), std::min<size_t>(len, out.size()));
        k.mem().write(data, buf.data(), len);
    }
    if (raw) k.mem().w32(a + 24, (uint32_t)std::min<size_t>(len ? len : out.size(), out.size()));
    k.mem().w32(a + 20, (uint32_t)oval);
    return kern::Ret::ok(0);
}

}  // namespace net::wifi
