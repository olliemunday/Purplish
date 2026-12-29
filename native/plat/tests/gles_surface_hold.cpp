// gles_surface_hold: a GL binding of an IOSurface keeps the surface's memory, as the GPU's mapping does on a
// device. The app releases a bound surface, another one lands at the same guest address, and the GL context still
// draws from, and writes to, the first. The real guest memory, gfx::Gfx and gles::Host, with the GL calls the
// guest's OpenGLES shim sends; only the IOSurface user client's four selectors are spelled out here.
//   ninja gles_surface_hold && ./gles_surface_hold       (needs GL; 0 = passed)
#include <unistd.h>

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <initializer_list>
#include <memory>
#include <vector>

#include "gfx/gfx.h"
#include "gles_host.h"
#define OUT_OF_TREE_BUILD 1             // the wire only, none of the host declarations
#include "hw/arm/guest-services/gles.h"  // GLES_ID_*, GLES_OP_*, surface FourCCs
#include "mem/guest_mem.h"

// On an EGL host a present comes back before its frame is in the surface; readers of the memory wait here
// (gles/src/egl_present.h).
#ifndef __APPLE__
extern "C" void gles_ios_settle(void) __attribute__((weak));
extern "C" uint64_t gles_egl_presents_taken(void) __attribute__((weak));
static void settle() { if (gles_ios_settle) gles_ios_settle(); }
static int64_t finished_later() { return gles_egl_presents_taken ? (int64_t)gles_egl_presents_taken() : -1; }
#else
static void settle() {}
static int64_t finished_later() { return -1; }
#endif

// What surface.cpp calls outside the surfaces: nothing is presented or paced here.
namespace gfx { void set_vsync_hz(double) {} }
namespace kern::qos {
void note_swap() {}
void host_thread_ui(const char*) {}
}  // namespace kern::qos

