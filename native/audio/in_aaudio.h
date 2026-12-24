// What the app asks of audio/in_aaudio.cpp.
#pragma once

namespace audio::in {

// The guest records now (purplish_app_wanted bit 4): the app holds RECORD_AUDIO or should ask for it. True from
// the guest starting its input until it stops it, permission or not. Any thread, never blocks.
bool wanted();

}  // namespace audio::in
