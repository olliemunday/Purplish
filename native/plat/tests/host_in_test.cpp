// audio/host_in.cpp: where captured frames land in the guest's input ring, the two gain paths, stop, and that no
// device leaves silence. Signals: IOSUSER_AUDIO_MIC_TONE and _WAV; built with PURPLISH_SDL also SDL's disk
// recording driver (never a real microphone). Takes about 3 s.
#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <thread>
#include <unistd.h>
#include <vector>

#include "audio/host_out.h"
#include "plat/clock.h"

namespace {

int g_failed = 0, g_checks = 0;
#define CHECK(c, ...) \
    do { \
        g_checks++; \
        if (!(c)) g_failed++, printf("FAIL %s:%d: %s: ", __FILE__, __LINE__, #c), printf(__VA_ARGS__), printf("\n"); \
    } while (0)

constexpr uint32_t kRate = 44100, kRing = 16384;
int16_t g_ring[kRing * 2];
const double kTpf = (double)plat::ns_to_ticks(1000000000) / kRate;

void wait_ms(int ms) { std::this_thread::sleep_for(std::chrono::milliseconds(ms)); }
void start() {
    std::memset(g_ring, 0x55, sizeof g_ring);
    audio::host::capture_start(g_ring, kRing, kRate, plat::ticks(), kTpf);
}
void settle() {   // until the start job has run
    for (int i = 0; i < 500 && audio::host::capture_starting(); i++) wait_ms(2);
    CHECK(!audio::host::capture_starting(), "still starting");
}
int peak() {
    int p = 0;
    for (int16_t v : g_ring) p = std::max(p, std::abs((int)v));
    return p;
}
bool stereo_equal() {
    for (uint32_t i = 0; i < kRing; i++)
        if (g_ring[2 * i] != g_ring[2 * i + 1]) return false;
    return true;
}
void stopped_and_untouched() {
    audio::host::capture_stop();
    std::vector<int16_t> was(g_ring, g_ring + kRing * 2);
    wait_ms(80);
    CHECK(!std::memcmp(was.data(), g_ring, sizeof g_ring), "the ring was written after stop");
}

std::string tmp(const char* name) {
    const char* d = getenv("TMPDIR");
    return std::string(d && *d ? d : "/tmp") + "/host_in_test." + std::to_string(getpid()) + "." + name;
}
void put(const std::string& path, const void* p, size_t n) {
    FILE* f = fopen(path.c_str(), "wb");
    if (!f || fwrite(p, 1, n, f) != n) printf("cannot write %s\n", path.c_str()), exit(2);
    fclose(f);
}

void tone() {
    setenv("IOSUSER_AUDIO_MIC_TONE", "440", 1);
    audio::host::capture_set_boosted_path(true);
    start();
    CHECK(peak() == 0 || audio::host::capture_starting() || peak() <= 801, "old contents left: %d", peak());
    settle();
    wait_ms(150);
    CHECK(peak() > 700 && peak() <= 801, "boosted path: peak %d, want 800 (-20 dB of 8000)", peak());
    CHECK(stereo_equal(), "channels differ");
    stopped_and_untouched();

    audio::host::capture_set_boosted_path(false);
    start();
    settle();
    wait_ms(150);
    CHECK(peak() > 7000 && peak() <= 8001, "plain path: peak %d, want 8000", peak());
    stopped_and_untouched();
    audio::host::capture_set_boosted_path(true);

    start();   // stopped before the source is up: nothing may be written
    audio::host::capture_stop();
    settle();
    wait_ms(100);
    CHECK(peak() == 0, "written after an immediate stop: peak %d", peak());
    unsetenv("IOSUSER_AUDIO_MIC_TONE");
}

void wav() {
    struct {
        char riff[4] = {'R', 'I', 'F', 'F'};
        uint32_t size = 36 + 2000;
        char wave[8] = {'W', 'A', 'V', 'E', 'f', 'm', 't', ' '};
        uint32_t flen = 16;
        uint16_t tag = 1, ch = 1;
        uint32_t rate = 22050, bytes = 44100;
        uint16_t align = 2, bits = 16;
        char data[4] = {'d', 'a', 't', 'a'};
        uint32_t dlen = 2000;
        int16_t s[1000];
    } w;
    for (auto& v : w.s) v = 5000;
    const std::string path = tmp("wav");
    put(path, &w, sizeof w);
    setenv("IOSUSER_AUDIO_MIC_WAV", path.c_str(), 1);
    audio::host::capture_set_boosted_path(false);
    start();
    settle();
    wait_ms(100);
    CHECK(peak() == 0, "a WAV starts with 3 s of silence: peak %d", peak());
    stopped_and_untouched();
    audio::host::capture_set_boosted_path(true);
#ifndef __APPLE__   // broken files are not run on the Mac
    w.rate = 0;
    put(path, &w, sizeof w);
    start();
    settle();
    wait_ms(50);
    stopped_and_untouched();
    put(path, &w, 30);   // cut off inside fmt
    start();
    settle();
    wait_ms(50);
    stopped_and_untouched();
#endif
    unsetenv("IOSUSER_AUDIO_MIC_WAV");
    unlink(path.c_str());
}

void device() {
#ifdef PURPLISH_SDL
    const std::string path = tmp("raw");
    setenv("SDL_AUDIO_DRIVER", "disk", 1);
    setenv("SDL_AUDIO_DISK_INPUT_FILE", path.c_str(), 1);
    setenv("SDL_AUDIO_DISK_OUTPUT_FILE", "/dev/null", 1);
    setenv("IOSUSER_AUDIO_TRACE", "1", 1);
    audio::host::prepare_session();
    // No such file: the driver cannot open, as with no microphone or no permission.
    for (int i = 0; i < 2; i++) {
        start();
        settle();
        wait_ms(50);
        CHECK(peak() == 0, "no device: peak %d", peak());
        stopped_and_untouched();
    }
    std::vector<int16_t> dc(kRate * 8, 10000);   // long enough for any format the driver opens with
    put(path, dc.data(), dc.size() * 2);
    start();
    settle();
    wait_ms(300);
    CHECK(peak() > 900 && peak() <= 1001, "disk recording: peak %d, want 1000 (-20 dB of 10000)", peak());
    CHECK(stereo_equal(), "channels differ");
    stopped_and_untouched();
    unlink(path.c_str());
#else
    start();
    settle();
    wait_ms(50);
    CHECK(peak() == 0, "built without SDL: peak %d", peak());
    stopped_and_untouched();
#endif
}

}  // namespace

int main() {
    unsetenv("IOSUSER_AUDIO_MIC_TONE");
    unsetenv("IOSUSER_AUDIO_MIC_WAV");
    unsetenv("IOSUSER_AUDIO_MIC_GAIN_DB");
    device();
    tone();
    wav();
    printf("host_in_test: %d checks, %d failed\n", g_checks, g_failed);
    return g_failed != 0;
}
