// Android's sensor values in iOS's axes (app.h: purplish_app_motion). No Android headers: the tests run anywhere.
//
// Android counts from the device's natural orientation (x right, y up, z out of the screen) and its accelerometer
// reads the force that holds the device: +9.81 on y when upright. iOS has the same axes on a phone held in portrait,
// counts in g and reads gravity itself: -1 on y. Gyroscope (rad/s) and magnetic field (microtesla) are the same.
#pragma once
#include <cstdint>

namespace sensors_android {

constexpr float kStandardGravity = 9.80665f;

// Turns x and y from the device's natural orientation into the screen's. rotation: Display.getRotation(), 0 to 3.
// 0 on a phone held by a portrait-only app; a tablet whose natural orientation is landscape shows a portrait app
// with 1 or 3, and the guest must feel the window's "up".
inline void turn(int rotation, float v[3]) {
    const float x = v[0], y = v[1];
    switch (rotation & 3) {
    case 1: v[0] = -y; v[1] = x; break;
    case 2: v[0] = -x; v[1] = -y; break;
    case 3: v[0] = y; v[1] = -x; break;
    default: break;
    }
}

// m/s^2 as Android reports it -> g as iOS does.
inline void ios_accel(int rotation, const float in[3], float out[3]) {
    for (int i = 0; i < 3; i++) out[i] = -in[i] / kStandardGravity;
    turn(rotation, out);
}

// Gyroscope and magnetic field: only the screen's turn.
inline void ios_vector(int rotation, const float in[3], float out[3]) {
    for (int i = 0; i < 3; i++) out[i] = in[i];
    turn(rotation, out);
}

// The period a sensor runs at (us) for the period the guest asks for. 0: off. Sensor: 0 accelerometer, 1 gyro,
// 2 compass. The floors are the iPhone app's (host/display_ios.mm).
inline uint32_t sample_period(int sensor, uint32_t us) {
    if (!us) return 0;
    const uint32_t floor = sensor == 2 ? 20000 : 10000;
    return us < floor ? floor : us;
}

}  // namespace sensors_android
