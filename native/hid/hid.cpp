// Fake IOHIDEventService user clients + injector (contracts: CONTRACTS.md sections 3-5).
#ifdef IOS_USER_SOFT_MMU
#include "kern/host_time.h"   // ios-web: no <mach/...> headers
#else
#include <mach/mach_time.h>
#endif

#include <algorithm>
#include <cstring>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <mutex>

#include "plat/clock.h"
#include "hid.h"
#include "profile/profile.h"

namespace hid {
namespace {

using kern::iokit::kIOReturnSuccess;
using kern::iokit::kIOReturnUnsupported;
constexpr int kIOReturnError = (int)0xe00002bc;  // what real services answer to copyEvent
constexpr int kIOReturnNoMemory = (int)0xe00002bd;

enum class Kind { Touch, Buttons, Accel, Gyro, Compass, Mesa };
Kind kindOf(Sensor s) { return s == Sensor::Gyro ? Kind::Gyro : s == Sensor::Compass ? Kind::Compass : Kind::Accel; }
const char* kindClass(Kind k) {
    return k == Kind::Touch ? kTouchscreenClass : k == Kind::Buttons ? kButtonsClass : k == Kind::Accel ? kAccelClass : k == Kind::Gyro ? kGyroClass : k == Kind::Mesa ? kMesaClass : kCompassClass;
}

class Client;
struct State {
    std::mutex m;
    std::vector<Client*> clients;
    Stats stats;
    bool trace = false;
    // Ring/silent switch level (true = ring). iPhone OS 1.x/2.x SpringBoard never polls it: it keeps
    // com.apple.springboard.ringerstate at 0 (silent, so mediaserverd drops every system sound) until the
    // buttons service reports the switch, which the real driver does when the event system opens it.
    bool ringer = true;
    std::function<uint64_t()> clock;
    bool v6 = false;
};

class Client final : public kern::iokit::UserClient {
public:
    Client(std::shared_ptr<State> st, Kind k) : st_(std::move(st)), kind_(k) {
        std::lock_guard<std::mutex> g(st_->m);
        st_->clients.push_back(this);
    }
    ~Client() override {
        std::lock_guard<std::mutex> g(st_->m);
        auto& v = st_->clients;
        v.erase(std::remove(v.begin(), v.end(), this), v.end());
    }

    int externalMethod(uint32_t sel, const uint64_t* sin, uint32_t nsin, const void*, size_t, uint64_t*,
                       uint32_t* nsout, void*, size_t* outSize) override {
        if (nsout) *nsout = 0;
        if (outSize) *outSize = 0;
        std::lock_guard<std::mutex> g(st_->m);
        if (st_->trace) fprintf(stderr, "[hid] %s sel %u (%u scalars)\n", name(), sel, nsin);
        switch (sel) {
            case 0:                                           // open(options)
                open_ = true;
                if (kind_ == Kind::Buttons && reportRingerAtOpen()) ringerPending_ = true, reportRinger();
                return kIOReturnSuccess;
            case 1: open_ = false; return kIOReturnSuccess;   // close(options)
            case 2: return kIOReturnError;                    // copyEvent: no polled state
            case 3: return kIOReturnSuccess;                  // setElementValue(page, usage, value)
            default: return kIOReturnUnsupported;
        }
    }

    int mapMemory(uint32_t type, uint32_t* addr, uint32_t* size) override {
        if (type != 0 || !host || !host->map_anywhere) return kIOReturnUnsupported;
        std::lock_guard<std::mutex> g(st_->m);
        if (!queue_) {
            uint32_t a = host->map_anywhere(kQueueHeaderSize + queueDataSize());
            if (!a) return kIOReturnNoMemory;
            uint32_t hdr[3] = {queueDataSize(), 0, 0};
            if (!host->write(a, hdr, sizeof hdr)) return kIOReturnNoMemory;
            queue_ = a;
        }
        *addr = queue_;
        *size = kQueueHeaderSize + queueDataSize();
        if (st_->trace) fprintf(stderr, "[hid] %s queue at 0x%08x\n", name(), queue_);
        reportRinger();
        return kIOReturnSuccess;
    }

    void setNotificationPort(uint32_t type) override {
        std::lock_guard<std::mutex> g(st_->m);
        if (type == 0) notify_ = true;
        reportRinger();
    }

    // SpringBoards that never poll the switch (see State::ringer): iPhone OS 1.x/2.x and iOS 4.0 (8A293: the
    // ringer state stays silent, so mediaserverd vibrates instead of playing lock/unlock sounds; 4.2.1 polls).
    static bool reportRingerAtOpen() { return profile::pre3() || std::strcmp(profile::os().version, "4.0") == 0; }

