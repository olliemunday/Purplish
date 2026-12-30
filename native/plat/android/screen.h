// What app.cpp (app.h's functions) and host/display_android.cpp share, and the hooks for the other files of the app.
#pragma once
#include <cstdint>

#include "host/display.h"

struct ANativeWindow;

namespace purplish_app {

class Renderer {
public:
    // Both return when done: the old window is out of use, or no GL call follows.
    virtual void set_window(ANativeWindow* window) = 0;   // takes a reference of its own; NULL: none
    virtual void set_active(bool active) = 0;
    virtual void set_upscale(bool sharp, float stops) = 0;   // stops: 0 is the sharpest
    virtual void set_framegen(bool on) = 0;                  // a made picture between two frames of a game held to 60 Hz
    virtual void stats(bool& lit, uint64_t& frames, uint64_t& shown) = 0;

protected:
    ~Renderer() = default;
};

// The display registers while it lives; what the app set before is handed to it here.
void attach(Renderer*, const host::DisplayCallbacks&, int width, int height);
void detach(Renderer*);
void resized(int width, int height);

// For the sensors, the microphone and the camera: a motion sample for the guest (dropped before the display exists),
// and purplish_app_wanted's bits (the display itself sets 0..2).
void motion(const host::MotionSample&);
void set_wanted(int bit, bool on);

// entry.cpp: purplish_core_main was called, and returned.
void core_starting();
void core_ended(int status);

}  // namespace purplish_app
