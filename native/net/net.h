// Guest networking: a fake Wi-Fi interface (en0) over host socket pass-through.
//
// Guest AF_INET/AF_INET6 sockets are host sockets (kern/bsd_net.cpp), so the host does the real
// routing and there is no packet-level NAT. What the guest sees of the network is synthesized here:
// - the interface list (sysctl NET_RT_IFLIST: lo0 + en0 192.168.2.2/24) and routing table
//   (NET_RT_DUMP: default via 192.168.2.1 on en0);
// - PF_ROUTE sockets (RTM_GET answered from that table, RTM_ADD/DELETE echoed as done) and
//   PF_SYSTEM kernel-event sockets (no events), both backed by host AF_UNIX socketpairs so the
//   existing select/poll/kqueue paths see them as ordinary host fds;
// - SIOCGIF* / SIOCSIF* / kernel-event / Apple80211 ioctls;
// - IOKit entries for the Wi-Fi controller and interface (AppleBCMWLANCore -> en0);
// - a Manual IPv4 + DNS Wi-Fi service in the overlay's SystemConfiguration preferences.
// `--net off` keeps the old view (lo0 only, no en0/Wi-Fi/bpf); PF_ROUTE and PF_SYSTEM sockets stay
// emulated, as XNU always has them.
#pragma once
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

namespace kern {
class Kernel;
struct Ret;
struct HostFile;
}

