#include "bio/mesa.h"

#include <stdlib.h>   // arc4random_buf

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <functional>
#include <memory>
#include <mutex>
#include <thread>
#include <chrono>
#include <vector>

#include "kern/iokit/registry.h"
#include "kern/iokit/user_client.h"

// The protocol below is read from biometrickitd and BiometricKit of iOS 7.1.2 (11D257, arm64):
//
// Commands: IOConnectCallStructMethod(selector 0) with "CMCM", cmd, sub, 2 pad bytes, payload (biometrickitd
// fn 0x1000085f8). Those we answer:
//   0x03 sub 1  enroll (start)               0x04  match (arm the sensor for one match)
//   0x05        restore template list (payload = what 0x07 returned before)
//   0x06        template list size (out u32)  0x07  template list (out bytes)
//   0x08 sub n  UUID of template n (out 16)   0x0f  template count (out u32)
//   0x13        cancel enroll / match          0x16  remove template (payload = UUID)
//   0x18        max template count (out u32)
// Every other command succeeds with zeroed output (calibration, provisioning, logging, debug images).
//
// Results: IOService::messageClients on AppleBiometricServices, which biometrickitd's IOGeneralInterest
// callback (0x10000e394) dispatches by type:
//   0xe3ff8001  status, argument = code (BiometricKit status table at 0xfb34): 0x3f finger on, 0x40 finger off,
//               0x41 enrollment complete, 0x42 cancelled, 0x43 failed, 100 + n enroll progress n/255
//   0xe3ff8002  match result {int32 matched; uint8 uuid[16]} (argument data)
//   0xe3ff8003  enroll result, argument = index + 1 of the new template (biometrickitd then asks 0x08 for its UUID)
// Settings' enroll screen (BiometricKitUI TwoSteps) draws the ridges from the progress value alone.

