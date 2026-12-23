#pragma once
// Speech to text for the portable Siri stand-in (net/siri.cpp). Linux and Android have no recognizer built
// in, so the front end gives one (Android: SpeechRecognizer). Without one, or when it returns no text, Siri
// says it did not catch that, as siri.mm does when recognition is not allowed. Apple builds do not use this
// (net/siri.mm uses the Speech framework).
//   IOSUSER_SIRI_HEARD=<text> or PURPLISH_SIRI_HEARD=<text>   tests: use this text, call no recognizer
#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <vector>

namespace net::siri {
struct Speech {
    std::vector<int16_t> pcm;   // one utterance: 16 kHz, mono, signed 16-bit (8 kHz input is resampled)
    std::string language;       // BCP 47; "en-US", the only language the replies are written in
    // Becomes true when the server stops waiting (15 s). The recognizer should give up then; what it
    // returns afterwards is dropped.
    std::shared_ptr<std::atomic<bool>> cancelled;
};
struct Heard {
    std::string text;    // UTF-8; "" = nothing recognized
    std::string error;   // why there is no text; logged
};
// Called on a thread of its own, one per utterance, so calls can overlap; it may block.
using Recognizer = std::function<Heard(const Speech&)>;
void set_recognizer(Recognizer r);   // thread safe; {} removes it

// Tests only: fixes the choice among easter egg lines. {} restores.
void set_random(std::function<uint32_t(uint32_t below)> r);
}  // namespace net::siri
