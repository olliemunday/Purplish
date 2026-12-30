// iOS 6 codec for mediaserverd's VirtualAudio HAL plug-in (see audio.h). The 10B329 device is
// AppleCS42L61Audio (DeviceTree arm-io/i2c0/audio0 "audio-control,cs42l61", data on
// i2s0/audio0). It is published as an IOAudio2Device whose registry properties describe the
// streams and controls (keys from CoreAudio's IOAudio2 strings, shapes from a live IOAudio2Device
// on a Mac). User-client protocol, as CoreAudio's IOAudio2 code uses it (10B329):
//   sel 0 / 1          start / stop I/O (no arguments)
//   sel 2 (id, value)  set a control's value -> value
//   sel 3 (32-byte entry) commit a configuration change announced with 'conf' (below)
//   sel 5 (stream, fmt) request a stream format: u64 rate (32.32 fixed), u32 format ID, u32 flags,
//                      u32 bytes/packet, frames/packet, bytes/frame, channels, bits
//   sel 6 (stream, on) enable a stream
//   notifications      on the port IOConnectSetNotificationPort(type 0) gave: 24-byte header,
//                      u32 reference (echo of the HAL's), u32 count, count x 32-byte entries
//                      {u32 object (0 = device), fourcc type, 3 x u32 args} (CoreAudio callback
//                      0x30e5aca8). Device types: 'conf' (HAL stops I/O, calls sel 3 with the
//                      entry, re-reads the registry, posts the format properties, restarts),
//                      'goin', 'halt', 'prop' (selector, scope, element). Control types (object = control
//                      ID): 'cval' (HAL re-reads that control from the registry), 'rcng', 'prop'.
//   mapMemory 0        status block: u64 sample time, u64 host time, u64 seed (the zero
//                      timestamp GetZeroTimeStamp reads, CoreAudio 0x30e63e50); at >= 40 bytes
//                      the HAL stores u64 input / output positions at +24 / +32
//   mapMemory 0x10000000 | stream ID   that stream's ring: kRingFrames frames, 16-bit stereo
// While I/O runs a clock thread publishes one zero timestamp per ring wrap at kRate; the HAL
// then writes output that host_out.cpp plays from the ring. Registry "is running" follows
// start/stop. (An IOGeneralInterest kIOMessageServicePropertyChange made the HAL tear the device
// down, so none is sent; the HAL only needs the timestamps to move.)
#include "plat/clock.h"
#include "plat/thread.h"
#ifndef __APPLE__
#include "plat/platform.h"
#endif
#include "audio/audio.h"
#include "profile/profile.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <memory>
#include <mutex>
#include <pthread.h>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "audio/host_out.h"
#include "kern/host_time.h"
#include "kern/host_vm.h"
#include "kern/iokit/registry.h"
#include "kern/iokit/user_client.h"

