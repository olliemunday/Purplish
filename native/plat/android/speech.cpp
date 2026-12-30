// Siri's ears (net/siri_speech.h): each utterance waits here for the app, which gives it to Android's speech
// recognition (Speech.java) and brings the words back. The app asks (app.h speech_*), so nothing calls into Java.
#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <cstring>
#include <deque>
#include <map>
#include <mutex>

#include "net/siri_speech.h"
#include "plat/android/app.h"

namespace {
struct Utterance {
    const net::siri::Speech* speech;   // the recognizer call's, which outlives the entry
    net::siri::Heard heard;
    bool done = false;
};
std::mutex g_mu;
std::condition_variable g_cv;
std::map<uint64_t, Utterance> g_open;
std::deque<uint64_t> g_new;
uint64_t g_last = 0;

net::siri::Heard hear(const net::siri::Speech& s) {
    std::unique_lock<std::mutex> lk(g_mu);
    const uint64_t id = ++g_last;
    Utterance& u = g_open[id];
    u.speech = &s;
    g_new.push_back(id);
    g_cv.notify_all();
    while (!u.done && !s.cancelled->load()) g_cv.wait_for(lk, std::chrono::milliseconds(200));
    net::siri::Heard h = u.done ? std::move(u.heard) : net::siri::Heard{"", "no answer from the app"};
    g_open.erase(id);
    std::erase(g_new, id);
    return h;
}
}  // namespace

extern "C" {
uint64_t purplish_app_speech_wait(void) {
    static const bool hooked = (net::siri::set_recognizer(hear), true);
    (void)hooked;
    std::unique_lock<std::mutex> lk(g_mu);
    g_cv.wait(lk, [] { return !g_new.empty(); });
    const uint64_t id = g_new.front();
    g_new.pop_front();
    return id;
}
size_t purplish_app_speech_pcm(uint64_t id, int16_t* out, size_t n) {
    std::lock_guard<std::mutex> lk(g_mu);
    const auto it = g_open.find(id);
    if (it == g_open.end()) return 0;
    const auto& pcm = it->second.speech->pcm;
    if (out) memcpy(out, pcm.data(), std::min(n, pcm.size()) * sizeof *out);
    return pcm.size();
}
bool purplish_app_speech_wanted(uint64_t id) {
    std::lock_guard<std::mutex> lk(g_mu);
    const auto it = g_open.find(id);
    return it != g_open.end() && !it->second.done && !it->second.speech->cancelled->load();
}
void purplish_app_speech_heard(uint64_t id, const char* text, const char* error) {
    std::lock_guard<std::mutex> lk(g_mu);
    const auto it = g_open.find(id);
    if (it == g_open.end() || it->second.done) return;
    it->second.heard = {text ? text : "", error ? error : ""};
    it->second.done = true;
    g_cv.notify_all();
}
}
