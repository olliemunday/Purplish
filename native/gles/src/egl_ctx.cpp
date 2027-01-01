/*
 * EGL + OpenGL ES contexts for the GL bridge off Apple (see egl_ctx.h). No window system: contexts are
 * made current without a surface (EGL_KHR_surfaceless_context), or on a 1x1 pbuffer of their own where
 * that is missing (PURPLISH_GL_EGL_PBUFFER=1 forces it).
 *
 * OpenGL ES 1.1 is the host driver's own, as on iPhone (kEAGLRenderingAPIOpenGLES1), where that passes
 * a short test; else the context is an ES 3 one with the layer of es1_gl.h, which the bridge's calls then
 * go to (es1_mode). PURPLISH_GL_ES1: 0 refuses ES1 guests, "layer" and "driver" choose.
 *
 * The bridge binds a context and lets it go again around every guest GL trap, and letting go flushes by
 * default: the driver then submits the trap's few commands on their own (on a tiled GPU that also splits
 * the render pass). With EGL_KHR_context_flush_control contexts are made to keep their commands when
 * released. What that flush gave is kept by hand: before a context of a sharegroup is bound, a sibling
 * that let go with commands pending is flushed, and so is a context about to be destroyed, so every
 * context of the group still sees all that was done before. PURPLISH_GL_EGL_FLUSH=1 keeps the old way.
 * Calls into this file are made one at a time (the bridge's lock), except a thread letting go of its own context.
 *
 * Kept contexts. eglMakeCurrent costs far more than a GL trap (on the Android emulator's host GPU it was two
 * thirds of the compositor's time), so a guest thread keeps its context current when the bridge's lock is released
 * (gles_egl_keep) and binds nothing at its next call. A context is current on one thread at a time, and binding one
 * flushes a sibling that let go with work pending, so: no thread has a context of a group current while another
 * binds or destroys one of that group. The one that wants it (it holds the bridge's lock) pokes the holder and
 * waits (take). The holder lets go by itself, without the bridge's lock, whenever it is not running guest code:
 * on every system call and Mach trap (Kernel::on_svc), whenever cpu::Cpu::run comes out of guest code (a poke, a
 * halt for a signal, suspend or exit), before a guest fault takes Ipc::mu, before any sleep or wait inside a GL
 * call (present pacing, the app-inactive gate, the bridge's lock itself when it is not free at once), and at thread
 * exit (cpu/gl_hold.h). Why nothing deadlocks: only the owner of the bridge's lock waits for a context, so there is
 * one waiter at a time; a holder is running guest code (the poke brings it out) or is in a callback from it that
 * either lets go first or takes only locks whose owners never wait for the bridge's lock (guest memory's, the
 * JIT's). Anything new that can block a thread in guest code or in a GL call must call glhold::drop() first.
 * PURPLISH_GL_EGL_KEEP=0: every call lets go when the lock is released, as before.
 *
 * Windows. ANGLE on D3D11 keeps one state per device, and all contexts are on one device: a context that becomes
 * current forgets what the last one had set, and a context that stayed current elsewhere is not told (its next draw
 * had no program and read a null pointer). So there all GL is under one more lock (gles_egl_device_lock), the
 * presents' thread too, and a kept context is bound again when another has been bound since. It comes after the
 * bridge's lock, and who waits for another thread while holding it lets it go (gles_egl_device_yield).
 *
 * EGL has no sharegroup object: a group here is a context that is never made current, which every
 * context of the group shares with, so the group's objects outlive any one context.
 *
 * License: GPL-2.0-or-later (links against qemu-ios's gles-host.c; see vendor/COPYING).
 */
#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <GLES/gl.h>
#include <GLES/glext.h>
#include <GLES2/gl2.h>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>

#include "../../cpu/gl_hold.h"
#include "egl_ctx.h"
#include "egl_present.h"
#include "es1_gl.h"

#ifndef EGL_PLATFORM_SURFACELESS_MESA
#define EGL_PLATFORM_SURFACELESS_MESA 0x31DD
#endif
#ifndef EGL_OPENGL_ES3_BIT_KHR
#define EGL_OPENGL_ES3_BIT_KHR 0x0040
#endif