namespace bio {
namespace {

using kern::iokit::kIOReturnSuccess;
using kern::iokit::kIOReturnUnsupported;
constexpr int kIOReturnBadArgument = (int)0xe00002c2;
constexpr int kIOReturnNoSpace = (int)0xe00002c3;

constexpr uint32_t kMsgStatus = 0xe3ff8001, kMsgMatch = 0xe3ff8002, kMsgEnroll = 0xe3ff8003;
constexpr uint32_t kFingerOn = 0x3f, kFingerOff = 0x40, kEnrollComplete = 0x41, kProgressBase = 100;
constexpr int kMaxTemplates = 5;
// Progress per accepted touch: 255 in about 16 touches, close to the device (the enroll UI switches to its
// second, edge phase part way through by itself).
constexpr int kProgressStep = 17;
// Template list blob (0x06/0x07 out, 0x05 in): magic, count, UUIDs. biometrickitd keeps it in TemplateList.cat.
constexpr char kBlobMagic[8] = {'P', 'R', 'P', 'L', 'M', 'E', 'S', 'A'};

using Uuid = std::array<uint8_t, 16>;
using SendFn = std::function<void(uint32_t, const void*, size_t)>;

struct State {
    std::mutex mu;
    bool active = false;          // a Touch ID device runs (register_mesa)
    std::vector<Uuid> templates;
    bool enrolling = false, matching = false, known = true, on = false;
    bool sensed = false;          // the current touch reached the sensor (FingerOn sent), so its lift sends FingerOff
    int progress = 0;             // 0..255 while enrolling
    int nodes = 0;                // accepted images of the enrollment so far (alignment nodes)
    int current = -1;             // node the last image added (-1: none)
    SendFn send;                  // the open connection's send_interest (takes Ipc::mu)
    const void* owner = nullptr;  // the client that set `send`
};
State& st() {
    static State s;
    return s;
}

struct Msg {
    uint32_t type;
    std::vector<uint8_t> arg;
};
Msg scalar(uint32_t type, uint64_t v) {
    Msg m{type, std::vector<uint8_t>(8)};
    memcpy(m.arg.data(), &v, 8);   // 8 bytes: IOKitLib hands the callback the value, not a pointer
    return m;
}

std::vector<uint8_t> blob_locked() {
    State& s = st();
    std::vector<uint8_t> b(kBlobMagic, kBlobMagic + 8);
    uint32_t n = (uint32_t)s.templates.size();
    b.insert(b.end(), (uint8_t*)&n, (uint8_t*)&n + 4);
    for (auto& u : s.templates) b.insert(b.end(), u.begin(), u.end());
    return b;
}

// Alignment / node topology (0x09, 0x1d, 0x1e: 524 bytes; BiometricKit __TranslateNodePlacement, ComponentSetUpdate):
//   u16 size 0x20c, u16 version 3, i16 node count, i16 node the image added (-1: rejected), u16 node it replaced
//   (-1: a new node), u16 scale, then 50 nodes of {i16 angle, i16 x, i16 y, u16 parent, u8 flags, u8 pad}
//   placed relative to their parent (parent == self: a root), then four u16/i16 area fields at 0x200.
// BiometricKit groups the nodes into components and its enroll statistics read component 0 unchecked (an
// all-zero answer crashed Settings when an enrollment finished). One tree: node 0 the root, the others
// children of it on a sunflower spiral, so the images look like overlapping patches of one finger.
struct NodePos { int angle, x, y; };
NodePos node_pos(int i) {
    double r = i ? 60.0 * std::sqrt((double)i) : 0, t = i * 2.39996;   // golden angle
    return {(i * 37) % 64 - 32, (int)std::lround(r * std::cos(t)), (int)std::lround(r * std::sin(t))};
}

void put16(std::vector<uint8_t>& a, size_t o, int v) { uint16_t u = (uint16_t)v; memcpy(&a[o], &u, 2); }

// padded: all 50 slots, unused ones parent -1. Topology readers (__GenerateTemplateTopology) walk the translated
// nodes up to the first parent -1 in a buffer only the first "count" entries of are written, so they need it.
std::vector<uint8_t> alignment_locked(int count, int current, bool padded = false) {
    std::vector<uint8_t> a(0x20c, 0);
    count = std::min(count, 50);
    put16(a, 0, 0x20c);
    put16(a, 2, 3);
    put16(a, 4, padded ? 50 : count);
    put16(a, 6, current);
    put16(a, 8, -1);
    put16(a, 0xa, 256);
    for (int i = 0; i < count; i++) {
        size_t o = 0xc + 10 * (size_t)i;
        NodePos n = node_pos(i);
        put16(a, o + 0, n.angle);
        put16(a, o + 2, n.x);
        put16(a, o + 4, n.y);
        put16(a, o + 6, 0);
    }
    for (int i = count; padded && i < 50; i++) put16(a, 0xc + 10 * (size_t)i + 6, -1);
    return a;
}

// Match topology (0x1e; BiometricKit GenerateMatchTemplateTopology): i16 at 4 = the template node the match
// image sits on, i16 angle/x/y at 6/8/0xa relative to it, then the template's alignment struct at 0xc. The
// alignment's "node the image added" != -1 marks the template as updated (phase two of an enrollment counts a
// whole step for that, half otherwise). Without a valid one BiometricKit drops the match info and the
// enrollment UI never sees the edge touches.
std::vector<uint8_t> match_topology_locked(size_t size, int count, int current) {
    std::vector<uint8_t> a(std::max<size_t>(size, 0xc + 0x20c), 0);
    NodePos n = node_pos(current >= 0 ? current : 0);
    put16(a, 4, 0);
    put16(a, 6, n.angle);
    put16(a, 8, n.x);
    put16(a, 0xa, n.y);
    auto al = alignment_locked(count, current, true);
    memcpy(&a[0xc], al.data(), al.size());
    a.resize(size);
    return a;
}

void rematch();
struct MesaClient : kern::iokit::UserClient {
    ~MesaClient() override {
        std::lock_guard<std::mutex> g(st().mu);
        if (st().owner == this) st().send = nullptr, st().owner = nullptr;
    }
    int externalMethod(uint32_t sel, const uint64_t*, uint32_t nin, const void* sin_p, size_t sin, uint64_t*, uint32_t* nout,
                       void* sout_p, size_t* sout) override {
        *nout = 0;
        const uint8_t* p = static_cast<const uint8_t*>(sin_p);
        if (sel != 0 || sin < 8 || memcmp(p, "CMCM", 4) != 0) {
            fprintf(stderr, "[mesa] externalMethod(selector %u, %u scalars, %zu struct bytes) -> unsupported\n", sel, nin, sin);
            *sout = 0;
            return kIOReturnUnsupported;
        }
        uint8_t cmd = p[4], sub = p[5];
        const uint8_t* pl = p + 8;
        size_t pn = sin - 8;
        size_t cap = sout_p ? *sout : 0;
        if (cap) memset(sout_p, 0, cap);
        auto put = [&](const void* v, size_t n) -> int {
            if (cap < n) { *sout = 0; return kIOReturnNoSpace; }
            memcpy(sout_p, v, n);
            *sout = n;
            return kIOReturnSuccess;
        };
        auto put32 = [&](uint32_t v) { return put(&v, 4); };
        State& s = st();
        std::lock_guard<std::mutex> g(s.mu);
        if (host && host->send_interest) s.send = host->send_interest, s.owner = this;
        int r = kIOReturnSuccess;
        switch (cmd) {
            case 0x03:   // enroll
                s.enrolling = true, s.matching = false, s.progress = 0, s.nodes = 0, s.current = -1;
                break;
            case 0x09: { auto a = alignment_locked(s.nodes, s.current); r = put(a.data(), a.size()); break; }   // pullAlignmentData
            case 0x1d: { auto a = alignment_locked(s.nodes, -1, true); r = put(a.data(), a.size()); break; }   // getNodeTopologyForIdentity
            case 0x1e: {   // pullMatchTopologyData
                if (cap < 0xc + 0x20c) { r = put(nullptr, 0xc + 0x20c); break; }
                auto a = match_topology_locked(cap, s.nodes, s.current);
                r = put(a.data(), a.size());
                break;
            }
            case 0x04:   // match
                if (!s.enrolling) s.matching = true;
                // A finger already on the sensor when a match is armed is matched too: pressing Home with a finger
                // wakes the screen, SpringBoard arms the lock-screen match, and the same touch unlocks, as on a device.
                // From another thread: the match messages take Ipc::mu, which this method runs under.
                if (s.matching && s.on && s.known && !s.templates.empty())
                    std::thread([] {
                        std::this_thread::sleep_for(std::chrono::milliseconds(30));
                        rematch();
                    }).detach();
                break;
            case 0x13:   // cancel
                s.enrolling = s.matching = false;
                break;
            case 0x05: {  // restore template list
                if (pn < 12 || memcmp(pl, kBlobMagic, 8) != 0) { r = kIOReturnBadArgument; break; }
                uint32_t n;
                memcpy(&n, pl + 8, 4);
                if (n > kMaxTemplates || pn < 12 + 16 * (size_t)n) { r = kIOReturnBadArgument; break; }
                s.templates.clear();
                for (uint32_t i = 0; i < n; i++) {
                    Uuid u;
                    memcpy(u.data(), pl + 12 + 16 * i, 16);
                    s.templates.push_back(u);
                }
                s.nodes = n ? 20 : 0;   // the blob keeps no topology: a full-looking template (15 + 5 images)
                break;
            }
            case 0x06: r = put32((uint32_t)blob_locked().size()); break;
            case 0x07: { auto b = blob_locked(); r = put(b.data(), b.size()); break; }
            case 0x08:
                if (sub >= s.templates.size()) { r = kIOReturnBadArgument; *sout = 0; break; }
                r = put(s.templates[sub].data(), 16);
                break;
            case 0x0f: r = put32((uint32_t)s.templates.size()); break;
            case 0x16:
                if (pn >= 16)
                    for (auto it = s.templates.begin(); it != s.templates.end(); ++it)
                        if (memcmp(it->data(), pl, 16) == 0) { s.templates.erase(it); break; }
                break;
            case 0x18: r = put32(kMaxTemplates); break;
            default:
                *sout = cap;   // zeroed
                break;
        }
        fprintf(stderr, "[mesa] cmd 0x%02x sub %u, %zu payload bytes, %zu/%zu out -> 0x%x (%zu templates)\n", cmd, sub, pn, *sout, cap,
                (unsigned)r, s.templates.size());
        return r;
    }
};

}  // namespace

void register_mesa() {
    using kern::iokit::register_service;
    using kern::iokit::register_user_client;
    {
        std::lock_guard<std::mutex> g(st().mu);
        st().active = true;
    }
    // AppleBiometricSensor: the Mesa SPI sensor driver (BiometricKit reads its patch-version).
    register_service("AppleBiometricSensor", {"AppleBiometricSensor"}, "<dict><key>patch-version</key><integer>1</integer></dict>");
    // AppleMesaSEPDriver (SEP endpoint) is what biometrickitd sets LoggingLevel on; it opens and listens on
    // AppleBiometricServices (launchd's com.apple.iokit.matching event for biometrickitd matches that class).
    register_service("AppleMesaSEPDriver", {"AppleMesaSEPDriver"}, "<dict></dict>");
    register_service("AppleMesaSEPDriver/AppleBiometricServices", {"AppleBiometricServices"}, "<dict></dict>");
    register_user_client("AppleBiometricServices", [](const std::string&, uint32_t) { return std::make_unique<MesaClient>(); });
}

bool finger(bool on) {
    std::vector<Msg> out;
    SendFn send;
    bool took = false, matched = false;
    {
        State& s = st();
        std::lock_guard<std::mutex> g(s.mu);
        if (!s.active || on == s.on) return false;
        s.on = on;
        send = s.send;
        if (on) s.sensed = s.enrolling || s.matching;
        if (on && s.enrolling) {
            took = true;
            out.push_back(scalar(kMsgStatus, kFingerOn));
            s.progress = std::min(255, s.progress + kProgressStep);
            s.current = std::min(s.nodes, 49);
            s.nodes = std::min(s.nodes + 1, 50);
            out.push_back(scalar(kMsgStatus, kProgressBase + s.progress));
        } else if (on && s.matching) {
            out.push_back(scalar(kMsgStatus, kFingerOn));
            Msg m{kMsgMatch, std::vector<uint8_t>(20, 0)};
            s.current = -1;
            if (s.known && !s.templates.empty()) {
                if (s.nodes < 50) s.current = s.nodes++;   // each match grows the template, as a real one does
                int32_t one = 1;
                memcpy(m.arg.data(), &one, 4);
                memcpy(m.arg.data() + 4, s.templates[0].data(), 16);
                took = matched = true;
            }
            out.push_back(std::move(m));   // the sensor keeps matching until 0x13 (phase two of an enrollment re-arms nothing)
        } else if (!on && s.enrolling) {
            took = true;
            out.push_back(scalar(kMsgStatus, kFingerOff));
            if (s.progress >= 255 && s.templates.size() < kMaxTemplates) {
                Uuid u;
                arc4random_buf(u.data(), u.size());
                s.templates.push_back(u);
                s.enrolling = false;
                out.push_back(scalar(kMsgEnroll, s.templates.size()));   // index + 1
                out.push_back(scalar(kMsgStatus, kEnrollComplete));
            }
        } else if (!on && s.sensed) {
            out.push_back(scalar(kMsgStatus, kFingerOff));
        }
        if (!on) s.sensed = false;
        fprintf(stderr, "[mesa] finger %s (%s, progress %d) -> %zu message(s)%s\n", on ? "on" : "off",
                s.enrolling ? "enrolling" : s.matching ? "matching" : "idle", s.progress, out.size(), send ? "" : ", no client");
    }
    // A match unlocks the keybag first, as the Secure Enclave does: SpringBoard unlocks on the keybag's report.
    if (matched) kern::iokit::aks_biometric_unlock();
    if (send)
        for (auto& m : out) send(m.type, m.arg.data(), m.arg.size());
    return took;
}

namespace {
// The finger that is down when a match is armed (see cmd 0x04): matched as a new touch.
void rematch() {
    {
        std::lock_guard<std::mutex> g(st().mu);
        if (!st().on || !st().matching) return;
        st().on = false;
    }
    finger(true);
}
}  // namespace

bool home_touch(bool down, const std::function<void(bool)>& press) {
    static std::atomic<bool> pressed{false};   // the current touch went to the guest as a Home press
    if (down) {
        if (finger(true)) { pressed = false; return true; }   // an enrollment image or a match: not a press
        pressed = true;
        press(true);
        return false;
    }
    finger(false);
    if (pressed.exchange(false)) press(false);
    return false;
}

void set_finger_known(bool known) {
    std::lock_guard<std::mutex> g(st().mu);
    st().known = known;
}

SensorMode sensor_mode() {
    std::lock_guard<std::mutex> g(st().mu);
    State& s = st();
    return !s.active ? SensorMode::Off : s.enrolling ? SensorMode::Enrolling : s.matching ? SensorMode::Matching : SensorMode::Idle;
}

}  // namespace bio

// Host apps (apprt/*/Bridge.h): the Settings switch for set_finger_known.
extern "C" void purplish_touch_id_known(bool known) { bio::set_finger_known(known); }
