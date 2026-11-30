// Standalone HID test: a fake guest reads the queue the way IOKit.framework does.
// The reader below is a transliteration of the 4.2.1 shared-cache code and shares no structs or
// constants with the writer: _IODataQueuePeek 0x32b0f040 / _IODataQueueDequeue 0x32b0efb4,
// _IOHIDEventCreateWithData 0x32b2c934, IOHIDEventGetIntegerValueWithOptions jump tables 0x32b2ba94, and
// SpringBoard's digitizer phase logic 0x515e8 + pixel mapping 0x50024.
#include <cmath>
#include <cstdio>
#include <cstring>
#include <vector>

#include "../hid.h"

using kern::iokit::UserClientHost;

static int failures = 0;
#define CHECK(c)                                                              \
    do {                                                                      \
        if (!(c)) {                                                           \
            fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #c);      \
            failures++;                                                       \
        }                                                                     \
    } while (0)

// ---------------- fake guest memory ----------------
struct FakeGuest {
    std::vector<uint8_t> mem = std::vector<uint8_t>(16 << 20);
    uint32_t baseAddr = 0x01000000, next = 0x01000000;
    int notifications = 0;
    UserClientHost host;
    FakeGuest() {
        host.read = [this](uint32_t a, void* d, size_t n) {
            if (a < baseAddr || a - baseAddr + n > mem.size()) return false;
            memcpy(d, &mem[a - baseAddr], n);
            return true;
        };
        host.write = [this](uint32_t a, const void* s, size_t n) {
            if (a < baseAddr || a - baseAddr + n > mem.size()) return false;
            memcpy(&mem[a - baseAddr], s, n);
            return true;
        };
        host.map_anywhere = [this](uint32_t size) {
            uint32_t a = next;
            next += (size + 0xfff) & ~0xfffu;
            return a;
        };
        host.send_async = [this](uint32_t type, int32_t id, const void*, size_t n) {
            if (type == 0 && id == 0 && n == 0) notifications++;
        };
    }
    uint8_t* p(uint32_t a) { return &mem[a - baseAddr]; }
    uint32_t u32(uint32_t a) { uint32_t v; memcpy(&v, p(a), 4); return v; }
    void set32(uint32_t a, uint32_t v) { memcpy(p(a), &v, 4); }
};

// ---------------- IODataQueuePeek / Dequeue (guest side) ----------------
// r0 = queue; [r0]=queueSize(lr) [r0+4]=head [r0+8]=tail; data at r0+12.
static bool dequeue(FakeGuest& g, uint32_t q, std::vector<uint8_t>& out, bool* wrapped) {
    uint32_t head = g.u32(q + 4), tail = g.u32(q + 8);
    if (head == tail) return false;
    uint32_t lr = g.u32(q), data = q + 12;
    uint32_t entryOff, size;
    if (lr < head + 4) {  // blo -> wrap
        entryOff = 0;
        size = g.u32(data);
    } else {
        uint32_t s = g.u32(data + head);
        if (lr >= head + s + 4) {
            entryOff = head;
            size = s;
        } else {
            entryOff = 0;
            size = g.u32(data);
        }
    }
    *wrapped = entryOff != head;
    out.assign(g.p(data + entryOff + 4), g.p(data + entryOff + 4) + size);
    g.set32(q + 4, entryOff + size + 4);  // str r6, [r4, #4]
    return true;
}

