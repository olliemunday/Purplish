// iPhone OS 2.x / 3.x hardware audio decoder: AppleAMCDriver, an IOAudio2Transformer. Movie playback
// on those versions decodes AAC only through it: AudioToolbox's ConverterRegistry picks the
// AudioCodecs ACAACDecoder_IOA2 (an ACTransformerCodec) and, when CreateTransformer finds no
// "IOAudio2Transformer" whose IOClass starts with "AppleAMCDriver", AudioConverterNew fails (-1) and
// the movie never plays. Here the transformer decodes on the host (aac_host.cpp).
//
// Registry (CoreAudio IOA2U_Transformer, 7E18 0x307834f8; AudioCodecs ACTransformerCodec::CreateTransformer
// 0x30138714):
//   AppleAMCDriver               IOClass "AppleAMCDriver..."; "transformer UID" = "AMC 1.0" / "AMC 2.0" /
//                                "AMC 2.1" (the codec's AMC version 100 / 200 / 210). The client
//                                sets "input format" / "output format" (IOAudio2 ASBD dictionaries:
//                                "sample rate", "format ID", ...), "input magic cookie", "power state",
//                                "exclusive access owner" (pid, -1 = none; must exist) with
//                                IORegistryEntrySetCFProperty.
//     two children, class IOAudio2TransformerStream, "is input" 1 / 0.
// Transformer user client (type 0): sel 0 prepare and sel 1 start (both in IOA2U_Transformer::Start,
// around opening the streams), sel 2 reset, sel 3 flush (drain: then a zero-length output buffer
// with control word 2 marks the end, for AMC 2.x).
// Stream user client (IOStream, CoreAudio IOStreamOpen 0x3078bda0), type 0:
//   sel 0 -> 1 scalar: buffer count. sel 1: close.
//   map 0x10000000 output queue (kernel -> client; IOStreamGetOutputQueue), 0x20000000 input queue
//   (client -> kernel; IOStreamEnqueueInputBuffer),
//   0x30000000 | i buffer i's data, 0x40000000 | i its control block.
//   queue: u32 entries, u32 head (read index), u32 tail (write index); entry k at +20 + 16 k:
//   u32 buffer index, u32 data length. Full when tail + 1 == head (mod entries).
//   trap 0 (IOConnectTrap1(conn, 0, 0)): the client enqueued on the input queue.
//   notification port type 0: any message = the output queue has entries (the CFMachPort callout
//   ignores its content).
// The input stream hands every buffer to the client at open (output queue = free buffers). An
// input buffer's control block: u32 packet count, u32 error (0 = fine; set when it comes back), then
// per packet {u64 offset, u32 variable frames, u32 bytes} (ACTransformerCodec::AppendInputData
// 0x30136830). Empty output buffers come back filled with up to one packet's
// frames of PCM in the output format, control word 0. The output stream starts with every buffer
// on the kernel side (the client only enqueues buffers it has consumed).
#include "audio/amc.h"
#include "audio/aac_host.h"
#include "kern/iokit/registry.h"
#include "kern/iokit/user_client.h"
#include "profile/profile.h"
#ifndef __APPLE__
#include "kern/host_vm.h"
#include "plat/platform.h"
#endif

#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <memory>
#include <string>
#include <vector>

