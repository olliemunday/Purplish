// Host location for the guest's locationd (iOS 6.1.3). locationd has a development NMEA provider
// (CLNmeaLocationProvider): when its preference NmeaDeviceName (com.apple.locationd, mobile's domain) names a
// device, it reads $GPGGA/$GPRMC sentences from it and reports them as GPS fixes to every CoreLocation client.
// kern/seed.cpp points that preference at kDevice; opening kDevice gives the guest one end of a stream socket
// pair and a host thread writes the current fix to it once a second. With no fix it writes nothing (no GPS).
// The host sets the fix: the iPhone and Mac apps from their own CoreLocation, the CLI from
// PURPLISH_LOCATION=<lat>,<lon>[,<accuracy m>] (Mac: IOSUSER_LOCATION).
#pragma once
#include <cmath>
#include <string>

namespace kern { class Kernel; struct Ret; }

namespace gps {
constexpr const char* kDevice = "/dev/tty.purplish-gps";
struct Fix {
    double lat = 0, lon = 0;
    double alt = 0;          // m above sea level
    double accuracy = 10;    // horizontal, m (sent as HDOP = accuracy / 5)
    double speed = -1;       // m/s, < 0 unknown
    double course = -1;      // degrees, < 0 unknown
};
// A place on Earth. Anything else is refused (the host's input is not trusted); set_fix also drops impossible
// accuracy, altitude, speed and course values.
inline bool valid(const Fix& f) { return std::fabs(f.lat) <= 90 && std::fabs(f.lon) <= 180; }   // false for NaN
// The embedding API (host/api.cpp) sets the fix through this, so that it does not link the kernel side in:
// gps.cpp fills it in. nullptr clears the fix.
inline void (*api_fix)(const Fix*) = nullptr;
void set_fix(const Fix& f);
void clear_fix();
bool has_fix();
bool get_fix(Fix& out);   // false with no fix
// Called once, on the first open of kDevice (host apps start CoreLocation here; host/location.mm).
void set_host_start(void (*fn)());
// True while the guest has kDevice open: the Android app runs the phone's location only then.
bool in_use();
// sys_open: kDevice -> a socket fed with NMEA. Returns true when handled.
bool open_hook(kern::Kernel& k, const std::string& guest_path, int flags, kern::Ret& r);
}  // namespace gps