// ---------------- IOHIDEventCreateWithData (guest side) ----------------
struct GEvent {
    uint64_t ts = 0;
    std::vector<uint8_t> d;  // bytes copied to event+0x28
    std::vector<GEvent> children;
    uint32_t w(uint32_t o) const { uint32_t v; memcpy(&v, &d[o], 4); return v; }
    uint16_t h(uint32_t o) const { uint16_t v; memcpy(&v, &d[o], 2); return v; }
    uint32_t type() const { return w(4); }  // event+0x2c
    // IOHIDEventGetIntegerValue(event, field): type 3 table at 0x32b2bc14, type 11 at 0x32b2bc38.
    int64_t integer(uint32_t field) const {
        uint32_t t = field >> 16, i = field & 0xffff;
        if (t != type()) return 0;
        if (t == 3) {
            switch (i) {
                case 0: return h(0x14);
                case 1: return h(0x16);
                case 2: return w(0x18);
                case 3: return w(0x10) & 0x10000;
            }
        }
        if (t == 11) {
            switch (i) {
                case 0: return w(0x14) >> 16;
                case 1: return w(0x18) >> 16;
                case 3: return w(0x34);
                case 5: return w(0x20);
                case 6: return w(0x28);
                case 7: return w(0x2c);
                case 8: return (w(0x10) >> 16) & 1;
                case 9: return (w(0x10) >> 17) & 1;
                case 0x18: return w(0x30);
            }
        }
        return 0;
    }
    double fl(uint32_t field) const {  // IOFixed fields of type 11
        uint32_t i = field & 0xffff;
        static const int off[] = {0x14, 0x18, 0x1c};
        int o = i <= 2 ? off[i] : i == 0xa ? 0x38 : i == 0x14 ? (w(0x44) == 2 ? 0x54 : -1) : -1;
        return o < 0 ? 0 : (int32_t)w(o) / 65536.0;
    }
};

static bool createWithData(const std::vector<uint8_t>& b, GEvent* out) {
    if (b.size() <= 0x17) return false;
    uint32_t count; memcpy(&count, &b[0x14], 4);
    uint64_t ts; memcpy(&ts, &b[0], 8);
    size_t len = b.size() - 0x18, off = 0;
    bool first = true;
    for (uint32_t i = 0; off < len && i < count; i++) {
        uint32_t size; memcpy(&size, &b[0x18 + off], 4);
        if (size == 0 || 0x18 + off + size > b.size()) return false;  // (real code trusts size)
        GEvent e;
        e.ts = ts;
        e.d.assign(b.begin() + 0x18 + off, b.begin() + 0x18 + off + size);
        if (first) { *out = e; first = false; }
        else out->children.push_back(e);  // IOHIDEventAppendEvent(parent, child)
        off += size;
    }
    return !first;
}

// ---------------- SpringBoard digitizer handling (0x515e8 subset) ----------------
struct SpringBoard {
    bool touching = false;
    // returns GS hand type: 1 down, 2 dragged, 6 up, 0 dropped
    int handle(const GEvent& e, int* px, int* py) {
        if (e.type() != 11) return 0;
        uint32_t mask = (uint32_t)e.integer(0xb0007);
        if (mask & 0x80) return 0;
        bool touch = e.integer(0xb0009) != 0;
        bool idsOk = true;
        for (auto& c : e.children) {
            if (c.type() != 11) return 0;
            if (c.integer(0xb0006) > 5) idsOk = false;
        }
        if (e.children.empty()) return 0;
        const GEvent& f = e.children[0];
        *px = std::min((int)roundf((float)(f.fl(0xb0000) * 640)), 639);
        *py = std::min((int)roundf((float)(f.fl(0xb0001) * 960)), 959);
        if (!idsOk) return 0;
        // Touching-finger count + index set (0x519b8..0x51a08), compared at 0x51b00..0x51b60.
        int count = 0;
        std::vector<int64_t> idx;
        for (auto& c : e.children)
            if (c.integer(0xb0009)) { count++; idx.push_back(c.integer(0xb0005)); }
        int type = 0;
        if (touch && downCount && (count != lastCount || idx != lastIdx)) type = 5;  // finger set changed
        else if (!touching) {
            if (!touch || !(mask & 2)) return 0;  // 0x52064: dropped, nothing saved
            touching = true; downCount = count; type = 1;  // 0x51b90..0x51ba4
        } else if (touch) {
            if ((mask & 3) || !(mask & 4)) return 0;
            type = 2;
        } else {
            if (!(mask & 2)) return 0;
            touching = false; type = 6;
        }
        lastCount = count; lastIdx = idx;           // 0x51c34, 0x51c40 loop
        if (type == 6) { downCount = 0; lastCount = 0; }  // 0x51cac..0x51cbc
        return type;
    }
    int downCount = 0, lastCount = 0;   // SpringBoard globals 0x18d384 / 0x18d388
    std::vector<int64_t> lastIdx;       // 0x18d394
};

static std::vector<GEvent> drain(FakeGuest& g, uint32_t q, int* wraps = nullptr) {
    std::vector<GEvent> v;
    std::vector<uint8_t> b;
    bool wr;
    while (dequeue(g, q, b, &wr)) {
        GEvent e;
        CHECK(createWithData(b, &e));
        v.push_back(e);
        if (wr && wraps) (*wraps)++;
    }
    return v;
}

