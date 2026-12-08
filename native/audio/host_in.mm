// Host microphone into the guest codec's input ring (see host_out.h). An AudioQueue input converts
// the default input device to the guest rate (16-bit mono); each buffer is written, duplicated to
// stereo, at a write cursor kept kLead frames ahead of the guest clock, so the HAL (which reads
// input a little behind its clock) always finds fresh frames. The cursor follows the buffers it
// writes and is re-anchored when it drifts too far from the clock (start, stalls, host clock drift).
#include <TargetConditionals.h>
#include "audio/host_out.h"

#include <AudioToolbox/AudioToolbox.h>
#include <dispatch/dispatch.h>
#include <mach/mach_time.h>
#if TARGET_OS_IPHONE
#import <AVFoundation/AVFoundation.h>
#endif

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <thread>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <vector>

namespace audio::host {
namespace {

constexpr uint32_t kBufFrames = 512, kBuffers = 4;
constexpr int64_t kLead = 1024, kResync = 4096;   // frames

struct In {
    int16_t* ring = nullptr;
    uint32_t ring_frames = 0;
    uint64_t t0 = 0;
    double ticks_per_frame = 1;
    int64_t cursor = -1;   // next ring position to write; -1 = anchor on the next buffer
    uint64_t frames = 0, loud = 0, resyncs = 0;
};

std::mutex g_in_mu;
AudioQueueRef g_queue = nullptr;
In g_in;
bool g_trace = getenv("IOSUSER_AUDIO_TRACE") != nullptr;
// Host input level -> codec level. The guest's built-in-mic path adds a fixed +20 dB (measured on n41
// Voice Memos: a 2000-amplitude sine records at 20500) to lift the raw codec mic to normal level; a
// host mic is already at normal level, so it is attenuated by that much or speech clips.
// IOSUSER_AUDIO_MIC_GAIN_DB overrides (dB, default -20).
float mic_gain() {
    const char* e = getenv("IOSUSER_AUDIO_MIC_GAIN_DB");
    return std::pow(10.0f, (e ? (float)atof(e) : -20.0f) / 20.0f);
}
const float g_mic_trim = mic_gain();
std::atomic<float> g_mic_gain{g_mic_trim};
std::atomic<int> g_starting{0};   // capture_start()s queued and not yet done

// One buffer of mono frames into the ring at the write cursor (g_in_mu held).
void write_locked(const int16_t* src, uint32_t n) {
    In& s = g_in;
    int64_t now = (int64_t)((double)(mach_absolute_time() - s.t0) / s.ticks_per_frame);
    if (s.cursor < 0 || s.cursor < now || s.cursor - now > kResync) {
        if (s.cursor >= 0) s.resyncs++;
        s.cursor = now + kLead;
    }
    for (uint32_t i = 0; i < n; i++, s.cursor++) {
        int16_t* f = s.ring + 2 * (s.cursor % s.ring_frames);
        f[0] = f[1] = (int16_t)std::max(-32768.0f, std::min(32767.0f, std::lrintf(src[i] * g_mic_gain.load(std::memory_order_relaxed)) * 1.0f));
        if (src[i]) s.loud++;
    }
    s.frames += n;
}

void on_input(void*, AudioQueueRef q, AudioQueueBufferRef b, const AudioTimeStamp*, UInt32, const AudioStreamPacketDescription*) {
    {
        std::lock_guard<std::mutex> g(g_in_mu);
        if (q == g_queue && g_in.ring) write_locked((const int16_t*)b->mAudioData, b->mAudioDataByteSize / 2);
    }
    AudioQueueEnqueueBuffer(q, b, 0, nullptr);
}

// IOSUSER_AUDIO_MIC_TONE=<Hz>[:<amplitude>]: a sine (default amplitude 8000) instead of the microphone
// (headless tests, no mic permission).
std::atomic<bool> g_tone_on{false};
std::thread g_tone;
// IOSUSER_AUDIO_MIC_WAV=<file>: a 16-bit PCM WAV (mono or the first channel; resampled by nearest frame), 3 s of
// silence before and after, repeated while capture runs (headless Siri / dictation tests).
std::vector<int16_t> g_wav;
bool load_wav(const char* path, uint32_t rate) {
    FILE* f = fopen(path, "rb");
    if (!f) return false;
    std::vector<uint8_t> b;
    uint8_t tmp[65536];
    for (size_t n; (n = fread(tmp, 1, sizeof tmp, f)) > 0;) b.insert(b.end(), tmp, tmp + n);
    fclose(f);
    auto u16 = [&](size_t o) { return (uint32_t)b[o] | (uint32_t)b[o + 1] << 8; };
    auto u32 = [&](size_t o) { return u16(o) | u16(o + 2) << 16; };
    if (b.size() < 12 || memcmp(b.data(), "RIFF", 4) || memcmp(b.data() + 8, "WAVE", 4)) return false;
    uint32_t ch = 1, src_rate = rate, bits = 16;
    g_wav.clear();
    for (size_t o = 12; o + 8 <= b.size();) {
        uint32_t len = u32(o + 4);
        if (!memcmp(b.data() + o, "fmt ", 4) && len >= 16) ch = std::max(1u, u16(o + 10)), src_rate = u32(o + 12), bits = u16(o + 22);
        if (!memcmp(b.data() + o, "data", 4) && bits == 16) {
            size_t n = std::min<size_t>(len, b.size() - o - 8) / (2 * ch);
            const size_t out = (size_t)((double)n * rate / src_rate);
            for (size_t i = 0; i < out; i++) {
                size_t k = (size_t)((double)i * src_rate / rate);
                g_wav.push_back((int16_t)u16(o + 8 + k * 2 * ch));
            }
        }
        o += 8 + len + (len & 1);
    }
    return !g_wav.empty();
}
void tone_loop(double hz, double amp, uint32_t rate) {
    int16_t buf[kBufFrames];
    double ph = 0;
    const uint64_t lead = rate * 3;
    auto t0 = std::chrono::steady_clock::now();
    for (uint64_t made = 0; g_tone_on; made += kBufFrames) {   // paced by the clock, like a capture device
        for (uint32_t i = 0; i < kBufFrames; i++, ph += 2 * M_PI * hz / rate)
            if (!g_wav.empty()) {
                uint64_t k = made + i;
                const uint64_t period = lead + g_wav.size() + rate * 3, j = k % period;   // repeats: the guest may listen late
                buf[i] = j >= lead && j - lead < g_wav.size() ? g_wav[j - lead] : 0;   // level as from a host mic
            } else
                buf[i] = (int16_t)(amp * std::sin(ph));
        {
            std::lock_guard<std::mutex> g(g_in_mu);
            if (g_in.ring) write_locked(buf, kBufFrames);
        }
        std::this_thread::sleep_until(t0 + std::chrono::microseconds((made + kBufFrames) * 1000000 / rate));
    }
}

void stop_locked() {
    if (g_tone_on.exchange(false)) {
        g_in_mu.unlock();
        g_tone.join();
        g_in_mu.lock();
        if (g_trace) fprintf(stderr, "[audio] mic: tone stop, %llu frames, %llu resyncs\n", (unsigned long long)g_in.frames, (unsigned long long)g_in.resyncs);
        g_in = In{};
    }
    AudioQueueRef q = g_queue;
    g_queue = nullptr;
    if (q) {
        if (g_trace)
            fprintf(stderr, "[audio] mic: stop, %llu frames, %llu non-silent, %llu resyncs\n", (unsigned long long)g_in.frames,
                    (unsigned long long)g_in.loud, (unsigned long long)g_in.resyncs);
        g_in = In{};
        g_in_mu.unlock();   // the callback takes g_in_mu; AudioQueueStop(sync) waits for it
        AudioQueueStop(q, true);
        AudioQueueDispose(q, true);
        g_in_mu.lock();
    }
    // The audio session stays in PlayAndRecord (iOS): switching it back rerouted the running output unit, and the
    // switch on the next start clipped the sound playing then (Siri's listening chime).
}

}  // namespace

namespace {
void start_now(int16_t* ring, uint32_t ring_frames, uint32_t rate, uint64_t t0, double ticks_per_frame) {
    std::lock_guard<std::mutex> g(g_in_mu);
    stop_locked();
    if (const char* w = getenv("IOSUSER_AUDIO_MIC_WAV"); w && load_wav(w, rate)) {
        g_in = In{ring, ring_frames, t0, ticks_per_frame};
        g_tone_on = true;
        g_tone = std::thread(tone_loop, 0.0, 0.0, rate);
        if (g_trace) fprintf(stderr, "[audio] mic: %s, %zu frames\n", w, g_wav.size());
        return;
    }
    if (const char* t = getenv("IOSUSER_AUDIO_MIC_TONE")) {
        g_in = In{ring, ring_frames, t0, ticks_per_frame};
        g_tone_on = true;
        const char* c = strchr(t, ':');
        g_tone = std::thread(tone_loop, atof(t) > 0 ? atof(t) : 440.0, c && atof(c + 1) > 0 ? atof(c + 1) : 8000.0, rate);
        if (g_trace) fprintf(stderr, "[audio] mic: test tone %s Hz\n", t);
        return;
    }
#if TARGET_OS_IPHONE
    // Input needs PlayAndRecord; keep sound on the speaker (not the receiver), mixable, and Bluetooth
    // headphones on A2DP (HFP would drop output quality for the whole app).
    AVAudioSession* av = [AVAudioSession sharedInstance];
    NSError* err = nil;
    if (![av.category isEqualToString:AVAudioSessionCategoryPlayAndRecord] && ![av setCategory:AVAudioSessionCategoryPlayAndRecord
              withOptions:AVAudioSessionCategoryOptionDefaultToSpeaker | AVAudioSessionCategoryOptionMixWithOthers |
                          AVAudioSessionCategoryOptionAllowBluetoothA2DP
                    error:&err])
        fprintf(stderr, "[audio] mic: PlayAndRecord failed: %s\n", err.localizedDescription.UTF8String);
    if (@available(iOS 13.0, *)) [av setAllowHapticsAndSystemSoundsDuringRecording:YES error:nil];
    [av setActive:YES error:nil];
#endif
    AudioStreamBasicDescription f{};
    f.mSampleRate = rate;
    f.mFormatID = kAudioFormatLinearPCM;
    f.mFormatFlags = kAudioFormatFlagIsSignedInteger | kAudioFormatFlagIsPacked;
    f.mBytesPerPacket = f.mBytesPerFrame = 2;
    f.mFramesPerPacket = 1;
    f.mChannelsPerFrame = 1;
    f.mBitsPerChannel = 16;
    AudioQueueRef q = nullptr;
    OSStatus e = AudioQueueNewInput(&f, on_input, nullptr, nullptr, nullptr, 0, &q);
    for (uint32_t i = 0; !e && i < kBuffers; i++) {
        AudioQueueBufferRef b = nullptr;
        e = AudioQueueAllocateBuffer(q, kBufFrames * 2, &b);
        if (!e) e = AudioQueueEnqueueBuffer(q, b, 0, nullptr);
    }
    g_in = In{ring, ring_frames, t0, ticks_per_frame};
    g_queue = q;
    if (!e) e = AudioQueueStart(q, nullptr);
    if (e) {
        fprintf(stderr, "[audio] mic: input queue failed (%d); the guest records silence\n", (int)e);
        stop_locked();
        return;
    }
    if (g_trace) fprintf(stderr, "[audio] mic: start at %u Hz\n", rate);
}

// Host mic start/stop run here, in order, off the caller's thread: the codec's start-I/O handler runs inside a
// guest IOKit call with the registry lock held, and switching the audio session (iOS) plus starting an input
// queue takes 100+ ms, which stalled every guest IOKit user (framebuffer, HID) as Siri started listening.
dispatch_queue_t mic_queue() {
    static dispatch_queue_t q = dispatch_queue_create("purplish.mic", dispatch_queue_attr_make_with_qos_class(
        DISPATCH_QUEUE_SERIAL, QOS_CLASS_USER_INITIATED, 0));
    return q;
}
}  // namespace

void capture_start(int16_t* ring, uint32_t ring_frames, uint32_t rate, uint64_t t0, double ticks_per_frame) {
    memset(ring, 0, (size_t)ring_frames * 4);   // silence until the host mic's first buffer
    g_starting++;
    dispatch_async(mic_queue(), ^{
        uint64_t a = mach_absolute_time();
        start_now(ring, ring_frames, rate, t0, ticks_per_frame);
        g_starting--;
        if (g_trace) {
            mach_timebase_info_data_t tb;
            mach_timebase_info(&tb);
            fprintf(stderr, "[audio] mic: host start took %.1f ms\n", (double)(mach_absolute_time() - a) * tb.numer / tb.denom / 1e6);
        }
    });
}

bool capture_starting() { return g_starting.load() > 0; }

void prepare_session() {
#if TARGET_OS_IPHONE
    AVAudioSession* av = [AVAudioSession sharedInstance];
    if ([av.category isEqualToString:AVAudioSessionCategoryPlayAndRecord]) return;
    NSError* err = nil;
    if (![av setCategory:AVAudioSessionCategoryPlayAndRecord
              withOptions:AVAudioSessionCategoryOptionDefaultToSpeaker | AVAudioSessionCategoryOptionMixWithOthers |
                          AVAudioSessionCategoryOptionAllowBluetoothA2DP
                    error:&err])
        fprintf(stderr, "[audio] session: PlayAndRecord failed: %s\n", err.localizedDescription.UTF8String);
    // iOS mutes haptics while a session records: the Home button's tap feedback went away once Siri had the mic.
    if (@available(iOS 13.0, *)) [av setAllowHapticsAndSystemSoundsDuringRecording:YES error:nil];
    [av setActive:YES error:nil];
#endif
}

void capture_set_boosted_path(bool boosted) {
    g_mic_gain = boosted ? g_mic_trim : 1.0f;
    if (g_trace) fprintf(stderr, "[audio] mic: %s path, feed gain %.2f\n", boosted ? "boosted" : "flat", g_mic_gain.load());
}

void capture_stop() {
    dispatch_async(mic_queue(), ^{
        std::lock_guard<std::mutex> g(g_in_mu);
        stop_locked();
    });
}

}  // namespace audio::host