namespace {

constexpr uint32_t kContextTag = 0x45474c43, kGroupTag = 0x45474c47;   // gles_egl_release takes either

#ifndef EGL_CONTEXT_RELEASE_BEHAVIOR_KHR
#define EGL_CONTEXT_RELEASE_BEHAVIOR_KHR 0x2097
#define EGL_CONTEXT_RELEASE_BEHAVIOR_NONE_KHR 0
#endif

struct Context;
struct Thread;

#ifdef _WIN32
constexpr bool kOneDeviceState = true;
#else
constexpr bool kOneDeviceState = false;
#endif
std::mutex& g_dev_mu = *new std::mutex;
const void* g_dev_bound = nullptr;   // the Context or Worker bound last, if it still is somewhere (under g_dev_mu)
thread_local int t_dev_depth = 0;

struct DeviceHold {
    DeviceHold() { gles_egl_device_lock(); }
    ~DeviceHold() { gles_egl_device_unlock(); }
};

// Who has a context of a group current. Leaf locks: nothing else is taken under them. Never destroyed, as threads
// let go of their contexts while the process ends.
std::mutex& g_hold_mu = *new std::mutex;
std::condition_variable& g_hold_cv = *new std::condition_variable;

struct Group {
    uint32_t tag = kGroupTag;
    Context* unflushed = nullptr;   // released without a flush; only one can be, since binding a sibling flushes it
    Thread* holder = nullptr;       // has one of the group's contexts current (under g_hold_mu)
    std::atomic<int> refs{1};
    EGLContext root = EGL_NO_CONTEXT;
    struct Worker {   // the presents' context (egl_present.h), made at the first one; current only on their thread
        EGLContext ctx = EGL_NO_CONTEXT;
        EGLSurface surface = EGL_NO_SURFACE;
    } worker;
    bool worker_tried = false;
    bool es2 = false;               // the guest's API
    bool es3 = false;               // the host context's version: also an ES1 guest's under the layer
    es1_share* share1 = nullptr;    // the layer's
};

struct Context {
    uint32_t tag = kContextTag;
    EGLContext ctx = EGL_NO_CONTEXT;
    EGLSurface surface = EGL_NO_SURFACE;
    Group* group = nullptr;
    bool fresh = true;
    bool no_flush = false;          // its release keeps the pending commands
    es1_context* es1 = nullptr;     // the layer's state, of an ES1 guest's ES 3 context
    std::atomic<bool> lost{false};
};

bool env_on(const char* name) {
    const char* e = getenv(name);
    return e && atoi(e) != 0;
}

bool has_word(const char* list, const char* word) {
    size_t n = strlen(word);
    for (const char* p = list; p && (p = strstr(p, word)); p += n)
        if ((p == list || p[-1] == ' ') && (!p[n] || p[n] == ' ')) return true;
    return false;
}

struct Display {
    EGLDisplay dpy = EGL_NO_DISPLAY;
    bool surfaceless = false;
    bool flush_control = false;

