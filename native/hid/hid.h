// Touch + hardware buttons for iOS 4.2.1 SpringBoard (see CONTRACTS.md).
// Two fake IOHIDEventService user clients share an IODataQueue with the guest; the host injects events
// with Hid::touch / Hid::button. Standalone: depends only on kern/iokit/user_client.h (header only).
#pragma once
#include <cstdint>
#include <functional>
#include <memory>
#include <vector>

#include "kern/iokit/user_client.h"

namespace hid {

// Service class names our factories are registered under (see README for the registry entries).
constexpr const char* kTouchscreenClass = "CMHIDTouchscreen";
constexpr const char* kButtonsClass = "CMHIDButtons";
constexpr const char* kAccelClass = "CMHIDAccelerometer";   // PrimaryUsage 0xFF00/3 (backboardd, locationd)
constexpr const char* kGyroClass = "CMHIDGyro";             // PrimaryUsage 0xFF00/9 (locationd)
constexpr const char* kCompassClass = "CMHIDCompass";       // PrimaryUsage 0xFF00/10 (locationd, iOS 6)
constexpr const char* kMesaClass = "CMHIDMesa";             // PrimaryUsage 0x20/0x10 (Touch ID sensor; MobileGestalt asks for it)

enum class Phase { Began, Moved, Ended };
constexpr int kMaxFingers = 5;   // contact slots; each new contact takes the next of path ids 2, 3, 4, 5, 1 (SpringBoard 4 drops > 5)

// One finger's change in a touch frame. `id` is the host's stable id for that finger (any value; a UITouch
// pointer, 0/1 for mouse fingers); a new id on Began takes a free slot, Ended frees it after this frame.
struct Contact {
    uint64_t id = 0;
    Phase phase = Phase::Began;
    float x = 0, y = 0;   // pixels for touches(), normalized 0..1 for touchesNormalized()
};
enum class Sensor { Accel, Gyro, Compass };   // IOHIDEvent types 13, 20 and 21
enum class Button { Home, Power, VolumeUp, VolumeDown, Ringer };   // Ringer: the ring/silent switch (a level, not a press)

// ---- wire formats (event.cpp) -----------------------------------------------------------------
constexpr uint32_t kQueueDataSize = 0x1000;  // IODataQueue data area; mapping = 12 + this = 0x100c
// iPhone OS 1 touch entries are ~2 KB each (see encodeDigitizer), so its queue data area is 64 KB; 2.x as well (event.cpp).
uint32_t queueDataSize();
constexpr uint32_t kQueueHeaderSize = 12;

struct Finger {
    float x = 0, y = 0;    // normalized 0..1
    uint32_t identity = 2; // path id; SpringBoard ignores > 5
    uint32_t index = 2;
    bool touching = false; // touch + range bits
    uint32_t eventMask = 0;
};
// Serialized IOHIDEvent (IOHIDEventCreateWithData input): header + parent hand + finger children.
// v6: the iOS 6 layout (16-byte header {u64 ts, u32 options, u32 count}; event base 0x20 with a depth
// byte at +0x14 that nests children: hand depth 0, fingers depth 1; fields move +0xc).
// iPhone OS 1 only (ignored elsewhere): with moved, a translation child (type 4) of (dx, dy) screen points.
// SpringBoard 1.0 (0x3c7e8) drops a one-finger drag unless a translation child moved it (GS type 2 never sent).
std::vector<uint8_t> encodeDigitizer(uint64_t timestamp, uint32_t parentMask, bool parentTouch,
                                     const std::vector<Finger>& fingers, bool v6 = false, bool moved = false,
                                     float dx = 0, float dy = 0);
std::vector<uint8_t> encodeKeyboard(uint64_t timestamp, uint16_t usagePage, uint16_t usage, bool down,
                                    bool v6 = false);
void buttonUsage(Button b, uint16_t* page, uint16_t* usage);
// Accelerometer (type 13, g) / gyro (type 20, deg/s: CoreMotion reports it / 57.3 as rad/s) / compass (type 21,
// microtesla, minimum size 0x30) event: x, y, z IOFixed at data +0x0/+0x4/+0x8, then
// motion type and subtype (u32). v6 size 0x34 (IOKit 10B329 _IOHIDEventCreate 0x31d214f8 minimum for 13/20;
// getters _IOHIDEventGetIntegerValueWithOptions 0x31d22466.. read +0x40/+0x44/+0x48/+0x4c/+0x50 of the
// object, i.e. event +0x20..+0x30). v4 is the same with the 0x14 base.
std::vector<uint8_t> encodeMotion(uint64_t timestamp, Sensor s, float x, float y, float z, bool v6 = false);

// ---- IODataQueue writer (queue.cpp) -----------------------------------------------------------
// Mirrors xnu IODataQueue::enqueue on guest memory at `base` (header + data). Returns false when full.
// *wasEmpty tells the caller to send the data-available notification.
bool queueEnqueue(kern::iokit::UserClientHost& host, uint32_t base, const void* data, uint32_t size,
                  bool* wasEmpty);

// ---- services ---------------------------------------------------------------------------------
struct Config {
    std::function<uint64_t()> clock;  // guest mach_absolute_time; default: host mach_absolute_time
    int width = 640, height = 960;    // pixel space of touch() coordinates
    // Digitizer X/Y units: false = normalized 0..1 (iOS 4 SpringBoard scales by the screen size),
    // true = screen points (iOS 3 SpringBoard rounds them directly, scaled from a 320x480 basis).
    bool touchPoints = false;
    bool v6 = false;                  // iOS 6 serialized IOHIDEvent layout (see encodeDigitizer)
    // Optional executor: when set, injections run inside post() (e.g. on the emulator thread) instead
    // of on the caller's thread. Guest memory is written from wherever the injection runs.
    std::function<void(std::function<void()>)> post;
    bool trace = false;
};

struct Stats {
    uint64_t enqueued = 0, dropped = 0, notified = 0, noClient = 0;
};

class Hid : public std::enable_shared_from_this<Hid> {
public:
    static std::shared_ptr<Hid> create(Config cfg);
    virtual ~Hid() = default;
    // Pixel coordinates (0..width-1, 0..height-1), as host::Display delivers them. Thread safe.
    // The panel changed size (iOS 6 live switch): touch() coordinates are in the new pixel space from now on.
    virtual void setSize(int w, int h) = 0;
    virtual void touch(Phase phase, int x, int y) = 0;
    virtual void touchNormalized(Phase phase, float x, float y) = 0;
    // Multitouch: one digitizer event per call carrying every finger that is down (changed fingers with
    // their masks, unchanged ones with mask 0). touch() is touches({{0, phase, x, y}}). Thread safe.
    virtual void touches(const std::vector<Contact>& changes) = 0;
    virtual void touchesNormalized(std::vector<Contact> changes) = 0;
    virtual void button(Button which, bool down) = 0;
    // One motion sample in the device frame (accel in g, gyro in rad/s, converted to the HID deg/s, compass in µT), sent to every open client of that
    // sensor's service. The host paces it (CoreMotion at 100 Hz on the iPhone). Thread safe.
    virtual void motion(Sensor which, float x, float y, float z) = 0;
    // The guest's ReportInterval for that service in microseconds (IOHIDServiceSetProperty; backboardd sets
    // 100000 = 100 ms on the accelerometer for orientation). 0 (the default, as on real hardware) drops samples; otherwise
    // samples closer together than the interval are dropped.
    virtual void setReportInterval(Sensor which, uint32_t us) = 0;
    virtual Stats stats() const = 0;
};

// One user client per IOServiceOpen on the matching service.
std::unique_ptr<kern::iokit::UserClient> makeTouchscreenClient(const std::shared_ptr<Hid>& h);
std::unique_ptr<kern::iokit::UserClient> makeButtonsClient(const std::shared_ptr<Hid>& h);
std::unique_ptr<kern::iokit::UserClient> makeSensorClient(const std::shared_ptr<Hid>& h, Sensor s);
// The Touch ID sensor's HID service: opens and maps a queue like the others, never reports an event.
std::unique_ptr<kern::iokit::UserClient> makeMesaClient(const std::shared_ptr<Hid>& h);

// Main build only (register.cpp, needs kern/iokit/registry.cpp): register both factories.
void registerUserClients(std::shared_ptr<Hid> h, bool sensors = false, bool compass = false);   // sensors: accel + gyro; compass: magnetometer

}  // namespace hid