namespace audio {
namespace {

using kern::iokit::UserClient;
using kern::iokit::UserClientHost;

constexpr uint32_t kRate = 44100;
constexpr uint32_t kRingFrames = 16384;   // "io buffer frame size"
constexpr uint32_t kOutStream = 200, kInStream = 100;
constexpr uint32_t kStatusBytes = 16384;  // one page; the HAL wants >= 24
constexpr uint32_t kRingBytes = kRingFrames * 4;
constexpr uint32_t kFlagsMixable = 0xc, kFlagsNonMixable = 0x4c;   // lpcm format flags (see format())
bool g_trace = getenv("IOSUSER_AUDIO_TRACE") != nullptr;

constexpr uint32_t fourcc(const char* s) { return (uint32_t)s[0] << 24 | (uint32_t)s[1] << 16 | (uint32_t)s[2] << 8 | (uint32_t)s[3]; }

// Controls published in the registry (device_props fills it): ID -> what it is, plus its value.
// dev = the device's first control ID: kCodecDev for "Codec", 500, 600, ... for Device::audio_extra.
constexpr uint32_t kCodecDev = 300, kExtraDev = 500, kDevIds = 100;
struct Control { uint32_t cls, scope, element, value, dev; };
std::mutex g_ctl_mu;
std::map<uint32_t, Control> g_controls;
std::atomic<uint32_t> g_play_dev{kCodecDev};   // device whose I/O host_out plays (one at a time)
uint32_t dev_of(uint32_t control_id) { return control_id < kExtraDev ? kCodecDev : control_id / kDevIds * kDevIds; }

// The iPod touch 1G has no speaker (only a beeper). Under iPhone OS 3 an unplugged jack leaves the fixed-level dock line out
// as its only route, where the volume buttons do nothing. So its headphones are plugged in ('jack' in device_props).
bool phones_plugged_in() { return !strcmp(profile::dev().id, "n45ap") && profile::os().version[0] == '3'; }

// Output gain of a device. The codec: the master (element 0) volume times the loudest unmuted
// output element (1 headphones, 2 line out, 3 receiver, 4 speaker; VirtualAudio routes by
// muting the others). Another device (N41 Speaker amp): its master volume and mute. Volumes are
// 0..100 steps over -64..0 dB, 0 = silent.
float output_gain(uint32_t dev = g_play_dev) {
    std::lock_guard<std::mutex> g(g_ctl_mu);
    uint32_t vol[5] = {}, mute[5] = {1, 1, 1, 1, 1};
    bool dmut = false;
    auto lin = [](uint32_t v) { return v == 0 ? 0.0f : std::pow(10.0f, (-64.0f + 0.64f * std::min(v, 100u)) / 20.0f); };
    if (dev != kCodecDev) {
        for (auto& [id, c] : g_controls) {
            if (c.scope != fourcc("outp") || c.dev != dev) continue;
            if (c.cls == fourcc("dmut")) dmut = c.value != 0;
            if (c.element == 0 && c.cls == fourcc("vlme")) vol[0] = c.value;
            if (c.element == 0 && c.cls == fourcc("mute")) mute[0] = c.value;
        }
        return dmut || mute[0] ? 0 : lin(vol[0]);
    }
    for (auto& [id, c] : g_controls) {
        if (c.scope != fourcc("outp") || c.dev != kCodecDev) continue;
        if (c.cls == fourcc("dmut")) dmut = c.value != 0;
        if (c.element > 4) continue;
        if (c.cls == fourcc("vlme")) vol[c.element] = c.value;
        if (c.cls == fourcc("mute")) mute[c.element] = c.value;
    }
    // Only the headphones' own volume counts here: the N45 route handler never sets the master, leaves elements 3 and 4 (parts
    // this iPod lacks) unmuted, and keeps the line out at 100. Its volume bar tops out at step 64 (-23 dB): play that as 0 dB.
    if (phones_plugged_in()) return dmut || mute[1] ? 0 : lin(std::min(vol[1], 64u)) / lin(64);
    uint32_t best = 0;
    bool any = false;
    for (int e = 1; e <= 4; e++)
        if (!mute[e]) any = true, best = std::max(best, vol[e]);
    if (dmut || mute[0] || !any) return 0;
    return lin(vol[0]) * lin(best);
}

std::string streams_xml(uint32_t id, uint32_t flags);
std::map<std::string, uint32_t> g_first_id;   // service class -> its first control ID (register_ios6)

// UID of the codec device. The WM8758 name in the 2G / iPod touch 1G rows is the iPhone OS 1.x (MeCCA) one; VirtualAudio
// (2.x+) builds a PhysicalDevice only for "Codec" on these boards, else mediaserverd has no routes and no sound.
const char* codec_uid() { return profile::os().version[0] == '1' && profile::os().version[1] == '.' ? profile::dev().audio_uid : "Codec"; }

// Device::audio_codec_dsrc on iOS 4 and later. iPhone OS 2 / 3 VirtualAudio gets its own codec 'inpt' list
// (register_ios6) and input gain controls (device_props).
const char* codec_mics() {
    const char* v = profile::os().version;
    if (v[1] == '.' && (v[0] == '1' || v[0] == '2' || v[0] == '3')) return nullptr;
    return profile::dev().audio_codec_dsrc;
}

struct CodecClient : UserClient {
    std::string cls;
    CodecClient(std::string c, uint32_t t) : cls(std::move(c)) {
        if (g_trace) fprintf(stderr, "[audio] %s %p open type %u\n", cls.c_str(), (void*)this, t);
        // iPhone OS 1.x starts I/O on "Baseband Output" without setting any of its controls first: gain follows
        // that device, not the Wolfson MeCCA mutes. (Later releases keep the sel 2 rule below.)
        if (profile::os().version[0] == '1' && profile::os().version[1] == '.' && g_first_id.count(cls)) dev = g_first_id[cls];
        if (host_enabled()) audio::host::open(kRate);
    }
    static bool host_enabled() {
        const char* h = getenv("IOSUSER_AUDIO_HOST");
        return !h || strcmp(h, "0") != 0;
    }
    ~CodecClient() override { stop_io(); }   // blocks stay allocated: guest mappings may outlive us

    // Notifications to the HAL (see the header comment).
    std::atomic<uint32_t> notify_ref{0};
    std::atomic<bool> notify_set{false};
    void setNotificationPort(uint32_t type, uint32_t reference) override {
        if (type != 0) return;
        notify_ref = reference;
        notify_set = true;
        if (g_trace) fprintf(stderr, "[audio] notification port set, reference 0x%x\n", reference);
    }
    struct Note { uint32_t object, type, a0, a1, a2; };
    void notify(std::initializer_list<Note> notes) {
        if (g_trace) fprintf(stderr, "[audio] %p notify %zu (port %s)\n", (void*)this, notes.size(), notify_set ? "set" : "none");
        if (!notify_set || !host || !host->send_async) return;
        std::vector<uint32_t> b{notify_ref.load(), (uint32_t)notes.size()};
        for (const Note& n : notes) b.insert(b.end(), {n.object, n.type, n.a0, n.a1, n.a2, 0, 0, 0});
        host->send_async(0, 0, b.data(), b.size() * 4);
    }
    std::atomic<bool> in_stream_on{false};   // sel 6 (kInStream, on)
    // Stream format change requested with sel 5, applied when the HAL commits it with sel 3.
    std::mutex fmt_mu;
    std::map<uint32_t, uint32_t> pending_flags;   // stream ID -> lpcm flags

