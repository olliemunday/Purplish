// Fake 802.11 driver for en0: Apple80211 ioctls (SIOCGA80211 / SIOCSA80211) and the
// AppleBCMWLANCore user client. The guest sees one associated network (config().ssid).
#pragma once
#include <cstdint>

namespace kern {
class Kernel;
struct Ret;
}

namespace net::wifi {

void register_iokit();
void register_amfi();   // AppleMobileFileIntegrity (entitlements); registered whether networking is on or off
// main.cpp, once the kernel exists (AppleMobileFileIntegrity looks tasks up by audit-token pid).
void attach(kern::Kernel& k);
kern::Ret ioctl80211(kern::Kernel& k, const char* ifname, bool get, uint32_t req_addr);

// csops(pid, CS_OPS_ENTITLEMENTS_BLOB = 7, buf, size): the target's entitlements blob from its
// Mach-O code signature. WiFiManager only serves clients whose entitlements it can read
// (SecTaskCopyValueForEntitlement); without this every MobileWiFi client is refused ("No Wi-Fi").
kern::Ret csops_entitlements(kern::Kernel& k, const uint32_t* a);
kern::Ret csops_identity(kern::Kernel& k, const uint32_t* a);   // CS_OPS_IDENTITY (11)

}  // namespace net::wifi
