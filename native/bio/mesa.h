// Touch ID (iPhone 5s): stand-in for the Mesa fingerprint sensor driver and the Secure Enclave matcher.
// biometrickitd talks to AppleBiometricServices (AppleMesaSEPDriver) through one struct method ("CMCM"
// command packets) and gets results as IOGeneralInterest messages; this module answers both. There is no
// sepOS: templates are opaque blobs biometrickitd stores itself, and a "finger" is a host input event.
#pragma once

#include <functional>

namespace bio {

// Publishes the Mesa services and their user client (before Registry::load_device_tree). Touch ID devices only.
void register_mesa();

// Host input: a finger on (true) or off (false) the Home button's sensor ring. Any thread. While the guest
// enrolls, each touch is one accepted image; while it waits for a match, a touch matches (see set_finger_known).
// Does nothing when no Touch ID device runs. Returns true when the sensor took the touch: an enrollment image,
// a successful match, or the lift of an enrollment touch.
bool finger(bool on);

// A touch on the Home button from a host UI, where touching and pressing are one gesture. The guest's sensor
// state decides: while it enrolls the touch is only an image; while it matches, a match is the whole action;
// a failed match, and any touch while it waits for nothing, is a Home press (press(true) now, press(false) on
// the lift, so a hold is still Siri). Returns true when the touch went to the sensor only.
bool home_touch(bool down, const std::function<void(bool)>& press);

// Which finger touches: true (default) one the guest enrolled, so a match succeeds; false an unknown one.
void set_finger_known(bool known);

// What the sensor is doing now, for a host UI deciding what a touch on the Home button means.
enum class SensorMode { Off, Idle, Enrolling, Matching };
SensorMode sensor_mode();

}  // namespace bio
