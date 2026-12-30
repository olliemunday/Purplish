// Android: what the rest of the app's core tells the phone's sensors and camera, and asks them. T75.
#pragma once
#include <cstdint>

#include "plat/android/app.h"

namespace sensors_android {

// host::Display::motionWanted (host/display_android.cpp): the guest asks for a sensor (0 accelerometer, 1 gyro,
// 2 compass) every us microseconds, 0: not at all. Safe to call often with the same values; never blocks.
void motion_wanted(int sensor, uint32_t us);

// purplish_app_set_active: false turns off the sensors and closes the camera; true turns on what is still wanted.
void app_active(bool active);

// Bits 0 to 3 and 5 of purplish_app_wanted: what the guest uses now. 0 while the app is not in front.
uint32_t wanted();

// The screen's turn from the device's natural orientation, Display.getRotation(), 0 to 3.
int rotation();

}  // namespace sensors_android

extern "C" {
// For app.h (lead) and the app: Display.getRotation(). 0, right for every phone held upright, until it is called.
PURPLISH_APP void purplish_app_rotation(int quarter_turns);
}
