// What audio/out_aaudio.cpp and audio/in_aaudio.cpp share: the callbacks' way to their device, waiting for a
// stream to change state, and the app being out of the front (purplish_audio_set_active).
#pragma once
#include <aaudio/AAudio.h>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <mutex>
#include <thread>

namespace audio::out {
void aaudio_apply_active();   // every open device follows aaudio::g_suspended
}
namespace audio::in {
void aaudio_apply_active();
}

namespace audio::aaudio {

inline std::atomic<bool> g_suspended{false};   // the app is not in front

// A stream's user data. AAudio can call the error callback late, even after the stream was closed, so this is
// never freed (a few bytes for each stream ever opened).
template <class T>
struct Link {
    std::atomic<T*> dev;
    const uint64_t gen;   // which of the device's streams
    Link(T* d, uint64_t g) : dev(d), gen(g) {}
};
inline std::mutex g_link_mu;   // held over an error callback's use of its device, and while one is taken away

// Data callbacks running now. Device code closes the gate (`live`), then drain() waits for the ones inside.
class Gate {
public:
    std::atomic<bool> live{false};
    // In the callback: true when it may use the device. Every enter() takes a leave().
    bool enter() {
        inside_.fetch_add(1);
        return live.load();
    }
    void leave() { inside_.fetch_sub(1); }
    // No callback that entered before this returns is still running, and later ones are told no.
    void drain() {
        live.store(false);
        while (inside_.load()) std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }

private:
    std::atomic<int> inside_{0};
};

// Waits (at most a second) for `s` to be in `want`; gives up on a stream that is gone.
inline void wait_for(AAudioStream* s, aaudio_stream_state_t want) {
    aaudio_stream_state_t now = AAudioStream_getState(s);
    for (int i = 0; i < 10 && now != want && now != AAUDIO_STREAM_STATE_DISCONNECTED && now != AAUDIO_STREAM_STATE_CLOSED; i++) {
        aaudio_stream_state_t next = now;
        const aaudio_result_t r = AAudioStream_waitForStateChange(s, now, &next, 100000000);
        if (r != AAUDIO_OK && r != AAUDIO_ERROR_TIMEOUT) break;
        now = next;
    }
}

}  // namespace audio::aaudio