namespace {

mem::GuestMem* g_mem;
kern::iokit::UserClientHost g_uc;       // the task's IOSurfaceRootUserClient
std::shared_ptr<gfx::Gfx> g_gfx;

int gm_rw(void*, uint32_t va, void* buf, size_t len, bool write) {
    return (write ? g_mem->write(va, buf, len) : g_mem->read(va, buf, len)) ? 0 : -1;
}
void* gm_translate(void*, uint32_t va, bool) {      // as main.cpp gles_translate
    if (!g_mem->is_mapped(va)) return nullptr;
#ifdef IOSUSER_SOFTMEM
    return g_mem->page_ptr(va, true);
#else
    return g_mem->host_pages(va);
#endif
}
#ifdef GLES_HOST_HAS_HOLD
void* gm_hold(void* o, uint32_t id, uint32_t va, uint32_t len, void** host, uint64_t* serial) {
    return g_gfx->hold(o, id, va, len, host, serial);
}
#endif

// ---- guest heap for the calls' arguments ----
constexpr uint32_t kHeap = 0x40000000, kHeapSize = 1u << 20;
uint32_t g_brk = kHeap;
uint32_t galloc(uint32_t n) {
    uint32_t a = (g_brk + 15) & ~15u;
    g_brk = a + n;
    if (g_brk > kHeap + kHeapSize) { fprintf(stderr, "guest heap full\n"); exit(2); }
    return a;
}
uint32_t gdata(const void* p, size_t n) {
    uint32_t a = galloc((uint32_t)n);
    g_mem->write(a, p, n);
    return a;
}
uint32_t rd32(uint32_t a) {
    uint32_t v = 0;
    g_mem->read(a, &v, 4);
    return v;
}
uint32_t F(float f) {
    uint32_t u;
    memcpy(&u, &f, 4);
    return u;
}

gles::Host* g_host;
gles::GuestMemory g_gm;
uint32_t g_call, g_spill, g_ctx;
int g_failed;

int64_t qc(uint32_t slot, uint32_t ctx, std::initializer_list<uint32_t> a) {
    uint32_t w[8] = {slot, ctx, (uint32_t)a.size(), 0, 0, 0, 0, 0};
    if (a.size() <= 4) {
        uint32_t i = 0;
        for (uint32_t v : a) w[4 + i++] = v;
    } else {
        g_mem->write(g_spill, a.begin(), a.size() * 4);
        w[3] = g_spill;
    }
    uint32_t number = gles::kCallGles;
    g_mem->write(g_call, &number, 4);
    g_mem->write(g_call + 4, w, 32);
    if (!g_host->handle_call(g_gm, g_call)) { fprintf(stderr, "call %u not handled\n", slot); exit(2); }
    int64_t r = 0;
    g_mem->read(g_call + 36, &r, 8);
    return r;
}
int64_t gl(uint32_t id, std::initializer_list<uint32_t> a) { return qc(id, g_ctx, a); }

enum : uint32_t {
    TEXTURE_2D = 0x0DE1, FRAMEBUFFER = 0x8D40, COLOR_ATTACHMENT0 = 0x8CE0, FRAMEBUFFER_COMPLETE = 0x8CD5,
    COLOR_BUFFER_BIT = 0x4000, TRIANGLE_STRIP = 5, FLOAT = 0x1406, TEX_MIN = 0x2801, TEX_MAG = 0x2800,
    TEX_WRAP_S = 0x2802, TEX_WRAP_T = 0x2803, CLAMP = 0x812F, NEAREST = 0x2600, VERTEX_SHADER = 0x8B31,
    FRAGMENT_SHADER = 0x8B30,
};
constexpr uint32_t kSide = 64;
constexpr uint32_t kGreen = 0xff00ff00, kRed = 0xffff0000, kBlue = 0xff0000ff;     // BGRA words

// ---- the IOSurface user client, as coresurface.cpp drives Gfx ----
struct Surf { uint32_t id, va; };
Surf create(uint32_t id, uint32_t colour, uint32_t fmt = GLES_SURFACE_BGRA32) {
    auto s = std::make_shared<gfx::Surface>();
    s->id = id;
    s->width = s->height = kSide;
    s->bytesPerRow = kSide * 4;
    s->allocSize = kSide * kSide * 4;
    s->pixelFormat = fmt;
    uint32_t va;
    {
        std::lock_guard<std::mutex> lk(g_gfx->mu);
        g_gfx->surfaces[id] = s;
        if (!g_gfx->ensureMapped(*s, &g_uc)) { fprintf(stderr, "surface not mapped\n"); exit(2); }
        g_gfx->retain(*s, &g_uc);
        va = s->maps[&g_uc];
    }
    std::vector<uint32_t> px((size_t)kSide * kSide, colour);
    g_mem->write(va, px.data(), px.size() * 4);
    return {id, va};
}
// The app's last release: the task's mapping goes and the surface is forgotten. Returns its memory, to see
// whether anything still keeps it.
std::weak_ptr<void> release(const Surf& s) {
    std::lock_guard<std::mutex> lk(g_gfx->mu);
    auto p = g_gfx->surfaces[s.id];
#ifdef IOS_USER_SOFT_MMU
    std::weak_ptr<void> memory = p->memObj;
#else
    std::weak_ptr<void> memory = p->hostMem;
#endif
    g_gfx->release(*p, &g_uc);
    g_gfx->surfaces.erase(s.id);
    return memory;
}
// The next surface made after `a` went: tried again until the freed memory is handed out to it once more, so that
// an old host pointer names it. That happens at once on Apple (the host pointer is the guest address); with soft
// memory the freed frames come back from the pool after a few rounds, and never while something holds them.
Surf successor(uint32_t id, const void* old_host) {
    Surf s = create(id, kRed);
    for (int i = 0; i < 64 && gm_translate(nullptr, s.va, false) != old_host; i++) {
        release(s);
        s = create(id, kRed);
    }
    return s;
}
uint32_t pixel(const Surf& s) { return rd32(s.va + (kSide / 2) * kSide * 4 + kSide / 2 * 4); }
void check(const char* what, bool ok, uint32_t got = 0) {
    printf("%-64s %s", what, ok ? "ok" : "FAIL");
    if (!ok && got) printf(" (0x%08x)", got);
    printf("\n");
    g_failed += !ok;
}

// Video frames: a luma plane and a chroma plane in one surface (grey: chroma 128).
constexpr uint32_t k420v = 0x34323076, kChroma = kSide * kSide;
void fill_nv12(const Surf& s, uint8_t luma) {
    std::vector<uint8_t> px((size_t)kChroma * 3 / 2, 128);
    memset(px.data(), luma, kChroma);
    g_mem->write(s.va, px.data(), px.size());
}
uint8_t luma(const Surf& s) {
    uint8_t y = 0;
    g_mem->read(s.va + (kSide / 2) * kSide + kSide / 2, &y, 1);
    return y;
}

// ---- GL ----
uint32_t gen(uint32_t id) {
    uint32_t p = galloc(4);
    gl(id, {1, p});
    return rd32(p);
}
uint32_t texture() {
    uint32_t t = gen(GLES_ID_glGenTextures);
    gl(GLES_ID_glBindTexture, {TEXTURE_2D, t});
    gl(GLES_ID_glTexParameteri, {TEXTURE_2D, TEX_MIN, NEAREST});
    gl(GLES_ID_glTexParameteri, {TEXTURE_2D, TEX_MAG, NEAREST});
    gl(GLES_ID_glTexParameteri, {TEXTURE_2D, TEX_WRAP_S, CLAMP});
    gl(GLES_ID_glTexParameteri, {TEXTURE_2D, TEX_WRAP_T, CLAMP});
    return t;
}
int64_t bind_surface(const Surf& s) {
    return gl(GLES_OP_BIND_SURFACE, {TEXTURE_2D, s.va, kSide * 4, kSide, kSide, GLES_SURFACE_BGRA32, 0, 0, s.id});
}
int64_t bind_nv12(const Surf& s) {
    return gl(GLES_OP_BIND_SURFACE, {TEXTURE_2D, s.va, kSide, kSide, kSide, k420v, s.va + kChroma, kSide, s.id});
}
void unbind_surface() { gl(GLES_OP_BIND_SURFACE, {TEXTURE_2D, 0, 0, 0, 0, 0, 0, 0, 0}); }
uint32_t framebuffer_on(uint32_t tex) {
    uint32_t fbo = gen(GLES_ID_glGenFramebuffers);
    gl(GLES_ID_glBindFramebuffer, {FRAMEBUFFER, fbo});
    gl(GLES_ID_glFramebufferTexture2D, {FRAMEBUFFER, COLOR_ATTACHMENT0, TEXTURE_2D, tex, 0});
    if (gl(GLES_ID_glCheckFramebufferStatus, {FRAMEBUFFER}) != FRAMEBUFFER_COMPLETE) {
        fprintf(stderr, "framebuffer incomplete\n");
        exit(2);
    }
    gl(GLES_ID_glViewport, {0, 0, kSide, kSide});
    return fbo;
}
uint32_t shader(uint32_t type, const char* src) {
    uint32_t sh = (uint32_t)gl(GLES_ID_glCreateShader, {type});
    uint32_t text = gdata(src, strlen(src) + 1);
    gl(GLES_ID_glShaderSource, {sh, 1, gdata(&text, 4), 0});
    gl(GLES_ID_glCompileShader, {sh});
    return sh;
}
void sampling_program() {
    uint32_t prog = (uint32_t)gl(GLES_ID_glCreateProgram, {});
    gl(GLES_ID_glAttachShader, {prog, shader(VERTEX_SHADER,
        "attribute vec2 a_pos;\nvarying mediump vec2 v_uv;\n"
        "void main() { gl_Position = vec4(a_pos, 0.0, 1.0); v_uv = a_pos * 0.5 + 0.5; }\n")});
    gl(GLES_ID_glAttachShader, {prog, shader(FRAGMENT_SHADER,
        "precision mediump float;\nvarying mediump vec2 v_uv;\nuniform sampler2D u_tex;\n"
        "void main() { gl_FragColor = texture2D(u_tex, v_uv); }\n")});
    gl(GLES_ID_glBindAttribLocation, {prog, 0, gdata("a_pos", 6)});
    gl(GLES_ID_glLinkProgram, {prog});
    gl(GLES_ID_glUseProgram, {prog});
    static const float quad[8] = {-1, -1, 1, -1, -1, 1, 1, 1};
    gl(GLES_ID_glVertexAttribPointer, {0, 2, FLOAT, 0, 0, gdata(quad, sizeof quad)});
    gl(GLES_ID_glEnableVertexAttribArray, {0});
}

// Draws texture `tex` over `out` (through a framebuffer of its own) and writes the frame back.
uint32_t draw_with(uint32_t tex, const Surf& out) {
    uint32_t target = texture();
    bind_surface(out);
    framebuffer_on(target);
    gl(GLES_ID_glBindTexture, {TEXTURE_2D, tex});
    usleep(30000);      // past the re-check interval: the draw looks at the surface's memory again
    gl(GLES_ID_glDrawArrays, {TRIANGLE_STRIP, 0, 4});
    gl(GLES_ID_glFinish, {});
    return pixel(out);
}

}  // namespace