    Display() {
        const char* client = eglQueryString(EGL_NO_DISPLAY, EGL_EXTENSIONS);
        EGLint major = 0, minor = 0;
        if (has_word(client, "EGL_MESA_platform_surfaceless") && has_word(client, "EGL_EXT_platform_base")) {
            auto get = (PFNEGLGETPLATFORMDISPLAYEXTPROC)eglGetProcAddress("eglGetPlatformDisplayEXT");
            EGLDisplay d = get ? get(EGL_PLATFORM_SURFACELESS_MESA, (void*)EGL_DEFAULT_DISPLAY, nullptr) : EGL_NO_DISPLAY;
            if (d != EGL_NO_DISPLAY && eglInitialize(d, &major, &minor)) dpy = d;
        }
        if (dpy == EGL_NO_DISPLAY) {
            EGLDisplay d = eglGetDisplay(EGL_DEFAULT_DISPLAY);
            if (d != EGL_NO_DISPLAY && eglInitialize(d, &major, &minor)) dpy = d;
        }
        if (dpy == EGL_NO_DISPLAY) {
            fprintf(stderr, "[gles-egl] no EGL display (0x%x)\n", eglGetError());
            return;
        }
        surfaceless = has_word(eglQueryString(dpy, EGL_EXTENSIONS), "EGL_KHR_surfaceless_context") &&
                      !env_on("PURPLISH_GL_EGL_PBUFFER");
        flush_control = has_word(eglQueryString(dpy, EGL_EXTENSIONS), "EGL_KHR_context_flush_control") &&
                        !env_on("PURPLISH_GL_EGL_FLUSH");
        fprintf(stderr, "[gles-egl] EGL %d.%d (%s), %s, release %s\n", major, minor, eglQueryString(dpy, EGL_VENDOR),
                surfaceless ? "surfaceless" : "1x1 pbuffers", flush_control ? "keeps pending work" : "flushes");
    }
};

Display& display() {
    static Display d;
    return d;
}

// An 8888 config for the API; the colour depth only matters to the pbuffer, which nothing draws to.
bool choose_config(const Display& d, bool es2, EGLConfig* out) {
    const EGLint attribs[] = {EGL_SURFACE_TYPE, d.surfaceless ? 0 : EGL_PBUFFER_BIT,   // not the default, WINDOW
                              EGL_RENDERABLE_TYPE, es2 ? EGL_OPENGL_ES3_BIT_KHR : EGL_OPENGL_ES_BIT,
                              EGL_RED_SIZE, 8, EGL_GREEN_SIZE, 8, EGL_BLUE_SIZE, 8, EGL_ALPHA_SIZE, 8, EGL_NONE};
    EGLConfig configs[256];
    EGLint n = 0;
    if (!eglChooseConfig(d.dpy, attribs, configs, 256, &n) || n <= 0) return false;
    *out = configs[0];
    for (EGLint i = 0; i < n; i++) {   // eglChooseConfig sorts deeper colour first: prefer an exact 8
        EGLint red = 0;
        if (eglGetConfigAttrib(d.dpy, configs[i], EGL_RED_SIZE, &red) && red == 8) {
            *out = configs[i];
            break;
        }
    }
    return true;
}

// eglMakeCurrent for `who` (nullptr: of nothing). The device is held.
bool bind(EGLSurface surface, EGLContext ctx, const void* who) {
    const EGLDisplay dpy = display().dpy;
    if (kOneDeviceState) {
        // Binding what this thread has current already does nothing, so it goes first.
        if (who && g_dev_bound != who && eglGetCurrentContext() == ctx)
            eglMakeCurrent(dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
        g_dev_bound = nullptr;
    }
    if (!eglMakeCurrent(dpy, surface, surface, ctx)) return false;
    if (kOneDeviceState) g_dev_bound = who;
    return true;
}
bool bind_none() { return bind(EGL_NO_SURFACE, EGL_NO_CONTEXT, nullptr); }

struct Thread {
    Context* current = nullptr;
    bool used = false;
    Group* holds = nullptr;          // the group whose `holder` this thread is
    glhold::Poke kick;               // while it keeps a context (under g_hold_mu)
    ~Thread();
};
thread_local Thread t_thread;

// This thread's current context is now one of `g`'s (nullptr: it has none).
void hold(Thread& t, Group* g) {
    std::lock_guard<std::mutex> l(g_hold_mu);
    if (t.holds && t.holds != g) {
        t.holds->holder = nullptr;
        g_hold_cv.notify_all();
    }
    t.holds = g;
    if (g) {
        g->holder = &t;
    } else {
        t.kick = {};
        glhold::release = nullptr;
    }
}

// Until no other thread has a context of `g` current. Only the owner of the bridge's lock waits here.
void take(Group* g) {
    {
        std::lock_guard<std::mutex> l(g_hold_mu);
        if (!g->holder || g->holder == &t_thread) return;
    }
    gles_egl_device_yield yield;   // the holder needs the device to let go
    std::unique_lock<std::mutex> l(g_hold_mu);
    if (!g->holder || g->holder == &t_thread) return;
    const auto since = std::chrono::steady_clock::now();
    bool said = false;
    while (g->holder && g->holder != &t_thread) {
        // Again each time: the first may have landed before the thread went into guest code.
        if (g->holder->kick.fn) g->holder->kick.fn(g->holder->kick.arg);
        g_hold_cv.wait_for(l, std::chrono::milliseconds(1));
        if (!said && std::chrono::steady_clock::now() - since > std::chrono::seconds(2)) {
            fprintf(stderr, "[gles-egl] still waiting after 2 s for a context another thread keeps\n");
            said = true;
        }
    }
}

// Runs what `c` still has pending. It is current nowhere else: the caller has taken its group, and binds what it
// wants afterwards.
void flush_released(Context* c) {
    c->group->unflushed = nullptr;
    if (c->lost) return;
    if (bind(c->surface, c->ctx, c)) glFlush();
    else fprintf(stderr, "[gles-egl] pending work of a released context not flushed: 0x%x\n", eglGetError());
}

// This thread is about to stop having `c` current.
void leaving(Context* c) {
    if (!c || !c->no_flush) return;
    std::lock_guard<std::mutex> l(g_hold_mu);
    c->group->unflushed = c;
}

Thread::~Thread() {
    if (!used) return;
    DeviceHold dev;
    leaving(current);
    g_dev_bound = nullptr;
    eglReleaseThread();   // before the group is given up: another thread may bind it at once
    hold(*this, nullptr);
}

void group_unref(Group* g) {
    if (--g->refs) return;
    if (g->worker.ctx != EGL_NO_CONTEXT) {
        gles_egl_presents_forget(&g->worker);
        eglDestroyContext(display().dpy, g->worker.ctx);
        if (g->worker.surface != EGL_NO_SURFACE) eglDestroySurface(display().dpy, g->worker.surface);
    }
    eglDestroyContext(display().dpy, g->root);
    if (g->share1) es1_share_free(g->share1);
    delete g;
}

// Whether BGRA texels may be stored in GL_RGBA storage (APPLE_texture_format_BGRA8888), per API: 0 ES1,
// 1 ES3. The extension's name is not enough: the Android emulator lists it and then refuses the upload.
// Probed once, on a new context, where there is no guest binding or pending error to disturb.
std::atomic<int8_t> g_bgra[2] = {{-1}, {-1}};

void probe_bgra(bool es3) {
    if (g_bgra[es3] >= 0) return;
    const char* list = (const char*)glGetString(GL_EXTENSIONS);
    bool ok = list && strstr(list, "GL_APPLE_texture_format_BGRA8888");
    if (ok) {
        GLuint tex = 0;
        const uint32_t texel = 0;
        glGenTextures(1, &tex);
        glBindTexture(GL_TEXTURE_2D, tex);
        while (glGetError() != GL_NO_ERROR) {}
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, 1, 1, 0, 0x80E1 /* GL_BGRA_EXT */, GL_UNSIGNED_BYTE, &texel);
        ok = glGetError() == GL_NO_ERROR;
        glBindTexture(GL_TEXTURE_2D, 0);
        glDeleteTextures(1, &tex);
        while (glGetError() != GL_NO_ERROR) {}
    }
    g_bgra[es3] = ok;
}

}  // namespace