    int externalMethod(uint32_t sel, const uint64_t* in, uint32_t nin, const void* sin, size_t sinN, uint64_t* out, uint32_t* nout, void*,
                       size_t* soutN) override {
        *soutN = 0;
        uint32_t want = *nout;
        *nout = 0;
        if (sel == 2 && nin >= 2) {   // set control value (control ID, value) -> value
            {
                std::lock_guard<std::mutex> g(g_ctl_mu);
                auto it = g_controls.find((uint32_t)in[0]);
                if (it != g_controls.end()) {
                    it->second.value = (uint32_t)in[1];
                    if (it->second.cls == fourcc("dsrc") && it->second.scope == fourcc("inpt") && it->second.dev == kCodecDev) {
                        audio::host::capture_set_boosted_path(in[1] == fourcc("imic"));
                    }
                }
            }
            dev = dev_of((uint32_t)in[0]);   // which device this connection drives
            float gain = output_gain();
            audio::host::set_gain(gain);
            if (g_trace) fprintf(stderr, "[audio] control %llu = %llu -> gain %.3f\n", (unsigned long long)in[0], (unsigned long long)in[1], gain);
            if (want >= 1) out[0] = in[1], *nout = 1;
        } else if (sel == 8 && nin == 0 && sin && sinN >= 8 && sinN % 4 == 0) {
            // Set a multi-selector's values (struct: u32 control ID, then the selected item IDs): N41's 'inpt'
            // DataSource when AVVoiceController (Siri) turns on the smic + fmic pair. The first item becomes current.
            const uint32_t* w = (const uint32_t*)sin;
            bool codec_inpt = false;
            {
                std::lock_guard<std::mutex> g(g_ctl_mu);
                auto it = g_controls.find(w[0]);
                if (it != g_controls.end()) {
                    it->second.value = w[1];
                    codec_inpt = it->second.cls == fourcc("dsrc") && it->second.scope == fourcc("inpt") && it->second.dev == kCodecDev;
                }
            }
            if (codec_inpt) audio::host::capture_set_boosted_path(sinN == 8 && w[1] == fourcc("imic"));
            // The HAL (HALPropertySynchronizer) then waits up to 2 s for the control's value to change: store the
            // selection in the registry's "controls" entry (this call holds the registry lock) and say so.
            if (const kern::iokit::Value* cs = host && host->get_property_held ? host->get_property_held("controls") : nullptr)
                for (const auto& c : cs->array) {
                    const kern::iokit::Value* idv = c ? c->get("control ID") : nullptr;
                    if (!idv || idv->num != w[0]) continue;
                    auto arr = std::make_shared<kern::iokit::Value>();
                    arr->kind = kern::iokit::Value::Array;
                    for (size_t i = 1; i < sinN / 4; i++) arr->array.push_back(kern::iokit::Value::n(w[i]));
                    for (auto& [k, v] : c->dict)
                        if (k == "value") v = arr;
                }
            // After this call returns: a notice that arrives while the HAL is still in its set call is missed.
            std::thread([this, id = w[0]] {
                std::this_thread::sleep_for(std::chrono::milliseconds(20));
                notify({{id, fourcc("cval"), 0, 0, 0}});
            }).detach();
            if (g_trace) {
                fprintf(stderr, "[audio] control %u = {", w[0]);
                for (size_t i = 1; i < sinN / 4; i++) {
                    char n[5] = {char(w[i] >> 24), char(w[i] >> 16), char(w[i] >> 8), char(w[i]), 0};
                    fprintf(stderr, "%s'%s'", i > 1 ? ", " : "", n);
                }
                fprintf(stderr, "}\n");
            }
        } else if ((sel == 0 || sel == 1) && nin == 0) {
            if (sel == 0) {
                // Device::audio_codec_records (N41 plays through the Speaker amp): I/O on the codec means recording,
                // so feed it the host microphone. Elsewhere only when the HAL enabled the input stream (sel 6): it
                // turns it off for playback-only I/O.
                const kern::iokit::Value* uid = host && host->get_property_held ? host->get_property_held("device UID") : nullptr;
                const bool codec = codec_mics() && uid && uid->str == codec_uid();
                start_io(codec && (profile::dev().audio_codec_records || in_stream_on));
            } else {
                stop_io();
            }
            // set_property takes the registry lock this handler call already holds.
            UserClientHost* h = host;
            bool run = sel == 0;
            std::thread([h, run] { h->set_property("is running", run ? "<true/>" : "<false/>"); }).detach();
            // iPhone OS 1.x HAL caches "is running" (IOA2_Device::IsHWRunning, +0x108) and only changes it on
            // 'goin' / 'halt' (HandleDeviceNotification); its IO thread spins until the device says it runs. iPhone OS 2.x
            // likewise (IOA2_HWDevice +0x1b8, set only by ConnectionNotificationPortCallBack; StartIOCycleTimingServices waits).
            if ((profile::os().version[0] == '1' || profile::os().version[0] == '2') && profile::os().version[1] == '.') notify({{0, fourcc(run ? "goin" : "halt"), 0, 0, 0}});
        } else if (sel == 5 && nin == 1) {
            // Request a stream format (VirtualAudio's 'sfmt'). Like the real driver, nothing changes
            // yet: the device announces a configuration change ('conf'), and the HAL stops I/O and
            // commits it with sel 3, then re-reads the registry and tells its clients.
            uint32_t flags = kFlagsMixable;
            if (sin && sinN >= 40) {
                uint64_t rate_fx;
                uint32_t w[8];
                memcpy(&rate_fx, sin, 8);
                memcpy(w, (const uint8_t*)sin + 8, 32);
                flags = w[1];
                if (g_trace)
                    fprintf(stderr, "[audio] stream %llu format: %.0f Hz '%c%c%c%c' flags 0x%x, %u B/packet, %u frames/packet, %u B/frame, %u ch, %u bit\n",
                            (unsigned long long)in[0], rate_fx / 4294967296.0, w[0] >> 24, w[0] >> 16 & 0xff, w[0] >> 8 & 0xff, w[0] & 0xff, w[1], w[2], w[3],
                            w[4], w[5], w[6]);
            } else {
                fprintf(stderr, "[audio] sel 5 (%llu): %zu struct bytes\n", (unsigned long long)in[0], sinN);
            }
            if (flags != kFlagsMixable && flags != kFlagsNonMixable) flags = kFlagsMixable;
            uint32_t id = (uint32_t)in[0];
            if (id == kOutStream || id == kInStream) {
                if (notify_set) {
                    {
                        std::lock_guard<std::mutex> g(fmt_mu);
                        pending_flags[id] = flags;
                    }
                    notify({{0, fourcc("conf"), id, flags, 0}});
                } else {   // no notification port: nobody would commit it, so apply it now
                    host->set_property_held(id == kOutStream ? "output streams" : "input streams", streams_xml(id, flags));
                }
            }
        } else if (sel == 3) {
            // Commit the configuration change a 'conf' announced (struct = that 32-byte entry).
            // Update the registry now: the HAL re-reads it as soon as this call returns.
            std::map<uint32_t, uint32_t> todo;
            {
                std::lock_guard<std::mutex> g(fmt_mu);
                todo.swap(pending_flags);
            }
            for (auto& [id, flags] : todo)
                host->set_property_held(id == kOutStream ? "output streams" : "input streams", streams_xml(id, flags));
            if (g_trace) fprintf(stderr, "[audio] sel 3: committed %zu stream format(s)\n", todo.size());
        } else if (sel == 4 && nin == 0 && sin && sinN == 8) {
            // Set the nominal sample rate (32.32 fixed point; the 1.x HAL sends it before starting I/O).
            // The device runs at kRate only, which the HAL asks for.
            uint64_t rate_fx;
            memcpy(&rate_fx, sin, 8);
            if (rate_fx >> 32 != kRate) return kern::iokit::kIOReturnUnsupported;
        } else if (sel == 6 && nin == 2) {
            // stream on/off: both rings always exist; the input stream's state says whether I/O records
            if (in[0] == kInStream) in_stream_on = in[1] != 0;
        } else {
            fprintf(stderr, "[audio] %s: unsupported selector %u, scalars [", cls.c_str(), sel);
            for (uint32_t i = 0; i < nin; i++) fprintf(stderr, "%s0x%llx", i ? " " : "", (unsigned long long)in[i]);
            fprintf(stderr, "], struct %zu bytes, %u scalars / %zu bytes out wanted\n", sinN, want, *soutN);
            if (sin && sinN) fprintf(stderr, "[audio]   %.*s\n", (int)std::min<size_t>(sinN, 2000), (const char*)sin);
            if (sin && sinN && sinN <= 64) {
                fprintf(stderr, "[audio]   hex");
                for (size_t i = 0; i < sinN; i++) fprintf(stderr, " %02x", ((const uint8_t*)sin)[i]);
                fprintf(stderr, "\n");
            }
            return kern::iokit::kIOReturnUnsupported;
        }
        if (g_trace && sel != 2) fprintf(stderr, "[audio] %p sel %u%s\n", (void*)this, sel, nin == 2 ? (" (" + std::to_string(in[0]) + ", " + std::to_string(in[1]) + ")").c_str() : "");
        return kern::iokit::kIOReturnSuccess;
    }