    // Called with st_->m held: the switch level once the client is open and can be woken (see State::ringer).
    void reportRinger() {
        if (ringerPending_ && deliver(encodeKeyboard(st_->clock(), 0x0B, 0x2E, st_->ringer, st_->v6))) {
            ringerPending_ = false;
            if (st_->trace) fprintf(stderr, "[hid] %s ringer %d at open\n", name(), st_->ringer);
        }
    }

    // Called with st_->m held.
    bool deliver(const std::vector<uint8_t>& ev) {
        // Without a way to wake the guest, an event would leave the queue non-empty and no later
        // enqueue would notify (notifications fire only on the empty -> non-empty edge). Hold off.
        if (!open_ || !queue_ || !host || !notify_ || !host->send_async) return false;
        bool wasEmpty = false;
        if (st_->trace) {  // queue {size, head, tail}: a head that never moves means nobody dequeues
            uint32_t hdr[3] = {};
            if (host->read && host->read(queue_, hdr, sizeof hdr))
                fprintf(stderr, "[hid] %s queue head %u tail %u\n", name(), hdr[1], hdr[2]);
        }
        if (!queueEnqueue(*host, queue_, ev.data(), (uint32_t)ev.size(), &wasEmpty)) {
            st_->stats.dropped++;
            return true;
        }
        st_->stats.enqueued++;
        if (wasEmpty) {
            host->send_async(0, 0, nullptr, 0);  // bare mach header, msgh_id 0, to the type-0 port
            st_->stats.notified++;
        }
        return true;
    }

    Kind kind() const { return kind_; }

private:
    const char* name() const { return kindClass(kind_); }
    std::shared_ptr<State> st_;
    Kind kind_;
    uint32_t queue_ = 0;
    bool open_ = false, notify_ = false, ringerPending_ = false;
};

class HidImpl final : public Hid {
public:
    explicit HidImpl(Config c) : cfg_(std::move(c)), st_(std::make_shared<State>()) {
        st_->trace = cfg_.trace;
        if (!cfg_.clock) cfg_.clock = [] { return plat::ticks(); };
        st_->clock = cfg_.clock;
        st_->v6 = cfg_.v6;
    }

    void setSize(int w, int h) override { cfg_.width = w; cfg_.height = h; }
    void touch(Phase ph, int x, int y) override { touches({Contact{0, ph, (float)x, (float)y}}); }

    void touchNormalized(Phase ph, float x, float y) override { touchesNormalized({Contact{0, ph, x, y}}); }

    void touches(const std::vector<Contact>& changes) override {
        std::vector<Contact> n = changes;
        for (auto& c : n) {
            int x = std::clamp((int)c.x, 0, cfg_.width - 1), y = std::clamp((int)c.y, 0, cfg_.height - 1);
            // SpringBoard (0x50024) maps back with min(roundf(v * W), W - 1), so v = px / W round-trips.
            c.x = (float)x / cfg_.width;
            c.y = (float)y / cfg_.height;
        }
        touchesNormalized(std::move(n));
    }

    void touchesNormalized(std::vector<Contact> changes) override {
        if (cfg_.touchPoints)  // SpringBoard 3.x (0x410a0): v * W/320, rounded
            for (auto& c : changes) { c.x *= 320.0f; c.y *= 480.0f; }
        run([this, changes = std::move(changes)] {
            std::lock_guard<std::mutex> g(st_->m);
            frame(changes);
        });
    }
    void button(Button b, bool down) override {
        run([this, b, down] {
            uint16_t page, usage;
            buttonUsage(b, &page, &usage);
            std::lock_guard<std::mutex> g(st_->m);
            if (b == Button::Ringer) st_->ringer = down;
            broadcast(Kind::Buttons, encodeKeyboard(cfg_.clock(), page, usage, down, cfg_.v6));
        });
    }