extern "C" {

}  // extern "C"

namespace {

// A context for a guest of API es2, on a host context of ES 3 (es3) or ES 1.1; layer: the ES 1.1 layer's.
void* create_context(bool es2, bool es3, bool layer, void* sharegroup, void** sharegroup_out) {
    Display& d = display();
    if (d.dpy == EGL_NO_DISPLAY) return nullptr;
    t_thread.used = true;
    eglBindAPI(EGL_OPENGL_ES_API);   // per thread

    Group* g = static_cast<Group*>(sharegroup);
    if (g && (g->tag != kGroupTag || g->es2 != es2 || g->es3 != es3)) return nullptr;
    EGLConfig config;
    const int version = es3 ? 3 : 1;
    if (!choose_config(d, es3, &config)) {
        fprintf(stderr, "[gles-egl] no config for OpenGL ES %d\n", version);
        return nullptr;
    }
    EGLint attribs[] = {EGL_CONTEXT_CLIENT_VERSION, version, EGL_NONE, EGL_NONE, EGL_NONE};
    const bool new_group = !g;
    if (new_group) {
        EGLContext root = eglCreateContext(d.dpy, config, EGL_NO_CONTEXT, attribs);
        if (root == EGL_NO_CONTEXT) {
            fprintf(stderr, "[gles-egl] no OpenGL ES %d context on this host (0x%x)\n", version, eglGetError());
            return nullptr;
        }
        g = new Group;
        g->root = root;
        g->es2 = es2;
        g->es3 = es3;
        if (layer) g->share1 = es1_share_new();
    } else {
        g->refs++;
    }
    Context* c = new Context;
    c->group = g;
    if (d.flush_control) {
        attribs[2] = EGL_CONTEXT_RELEASE_BEHAVIOR_KHR;
        attribs[3] = EGL_CONTEXT_RELEASE_BEHAVIOR_NONE_KHR;
        c->ctx = eglCreateContext(d.dpy, config, g->root, attribs);
        c->no_flush = c->ctx != EGL_NO_CONTEXT;
        attribs[2] = EGL_NONE;
    }
    if (c->ctx == EGL_NO_CONTEXT) c->ctx = eglCreateContext(d.dpy, config, g->root, attribs);
    if (c->ctx != EGL_NO_CONTEXT && !d.surfaceless) {
        const EGLint size[] = {EGL_WIDTH, 1, EGL_HEIGHT, 1, EGL_NONE};
        c->surface = eglCreatePbufferSurface(d.dpy, config, size);
    }
    if (c->ctx == EGL_NO_CONTEXT || (!d.surfaceless && c->surface == EGL_NO_SURFACE)) {
        fprintf(stderr, "[gles-egl] OpenGL ES %d context failed (0x%x)\n", version, eglGetError());
        gles_egl_release(c);                  // drops the context's ref on the group
        if (new_group) group_unref(g);        // and ours
        return nullptr;
    }
    if (layer && !(c->es1 = es1_context_new(g->share1))) {
        gles_egl_release(c);
        if (new_group) group_unref(g);
        return nullptr;
    }
    // A new group's first ref (ours) goes to the caller as *sharegroup_out; the context holds its own.
    if (new_group) g->refs++;
    if (sharegroup_out) {
        if (!new_group) g->refs++;
        *sharegroup_out = g;
    } else if (new_group) {
        g->refs--;
    }
    return c;
}

// The driver's ES 1.1 does what the bridge and iOS need of it, tried on a context of its own; why not.
// Android emulator: its software driver has ES1 contexts without OES_framebuffer_object (and hands out the
// entry points all the same), its host-GPU driver refuses glAlphaFunc and ignores GL_DECAL.
const char* driver_es1_problem() {
    void* before = gles_egl_get_current();
    void* group = nullptr;
    void* c = create_context(false, false, false, nullptr, &group);
    const char* problem = "no context";
    if (c && gles_egl_set_current(c)) {
        const char* list = (const char*)glGetString(GL_EXTENSIONS);
        auto gen_fb = (PFNGLGENFRAMEBUFFERSOESPROC)eglGetProcAddress("glGenFramebuffersOES");
        auto bind_fb = (PFNGLBINDFRAMEBUFFEROESPROC)eglGetProcAddress("glBindFramebufferOES");
        auto gen_rb = (PFNGLGENRENDERBUFFERSOESPROC)eglGetProcAddress("glGenRenderbuffersOES");
        auto bind_rb = (PFNGLBINDRENDERBUFFEROESPROC)eglGetProcAddress("glBindRenderbufferOES");
        auto storage = (PFNGLRENDERBUFFERSTORAGEOESPROC)eglGetProcAddress("glRenderbufferStorageOES");
        auto attach = (PFNGLFRAMEBUFFERRENDERBUFFEROESPROC)eglGetProcAddress("glFramebufferRenderbufferOES");
        auto del_fb = (PFNGLDELETEFRAMEBUFFERSOESPROC)eglGetProcAddress("glDeleteFramebuffersOES");
        auto del_rb = (PFNGLDELETERENDERBUFFERSOESPROC)eglGetProcAddress("glDeleteRenderbuffersOES");
        if (!list || !strstr(list, "GL_OES_framebuffer_object") || !gen_fb || !bind_fb || !gen_rb || !bind_rb ||
            !storage || !attach || !del_fb || !del_rb) {
            problem = "no OES_framebuffer_object";
        } else {
            GLuint fb = 0, rb = 0, tex = 0;
            gen_fb(1, &fb);
            bind_fb(GL_FRAMEBUFFER_OES, fb);
            gen_rb(1, &rb);
            bind_rb(GL_RENDERBUFFER_OES, rb);
            storage(GL_RENDERBUFFER_OES, GL_RGBA4_OES, 1, 1);
            attach(GL_FRAMEBUFFER_OES, GL_COLOR_ATTACHMENT0_OES, GL_RENDERBUFFER_OES, rb);
            while (glGetError() != GL_NO_ERROR) {}
            glAlphaFunc(GL_GREATER, 0.1f);
            const bool alpha_ok = glGetError() == GL_NO_ERROR;
            // DECAL: a half-transparent red texel over green is half of each.
            static const uint8_t texel[4] = {255, 0, 0, 128};
            static const float quad[8] = {-1, -1, 1, -1, -1, 1, 1, 1}, uv[8] = {};
            glGenTextures(1, &tex);
            glBindTexture(GL_TEXTURE_2D, tex);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
            glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, 1, 1, 0, GL_RGBA, GL_UNSIGNED_BYTE, texel);
            glEnable(GL_TEXTURE_2D);
            glTexEnvi(GL_TEXTURE_ENV, GL_TEXTURE_ENV_MODE, GL_DECAL);
            glViewport(0, 0, 1, 1);
            glColor4f(0, 1, 0, 1);
            glEnableClientState(GL_VERTEX_ARRAY);
            glEnableClientState(GL_TEXTURE_COORD_ARRAY);
            glVertexPointer(2, GL_FLOAT, 0, quad);
            glTexCoordPointer(2, GL_FLOAT, 0, uv);
            glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
            uint8_t px[4] = {};
            glReadPixels(0, 0, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, px);
            const bool decal_ok = px[0] > 90 && px[0] < 170 && px[1] > 90 && px[1] < 170;
            problem = !alpha_ok ? "glAlphaFunc refused" : !decal_ok ? "GL_DECAL drawn wrong" : nullptr;
            // A driver that failed is not asked to delete them (the emulator's host-GPU driver crashes in
            // glDeleteFramebuffersOES): they go with the context below.
            if (!problem) {
                glDeleteTextures(1, &tex);
                bind_fb(GL_FRAMEBUFFER_OES, 0);
                del_fb(1, &fb);
                del_rb(1, &rb);
            }
        }
    }
    gles_egl_set_current(before);
    gles_egl_release(c);
    gles_egl_release(group);
    return problem;
}