    // Shared blocks by memory type (zeroed, 16K-aligned host memory mapped into the guest).
    std::mutex blocks_mu;
    std::map<uint32_t, void*> blocks;
    static uint32_t block_size(uint32_t t) { return t == 0 ? kStatusBytes : kRingBytes; }
    void* block(uint32_t t) {
        std::lock_guard<std::mutex> g(blocks_mu);
        void*& b = blocks[t];
        if (!b && mirrored(t)) b = mirrored_ring();
#ifdef __APPLE__
        if (!b) b = aligned_alloc(16384, map_size(t)), memset(b, 0, map_size(t));
#else   // map_shared aliases it, so it must be shared memory (and not a tagged malloc pointer): zero-filled pages
        if (!b) b = kern::host_alloc((map_size(t) + plat::page_size() - 1) & ~(plat::page_size() - 1));
#endif
        return b;
    }
    // iPhone OS 1.x's HAL hands an IOProc the address in the ring itself (IOA2_Stream::GetHWBuffer) and never splits a
    // buffer at the ring's end: with the 32-frame safety offset the last 1024-frame buffer runs 32 frames past it (1.1
    // MeCCA's memset faulted there and killed mediaserverd). The guest gets the ring twice in a row, both halves the same
    // host memory, so what runs past the end lands at the start.
    static bool mirrored(uint32_t t) { return t != 0 && profile::os().version[0] == '1' && profile::os().version[1] == '.'; }
    static uint32_t map_size(uint32_t t) { return block_size(t) * (mirrored(t) ? 2 : 1); }
    static void* mirrored_ring() {
        void* p = kern::host_alloc(2 * kRingBytes);
        if (p && !kern::host_alias_at((uint8_t*)p + kRingBytes, p, kRingBytes))
            fprintf(stderr, "[audio] no ring mirror: 32 frames of each lap are lost\n");
        return p;
    }
    int mapMemory(uint32_t t, uint32_t* addr, uint32_t* size) override {
        if (t != 0 && t != (0x10000000 | kOutStream) && t != (0x10000000 | kInStream)) {
            fprintf(stderr, "[audio] %s: unsupported memory type 0x%x\n", cls.c_str(), t);
            return kern::iokit::kIOReturnUnsupported;
        }
        uint32_t a = host ? host->map_shared(block(t), map_size(t)) : 0;
        if (g_trace) fprintf(stderr, "[audio] map type 0x%x -> 0x%x\n", t, a);
        if (!a) return kern::iokit::kIOReturnUnsupported;
        *addr = a;
        *size = block_size(t);
        return kern::iokit::kIOReturnSuccess;
    }