namespace audio {
namespace {

using kern::iokit::kIOReturnSuccess;
using kern::iokit::kIOReturnUnsupported;
using kern::iokit::UserClient;
using kern::iokit::UserClientHost;
using kern::iokit::Value;

bool g_trace = false;

constexpr uint32_t kBuffers = 8;
constexpr uint32_t kDataBytes = 32768;   // input: several AAC packets; output: one packet of PCM (<= 8 ch, 16-bit, 2048 frames)
constexpr uint32_t kCtrlBytes = 16384;   // input: 8 + 16 x 1023 packet descriptions
constexpr uint32_t kQueueBytes = 16384;
constexpr uint32_t kQueueEntries = kBuffers * 2;

void* block(uint32_t n) {
#ifdef __APPLE__
    void* p = aligned_alloc(16384, n);
    memset(p, 0, n);
    return p;
#else   // the driver maps it into the task, so it must be shared memory (zeroed already)
    return kern::host_alloc((n + plat::page_size() - 1) & ~(plat::page_size() - 1));
#endif
}

// One IOStream queue in shared memory.
struct Queue {
    volatile uint32_t* w = nullptr;
    void init() { w[0] = kQueueEntries; w[1] = 0; w[2] = 0; }
    bool empty() const { return w[1] == w[2]; }
    bool peek(uint32_t& id, uint32_t& len) const {
        __atomic_thread_fence(__ATOMIC_ACQUIRE);
        uint32_t h = w[1], n = w[0];
        if (h == w[2] || n == 0 || n > kQueueEntries) return false;
        id = w[(20 + 16 * h) / 4];
        len = w[(24 + 16 * h) / 4];
        return true;
    }
    void drop() { uint32_t h = w[1] + 1; w[1] = h >= w[0] ? 0 : h; __atomic_thread_fence(__ATOMIC_RELEASE); }
    bool push(uint32_t id, uint32_t len) {
        uint32_t t = w[2], n = w[0], t1 = t + 1 >= n ? 0 : t + 1;
        if (t1 == w[1]) return false;
        w[(20 + 16 * t) / 4] = id;
        w[(24 + 16 * t) / 4] = len;
        __atomic_thread_fence(__ATOMIC_RELEASE);
        w[2] = t1;
        return true;
    }
};

struct Stream {
    bool input = false;
    void* data[kBuffers] = {};
    void* ctrl[kBuffers] = {};
    Queue qin, qout;
    UserClientHost* host = nullptr;   // the client that opened it (notifications)
    bool open = false;
    std::deque<uint32_t> owned;       // output stream: empty buffers the kernel holds (all of them at open)
    Stream() {
        for (uint32_t i = 0; i < kBuffers; i++) data[i] = block(kDataBytes), ctrl[i] = block(kCtrlBytes);
        qin.w = (volatile uint32_t*)block(kQueueBytes);
        qout.w = (volatile uint32_t*)block(kQueueBytes);
    }
    void reset() {
        qin.init();
        qout.init();
        owned.clear();
        for (uint32_t i = 0; i < kBuffers; i++)
            if (input) qout.push(i, 0);
            else owned.push_back(i);
    }
    void notify() { if (host && host->send_async) host->send_async(0, 0, nullptr, 0); }
};

uint32_t num(const Value* d, const char* k) {
    const Value* v = d ? d->get(k) : nullptr;
    return v && v->kind == Value::Number ? (uint32_t)v->num : 0;
}

bool format_of(const Value* d, aac::Format& f) {
    if (!d || d->kind != Value::Dict) return false;
    // IOAudio2_DictionaryFromASBD stores the rate as 32.32 fixed point in a 64-bit integer.
    const Value* r = d->get("sample rate");
    if (r && r->kind == Value::Number && r->bits == 64) f.rate = (double)r->num / 4294967296.0;
    else f.rate = r && r->kind == Value::Number ? (double)r->num : 0;
    f.id = num(d, "format ID");
    f.flags = num(d, "format flags");
    f.bytes_per_packet = num(d, "bytes per packet");
    f.frames_per_packet = num(d, "frames per packet");
    f.bytes_per_frame = num(d, "bytes per frame");
    f.channels = num(d, "channels per frame");
    f.bits = num(d, "bits per channel");
    return f.id != 0;
}

// The one transformer. Every call runs under Ipc::mu (user client methods and traps).
struct Amc {
    Stream in, out;
    aac::Decoder* dec = nullptr;
    aac::Format ifmt, ofmt;
    std::deque<uint8_t> pcm;
    bool eos = false;   // flush asked: end the output once the PCM is out
    uint64_t packets = 0, frames = 0;

    Amc() { in.input = true; }

    void prepare(UserClientHost* h) {
        aac::destroy(dec);
        dec = nullptr;
        pcm.clear();
        eos = false;
        packets = frames = 0;
        const Value* fi = h && h->get_property_held ? h->get_property_held("input format") : nullptr;
        const Value* fo = h && h->get_property_held ? h->get_property_held("output format") : nullptr;
        const Value* ck = h && h->get_property_held ? h->get_property_held("input magic cookie") : nullptr;
        if (!format_of(fi, ifmt) || !format_of(fo, ofmt)) {
            fprintf(stderr, "[amc] prepare: no input/output format\n");
            return;
        }
        std::string cookie = ck && ck->kind == Value::Data ? ck->str : std::string();
        dec = aac::create(ifmt, ofmt, cookie.data(), cookie.size());
        fprintf(stderr, "[amc] prepare '%.4s' %g Hz %u ch fpp %u -> pcm %g Hz %u ch %u bit flags 0x%x, cookie %zu bytes: %s\n",
                (const char*)&ifmt.id, ifmt.rate, ifmt.channels, ifmt.frames_per_packet, ofmt.rate, ofmt.channels, ofmt.bits,
                ofmt.flags, cookie.size(), dec ? "ok" : "no decoder");
    }

