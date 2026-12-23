// What one guest GL trap costs in the host: many cheap calls through gles::Host, the way the guest's
// OpenGLES shim sends them, from one and from two host threads.
//
//   gles_bench [traps]      default 20000 traps per case
//
// Per case: wall and CPU (user + sys of the whole process, driver threads included) per trap.
//   own contexts     each thread has its own context, as each guest process does
//   one context      the threads take turns with one context, as a guest that renders from a GCD queue
//
// Then a frame's readback, and checks that contexts of a sharegroup see each other's work (exit status 1 if not).
// PURPLISH_GL_EGL_FLUSH=1 compares with the EGL host flushing at every release.
//
// Built by the main build (gles_bench.cmake); `ninja gles_bench`.
#include <cstdio>
#ifdef PURPLISH_NO_GLES
int main() {
    puts("gles_bench: built without the GL host (IOS_USER_GLES=OFF)");
    return 0;
}
#else
#include <sys/resource.h>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <initializer_list>
#include <thread>
#include <vector>

#include "gles_host.h"
#define OUT_OF_TREE_BUILD 1
#include "hw/arm/guest-services/gles.h"

namespace {

constexpr uint32_t kMemSize = 16u << 20;
std::vector<uint8_t> g_mem;
std::atomic<uint32_t> g_brk{0x10000};
std::atomic<int> g_errors{0};
gles::Host* g_host;

int mem_rw(void*, uint32_t va, void* buf, size_t len, bool write) {
    if ((uint64_t)va + len > kMemSize || va < 0x1000) return -1;
    if (write) memcpy(&g_mem[va], buf, len);
    else memcpy(buf, &g_mem[va], len);
    return 0;
}
void* mem_translate(void*, uint32_t va, bool) { return va >= 0x1000 && va < kMemSize ? &g_mem[va] : nullptr; }
gles::GuestMemory g_gm{nullptr, mem_rw, mem_translate};

uint32_t galloc(uint32_t n) { return g_brk.fetch_add((n + 15) & ~15u); }

struct Caller {   // one guest thread's trap record and arrays
    uint32_t call, spill, data, ctx = 0;
    Caller() : call(galloc(gles::kCallSize)), spill(galloc(64)), data(galloc(32 * 1024)) {}
    int64_t qc(uint32_t slot, uint32_t c, std::initializer_list<uint32_t> a) {
        uint32_t w[8] = {slot, c, (uint32_t)a.size(), 0, 0, 0, 0, 0};
        if (a.size() <= 4) {
            uint32_t i = 0;
            for (uint32_t v : a) w[4 + i++] = v;
        } else {
            memcpy(&g_mem[spill], a.begin(), a.size() * 4);
            w[3] = spill;
        }
        uint32_t number = gles::kCallGles;
        memcpy(&g_mem[call], &number, 4);
        memcpy(&g_mem[call + 4], w, 32);
        if (!g_host->handle_call(g_gm, call)) g_errors++;
        int64_t r;
        memcpy(&r, &g_mem[call + 36], 8);
        return r;
    }
    int64_t gl(uint32_t id, std::initializer_list<uint32_t> a) { return qc(id, ctx, a); }
};

uint32_t F(float f) {
    uint32_t u;
    memcpy(&u, &f, 4);
    return u;
}

struct State {
    uint32_t group = 0, tex = 0, fbo = 0, rb = 0;
};

// A context with a 64x64 renderbuffer bound, and a texture to bind.
State setup(Caller& c) {
    State s;
    s.group = (uint32_t)c.qc(GLES_OP_NEW_SHAREGROUP, 0, {});
    c.ctx = (uint32_t)c.qc(GLES_OP_NEW_CONTEXT, 0, {s.group, 2});
    const uint32_t names = c.data;
    c.gl(GLES_ID_glGenTextures, {1, names});
    memcpy(&s.tex, &g_mem[names], 4);
    c.gl(GLES_ID_glGenFramebuffers, {1, names});
    memcpy(&s.fbo, &g_mem[names], 4);
    c.gl(GLES_ID_glGenRenderbuffers, {1, names});
    memcpy(&s.rb, &g_mem[names], 4);
    c.gl(GLES_ID_glBindRenderbuffer, {0x8D41, s.rb});
    c.gl(GLES_ID_glRenderbufferStorage, {0x8D41, 0x8058 /* RGBA8 */, 64, 64});
    c.gl(GLES_ID_glBindFramebuffer, {0x8D40, s.fbo});
    c.gl(GLES_ID_glFramebufferRenderbuffer, {0x8D40, 0x8CE0, 0x8D41, s.rb});
    c.gl(GLES_ID_glViewport, {0, 0, 64, 64});
    return s;
}

enum Kind { kGetError, kBind, kClear, kBatch };

void one(Caller& c, const State& s, Kind k, int i) {
    switch (k) {
    case kGetError: c.gl(GLES_ID_glGetError, {}); break;
    case kBind: c.gl(GLES_ID_glBindTexture, {0x0DE1, (i & 1) ? s.tex : 0}); break;
    case kClear:
        c.gl(GLES_ID_glClearColor, {F((i & 7) / 8.0f), F(0), F(0), F(1)});
        c.gl(GLES_ID_glClear, {0x4000});
        break;
    case kBatch: {   // 64 state calls in one trap, as the shim's command buffer sends them
        uint32_t* w = reinterpret_cast<uint32_t*>(&g_mem[c.data]);
        uint32_t n = 0;
        for (int j = 0; j < 64; j++) {
            w[n++] = GLES_ID_glBindTexture | 2u << 16;
            w[n++] = 0x0DE1;
            w[n++] = (j & 1) ? s.tex : 0;
        }
        c.qc(GLES_OP_BATCH, c.ctx, {c.data, n});
        break;
    }
    }
}

double cpu_now() {
    rusage r;
    getrusage(RUSAGE_SELF, &r);
    return r.ru_utime.tv_sec + r.ru_stime.tv_sec + (r.ru_utime.tv_usec + r.ru_stime.tv_usec) * 1e-6;
}

void report(const char* what, int threads, int traps, double wall, double cpu) {
    printf("%-34s %d thread%s  wall %7.2f us/trap  cpu %7.2f us/trap\n", what, threads, threads > 1 ? "s" : " ",
           wall * 1e6 / traps, cpu * 1e6 / traps);
}

void run(const char* what, Kind k, int threads, bool shared_context, int traps) {
    std::vector<Caller> callers(threads);
    std::vector<State> states(threads);
    for (int t = 0; t < threads; t++) {
        if (shared_context && t) {
            callers[t].ctx = callers[0].ctx;
            states[t] = states[0];
        } else {
            states[t] = setup(callers[t]);
        }
    }
    std::atomic<int> go{0}, turn{0};
    std::vector<std::thread> th;
    for (int t = 0; t < threads; t++)
        th.emplace_back([&, t] {
            go++;
            while (go.load() <= threads) std::this_thread::yield();
            for (int i = 0; i < traps / threads; i++) {
                if (shared_context && threads > 1) {   // strictly in turns, sleeping: no spinning in the CPU time
                    for (int v; (v = turn.load()) % threads != t;) turn.wait(v);
                    one(callers[t], states[t], k, i);
                    turn++;
                    turn.notify_all();
                } else {
                    one(callers[t], states[t], k, i);
                }
            }
        });
    while (go.load() < threads) std::this_thread::yield();
    const double c0 = cpu_now();
    const auto w0 = std::chrono::steady_clock::now();
    go++;
    for (auto& t : th) t.join();
    const double wall = std::chrono::duration<double>(std::chrono::steady_clock::now() - w0).count();
    report(what, threads, traps, wall, cpu_now() - c0);
    for (int t = 0; t < threads; t++) {
        if (shared_context && t) continue;
        const int64_t err = callers[t].gl(GLES_ID_glGetError, {});
        if (err) {
            printf("GL error 0x%llx\n", (unsigned long long)err);
            g_errors++;
        }
        callers[t].qc(GLES_OP_DELETE_CONTEXT, callers[t].ctx, {});
        callers[t].qc(GLES_OP_DELETE_SHAREGROUP, 0, {states[t].group});
    }
}

// Contexts of one sharegroup: what one did is there for the next, although none of them calls glFlush between.
// (A device asks for that glFlush; the bridge did not need it while it flushed on every release, and must not
// start to.) Each step draws in one context and reads the shared texture from another, on its own thread.
uint32_t attach(Caller& c, uint32_t tex) {
    c.gl(GLES_ID_glGenFramebuffers, {1, c.data});
    uint32_t fbo;
    memcpy(&fbo, &g_mem[c.data], 4);
    c.gl(GLES_ID_glBindFramebuffer, {0x8D40, fbo});
    c.gl(GLES_ID_glFramebufferTexture2D, {0x8D40, 0x8CE0, 0x0DE1, tex, 0});
    return fbo;
}
void paint(Caller& c, float r, float g) {
    c.gl(GLES_ID_glViewport, {0, 0, 16, 16});
    c.gl(GLES_ID_glClearColor, {F(r), F(g), F(0), F(1)});
    c.gl(GLES_ID_glClear, {0x4000});
}
void expect(Caller& c, const char* what, uint32_t rgba) {
    const uint32_t px = c.data + 64;
    c.gl(GLES_ID_glReadPixels, {7, 7, 1, 1, 0x1908, 0x1401, px});
    uint32_t got;
    memcpy(&got, &g_mem[px], 4);
    printf("%-34s %08x %s\n", what, got, got == rgba ? "ok" : "WRONG");
    if (got != rgba) g_errors++;
}
void sharing() {
    Caller a, b, d;
    const uint32_t group = (uint32_t)a.qc(GLES_OP_NEW_SHAREGROUP, 0, {});
    a.ctx = (uint32_t)a.qc(GLES_OP_NEW_CONTEXT, 0, {group, 2});
    b.ctx = (uint32_t)b.qc(GLES_OP_NEW_CONTEXT, 0, {group, 2});
    d.ctx = (uint32_t)d.qc(GLES_OP_NEW_CONTEXT, 0, {group, 2});
    a.gl(GLES_ID_glGenTextures, {1, a.data});
    uint32_t tex;
    memcpy(&tex, &g_mem[a.data], 4);
    a.gl(GLES_ID_glBindTexture, {0x0DE1, tex});
    a.gl(GLES_ID_glTexImage2D, {0x0DE1, 0, 0x1908, 16, 16, 0, 0x1908, 0x1401, 0});
    attach(a, tex);
    std::thread([&] {
        attach(b, tex);
    }).join();
    paint(a, 1, 0);
    std::thread([&] { expect(b, "drawn elsewhere, read here", 0xff0000ffu); }).join();
    std::thread([&] { paint(b, 0, 1); }).join();
    expect(a, "and back", 0xff00ff00u);
    attach(d, tex);
    paint(d, 1, 1);
    d.qc(GLES_OP_DELETE_CONTEXT, d.ctx, {});
    expect(a, "drawn by a context since deleted", 0xff00ffffu);
    a.qc(GLES_OP_DELETE_CONTEXT, a.ctx, {});
    b.qc(GLES_OP_DELETE_CONTEXT, b.ctx, {});
    a.qc(GLES_OP_DELETE_SHAREGROUP, 0, {group});
}

// A frame's readback as a present does it: 640x1136 BGRA out of an RGBA8 renderbuffer.
void readback(int frames) {
    Caller c;
    State s = setup(c);
    c.gl(GLES_ID_glRenderbufferStorage, {0x8D41, 0x8058, 640, 1136});
    const uint32_t px = galloc(640 * 1136 * 4);
    c.gl(GLES_ID_glClearColor, {F(1), F(0.5f), F(0), F(1)});
    c.gl(GLES_ID_glClear, {0x4000});
    c.gl(GLES_ID_glFinish, {});
    const double c0 = cpu_now();
    const auto w0 = std::chrono::steady_clock::now();
    for (int i = 0; i < frames; i++) c.gl(GLES_ID_glReadPixels, {0, 0, 640, 1136, 0x80E1 /* BGRA */, 0x1401, px});
    const double wall = std::chrono::duration<double>(std::chrono::steady_clock::now() - w0).count();
    report("glReadPixels 640x1136 BGRA", 1, frames, wall, cpu_now() - c0);
    c.qc(GLES_OP_DELETE_CONTEXT, c.ctx, {});
    c.qc(GLES_OP_DELETE_SHAREGROUP, 0, {s.group});
}

}  // namespace

int main(int argc, char** argv) {
    const int traps = argc > 1 ? atoi(argv[1]) : 20000;
    g_mem.assign(kMemSize, 0);
    gles::Host host({});
    g_host = &host;
    run("glGetError", kGetError, 1, false, traps);
    run("glGetError, own contexts", kGetError, 2, false, traps);
    run("glGetError, one context", kGetError, 2, true, traps);
    run("glBindTexture", kBind, 1, false, traps);
    run("glBindTexture, own contexts", kBind, 2, false, traps);
    run("glClearColor + glClear (2 traps)", kClear, 1, false, traps);
    run("batch of 64 glBindTexture", kBatch, 1, false, traps);
    readback(traps / 40);
    sharing();
    printf("%d errors\n", g_errors.load());
    return g_errors ? 1 : 0;
}
#endif