    // I/O: the clock thread publishes zero timestamps, host_out plays the output ring. Only the device
    // that runs I/O drives host_out (N41: the Speaker amp; its Codec / Voice / Reference connections stay idle).
    // A start that is for the microphone (N41 Codec, see externalMethod sel 0) only captures: it takes host
    // output once the HAL writes output to it (its output position moves), so the Speaker keeps playing
    // while a recording runs. Only the connection that owns host output stops it.
    std::atomic<uint32_t> dev{kCodecDev};
    std::atomic<bool> running{false}, mic{false}, owns_out{false};
    std::thread clock;
    void take_output(int16_t* ring, uint64_t t0, double ticks_per_frame) {
        // Play ~46 ms behind the clock: the HAL writes each cycle's frames a little ahead of it.
        g_play_dev = dev.load();
        owns_out = true;
        if (g_trace) fprintf(stderr, "[audio] %p host output: device %u, gain %.3f\n", (void*)this, dev.load(), output_gain());
        if (host_enabled()) {
            audio::host::set_gain(output_gain());
            audio::host::start(ring, kRingFrames, kRate, t0, ticks_per_frame, 2048);
        }
    }
    void start_io(bool with_mic = false) {
        if (g_trace) fprintf(stderr, "[audio] %p start io%s\n", (void*)this, with_mic ? " with host mic" : "");
        stop_io();
        uint64_t* st = (uint64_t*)block(0);
        int16_t* ring = (int16_t*)block(0x10000000 | kOutStream);
        kern::HostTimebase tb{};
        mach_timebase_info(&tb);
        double ticks_per_frame = 1e9 / kRate * tb.denom / tb.numer;
        uint64_t t0 = plat::ticks();
        const uint64_t out0 = st[4];   // the HAL's output position (stale from an earlier run until it writes)
        running = true;
        clock = std::thread([this, st, ring, t0, ticks_per_frame, out0] {
            plat::set_thread_name("audio clock");   // host thread name (perf top threads)
            for (uint64_t wrap = 0; running; wrap++) {
                uint64_t when = t0 + (uint64_t)(wrap * kRingFrames * ticks_per_frame);
                // Polls every 2 ms only while a mic-only start waits for the HAL's first output; otherwise it
                // sleeps to the wrap (at most 50 ms a nap, so stop_io's join stays quick): one wakeup per
                // ~20 ms instead of 500 a second.
                for (uint64_t now; running && (now = plat::ticks()) < when;) {
                    if (!owns_out && st[4] != out0 && !audio::host::capture_starting()) take_output(ring, t0, ticks_per_frame);   // mic start that now plays too (once the host input is up)
                    const double left_ms = (double)(when - now) / ticks_per_frame * 1000.0 / kRate;
                    const double nap = owns_out ? std::min(left_ms, 50.0) : 2.0;
                    std::this_thread::sleep_for(std::chrono::microseconds((int64_t)(nap * 1000) + 50));
                }
                if (!running) break;
                st[0] = wrap * kRingFrames;
                st[1] = when;
                st[2] = 1;   // seed: changes only on a discontinuity
                if (g_trace) {
                    uint32_t loud = 0, peak = 0;
                    for (uint32_t i = 0; i < kRingFrames * 2; i++) loud += ring[i] != 0, peak = std::max<uint32_t>(peak, std::abs((int)ring[i]));
                    if (loud) fprintf(stderr, "[audio]   peak %u, samples %d %d %d %d %d %d %d %d\n", peak, ring[4000], ring[4001], ring[4002], ring[4003], ring[8000], ring[8001], ring[8002], ring[8003]);
                    fprintf(stderr, "[audio] wrap %llu: %u non-zero output samples, HAL output position %llu, input position %llu\n",
                            (unsigned long long)wrap, loud, (unsigned long long)st[4], (unsigned long long)st[3]);
                }
            }
        });
        if (g_trace) fprintf(stderr, "[audio] %p start I/O, device %u%s\n", (void*)this, dev.load(), with_mic ? ", microphone" : "");
        if (!with_mic) take_output(ring, t0, ticks_per_frame);
        if (with_mic && host_enabled()) {
            audio::host::capture_start((int16_t*)block(0x10000000 | kInStream), kRingFrames, kRate, t0, ticks_per_frame);
            mic = true;
        }
    }
    void stop_io() {
        running = false;
        if (clock.joinable()) clock.join();
        if (owns_out.exchange(false)) audio::host::stop();   // not when another device's idle connection closes
        if (mic.exchange(false)) audio::host::capture_stop();
    }
};

std::string num(uint64_t v, int bits = 32) {
    char b[64];
    snprintf(b, sizeof b, "<integer size=\"%d\">0x%llx</integer>", bits, (unsigned long long)v);
    return b;
}
std::string kv(const char* k, const std::string& v) { return std::string("<key>") + k + "</key>" + v; }
// Shapes follow a live IOAudio2Device on the host (AppleEmbeddedAudio "Codec Output"); sample
// rates are 32.32 fixed point. One output and one input stream: 44.1 kHz, 16-bit signed packed
// stereo, offered mixable (flags 0xc) and non-mixable (0x4c: VirtualAudio switches to it for the
// ringtone category, and starts no I/O until the stream's current format says so).
std::string format(bool current, uint32_t flags) {
    std::string f = "<dict>" + kv("format ID", num(fourcc("lpcm"))) + kv("format flags", num(flags)) + kv("bytes per packet", num(4)) +
                    kv("frames per packet", num(1)) + kv("bytes per frame", num(4)) + kv("channels per frame", num(2)) +
                    kv("bits per channel", num(16));
    if (current) f += kv("sample rate", num((uint64_t)kRate << 32, 64));
    else f += kv("min sample rate", num((uint64_t)kRate << 32, 64)) + kv("max sample rate", num((uint64_t)kRate << 32, 64));
    return f + "</dict>";
}

// One "input streams" / "output streams" array (a single stream) with the given current format.
std::string streams_xml(uint32_t id, uint32_t flags) {
    return "<array><dict>" + kv("stream ID", num(id)) + kv("starting channel", num(1)) + kv("terminal type", num(0)) +
           kv("current format", format(true, flags)) +
           kv("available formats", "<array>" + format(false, kFlagsMixable) + format(false, kFlagsNonMixable) + "</array>") + "</dict></array>";
}

// uid "Codec" (the codec, control IDs from 300) or another of the device's ports (Device::audio_extra, IDs
// from 500 in steps of 100; output_gain() reads the controls of whichever device runs I/O).
struct DataSource { uint32_t scope; bool multi; std::vector<uint32_t> ids; };   // selector items; multi: all selected
using DataSources = std::vector<DataSource>;
std::string device_props(const char* uid = "Codec", uint32_t first_id = kCodecDev, const DataSources& dsrc = {}) {
    // Controls. VirtualAudio (GetElementForPortType, VirtualAudio+0x21334) maps its output ports
    // to device elements: 1 headphones 'phpw' (and TTY), 2 line out 'plou', 3 receiver 'prec',
    // 4 speaker 'pspk'. Per element: volume ('levl'/'vlme', 0..100 steps over -64..0 dB) + mute;
    // the headphone jack ('togl'/'jack', element 1) reads unplugged, except on the iPod touch 1G (phones_plugged_in).
    uint32_t next_id = first_id;
    auto ctl = [&](uint32_t base, uint32_t cls, uint32_t scope, uint32_t elem, uint32_t value, const std::string& extra,
                   const std::string& value_xml = "") {
        {
            std::lock_guard<std::mutex> g(g_ctl_mu);
            g_controls[next_id] = Control{cls, scope, elem, value, first_id};
        }
        return "<dict>" + kv("control ID", num(next_id++)) + kv("base class", num(base)) + kv("class", num(cls)) + kv("scope", num(scope)) +
               kv("element", num(elem)) + kv("read only", num(0)) + kv("variant", num(0)) + kv("value", value_xml.empty() ? num(value) : value_xml) + extra + "</dict>";
    };
    std::string range = kv("range map", "<array><dict>" + kv("start int value", num(0)) + kv("start db value", num((uint64_t)(-64ll << 32), 64)) +
                                            kv("integer steps", num(100)) + kv("db per step", num((uint64_t)(64ll << 32) / 100, 64)) +
                                            "</dict></array>") +
                        kv("transfer function", num(0));
    const bool phones_in = phones_plugged_in();
    std::string controls = ctl(fourcc("togl"), fourcc("jack"), fourcc("outp"), 1, phones_in, "");
    for (uint32_t e = 0; e <= 4; e++)   // 0 = master
        controls += ctl(fourcc("levl"), fourcc("vlme"), fourcc("outp"), e, 75, range) + ctl(fourcc("togl"), fourcc("mute"), fourcc("outp"), e, 0, "");
    // Input gain. With built-in mics published (Device::audio_codec_dsrc) VirtualAudio's
    // ConfigureInputVolumeControl applies the routing database's mic gain, which goes above 0 dB, and throws
    // "maximum decibel volume above ioVolumeControl's maximum hardware range" (the route fails) unless the
    // control reaches it: -64..+64 dB in 1 dB steps there (a mic preamp's range); 0..100 over -64..0 dB elsewhere.
    if (first_id == kCodecDev && codec_mics()) {
        std::string in_range = kv("range map", "<array><dict>" + kv("start int value", num(0)) + kv("start db value", num((uint64_t)(-64ll << 32), 64)) +
                                                   kv("integer steps", num(128)) + kv("db per step", num(1ull << 32, 64)) + "</dict></array>") +
                               kv("transfer function", num(0));
        controls += ctl(fourcc("levl"), fourcc("vlme"), fourcc("inpt"), 1, 64, in_range);
        controls += ctl(fourcc("levl"), fourcc("vlme"), fourcc("inpt"), 0, 64, in_range);
    } else {
        controls += ctl(fourcc("levl"), fourcc("vlme"), fourcc("inpt"), 1, 75, range);
    }
    // iPhone OS 3 VirtualAudio sets the input gain in dB ('vold') on the master element (PV_GetN88CodecInputGain);
    // without that control the HAL answers 'who?' and the whole route change throws (nothing plays).
    if (profile::os().version[0] == '3' && profile::os().version[1] == '.') controls += ctl(fourcc("levl"), fourcc("vlme"), fourcc("inpt"), 0, 75, range);
    // Play-through toggles VirtualAudio's codec code sets while routing (baseband <-> codec paths).
    // Not on the iPod touch 1G and 2G under iPhone OS 3: they have no baseband, so VirtualAudio builds no synchronizer for them,
    // and finding the controls it still sets them ("mBBToCodecPlayThroughPropertySynchronizer is NULL"): no route,
    // every StartIO fails, no sound.
    if (!((!strcmp(profile::dev().id, "n72ap") || !strcmp(profile::dev().id, "n45ap")) && profile::os().version[0] == '3'))
        for (const char* c : {"bb2w", "w2bb"}) controls += ctl(fourcc("togl"), fourcc(c), fourcc("ptru"), 0, 0, "");
    // iPhone OS 1.x MeCCA (MeCCAAudioDevice_CoreAudio::getPlaythruPropertyIDForAudioRoute) enables each route
    // with a 'ptru' toggle on the Wolfson / baseband devices, and reads 'jack' in both scopes, element 0.
    // VirtualAudio in iPhone OS 3 switches the same WM8758 paths while routing (N45 handler: 'fm2r' first, 'who?' = no route).
    const bool os1 = profile::os().version[0] == '1' && profile::os().version[1] == '.';
    if (os1 || (profile::os().version[0] == '3' && !strcmp(profile::dev().audio_class, "AppleWM8758Audio"))) {
        for (const char* c : {"bhsc", "bhsp", "bhsr", "dhpp", "fm2r", "l2bb", "linr", "lioc", "mhpc", "micr", "mrcc", "mspc", "recp",
                              "spkp", "ttyc", "whsc", "whsr"})
            controls += ctl(fourcc("togl"), fourcc(c), fourcc("ptru"), 0, 0, "");
    }
    if (os1 || phones_in)   // VirtualAudio 3.x reads 'jack' at element 0 too
        controls += ctl(fourcc("togl"), fourcc("jack"), fourcc("outp"), 0, phones_in, "") + ctl(fourcc("togl"), fourcc("jack"), fourcc("inpt"), 0, 0, "");
    if (os1)
        controls += ctl(fourcc("togl"), fourcc("solo"), fourcc("outp"), 1, 0, "");   // MeccaCoreAudioDevice::SetOutputMute (line out)
    // iPod touch 2G (N72, iPhone OS 2.2.1): its VirtualAudio routing handlers (RoutingHandler_*_N72) switch these
    // play-through paths while routing; a missing control makes the HAL answer 'who?', the route throws and has no ports.
    if (!strcmp(profile::dev().id, "n72ap"))
        for (const char* c : {"bhsc", "bhsp", "bhsr", "dhpp", "fmlr", "fmlt", "fm2r", "l2bb", "lhpl", "lhsl", "linr", "lioc", "liol", "liox", "lirl",
                              "lnix", "lnox", "lort", "lpbk", "micr", "mhpc", "mhpl", "mrcc", "mrcl", "mspc", "mspl", "phpb", "phpw", "phsw",
                              "plin", "plou", "pspk", "recp", "spkp", "ttyc", "whsc", "whsl", "whsr"})
            controls += ctl(fourcc("togl"), fourcc(c), fourcc("ptru"), 0, 0, "");
    // Toggles that answer one HAL property each ('property selectors', as on the host's codec).
    auto prop_toggle = [&](const char* cls, const char* scope, uint32_t elem) {
        return ctl(fourcc("togl"), fourcc(cls), fourcc(scope), elem, 0, kv("property selectors", "<array>" + num(fourcc(cls)) + "</array>"));
    };
    controls += prop_toggle("dmut", "outp", 0);
    // DataSource selectors from the profile (Device::audio_extra "scope=id/id..."; element 0; IOAudio2 shape:
    // base 'slct', class 'dsrc', 'selectors' items as on a Mac's CS42L84 Input). The first item is current.
    // N41 VirtualAudio needs, per device UID:
    //   Voice, Reference  'glob': the data routes of their DeviceTree audio-data node ("data-sources",
    //                     IDs stored little-endian: Voice ap2v "Codec" + ap2d "DSP", Reference ap2x).
    //                     Device_Voice_Aspen::SetPropertyData sets 'ap2v' and throws '!siz' when the
    //                     physical device has no global DataSource.
    //   Speaker           'inpt': the CS35L19 speaker-protection sense taps. VirtualAudio scans the input
    //                     DataSources ('ssc#'), maps each through its sub-port -> port table (spV0..spF0
    //                     -> 'pspr', VirtualAudio+0x17f7b0) and builds the Speaker Protection Monitor from
    //                     map['pspr']; with no entry it copies garbage and throws length_error.
    for (const auto& [scope, multi, ids] : dsrc) {
        std::string items = "<array>", all = "<array>";
        for (uint32_t id : ids) {
            char n[5] = {char(id >> 24), char(id >> 16), char(id >> 8), char(id), 0};
            items += "<dict>" + kv("value", num(id)) + kv("name", std::string("<string>") + n + "</string>") + "</dict>";
            all += num(id);
        }
        controls += ctl(fourcc("slct"), fourcc("dsrc"), scope, 0, ids.empty() ? 0 : ids[0],
                        kv("selectors", items + "</array>") + (multi ? kv("multi-selector", "<true/>") : ""), multi ? all + "</array>" : "");
    }
    // iPhone OS 2 CoreAudio loads a device's HAL plug-in lazily, by the bundle the device names (there is no
    // AudioDriverPlugIns scan as on 3.x): without it mediaserverd never opens the codec and nothing plays.
    std::string plugin;
    if (profile::os().version[0] == '2' && profile::os().version[1] == '.')
        plugin = kv("plug-in bundle ID", "<string>com.apple.audio.CoreAudio.VirtualAudio</string>");
    return "<dict>" + plugin + kv("device name", std::string("<string>") + uid + "</string>") + kv("device UID", std::string("<string>") + uid + "</string>") +
           kv("device manufacturer", "<string>Apple Inc.</string>") + kv("transport type", num(fourcc("bltn"))) +
           kv("clock domain", num(0)) + kv("is private", "<false/>") + kv("is running", "<false/>") +
           kv("exclusive access owner", num(0xffffffff)) + kv("sample rate", num((uint64_t)kRate << 32, 64)) +
           kv("io buffer frame size", num(16384)) + kv("input safety offset", num(0)) + kv("output safety offset", num(32)) +
           kv("input latency", num(0)) + kv("output latency", num(0)) + kv("input streams", streams_xml(kInStream, kFlagsMixable)) +
           kv("output streams", streams_xml(kOutStream, kFlagsMixable)) + kv("controls", "<array>" + controls + "</array>") +
           kv("data exchange blocks", "<array></array>") + kv("wants output trap", "<false/>") + kv("wants input trap", "<false/>") + "</dict>";
}


// One "scope=id/id..." DataSource list ("scope*=" = multi-selector), as in Device::audio_extra.
bool parse_dsrc(const std::string& f, DataSources& out) {
    const bool multi = f.size() > 5 && f[4] == '*';
    const size_t at = multi ? 6 : 5;
    if (f.size() < at || f[at - 1] != '=') return false;
    std::vector<uint32_t> ids;
    for (size_t q = at; q + 4 <= f.size(); q += 5) ids.push_back(fourcc(f.c_str() + q));
    out.push_back({fourcc(f.c_str()), multi, ids});
    return true;
}
}  // namespace

void register_ios6() {
    // iPhone OS 3 VirtualAudio (PV_GetCodecDataSource, VirtualAudio+0x3eb24) picks the codec's input with an 'inpt'
    // DataSource: 'imic' built-in mic (mhpc), 'emic' headset mic (ttyc / whsc), 'line' line in (lioc). iPhone OS 2.2.1
    // VirtualAudio (Device_Codec CreatePorts, +0x7b1fc) reads the same list and throws without it (no ports, no sound).
    DataSources codec_dsrc;
    if ((profile::os().version[0] == '3' || profile::os().version[0] == '2') && profile::os().version[1] == '.')
        codec_dsrc.push_back({fourcc("inpt"), false, {fourcc("imic"), fourcc("emic"), fourcc("line")}});
    // Device::audio_codec_dsrc (the built-in mics, which VirtualAudio's InitializeInputDataSources reads).
    // iOS 6 video recording asks for the iPhone 4's (and 4S's) second mic ('smic'); without it the camera's video
    // mode fails to start its audio, over and over.
    const bool smic = profile::camera_plugin() && (!strcmp(profile::dev().id, "n90ap") || !strcmp(profile::dev().id, "n94ap"));
    if (const char* x = smic ? "inpt*=imic/smic" : codec_mics())
        for (const char* p = x; *p;) {
            const char* e = p + strcspn(p, " ");
            parse_dsrc(std::string(p, e), codec_dsrc);
            p = *e ? e + 1 : e;
        }
    kern::iokit::register_service(profile::dev().audio_class, {profile::dev().audio_class, "IOAudio2Device"},
                                  device_props(codec_uid(), kCodecDev, codec_dsrc));
    g_first_id[profile::dev().audio_class] = kCodecDev;
    // iPhone 3GS on iOS 6: RoutingHandler_Base_N88::ClearRouting looks up UID "Codec", then "Baseband"; with no
    // Baseband IOAudio2Device it throws ("error getting the baseband device"), routing fails ('nort'), and
    // SpringBoard's InitializeSystemSoundPorts times out on mediaserverd and kills itself every 25 s. Earlier
    // 3GS releases do not ask for it.
    const bool n88_bb = atoi(profile::os().version) == 6 && !strcmp(profile::dev().id, "n88ap");
    if (const char* x = n88_bb ? "AppleBasebandAudio:Baseband" : profile::dev().audio_extra) {   // "Class:UID[:scope=id/id...]... ..."
        uint32_t first_id = kExtraDev;
        const char* sep = strchr(x, ';') ? ";" : " ";   // ';' between entries when a UID has spaces (1.x "Baseband Output")
        for (const char* p = x; *p;) {
            const char* e = p + strcspn(p, sep);
            std::vector<std::string> f;   // Class, UID, then DataSource lists
            for (const char* q = p; q < e;) {
                const char* c = std::find(q, e, ':');
                f.emplace_back(q, c);
                q = c < e ? c + 1 : e;
            }
            DataSources dsrc;
            for (size_t i = 2; i < f.size(); i++) parse_dsrc(f[i], dsrc);
            const std::string& cls = f[0];
            const std::string& uid = f.size() > 1 ? f[1] : f[0];
            kern::iokit::register_service(cls, {cls, "IOAudio2Device"}, device_props(uid.c_str(), first_id, dsrc));
            g_first_id[cls] = first_id;
            first_id += kDevIds;
            p = *e ? e + 1 : e;
        }
    }
    kern::iokit::register_user_client("IOAudio2Device", [](const std::string& c, uint32_t t) { return std::make_unique<CodecClient>(c, t); });
}

}  // namespace audio