int main() {
    g_mem = new mem::GuestMem;
    if (!g_mem->map(kHeap, kHeapSize, 3)) { fprintf(stderr, "no guest heap\n"); return 2; }
    g_uc.space = g_mem;
    g_uc.pid = 1;
    g_uc.write = [](uint32_t a, const void* p, size_t n) { return g_mem->write(a, p, n); };
    g_uc.map_shared = [](void* p, uint32_t size) { return g_mem->map_shared(p, size, 3); };
    g_uc.unmap_shared = [](uint32_t a, uint32_t size) { g_mem->unmap_shared(a, size); };
#ifdef IOS_USER_SOFT_MMU
    g_uc.map_object = [](const std::shared_ptr<mem::MemObject>& o, uint32_t size) {
        return g_mem->map_shared(o, 0, size, 3);
    };
#endif
    g_gfx = std::make_shared<gfx::Gfx>(gfx::Config{});

    g_gm.opaque = g_mem;
    g_gm.rw = gm_rw;
    g_gm.translate = gm_translate;
#ifdef GLES_HOST_HAS_HOLD
    g_gm.hold = gm_hold;
    g_gm.unhold = gfx::Gfx::unhold;
#endif
    gles::Host host({});
    g_host = &host;
    g_call = galloc(256);
    g_spill = galloc(256);
    uint32_t group = (uint32_t)qc(GLES_OP_NEW_SHAREGROUP, 0, {});
    int64_t ctx = qc(GLES_OP_NEW_CONTEXT, 0, {group, 2});
    if (ctx == -1) { fprintf(stderr, "no ES 2.0 context\n"); return 2; }
    g_ctx = (uint32_t)ctx;
    sampling_program();

    {   // sampled after the release, another surface at the address
        Surf a = create(100, kGreen), out = create(101, 0);
        uint32_t t = texture();
        bind_surface(a);
        const void* old = gm_translate(nullptr, a.va, false);
        release(a);
        Surf b = successor(102, old);
        check("sample: the new surface is at the old address", b.va == a.va, b.va);
        uint32_t got = draw_with(t, out);
        check("sample: the texture still shows its own surface", got == kGreen, got);
        check("sample: the new surface is untouched", pixel(b) == kRed, pixel(b));
        release(b);
        release(out);
    }
    {   // rendered into, released before the frame is written back
        Surf a = create(110, kGreen);
        uint32_t t = texture();
        bind_surface(a);
        framebuffer_on(t);
        gl(GLES_ID_glClearColor, {F(0), F(0), F(1), F(1)});
        gl(GLES_ID_glClear, {COLOR_BUFFER_BIT});
        const void* old = gm_translate(nullptr, a.va, false);
        std::weak_ptr<void> memory = release(a);
        Surf b = successor(111, old);
        check("write: the new surface is at the old address", b.va == a.va, b.va);
        gl(GLES_ID_glFinish, {});
        check("write: the frame stays out of the new surface", pixel(b) == kRed, pixel(b));
        uint32_t name = gdata(&t, 4);
        gl(GLES_ID_glDeleteTextures, {1, name});
        check("write: deleting the texture frees the surface's memory", memory.expired());
        release(b);
    }
    Surf probe = create(130, 0);
    fill_nv12(probe, 235);
    uint32_t video = texture();
    if (bind_nv12(probe) != 0) {
        printf("NV12: this GL host does not bind it, not tested\n");
    } else {
        {   // sampled after the release: the chroma and luma planes are read again from the held memory
            Surf out = create(131, 0);
            const void* old = gm_translate(nullptr, probe.va, false);
            release(probe);
            Surf b = successor(132, old);
            fill_nv12(b, 16);
            uint32_t got = draw_with(video, out);
            check("NV12 sample: white, as its own surface", (got & 0xff) > 0xe0 && (got >> 8 & 0xff) > 0xe0, got);
            release(b);
            release(out);
        }
        for (int gone = 0; gone < 2; gone++) {  // rendered into: the planes are written back
            Surf a = create(140, 0);
            fill_nv12(a, 16);
            uint32_t t = texture();
            bind_nv12(a);
            framebuffer_on(t);
            gl(GLES_ID_glClearColor, {F(1), F(1), F(1), F(1)});
            gl(GLES_ID_glClear, {COLOR_BUFFER_BIT});
            const void* old = gm_translate(nullptr, a.va, false);
            Surf b = a;
            if (gone) {
                release(a);
                b = successor(141, old);
                fill_nv12(b, 16);
            }
            gl(GLES_ID_glFinish, {});
            if (gone) check("NV12 write: the frame stays out of the new surface", luma(b) == 16, luma(b));
            else check("NV12 write: the frame reaches its surface", luma(b) > 0xe0, luma(b));
            uint32_t name = gdata(&t, 4);
            gl(GLES_ID_glDeleteTextures, {1, name});
            release(b);
        }
    }
    {   // a present: the drawable's rows are written through a hold taken for the call
        Surf drawable = create(150, kRed);
        gl(GLES_OP_DRAWABLE_STORAGE, {kSide, kSide});
        gl(GLES_ID_glBindFramebuffer, {FRAMEBUFFER, 0});
        gl(GLES_ID_glViewport, {0, 0, kSide, kSide});
        gl(GLES_ID_glClearColor, {F(0), F(0), F(1), F(1)});
        gl(GLES_ID_glClear, {COLOR_BUFFER_BIT});
        int64_t r = gl(GLES_OP_PRESENT_SURFACE, {drawable.va, kSide * 4, kSide, kSide, GLES_SURFACE_BGRA32});
        settle();
        check("present: the frame reaches the drawable", r == 0 && pixel(drawable) == kBlue, pixel(drawable));

        // Frames one after another into two surfaces, the lower half of each another colour (a scissored clear,
        // whose scissor stays on): every frame whole and the right way up in its own surface.
        Surf other = create(151, kRed);
        gl(GLES_ID_glScissor, {0, 0, kSide, kSide / 2});   // GL's lower half
        int64_t bad = 0, error = 0;
        for (int i = 0; i < 40; i++) {
            Surf& to = i & 1 ? other : drawable;
            gl(GLES_ID_glDisable, {0x0C11 /* SCISSOR_TEST */});
            gl(GLES_ID_glClearColor, {F(i & 2 ? 1 : 0), F(0), F(i & 2 ? 0 : 1), F(1)});
            gl(GLES_ID_glClear, {COLOR_BUFFER_BIT});
            gl(GLES_ID_glEnable, {0x0C11});
            gl(GLES_ID_glClearColor, {F(0), F(1), F(0), F(1)});
            gl(GLES_ID_glClear, {COLOR_BUFFER_BIT});
            if (i & 4) gl(GLES_ID_glColorMask, {0, uint32_t(i & 1), 0, 0});   // what a game leaves behind is not the frame's
            if (i == 10) gl(GLES_ID_glEnable, {0xdead});            // nor is an error of its own the present's
            r |= gl(GLES_OP_PRESENT_SURFACE, {to.va, kSide * 4, kSide, kSide, GLES_SURFACE_BGRA32});
            gl(GLES_ID_glColorMask, {1, 1, 1, 1});
            if (i == 11) error = gl(GLES_ID_glGetError, {});
            if (i % 5) continue;   // the others: the next frame comes while this one is on its way
            settle();
            const uint32_t top = i & 2 ? kRed : kBlue;
            for (uint32_t y = 0; y < kSide; y++)
                for (uint32_t x = 0; x < kSide; x++) {
                    uint32_t px = 0;
                    g_mem->read(to.va + (y * kSide + x) * 4, &px, 4);
                    bad += px != (y < kSide / 2 ? top : kGreen);
                }
        }
        check("present: frames in a row, each whole and upright", r == 0 && bad == 0, (uint32_t)bad);
        check("present: the guest's own GL error stays for it", error == 0x0500 /* INVALID_ENUM */, (uint32_t)error);
        check("present: none of them kept the caller waiting", finished_later() < 0 || finished_later() == 41, (uint32_t)finished_later());
        gl(GLES_ID_glDisable, {0x0C11});

        // A layer without alpha (RGB565): whatever alpha is drawn, the surface gets 255.
        gl(GLES_OP_DRAWABLE_STORAGE, {kSide, kSide, 0x8D62});
        gl(GLES_ID_glClearColor, {F(0), F(1), F(0), F(0)});
        gl(GLES_ID_glClear, {COLOR_BUFFER_BIT});
        r = gl(GLES_OP_PRESENT_SURFACE, {drawable.va, kSide * 4, kSide, kSide, GLES_SURFACE_BGRA32});
        settle();
        check("present: a drawable without alpha gives 255", r == 0 && pixel(drawable) == kGreen, pixel(drawable));
        gl(GLES_OP_DRAWABLE_STORAGE, {kSide, kSide, 0x8058 /* RGBA8 */});

        // The surface goes while a frame for it is on its way: that writes to the memory it holds, no one else's.
        gl(GLES_ID_glClearColor, {F(0), F(0), F(1), F(1)});
        gl(GLES_ID_glClear, {COLOR_BUFFER_BIT});
        gl(GLES_OP_PRESENT_SURFACE, {other.va, kSide * 4, kSide, kSide, GLES_SURFACE_BGRA32});
        std::weak_ptr<void> gone = release(other);
        settle();
        for (int i = 0; i < 200 && !gone.expired(); i++) usleep(1000);
        check("present: a surface released meanwhile is freed after it", gone.expired());
        release(drawable);
    }
    {   // occlusion queries (iOS's Maps makes them): did anything of what was drawn show?
        constexpr uint32_t kAny = 0x8C2F, kResult = 0x8866, kAvailable = 0x8867, kScissor = 0x0C11;
        Surf out = create(140, kRed);
        uint32_t target = texture(), names = galloc(12), value = galloc(4);
        bind_surface(out);
        framebuffer_on(target);
        gl(GLES_ID_glBindTexture, {TEXTURE_2D, texture()});
        while (gl(GLES_ID_glGetError, {})) {}
        gl(GLES_ID_glGenQueries, {3, names});
        const uint32_t seen = rd32(names), hidden = rd32(names + 4), nested = rd32(names + 8);
        check("queries: three names", seen && hidden && nested && seen != hidden && hidden != nested);
        auto draw = [&](uint32_t q) {
            gl(GLES_ID_glBeginQuery, {kAny, q});
            gl(GLES_ID_glDrawArrays, {TRIANGLE_STRIP, 0, 4});
            gl(GLES_ID_glEndQuery, {kAny});
        };
        draw(seen);
        gl(GLES_ID_glEnable, {kScissor});
        gl(GLES_ID_glScissor, {0, 0, 0, 0});
        draw(hidden);
        gl(GLES_ID_glDisable, {kScissor});
        auto result = [&](uint32_t q) {
            g_mem->write(value, "\x77\x77\x77\x77", 4);
            gl(GLES_ID_glGetQueryObjectuiv, {q, kResult, value});
            return rd32(value);
        };
        check("queries: a quad in sight gives 1", result(seen) == 1, result(seen));
        check("queries: one clipped away gives 0", result(hidden) == 0, result(hidden));
        gl(GLES_ID_glGetQueryObjectuiv, {seen, kAvailable, value});
        check("queries: a result read is available", rd32(value) == 1, rd32(value));
        // names made and deleted while a query runs leave it alone, and its own name may go
        gl(GLES_ID_glBeginQuery, {kAny, nested});
        gl(GLES_ID_glDrawArrays, {TRIANGLE_STRIP, 0, 4});
        gl(GLES_ID_glDeleteQueries, {1, names});
        gl(GLES_ID_glGenQueries, {1, names});
        gl(GLES_ID_glEndQuery, {kAny});
        check("queries: one that ran across others' names gives 1", result(nested) == 1, result(nested));
        check("queries: no GL error so far", gl(GLES_ID_glGetError, {}) == 0);
        gl(GLES_ID_glBeginQuery, {0x8914 /* SAMPLES_PASSED */, hidden});
#ifndef __APPLE__
        check("queries: a desktop target is refused", gl(GLES_ID_glGetError, {}) == 0x0500);
#endif
        gl(GLES_ID_glBeginQuery, {kAny, hidden});       // still running when the context goes
        release(out);
    }
    {   // the reference goes with a rebind, a detach and a delete, however often it was bound
        Surf a = create(120, kGreen), b = create(121, kRed);
        uint32_t t = texture();
        for (int i = 0; i < 100; i++) bind_surface(a);
        std::weak_ptr<void> first = release(a);
        bind_surface(b);
        check("lifetime: binding another surface frees the first", first.expired());
        std::weak_ptr<void> second = release(b);
        unbind_surface();
        check("lifetime: detaching frees it", second.expired());
        Surf c = create(122, kGreen);
        bind_surface(c);
        std::weak_ptr<void> third = release(c);
        uint32_t name = gdata(&t, 4);
        gl(GLES_ID_glDeleteTextures, {1, name});
        check("lifetime: deleting the texture frees it", third.expired());
        Surf d = create(123, kGreen);
        texture();
        bind_surface(d);
        std::weak_ptr<void> fourth = release(d);
        qc(GLES_OP_DELETE_CONTEXT, g_ctx, {});
        qc(GLES_OP_DELETE_SHAREGROUP, 0, {group});
        check("lifetime: dropping the context frees it", fourth.expired());
    }
    printf("%s\n", g_failed ? "FAILED" : "passed");
    return g_failed ? 1 : 0;
}