static uint32_t openClient(FakeGuest& g, kern::iokit::UserClient& c) {
    c.host = &g.host;
    uint32_t addr = 0, size = 0;
    CHECK(c.mapMemory(0, &addr, &size) == 0);
    CHECK(size == 0x100c);
    CHECK(g.u32(addr) == 0x1000 && g.u32(addr + 4) == 0 && g.u32(addr + 8) == 0);
    uint32_t a2 = 0, s2 = 0;
    CHECK(c.mapMemory(0, &a2, &s2) == 0 && a2 == addr);  // same queue on re-map
    CHECK(c.mapMemory(1, &a2, &s2) != 0);
    c.setNotificationPort(0);
    uint64_t opt = 0;
    uint32_t nso = 0;
    size_t so = 0;
    CHECK(c.externalMethod(0, &opt, 1, nullptr, 0, nullptr, &nso, nullptr, &so) == 0);
    return addr;
}

int main() {
    FakeGuest g;
    uint64_t now = 1000;
    hid::Config cfg;
    cfg.clock = [&] { return now += 16; };
    auto h = hid::Hid::create(cfg);
    auto touch = hid::makeTouchscreenClient(h);
    auto buttons = hid::makeButtonsClient(h);

    // Nothing is queued before open.
    h->touch(hid::Phase::Began, 10, 10);
    h->touch(hid::Phase::Ended, 10, 10);
    CHECK(h->stats().enqueued == 0 && h->stats().noClient == 2);

    uint32_t tq = openClient(g, *touch);
    uint32_t bq = openClient(g, *buttons);
    CHECK(tq != bq);
    {
        uint32_t nso = 0; size_t so = 0;
        uint64_t s[2] = {11, 0};
        CHECK(touch->externalMethod(2, s, 2, nullptr, 0, nullptr, &nso, nullptr, &so) == (int)0xe00002bc);
        uint64_t s3[3] = {0x0c, 0x40, 1};
        CHECK(buttons->externalMethod(3, s3, 3, nullptr, 0, nullptr, &nso, nullptr, &so) == 0);
        CHECK(touch->externalMethod(9, nullptr, 0, nullptr, 0, nullptr, &nso, nullptr, &so) != 0);
    }

    SpringBoard sb;
    int px = -1, py = -1;

    // ---- tap ----
    h->touch(hid::Phase::Began, 320, 480);
    h->touch(hid::Phase::Ended, 320, 480);
    CHECK(g.notifications == 1);  // only the empty -> non-empty edge
    {
        auto ev = drain(g, tq);
        CHECK(ev.size() == 2);
        if (ev.size() == 2) {
            const GEvent& b = ev[0];
            CHECK(b.type() == 11 && b.w(0) == 0x5c && b.w(0x24) == 0x23);
            CHECK(b.children.size() == 1 && b.children[0].w(0x24) == 0x22);
            CHECK(b.integer(0xb0007) == 3 && b.integer(0xb0009) == 1 && b.integer(0xb0008) == 1);
            CHECK(b.children[0].integer(0xb0006) <= 5);
            CHECK(b.children[0].fl(0xb0014) > 0);  // majorRadius readable (orientation type 2)
            CHECK(b.children[0].fl(0xb000a) > 0);  // pressure
            CHECK(sb.handle(b, &px, &py) == 1 && px == 320 && py == 480);
            CHECK(ev[1].integer(0xb0009) == 0 && ev[1].children[0].integer(0xb0009) == 0);
            CHECK(sb.handle(ev[1], &px, &py) == 6 && px == 320 && py == 480);
            CHECK(ev[1].ts > ev[0].ts);
        }
        printf("tap: %zu events, SpringBoard down/up at (%d,%d)\n", ev.size(), px, py);
    }

    // ---- swipe ----
    {
        h->touch(hid::Phase::Began, 100, 800);
        for (int i = 1; i <= 10; i++) h->touch(hid::Phase::Moved, 100 + i * 44, 800);
        h->touch(hid::Phase::Ended, 540, 800);
        h->touch(hid::Phase::Moved, 1, 1);  // move with no finger down: ignored
        CHECK(g.notifications == 2);
        auto ev = drain(g, tq);
        CHECK(ev.size() == 12);
        std::vector<int> types;
        int lastX = -1;
        bool mono = true;
        for (auto& e : ev) {
            types.push_back(sb.handle(e, &px, &py));
            if (px < lastX || py != 800) mono = false;
            lastX = px;
        }
        bool ok = types.size() == 12 && types.front() == 1 && types.back() == 6;
        for (size_t i = 1; i + 1 < types.size(); i++) ok &= types[i] == 2;
        CHECK(ok && mono && lastX == 540);
        printf("swipe: %zu events, phases 1,2x%zu,6 %s, x 100->%d\n", ev.size(), types.size() - 2,
               ok ? "ok" : "BAD", lastX);
    }

    // ---- Home press (buttons queue only) ----
    {
        h->button(hid::Button::Home, true);
        h->button(hid::Button::Home, false);
        h->button(hid::Button::Power, true);
        h->button(hid::Button::VolumeUp, true);
        h->button(hid::Button::VolumeDown, true);
        CHECK(drain(g, tq).empty());
        auto ev = drain(g, bq);
        CHECK(ev.size() == 5);
        if (ev.size() == 5) {
            CHECK(ev[0].type() == 3 && ev[0].w(0) == 0x1c);
            CHECK(ev[0].integer(0x30000) == 0x0c && ev[0].integer(0x30001) == 0x40 && ev[0].integer(0x30002) == 1);
            CHECK(ev[1].integer(0x30001) == 0x40 && ev[1].integer(0x30002) == 0);
            CHECK(ev[2].integer(0x30001) == 0x30 && ev[3].integer(0x30001) == 0xe9 && ev[4].integer(0x30001) == 0xea);
            CHECK(ev[0].integer(0x30003) == 0);  // not a repeat
        }
        printf("home: %zu button events (page 0x%llx usage 0x%llx down %lld/%lld)\n", ev.size(),
               ev.empty() ? 0ull : (unsigned long long)ev[0].integer(0x30000),
               ev.empty() ? 0ull : (unsigned long long)ev[0].integer(0x30001),
               ev.size() > 1 ? (long long)ev[0].integer(0x30002) : -1, ev.size() > 1 ? (long long)ev[1].integer(0x30002) : -1);
    }

    // ---- wrap: keep the queue partly full while streaming moves ----
    {
        int wraps = 0, got = 0, expectX = 0;
        bool order = true;
        h->touch(hid::Phase::Began, 0, 100);
        auto first = drain(g, tq, &wraps);
        got += (int)first.size();
        for (int i = 1; i <= 300; i++) {
            h->touch(hid::Phase::Moved, i % 640, 100);
            if (i % 7 == 0) {
                for (auto& e : drain(g, tq, &wraps)) {
                    sb.handle(e, &px, &py);
                    if (px != ++expectX % 640) order = false;
                    got++;
                }
            }
        }
        for (auto& e : drain(g, tq, &wraps)) {
            sb.handle(e, &px, &py);
            if (px != ++expectX % 640) order = false;
            got++;
        }
        h->touch(hid::Phase::Ended, 0, 100);
        drain(g, tq, &wraps);
        CHECK(wraps > 0 && order && got == 301 && h->stats().dropped == 0);
        printf("wrap: %d frames streamed, %d wraps, order %s, dropped %llu\n", got, wraps, order ? "ok" : "BAD",
               (unsigned long long)h->stats().dropped);
    }

    // ---- full queue: drop, never corrupt ----
    {
        sb.touching = false;
        uint64_t before = h->stats().enqueued;
        h->touch(hid::Phase::Began, 5, 5);
        for (int i = 0; i < 40; i++) h->touch(hid::Phase::Moved, 6 + i, 5);
        uint64_t queued = h->stats().enqueued - before;
        CHECK(h->stats().dropped > 0);
        CHECK(g.u32(tq + 8) != g.u32(tq + 4));  // tail never caught up with head
        auto ev = drain(g, tq);
        CHECK(ev.size() == queued);
        bool ok = true;
        int lx = -1;
        for (auto& e : ev) {
            ok &= e.type() == 11 && e.children.size() == 1;
            sb.handle(e, &px, &py);
            ok &= px > lx;
            lx = px;
        }
        CHECK(ok);
        int n0 = g.notifications;
        h->touch(hid::Phase::Ended, 50, 5);  // queue empty again -> notifies
        CHECK(g.notifications == n0 + 1);
        drain(g, tq);
        printf("full: %llu queued, %llu dropped, reader intact %s\n", (unsigned long long)queued,
               (unsigned long long)h->stats().dropped, ok ? "yes" : "NO");
    }

    // ---- multitouch: two fingers down, move, one lifts, the other moves and lifts ----
    {
        SpringBoard sb2;
        int px2, py2;
        drain(g, tq);
        using C = hid::Contact;
        h->touches({C{7, hid::Phase::Began, 100, 100}, C{9, hid::Phase::Began, 500, 800}});
        h->touches({C{7, hid::Phase::Moved, 120, 120}, C{9, hid::Phase::Moved, 480, 780}});
        h->touches({C{9, hid::Phase::Moved, 470, 770}});            // finger 7 still, sent with mask 0
        h->touches({C{9, hid::Phase::Ended, 470, 770}});
        h->touches({C{7, hid::Phase::Moved, 140, 140}});
        h->touches({C{9, hid::Phase::Moved, 1, 1}});                // lifted finger: ignored
        h->touches({C{7, hid::Phase::Ended, 140, 140}});
        auto ev = drain(g, tq);
        CHECK(ev.size() == 6);
        std::vector<int> types;
        for (auto& e : ev) types.push_back(sb2.handle(e, &px2, &py2));
        CHECK(types == (std::vector<int>{1, 2, 2, 5, 2, 6}));
        if (ev.size() == 6) {
            CHECK(ev[0].children.size() == 2 && ev[0].children[0].integer(0xb0006) == 2 &&
                  ev[0].children[1].integer(0xb0006) == 3 && ev[0].children[1].integer(0xb0005) == 3);
            CHECK(ev[2].children.size() == 2 && ev[2].children[0].integer(0xb0007) == 0 &&
                  ev[2].children[1].integer(0xb0007) == 4 && ev[2].integer(0xb0007) == 4);
            CHECK(ev[3].children.size() == 2 && ev[3].integer(0xb0009) == 1 &&
                  ev[3].children[1].integer(0xb0009) == 0 && ev[3].children[1].integer(0xb0007) == 3);
            CHECK(ev[4].children.size() == 1 && ev[5].integer(0xb0009) == 0 && px2 == 140);
        }
        // Six fingers: the sixth gets no slot.
        std::vector<C> six;
        for (int i = 0; i < 6; i++) six.push_back(C{(uint64_t)i, hid::Phase::Began, 50.0f + i * 90, 400});
        h->touches(six);
        for (auto& c : six) c.phase = hid::Phase::Ended;
        h->touches(six);
        ev = drain(g, tq);
        CHECK(ev.size() == 2 && ev[0].children.size() == 5 && ev[1].children.size() == 5);
        std::vector<int64_t> ids;
        if (!ev.empty()) for (auto& c : ev[0].children) ids.push_back(c.integer(0xb0006));
        CHECK(ids == (std::vector<int64_t>{2, 3, 4, 5, 1}));
        // iOS 6 layout: hand depth 0, every finger depth 1 (siblings under the hand).
        std::vector<hid::Finger> two(2);
        two[1].identity = two[1].index = 3;
        auto b6 = hid::encodeDigitizer(1, 3, true, two, true);
        uint32_t cnt; memcpy(&cnt, &b6[0xc], 4);
        CHECK(b6.size() == 0x10 + 3 * 0x68 && cnt == 3 && b6[0x10 + 0x14] == 0 && b6[0x10 + 0x68 + 0x14] == 1 &&
              b6[0x10 + 2 * 0x68 + 0x14] == 1);
        printf("multitouch: SpringBoard phases %d,%d,%d,%d,%d,%d; 6th finger dropped; v6 depths 0,1,1\n",
               types.size() > 0 ? types[0] : -1, types.size() > 1 ? types[1] : -1, types.size() > 2 ? types[2] : -1,
               types.size() > 3 ? types[3] : -1, types.size() > 4 ? types[4] : -1, types.size() > 5 ? types[5] : -1);
    }

    // ---- accelerometer / gyro: off until ReportInterval, then type 13/20 with IOFixed x/y/z ----
    {
        auto acc = hid::makeSensorClient(h, hid::Sensor::Accel);
        auto gyr = hid::makeSensorClient(h, hid::Sensor::Gyro);
        uint32_t aq = openClient(g, *acc), gq = openClient(g, *gyr);
        h->motion(hid::Sensor::Accel, 0, -1, 0);   // ReportInterval 0: dropped
        CHECK(drain(g, aq).empty());
        h->setReportInterval(hid::Sensor::Accel, 10000);
        h->motion(hid::Sensor::Accel, 0.5f, -1, 0.25f);
        h->motion(hid::Sensor::Accel, 0.6f, -1, 0.25f);   // closer than 10 ms to the last: dropped
        h->motion(hid::Sensor::Gyro, 1, 2, 3);             // gyro still off
        auto ev = drain(g, aq);
        CHECK(ev.size() == 1 && drain(g, gq).empty());
        if (!ev.empty()) {
            CHECK(ev[0].type() == 13 && ev[0].w(0) == 0x28);
            CHECK((int32_t)ev[0].w(0x14) == 0x8000 && (int32_t)ev[0].w(0x18) == -0x10000 && (int32_t)ev[0].w(0x1c) == 0x4000);
        }
        h->setReportInterval(hid::Sensor::Gyro, 5000);
        h->motion(hid::Sensor::Gyro, 0.5f, 0, -2);
        ev = drain(g, gq);
        CHECK(ev.size() == 1 && !ev.empty() && ev[0].type() == 20 && (int32_t)ev[0].w(0x1c) == (int32_t)lroundf(-2 * 57.29577951f * 65536));   // rad/s -> deg/s
        auto b6 = hid::encodeMotion(5, hid::Sensor::Accel, 1, 0, 0, true);
        uint32_t sz, ty, x; memcpy(&sz, &b6[0x10], 4); memcpy(&ty, &b6[0x14], 4); memcpy(&x, &b6[0x30], 4);
        CHECK(b6.size() == 0x10 + 0x34 && sz == 0x34 && ty == 13 && x == 0x10000);
        printf("motion: gated by ReportInterval, accel 13 (g) / gyro 20 (deg/s) IOFixed, v6 size 0x34\n");
    }

    // ---- close + teardown ----
    {
        uint64_t opt = 0; uint32_t nso = 0; size_t so = 0;
        CHECK(touch->externalMethod(1, &opt, 1, nullptr, 0, nullptr, &nso, nullptr, &so) == 0);
        uint64_t e0 = h->stats().enqueued;
        h->touch(hid::Phase::Began, 1, 1);
        h->touch(hid::Phase::Ended, 1, 1);
        CHECK(h->stats().enqueued == e0);
        touch.reset();
        buttons.reset();
        h->button(hid::Button::Home, true);  // no clients: no crash
        CHECK(h->stats().enqueued == e0);
    }

    // ---- notification port set after open: nothing queued until the guest can be woken ----
    {
        auto late = hid::makeButtonsClient(h);
        late->host = &g.host;
        uint32_t q = 0, sz = 0;
        CHECK(late->mapMemory(0, &q, &sz) == 0);
        uint64_t opt = 0; uint32_t nso = 0; size_t so = 0;
        CHECK(late->externalMethod(0, &opt, 1, nullptr, 0, nullptr, &nso, nullptr, &so) == 0);
        h->button(hid::Button::Home, true);
        CHECK(g.u32(q + 8) == 0);  // not queued: no port yet
        late->setNotificationPort(0);
        int n0 = g.notifications;
        h->button(hid::Button::Home, false);
        CHECK(g.notifications == n0 + 1);
        auto ev = drain(g, q);
        CHECK(ev.size() == 1 && ev[0].integer(0x30002) == 0);
        printf("late port: held until port set, then %zu event + notify\n", ev.size());
    }

    hid::Stats s = h->stats();
    printf("stats: enqueued %llu dropped %llu notified %llu noClient %llu\n", (unsigned long long)s.enqueued,
           (unsigned long long)s.dropped, (unsigned long long)s.notified, (unsigned long long)s.noClient);
    printf(failures ? "hid_test: %d FAILURES\n" : "hid_test: all passed\n", failures);
    return failures ? 1 : 0;
}