    // Consume queued input, fill queued output buffers.
    void pump() {
        bool in_moved = false, out_moved = false;
        uint32_t id, len;
        while (in.open && in.qin.peek(id, len)) {
            in.qin.drop();
            if (id < kBuffers) {
                auto* c = (uint32_t*)in.ctrl[id];
                uint32_t n = c[0];
                if (n > (kCtrlBytes - 8) / 16) n = (kCtrlBytes - 8) / 16;
                bool err = false;
                for (uint32_t k = 0; k < n; k++) {
                    const uint32_t* p = c + 2 + 4 * k;
                    uint64_t off = p[0] | ((uint64_t)p[1] << 32);
                    uint32_t sz = p[3];
                    if (off + sz > kDataBytes || off + sz > len) { err = true; break; }
                    std::vector<uint8_t> o;
                    int f = aac::decode(dec, (const uint8_t*)in.data[id] + off, sz, ifmt.frames_per_packet, o);
                    if (f < 0) continue;   // a bad packet decodes to nothing, like a skipped frame
                    pcm.insert(pcm.end(), o.begin(), o.end());
                    frames += (uint64_t)f;
                }
                packets += n;
                c[1] = err ? 1 : 0;
                if (g_trace) fprintf(stderr, "[amc] in buf %u: %u bytes, %u packets -> pcm %zu bytes queued\n", id, len, n, pcm.size());
            }
            in.qout.push(id, 0);
            in_moved = true;
        }
        uint32_t bpf = ofmt.bytes_per_frame ? ofmt.bytes_per_frame : 4;
        size_t chunk = (size_t)(ifmt.frames_per_packet ? ifmt.frames_per_packet : 1024) * bpf;
        if (chunk > kDataBytes) chunk = kDataBytes / bpf * bpf;
        while (out.open && out.qin.peek(id, len)) {   // buffers the client gave back
            out.qin.drop();
            if (id < kBuffers) out.owned.push_back(id);
        }
        while (out.open && (!pcm.empty() || eos) && !out.owned.empty()) {
            id = out.owned.front();
            out.owned.pop_front();
            auto* c = (uint32_t*)out.ctrl[id];
            size_t n = pcm.size() < chunk ? pcm.size() : chunk;
            n -= n % bpf;
            if (n == 0) {   // flush: drained
                c[0] = 2;
                out.qout.push(id, 0);
                eos = false;
                if (g_trace) fprintf(stderr, "[amc] out buf %u: end of stream\n", id);
            } else {
                std::copy(pcm.begin(), pcm.begin() + (long)n, (uint8_t*)out.data[id]);
                pcm.erase(pcm.begin(), pcm.begin() + (long)n);
                c[0] = 0;
                out.qout.push(id, (uint32_t)n);
                if (g_trace) fprintf(stderr, "[amc] out buf %u: %zu bytes\n", id, n);
            }
            out_moved = true;
        }
        if (in_moved) in.notify();
        if (out_moved) out.notify();
    }