    void motion(Sensor which, float x, float y, float z) override {
        int i = (int)which;
        uint32_t us = interval_[i].load(std::memory_order_relaxed);
        if (!us) return;
        auto now = std::chrono::steady_clock::now();
        {
            std::lock_guard<std::mutex> g(motionMu_);
            // 10% slack so a 100 Hz host feed is not halved by jitter against a 10 ms interval.
            if (now - lastMotion_[i] < std::chrono::microseconds(us * 9 / 10)) return;
            lastMotion_[i] = now;
        }
        if (which == Sensor::Gyro) {   // HID gyro events are deg/s: CoreMotion divides by 57.3 (motiontest)
            constexpr float kDeg = 57.29577951f;
            x *= kDeg, y *= kDeg, z *= kDeg;
        }
        // Before 3.0 the driver reports the chip's own scale and x sign: SpringBoard 2.2.1 (0x44b4c) divides by 0.43,
        // its orientation scores (0x44cd0) take x = +1 as landscape left, and UIAccelerometer negates x for apps.
        if (which == Sensor::Accel && profile::pre3()) x *= -0.43f, y *= 0.43f, z *= 0.43f;
        run([this, which, x, y, z] {
            std::lock_guard<std::mutex> g(st_->m);
            broadcast(kindOf(which), encodeMotion(cfg_.clock(), which, x, y, z, cfg_.v6));
        });
    }

    void setReportInterval(Sensor which, uint32_t us) override {
        int i = (int)which;
        if (interval_[i].exchange(us) != us && cfg_.trace)
            fprintf(stderr, "[hid] %s ReportInterval %u us\n", kindClass(kindOf(which)), us);
    }

    Stats stats() const override {
        std::lock_guard<std::mutex> g(st_->m);
        return st_->stats;
    }

    std::shared_ptr<State> state() const { return st_; }

private:
    void run(std::function<void()> fn) {
        if (cfg_.post) cfg_.post(std::move(fn));
        else fn();
    }
    void broadcast(Kind k, const std::vector<uint8_t>& ev) {
        bool any = false;
        for (Client* c : st_->clients)
            if (c->kind() == k) any |= c->deliver(ev);
        if (!any) st_->stats.noClient++;
        bool motion = k == Kind::Accel || k == Kind::Gyro || k == Kind::Compass;
        if (st_->trace && (!motion || motionTraced_++ < 8))
            fprintf(stderr, "[hid] %s event %zu bytes%s\n", kindClass(k), ev.size(), any ? "" : " (no open client)");
    }

    // One touch frame (under st_->m). Masks per SpringBoard 0x515e8: began/ended = range|touch (3) with
    // touch 1/0, moved = position (4), unchanged = 0. Every down finger is sent each frame, as the real
    // multitouch driver does; a lifted finger is sent once with touch 0 and then leaves its slot. The hand
    // (parent) carries the OR of the finger masks and touch = any finger still down. iOS 6
    // _IOHIDEventCreateWithData (0x31d2329c) climbs to the hand for each depth-1 finger, so they are siblings.
    // iOS 7 digitizer event mask bits the touch firmware sets for a touch that starts at the bezel:
    // FromEdgeFlat 0x400, FromEdgeTip 0x800, FromCorner 0x1000. SpringBoard 7.1.2 (0x5d8a6) reads them
    // from the hand's mask into the touch flags; _UIScreenEdgePanRecognizer's bottom edge (Control
    // Center) needs FromEdgeFlat or FromEdgeTip, and without either fails as soon as the touch begins.
    static constexpr uint32_t kFromEdgeFlat = 0x400;
    const bool ios7_ = atoi(profile::os().version) >= 7;
    // iOS 9 (and 8) read FromEdgeFlat from the finger (child) events too: with it on the hand only, the top and
    // bottom edge swipes (Notification Center, Control Center) never started on 9.3.5.
    const bool ios8_ = profile::ios8plus();
    static bool atEdge(float x, float y) {  // normalized 0..1
        constexpr float m = 0.04f;
        return x < m || y < m || x > 1 - m || y > 1 - m;
    }

    // Path id (identity = index) of a new contact: the next of 2, 3, 4, 5, 1 after the last one given out, skipping
    // ids still held by fingers down. The real touch firmware gives each new contact a new path id; WebKit before
    // iOS 4 takes Touch.identifier from the GSEvent path index, and FastClick (Cydia's home page) cancels every
    // touchstart whose identifier equals the last one's: with one fixed id per slot, the page never scrolled again
    // after the first touch on iOS 3.
    uint32_t nextIdentity() {
        static constexpr uint32_t kIdentity[kMaxFingers] = {2, 3, 4, 5, 1};
        for (int k = 0; k < kMaxFingers; k++) {
            int j = (nextIdent_ + k) % kMaxFingers;
            bool used = false;
            for (auto& t : slots_) used |= t.active && t.identity == kIdentity[j];
            if (used) continue;
            nextIdent_ = (j + 1) % kMaxFingers;
            return kIdentity[j];
        }
        return kIdentity[0];   // unreachable: a free slot means a free id
    }

