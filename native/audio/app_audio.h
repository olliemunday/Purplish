// The two things the app's library calls (plat/android/app.cpp) on Android's sound devices, audio/out_aaudio.cpp
// and in_aaudio.cpp.
#pragma once

namespace audio::app {

// For purplish_app_wanted bit 4: the guest records now, so the app holds RECORD_AUDIO or should ask for it. True
// from the guest starting its input until it stops it, permission or not. Any thread, never blocks.
bool mic_wanted();

// For purplish_app_set_active. false (the app left the front): when this returns, nothing is played and the
// microphone is closed. The guest carries on: what it plays is taken from it at the same rate and dropped, and
// what it records is silence. true: both come back. Any thread; may take some tens of milliseconds.
void set_active(bool active);

}  // namespace audio::app
