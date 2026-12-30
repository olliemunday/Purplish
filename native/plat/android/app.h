// What the Android app calls in libpurplish.so while the core runs (entry.h starts it). Same meaning as the iPhone
// app's functions in apprt/ios/Bridge.h, but in the :core process only: the UI reaches them through ICore.aidl.
// Every function may be called from any thread, before purplish_core_main has made its display and after it is gone:
// then it keeps the last value (window, active, battery, location, ringer) or does nothing.
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif
#define PURPLISH_APP __attribute__((visibility("default")))

struct ANativeWindow;

// The window the guest's screen is drawn into, scaled to fill it (the app keeps the shape right); NULL: none.
// The core holds its own reference. When this returns, the core no longer draws into the window it had before.
// The same surface may come again as another ANativeWindow: the old EGLSurface goes before the new one is made.
PURPLISH_APP void purplish_app_set_window(struct ANativeWindow* window);

typedef struct { uint64_t id; int32_t phase, x, y; } PurplishTouch;   // 0 began, 1 moved, 2 ended; guest pixels
PURPLISH_APP void purplish_app_touches(const PurplishTouch* t, int n);   // the changed fingers of one event
// 0 home, 1 power, 2 volume up, 3 volume down, 4 ringer (down = ring), 5 Home press with no finger
PURPLISH_APP void purplish_app_button(int button, bool down);

// Any of the three may be NULL. iOS axes: g with gravity in it (upright portrait is about 0,-1,0), rad/s, microtesla.
PURPLISH_APP void purplish_app_motion(const float accel[3], const float gyro[3], const float mag[3]);
PURPLISH_APP void purplish_app_battery(int percent, bool charging, bool external);
PURPLISH_APP void purplish_app_location(double lat, double lon, double accuracy, double alt, double speed, double course);
PURPLISH_APP void purplish_app_location_clear(void);
// Display.getRotation(), 0 to 3: turns the motion sensors and the camera into the window's frame.
PURPLISH_APP void purplish_app_rotation(int quarter_turns);
// Which sensors the guest reads now: bit 0 accelerometer, 1 gyro, 2 compass, 3 location, 4 microphone, 5 camera.
// The app turns the phone's own on, and asks for its permission, only for these.
PURPLISH_APP uint32_t purplish_app_wanted(void);

// false: the app is not in front. Once this returns nothing is drawn and sound out and the microphone are paused, as on
// the iPhone. The guest's GL calls wait only after 30 s away (gles_host_set_app_active), so that a restart or shutdown
// of iOS's own gets through; never while the host has asked iOS to shut down.
PURPLISH_APP void purplish_app_set_active(bool active);
// true: a phone call rings or runs. Sound out and the microphone are paused then too; the picture goes on.
PURPLISH_APP void purplish_app_in_call(bool call);
// A setting that applies at once, at any time; an unknown name or value is ignored.
//   upscale: smooth, low, medium or high (the last three: FSR, by sharpness). At the start: medium.
//   framegen: 1 to show a made picture between two frames of a game that iOS's 120 Hz screen holds to 60.
//   monitor: 1 to have memory, jitUsed and jitSize in the status, else 0.
PURPLISH_APP void purplish_app_set_option(const char* name, const char* value);
PURPLISH_APP void purplish_app_trim_memory(int level);   // ComponentCallbacks2's level

// Siri: what the user said, for the app's speech recognition. _wait blocks until there is something (from the first call
// on Siri has a recognizer) and gives its number; _pcm copies up to n samples (16 kHz, mono) and returns how many there
// are; _heard answers, text "" with the reason; _wanted turns false when Siri has given up on it (15 s).
PURPLISH_APP uint64_t purplish_app_speech_wait(void);
PURPLISH_APP size_t purplish_app_speech_pcm(uint64_t id, int16_t* out, size_t n);
PURPLISH_APP bool purplish_app_speech_wanted(uint64_t id);
PURPLISH_APP void purplish_app_speech_heard(uint64_t id, const char* text, const char* error);

// One JSON object, always whole: {"phase":"starting|booting|running|ended","width":640,"height":1136,"lit":true,
// "frames":123,"presented":120,"wanted":1,"error":""}. Returns its length, or what it needs if n is too small.
PURPLISH_APP size_t purplish_app_status(char* buf, size_t n);

// Called once by the :core process on its start thread, after the boot's overlay is known and before
// purplish_core_main: starts the server that hands apps to the guest and points this overlay's settings at it.
PURPLISH_APP void purplish_app_before_boot(const char* overlay, const char* package, const char* work_dir);
// Queues an IPA for the running guest and takes the file away from path. false: refused, with the reason in why.
PURPLISH_APP bool purplish_app_install_ipa(const char* path, char* why, size_t n);
// How the queue stands, one JSON object: {"waiting":1,"now":"Name of the app","done":3,"failed":1,"last":"Name",
// "error":"why the last one failed, or empty"}. Counts are of this run. Returns as purplish_app_status does.
PURPLISH_APP size_t purplish_app_install_status(char* buf, size_t n);
// 1: asked. force: the host ends the guest without its own shutdown.
PURPLISH_APP int purplish_app_shut_down(bool force);

#ifdef __cplusplus
}
#endif