enum class Es1 { kNone, kDriver, kLayer };

// How ES1 guest contexts are made, decided once.
Es1 es1_mode() {
    static const Es1 mode = [] {
        const char* e = getenv("PURPLISH_GL_ES1");
        const bool layer = e && !strcmp(e, "layer"), driver = e && !strcmp(e, "driver");
        if (e && !layer && !driver && !strcmp(e, "0")) {
            fprintf(stderr, "[gles-egl] OpenGL ES 1.1 guests refused (PURPLISH_GL_ES1=0)\n");
            return Es1::kNone;
        }
        const char* problem = layer ? "PURPLISH_GL_ES1=layer" : driver_es1_problem();
        if (driver && problem) {
            fprintf(stderr, "[gles-egl] OpenGL ES 1.1 guests refused (PURPLISH_GL_ES1=driver, driver: %s)\n", problem);
            return Es1::kNone;
        }
        if (problem) {
            fprintf(stderr, "[gles-es1] OpenGL ES 1.1 guests are drawn with ES 3 by the layer (%s%s)\n",
                    layer ? "" : "the driver's ES 1.1: ", problem);
            return Es1::kLayer;
        }
        fprintf(stderr, "[gles-egl] OpenGL ES 1.1 guests use the driver's ES 1.1 (%s)\n",
                driver ? "PURPLISH_GL_ES1=driver" : "it passed the test");
        return Es1::kDriver;
    }();
    return mode;
}

}  // namespace

