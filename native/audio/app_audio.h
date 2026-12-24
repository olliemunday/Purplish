// What Android's sound devices (out_aaudio.cpp, in_aaudio.cpp) have to do with the app (plat/android/app.cpp).
// The other way, in_aaudio.cpp keeps purplish_app_wanted bit 4 set while the guest records
// (purplish_app::set_wanted), permission or not, so that the app can ask for RECORD_AUDIO.
#pragma once

// app.cpp calls it from purplish_app_set_active. false (the app left the front): when this returns, nothing is
// played and the microphone is closed. The guest carries on: what it plays is taken from it at the same rate and
// dropped, and what it records is silence. true: both come back. Any thread; may take some tens of milliseconds.
extern "C" void purplish_audio_set_active(bool active);