    void frame(const std::vector<Contact>& changes) {
        for (auto& s : slots_) s.mask = 0;
        bool changed = false, moved = false;
        float mdx = 0, mdy = 0;   // first moved finger's step (iPhone OS 1 translation child)
        for (auto& c : changes) {
            Slot* s = nullptr;
            for (auto& t : slots_)
                if (t.active && !t.lifting && t.id == c.id) { s = &t; break; }
            if (c.phase == Phase::Began && !s) {
                for (auto& t : slots_)
                    if (!t.active) { s = &t; break; }
                if (!s) continue;  // more fingers than slots: ignore this one
                *s = Slot{true, false, c.id, c.x, c.y, 3, ios7_ && atEdge(c.x, c.y), nextIdentity()};
                changed = true;
                continue;
            }
            if (!s) continue;  // move/end for a finger we do not track
            if (c.phase == Phase::Ended) {
                s->x = c.x, s->y = c.y, s->mask = 3, s->lifting = true;
                changed = true;
            } else if (s->x != c.x || s->y != c.y) {  // Moved, or Began for a finger already down
                if (!moved) moved = true, mdx = c.x - s->x, mdy = c.y - s->y;
                s->x = c.x, s->y = c.y, s->mask |= 4;
                changed = true;
            }
        }
        if (!changed) return;
        std::vector<Finger> fingers;
        uint32_t parentMask = 0;
        bool anyDown = false;
        for (int i = 0; i < kMaxFingers; i++) {
            Slot& s = slots_[i];
            if (!s.active) continue;
            Finger f;
            f.x = s.x;
            f.y = s.y;
            f.identity = f.index = s.identity;
            f.touching = !s.lifting;
            f.eventMask = s.mask | (s.edge && ios8_ ? kFromEdgeFlat : 0);
            fingers.push_back(f);
            parentMask |= s.mask;
            if (s.edge) parentMask |= kFromEdgeFlat;
            anyDown |= !s.lifting;
        }
        // Parent x/y = first finger still down (encodeDigitizer uses fingers[0]).
        std::stable_partition(fingers.begin(), fingers.end(), [](const Finger& f) { return f.touching; });
        if (!cfg_.touchPoints) mdx *= 320.0f, mdy *= 480.0f;   // normalized -> 1.x screen points
        broadcast(Kind::Touch, encodeDigitizer(cfg_.clock(), parentMask, anyDown, fingers, cfg_.v6, moved && anyDown, mdx, mdy));
        for (auto& s : slots_)
            if (s.lifting) s = Slot{};
    }

    struct Slot {
        bool active = false, lifting = false;
        uint64_t id = 0;
        float x = 0, y = 0;
        uint32_t mask = 0;
        bool edge = false;  // began at the bezel (iOS 7 FromEdgeFlat)
        uint32_t identity = 0;   // path id for this contact's life (nextIdentity)
    };
    int nextIdent_ = 0;   // nextIdentity's place in its id list

    Config cfg_;
    std::shared_ptr<State> st_;
    Slot slots_[kMaxFingers];
    unsigned motionTraced_ = 0;
    std::atomic<uint32_t> interval_[3] = {0, 0, 0};   // accel, gyro, compass: guest ReportInterval (us)
    std::mutex motionMu_;
    std::chrono::steady_clock::time_point lastMotion_[3];
};

std::shared_ptr<State> stateOf(const std::shared_ptr<Hid>& h) {
    return static_cast<HidImpl*>(h.get())->state();
}

}  // namespace

std::shared_ptr<Hid> Hid::create(Config cfg) { return std::make_shared<HidImpl>(std::move(cfg)); }

std::unique_ptr<kern::iokit::UserClient> makeTouchscreenClient(const std::shared_ptr<Hid>& h) {
    return std::make_unique<Client>(stateOf(h), Kind::Touch);
}
std::unique_ptr<kern::iokit::UserClient> makeButtonsClient(const std::shared_ptr<Hid>& h) {
    return std::make_unique<Client>(stateOf(h), Kind::Buttons);
}
std::unique_ptr<kern::iokit::UserClient> makeSensorClient(const std::shared_ptr<Hid>& h, Sensor s) {
    return std::make_unique<Client>(stateOf(h), kindOf(s));
}
std::unique_ptr<kern::iokit::UserClient> makeMesaClient(const std::shared_ptr<Hid>& h) {
    return std::make_unique<Client>(stateOf(h), Kind::Mesa);
}

}  // namespace hid