    void reset() {
        aac::reset(dec);
        pcm.clear();
        eos = false;
    }
};

Amc& amc() {
    static Amc* a = new Amc;
    return *a;
}

struct TransformerClient : UserClient {
    int externalMethod(uint32_t sel, const uint64_t*, uint32_t, const void*, size_t, uint64_t*, uint32_t* nout, void*,
                       size_t* sout) override {
        Amc& a = amc();
        switch (sel) {
        case 0: a.prepare(caller ? caller : host); break;
        case 1: a.pump(); break;
        case 2: a.reset(); break;
        case 3: a.eos = true; a.pump(); break;
        default:
            fprintf(stderr, "[amc] transformer: unknown selector %u\n", sel);
            return kIOReturnUnsupported;
        }
        if (g_trace || sel != 1) fprintf(stderr, "[amc] transformer sel %u (%s)\n", sel, sel == 0 ? "prepare" : sel == 1 ? "start" : sel == 2 ? "reset" : "flush");
        if (nout) *nout = 0;
        if (sout) *sout = 0;
        return kIOReturnSuccess;
    }
};

struct StreamClient : UserClient {
    Stream* s = nullptr;
    Stream& st() {
        if (!s) {
            const Value* v = host && host->get_property_held ? host->get_property_held("is input") : nullptr;
            s = v && v->kind == Value::Number && v->num ? &amc().in : &amc().out;
        }
        return *s;
    }
    ~StreamClient() override {
        if (s && s->host == host) { s->open = false; s->host = nullptr; }
    }
    int externalMethod(uint32_t sel, const uint64_t*, uint32_t, const void*, size_t, uint64_t* out, uint32_t* nout, void*,
                       size_t* sout) override {
        Stream& x = st();
        if (sout) *sout = 0;
        if (sel == 0) {
            x.reset();
            x.host = host;
            x.open = true;
            if (out && nout && *nout >= 1) { out[0] = kBuffers; *nout = 1; }
            fprintf(stderr, "[amc] %s stream open: %u buffers\n", x.input ? "input" : "output", kBuffers);
            return kIOReturnSuccess;
        }
        if (sel == 1) {
            x.open = false;
            if (nout) *nout = 0;
            fprintf(stderr, "[amc] %s stream close\n", x.input ? "input" : "output");
            return kIOReturnSuccess;
        }
        fprintf(stderr, "[amc] stream: unknown selector %u\n", sel);
        return kIOReturnUnsupported;
    }
    int mapMemory(uint32_t type, uint32_t* addr, uint32_t* size) override {
        Stream& x = st();
        uint32_t i = type & 0xffff;
        void* p = nullptr;
        uint32_t n = 0;
        switch (type & 0xf0000000) {
        case 0x10000000: p = (void*)x.qout.w; n = kQueueBytes; break;
        case 0x20000000: p = (void*)x.qin.w; n = kQueueBytes; break;
        case 0x30000000: if (i < kBuffers) p = x.data[i], n = kDataBytes; break;
        case 0x40000000: if (i < kBuffers) p = x.ctrl[i], n = kCtrlBytes; break;
        }
        uint32_t a = p && host ? host->map_shared(p, n) : 0;
        if (g_trace || !a) fprintf(stderr, "[amc] %s stream map 0x%x -> 0x%x\n", x.input ? "input" : "output", type, a);
        if (!a) return kIOReturnUnsupported;
        *addr = a;
        *size = n;
        return kIOReturnSuccess;
    }
    int trap(uint32_t index, const uint32_t*) override {
        if (g_trace) fprintf(stderr, "[amc] %s stream trap %u\n", st().input ? "input" : "output", index);
        amc().pump();
        return kIOReturnSuccess;
    }
};

}  // namespace

void register_amc() {
    g_trace = getenv("IOSUSER_AUDIO_TRACE") != nullptr;
    const char* v = profile::os().version;
    const char* uid = v[0] == '3' ? "AMC 2.1" : "AMC 2.0";
    kern::iokit::register_service("AppleAMCDriver", {"AppleAMCDriver", "IOAudio2Transformer"},
                                  std::string("<dict><key>transformer UID</key><string>") + uid +
                                      // -1: no owner (IOA2U_Transformer::GetExclusiveAccessOwnerFromPref throws when it is missing).
                                      "</string><key>exclusive access owner</key><integer size=\"32\">0xffffffff</integer></dict>");
    kern::iokit::register_service("AppleAMCDriver/AppleAMCInputStream", {"IOAudio2TransformerStream", "IOStream"},
                                  "<dict><key>is input</key><integer size=\"32\">1</integer></dict>");
    kern::iokit::register_service("AppleAMCDriver/AppleAMCOutputStream", {"IOAudio2TransformerStream", "IOStream"},
                                  "<dict><key>is input</key><integer size=\"32\">0</integer></dict>");
    kern::iokit::register_user_client("AppleAMCDriver", [](const std::string&, uint32_t) { return std::make_unique<TransformerClient>(); });
    kern::iokit::register_user_client("IOAudio2TransformerStream", [](const std::string&, uint32_t) { return std::make_unique<StreamClient>(); });
}

}  // namespace audio
