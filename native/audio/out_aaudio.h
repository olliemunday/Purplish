// What audio/out_aaudio.cpp counts, for its log and its test (plat/tests/aaudio_test.cpp).
#pragma once
#include <cstdint>

namespace audio::out {

struct AAudioStats {
    uint64_t callbacks, frames;   // data callbacks and the frames they asked for, since the process started
    uint64_t underruns;           // AAudioStream_getXRunCount, over every stream
    uint64_t late;                // callbacks that came more than a whole buffer after the one before
    uint64_t opens, lost;         // streams opened; streams the device took away (route change, audio server)
    uint64_t restarts;            // times the clock had run too far ahead and started again
    uint64_t unstamped;           // callbacks timed without AAudioStream_getTimestamp
    int64_t lead_min_ns, lead_max_ns;   // due time less the callback's time, since the last start
    bool low_latency;             // the stream open now got that mode
};
AAudioStats aaudio_stats();

}  // namespace audio::out