namespace net {

struct Config {
#ifdef IOS_USER_COOPERATIVE
    bool enabled = false;           // web: no host sockets, so no en0 / Wi-Fi emulation (= native --net off)
#else
    bool enabled = true;
#endif
    uint32_t addr = 0xc0a80202;     // 192.168.2.2 (host order)
    uint32_t mask = 0xffffff00;
    uint32_t router = 0xc0a80201;   // 192.168.2.1
    std::vector<std::string> dns;   // filled from the host's resolv.conf when empty
    std::string ssid = "Purplish WiFi";
    bool known_network = false;     // iOS 3 Wi-Fi: seed it into com.apple.wifi.plist (WiFiManager joins only known networks),
                                    // and drive scan/associate through the status device (kWifiStatusDev)
    // SCPreferences folder in the rootfs. iPhone OS 1.x configd keeps it under root's home
    // (/var/root/Library/Preferences/SystemConfiguration); later versions use /var/preferences.
    std::string sc_prefs_dir = "/private/var/preferences/SystemConfiguration";
    // iPhone OS 1.x Aeropuerto autojoins only after en0's AirPort setup carries JoinMode (configd's own
    // default has "Automatic"); an empty AirPort dict never triggers it.
    bool airport_join_mode = false;
    bool scan_ie_v1 = false;        // iPhone OS 1.x scan record: IE length/pointer at 0x84/0x88 (iOS 3: 0x88/0x8c)
    bool status_bitmask = false;    // iPhone OS 1.x status device: each record is a u16 bitmask, bit n-1 = event n (iOS 3: {u32 type, u32 len, data})
    // iPhone OS 2.x Apple80211 / AirPortSettings: RSSI is a positive signal value, not dBm (Settings lists only
    // RSSI >= SignalStrengthThreshold, default 10), and RATE is read as the ioctl value (len 0; Settings draws
    // the joined network's bars from it: <=10 one, <=35 two, else three).
    bool apple80211_v2 = false;
    bool trace = false;
};
Config& config();
inline bool enabled() { return config().enabled; }

// net/prefs.cpp: Wi-Fi service in <overlay>/private/var/preferences/SystemConfiguration/preferences.plist
// unless ours is already there (any other NetworkServices, e.g. configd's DHCP default, is replaced).
void seed_preferences(const std::string& overlay);
void seed_region(const std::string& overlay);   // Setup's guessed country from the host region
// net/prefs.cpp: config().ssid as a known open network in com.apple.wifi.plist, unless the list exists.
void seed_known_network(const std::string& overlay);

// main.cpp: before Registry::load_device_tree. Seeds the overlay and publishes the IOKit entries.
void setup(const std::string& overlay, const std::string& root, bool trace);
// main.cpp warm reboot: the overlay seeding of setup() again (the host app may have erased the overlay). No-op
// with networking off.
void reseed(const std::string& overlay);
#ifndef __APPLE__
// The host's network changed: read its DNS servers again now. Linux finds out by itself (netlink); Android's front end
// calls this after plat::set_dns_servers.
void network_changed();
#endif

// sysctl CTL_NET.PF_ROUTE.0.af.{NET_RT_DUMP=1, NET_RT_FLAGS=2, NET_RT_IFLIST=3}.arg
std::vector<uint8_t> route_sysctl(int af, int op, int arg);

// socket(): PF_ROUTE and PF_SYSTEM are emulated. Returns true (and sets r) when handled.
bool socket_hook(kern::Kernel& k, int domain, int type, int proto, kern::Ret& r);
// connect() on an emulated PF_SYSTEM control socket (sockaddr_ctl). Returns true when handled.
bool connect_hook(kern::Kernel& k, uint32_t gfd, const void* sockaddr, unsigned len, kern::Ret& r);
// write()/sendto() on an emulated socket: answered synchronously. Returns true when handled.
bool write_hook(kern::Kernel& k, uint32_t gfd, uint32_t buf, uint32_t len, kern::Ret& r);
// open("/dev/bpfN"): emulated bpf on en0 (ARP only). Returns true when handled.
bool open_hook(kern::Kernel& k, const std::string& path, int flags, kern::Ret& r);
// iOS 3 Apple80211 reads driver events from /dev/<STATUS_DEV_NAME>: records {u32 type; u32 len; data}.
inline constexpr const char* kWifiStatusDev = "apple80211_status0";
// Queue an Apple80211 event (APPLE80211_M_*: 4 LINK_CHANGED, 9 ASSOC_DONE, 10 SCAN_DONE) on every open status device.
void post_wifi_status(uint32_t type, const void* data, size_t n);
// Queue a kernel event on every PF_SYSTEM socket whose SIOCSKEVFILT filter matches.
void post_kev(uint32_t vendor, uint32_t cls, uint32_t subcls, uint32_t code, const void* data, size_t n);
// ioctl on any fd: interface / kernel-event / 802.11 requests. Returns true when handled.
bool ioctl_hook(kern::Kernel& k, kern::HostFile& f, uint32_t req, uint32_t arg, kern::Ret& r);

// Address rewrites between the guest's view (192.168.2.2) and the host's.
void rewrite_bind(void* sockaddr, unsigned len);       // guest en0 address -> INADDR_ANY
void rewrite_connect(void* sockaddr, unsigned len);    // guest en0 address -> 127.0.0.1
void rewrite_local(void* sockaddr, unsigned len);      // host local address -> guest en0 address
// DNS servers follow the host (net.cpp): rewrite_connect sends port-53 traffic for the servers the guest was given to
// the host's current ones; rewrite_from maps an answer's source back. dns_follow_init: setup(), after config().dns.
void rewrite_from(void* sockaddr, unsigned len);       // recvfrom/recvmsg source
void dns_follow_init();
// The host app came back to the foreground (iPhone host: it may have been suspended, and the network may have
// changed). Re-reads the host's DNS servers and logs guest sockets the host defuncted while suspended (TN2277).
void network_resume(kern::Kernel& k);

// A datagram the guest received (recvfrom/recvmsg) from `from`: a DNS answer (source port 53) for an
// Apple OTA / asset host becomes NXDOMAIN (PURPLISH_NET_BLOCK_UPDATES, default on), and answers are
// logged with PURPLISH_NET_LOG. An A query for a weather host (weather.h) is answered with the stand-in
// server's address. Edits p in place (up to cap bytes); returns the new length.
size_t dns_reply(int pid, uint8_t* p, size_t n, size_t cap, const void* from, unsigned fromlen);
// Outbound connect (after the host call): logged with PURPLISH_NET_LOG, with the name the address was resolved from.
void log_connect(int pid, const void* sockaddr, unsigned len, int r, int err);

}  // namespace net