extern "C" {

void* gles_egl_create(bool es2, void* sharegroup, void** sharegroup_out) {
    if (es2) return create_context(true, true, false, sharegroup, sharegroup_out);
    const Es1 mode = es1_mode();
    if (mode == Es1::kNone) return nullptr;
    return create_context(false, mode == Es1::kLayer, mode == Es1::kLayer, sharegroup, sharegroup_out);
}

bool gles_egl_set_current(void* ctx) {
    DeviceHold dev;
    Context* c = static_cast<Context*>(ctx);
    if (!c) {
        if (!t_thread.used) return true;
        leaving(t_thread.current);
        t_thread.current = nullptr;
        gles_es1 = nullptr;
        const bool ok = bind_none();
        hold(t_thread, nullptr);   // after: another thread may bind it at once
        return ok;
    }
    take(c->group);
    if (c->lost) return false;
    t_thread.used = true;
    if (t_thread.current != c) leaving(t_thread.current);
    if (c->group->unflushed && c->group->unflushed != c) flush_released(c->group->unflushed);
    if (!bind(c->surface, c->ctx, c)) {
        EGLint e = eglGetError();
        if (e == EGL_CONTEXT_LOST) c->lost = true;
        static std::atomic<unsigned> said{0};
        if (said++ < 16)
            fprintf(stderr, "[gles-egl] eglMakeCurrent failed: 0x%x%s\n", e,
                    e == EGL_BAD_ACCESS ? " (current on another thread)" : e == EGL_CONTEXT_LOST ? " (context lost)" : "");
        return false;
    }
    hold(t_thread, c->group);
    t_thread.current = c;
    gles_es1 = c->es1;
    if (c->group->unflushed == c) c->group->unflushed = nullptr;
    if (c->fresh) {
        c->fresh = false;
        if (c->surface != EGL_NO_SURFACE) {   // as with no surface, and as EAGL: no drawable, an empty viewport
            glViewport(0, 0, 0, 0);
            glScissor(0, 0, 0, 0);
        }
        probe_bgra(c->group->es3);
    }
    return true;
}

bool gles_egl_worker_current(void* worker) {
    auto* k = static_cast<Group::Worker*>(worker);
    DeviceHold dev;
    if (k && kOneDeviceState && g_dev_bound == k) return true;
    return k ? bind(k->surface, k->ctx, k) : bind_none();
}

void* gles_egl_worker_context(void) {
    Context* c = t_thread.current;
    Display& d = display();
    if (!c || !c->group->es3) return nullptr;
    Group* g = c->group;
    if (!g->worker_tried) {
        g->worker_tried = true;
        EGLConfig config;
        const EGLint attribs[] = {EGL_CONTEXT_CLIENT_VERSION, 3, EGL_NONE}, size[] = {EGL_WIDTH, 1, EGL_HEIGHT, 1, EGL_NONE};
        if (choose_config(d, true, &config)) {
            if (!d.surfaceless) g->worker.surface = eglCreatePbufferSurface(d.dpy, config, size);
            if (d.surfaceless || g->worker.surface != EGL_NO_SURFACE)
                g->worker.ctx = eglCreateContext(d.dpy, config, g->root, attribs);
        }
        if (g->worker.ctx == EGL_NO_CONTEXT)
            fprintf(stderr, "[gles-egl] no context to finish presents with: 0x%x\n", eglGetError());
    }
    return g->worker.ctx != EGL_NO_CONTEXT ? &g->worker : nullptr;
}

bool gles_egl_current_es3(void) { return t_thread.current && t_thread.current->group->es3; }

void* gles_egl_get_current(void) {
    return t_thread.used && eglGetCurrentContext() != EGL_NO_CONTEXT ? t_thread.current : nullptr;
}

bool gles_egl_bgra_in_rgba(void) { return t_thread.current && g_bgra[t_thread.current->group->es3] > 0; }

bool gles_egl_current_es1(void) { return t_thread.current && !t_thread.current->group->es2; }

void gles_egl_release_thread(void) {
    if (!t_thread.used) return;
    DeviceHold dev;
    leaving(t_thread.current);
    g_dev_bound = nullptr;
    eglReleaseThread();
    hold(t_thread, nullptr);
    t_thread.current = nullptr;
    t_thread.used = false;
    gles_es1 = nullptr;
}

void gles_egl_release(void* obj) {
    if (!obj) return;
    uint32_t tag = *static_cast<uint32_t*>(obj);
    if (tag == kGroupTag) {
        group_unref(static_cast<Group*>(obj));
        return;
    }
    if (tag != kContextTag) return;
    Context* c = static_cast<Context*>(obj);
    Display& d = display();
    take(c->group);   // kept elsewhere: it, or a sibling that would be flushed here
    if (t_thread.current == c && eglGetCurrentContext() == c->ctx) gles_egl_set_current(nullptr);
    if (c->es1) {   // its programs are the group's objects: delete them on it
        void* before = gles_egl_get_current();
        const bool current = gles_egl_set_current(c);
        es1_context_free(c->es1, current);
        c->es1 = nullptr;
        gles_egl_set_current(before);
    }
    if (c->group->unflushed == c) {   // its objects may live on in the group
        Context* before = t_thread.current;
        t_thread.used = true;
        flush_released(c);
        bind_none();
        hold(t_thread, nullptr);
        t_thread.current = nullptr;
        if (before && before != c) gles_egl_set_current(before);
    }
    if (c->ctx != EGL_NO_CONTEXT) eglDestroyContext(d.dpy, c->ctx);
    if (c->surface != EGL_NO_SURFACE) eglDestroySurface(d.dpy, c->surface);
    group_unref(c->group);
    c->tag = 0;
    delete c;
}

void gles_egl_device_lock(void) {
    if (!kOneDeviceState || t_dev_depth++) return;
    g_dev_mu.lock();
    Context* c = t_thread.current;
    if (c && !c->lost && g_dev_bound != c && !bind(c->surface, c->ctx, c)) c->lost = eglGetError() == EGL_CONTEXT_LOST;
}
void gles_egl_device_unlock(void) {
    if (!kOneDeviceState || --t_dev_depth) return;
    g_dev_mu.unlock();
}
int gles_egl_device_leave(void) {
    const int depth = t_dev_depth;
    if (depth) {
        t_dev_depth = 0;
        g_dev_mu.unlock();
    }
    return depth;
}
void gles_egl_device_back(int depth) {
    if (!depth) return;
    gles_egl_device_lock();
    t_dev_depth = depth;
}

bool gles_egl_es1(void) { return es1_mode() != Es1::kNone; }

bool gles_egl_keep(void) {
    static const bool on = [] {
        const char* e = getenv("PURPLISH_GL_EGL_KEEP");
        return !e || atoi(e) != 0;
    }();
    Thread& t = t_thread;
    // Only a guest thread in a GL call, which can be poked and whose system calls let go.
    if (!on || !glhold::poke.fn || !t.current || t.current->lost) return false;
    {
        std::lock_guard<std::mutex> l(g_hold_mu);
        t.kick = glhold::poke;
    }
    glhold::release = gles_host_thread_release;
    return true;
}

void* gles_egl_proc(const char* name) {
    if (display().dpy == EGL_NO_DISPLAY) return nullptr;
    if (es1_mode() == Es1::kLayer)
        if (void* p = es1_proc(name)) return p;
    return reinterpret_cast<void*>(eglGetProcAddress(name));
}

bool gles_egl_surfaces(void) { return false; }
void* gles_egl_surface_create(uint32_t, uint32_t, size_t*) { return nullptr; }
bool gles_egl_tex_surface(void*, uint32_t, uint32_t, uint32_t, uint32_t) { return false; }
uint8_t* gles_egl_surface_lock(void*, bool) { return nullptr; }
void gles_egl_surface_unlock(void*, bool) {}

}  // extern "C"
