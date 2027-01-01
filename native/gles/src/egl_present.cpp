/* See egl_present.h. License: GPL-2.0-or-later (links against qemu-ios's gles-host.c; see vendor/COPYING). */
#include "egl_present.h"
#include "egl_ctx.h"

#include <EGL/egl.h>
#include <GLES3/gl3.h>
#include <pthread.h>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <map>
#include <mutex>
#include <thread>
#include <vector>

#include "../../cpu/gl_hold.h"
#include "../../gfx/gpu_frame.h"
#include "../../gfx/turn.h"

extern "C" void gles_ios_surface_written(void);   // vendor/gles-host.c: bound surface textures compare their memory again
extern void (*gles_wait_hook)(int begin);   // src/host.cpp: a sleep of the calling guest thread

namespace {

constexpr GLenum kBgra = 0x80E1;   // GL_BGRA_EXT (GL_EXT_read_format_bgra)

uint64_t now_ns() {
    return (uint64_t)std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
}

// The host's sharing calls, NULL where it has none.
struct Egl {
    using Image = void* (*)(EGLDisplay, EGLContext, EGLenum, EGLClientBuffer, const EGLint*);
    using Free = EGLBoolean (*)(EGLDisplay, void*);
    using Sync = void* (*)(EGLDisplay, EGLenum, const EGLint*);
    using Wait = EGLint (*)(EGLDisplay, void*, EGLint, uint64_t);
    EGLDisplay dpy = eglGetDisplay(EGL_DEFAULT_DISPLAY);
    Image image = (Image)eglGetProcAddress("eglCreateImageKHR");
    Free free_image = (Free)eglGetProcAddress("eglDestroyImageKHR");
    Sync sync = (Sync)eglGetProcAddress("eglCreateSyncKHR");
    Free free_sync = (Free)eglGetProcAddress("eglDestroySyncKHR");
    Wait wait = (Wait)eglGetProcAddress("eglClientWaitSyncKHR");
    bool ok = image && free_image && sync && free_sync && wait;
};
Egl& egl() {
    static Egl& e = *new Egl;
    return e;
}

struct Device {
    Device() { gles_egl_device_lock(); }
    ~Device() { gles_egl_device_unlock(); }
};

struct Slot {
    void* image = nullptr;
    ~Slot() { if (image) egl().free_image(egl().dpy, image); }
};

struct FreeFrame {
    void operator()(gfx::GpuFrame* f) const {
        if (f->sync) egl().free_sync(egl().dpy, f->sync);
        delete f;
    }
};

struct Item {
    GLESPresentJob job{};
    void* ctx = nullptr;   // gles_egl_worker_context's
    GLsync fence = nullptr;
    std::shared_ptr<gfx::GpuFrame> frame;   // its sync instead of the fence
    std::shared_ptr<void> hold;             // instead of job.hold
    bool turned = false, from_bottom = false, from_right = false;   // frame -> pixels
    uint64_t born = 0;                      // Worker::forgets then
    bool forget = false;   // no job: drop what is kept for ctx
};

struct Worker {
    std::mutex mu;
    std::condition_variable more, finished;
    std::deque<Item> items;
    std::atomic<uint64_t> taken{0}, done{0};
    uint64_t forgets = 0, forgotten = 0;   // under mu
    // Under mu: frames not read back, by the memory they belong in. An entry's memory is stale.
    std::map<const uint8_t*, Item> kept;
    std::atomic<uint32_t> kept_n{0};
    std::map<void*, uint64_t> forgot;   // the last forget of a context
    std::shared_ptr<gfx::GpuFrame> recent[2];   // the last two kept, whoever presented them
    std::atomic<bool> wanted{false}, never{false};
    int missed = 0;                          // under mu: settles in a row with no frame dropped unread in between
    std::atomic<uint64_t> paused_until{0};   // now_ns
    uint64_t frames = 0, dropped = 0, read_back = 0;
    std::atomic<const void*> owner{nullptr};
    std::atomic<uint64_t> work_ns{0}, wait_ns{0};
    bool started = false;

    std::vector<uint8_t> scratch;

    void read_back_kept();   // under mu
    struct Own { GLuint fbo = 0; bool bgra = false; };
    std::map<void*, Own> own;   // the worker's
    void* current = nullptr;

    void run();
    void start() {   // under mu
        if (!started) std::thread([this] { run(); }).detach();
        started = true;
    }
    bool use(void* ctx);
    void present(Item& it);
    void forget(void* ctx);
};
// Never destroyed: guest threads may still wait on it while the process ends.
Worker& w = *new Worker;

bool Worker::use(void* ctx) {
#ifndef _WIN32   // there another context's binding takes this one's state away
    if (current == ctx) return true;
#endif
    if (!gles_egl_worker_current(ctx)) {
        static unsigned said;
        if (said++ < 8) fprintf(stderr, "[gles-present] worker context refused: 0x%x\n", eglGetError());
        current = nullptr;
        return false;
    }
    current = ctx;
    return true;
}

void Worker::forget(void* ctx) {
    Device dev;
    auto it = own.find(ctx);
    if (it != own.end()) {
        if (it->second.fbo && use(ctx)) glDeleteFramebuffers(1, &it->second.fbo);
        own.erase(it);
    }
    if (current == ctx) {
        gles_egl_worker_current(nullptr);
        current = nullptr;
    }
}

void Worker::present(Item& it) {
    const GLESPresentJob& j = it.job;
    Device dev;
    if (!use(it.ctx)) return;
#ifdef _WIN32   // one queue for all contexts: the read comes after the drawing anyway
    if (it.fence) glDeleteSync(it.fence), it.fence = nullptr;
#endif
    if (it.fence) {
        while (glClientWaitSync(it.fence, 0, 1000000000ull) == GL_TIMEOUT_EXPIRED) {}
        glDeleteSync(it.fence);
    }
    if (it.frame) egl().wait(egl().dpy, it.frame->sync, 0, 1000000000ull);
    Own& o = own[it.ctx];
    if (!o.fbo) {
        glGenFramebuffers(1, &o.fbo);
        glPixelStorei(GL_PACK_ALIGNMENT, 4);
        GLint n = 0;
        glGetIntegerv(GL_NUM_EXTENSIONS, &n);
        for (GLint i = 0; i < n && !o.bgra; i++) {
            auto* e = (const char*)glGetStringi(GL_EXTENSIONS, (GLuint)i);
            o.bgra = e && !strcmp(e, "GL_EXT_read_format_bgra");
        }
    }
    glBindFramebuffer(GL_READ_FRAMEBUFFER, o.fbo);
    // Attached anew each time: that is what makes another context's changes to the texture visible here.
    glFramebufferTexture2D(GL_READ_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, j.texture, 0);
    // A turned frame is read as it is, then turned: rare (a screenshot, the end of a landscape game).
    uint8_t* to = j.pixels;
    uint32_t stride = j.stride;
    if (it.turned) {
        stride = j.width * 4;
        scratch.resize((size_t)stride * j.height);
        to = scratch.data();
    }
    glPixelStorei(GL_PACK_ROW_LENGTH, (GLint)(stride / 4));
    glReadPixels(0, 0, (GLsizei)j.width, (GLsizei)j.height, o.bgra ? kBgra : GL_RGBA, GL_UNSIGNED_BYTE, to);
    const GLenum err = glGetError();
    glFramebufferTexture2D(GL_READ_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, 0, 0);
    if (err) {
        static unsigned said;
        if (said++ < 8) fprintf(stderr, "[gles-present] reading a %ux%u frame failed: 0x%x\n", j.width, j.height, err);
        return;
    }
    if (!o.bgra)
        for (uint32_t y = 0; y < j.height; y++) {
            uint8_t* p = to + (size_t)y * stride;
            for (uint32_t x = 0; x < j.width; x++, p += 4) std::swap(p[0], p[2]);
        }
    if (it.turned)
        gfx::turn::quarter<4>(to, stride, j.pixels, j.height, j.width, j.stride, it.from_bottom, it.from_right);
    if (j.check) {
        static uint64_t frames, bad;
        size_t diff = 0, row = (size_t)j.width * 4;
        for (uint32_t y = 0; y < j.height; y++) {
            const uint8_t *a = j.pixels + (size_t)y * j.stride, *b = j.check + (size_t)(j.height - 1 - y) * row;
            if (memcmp(a, b, row))
                for (size_t i = 0; i < row; i++) diff += a[i] != b[i];
        }
        frames++;
        if (diff) bad++;
        if (diff ? bad <= 16 : !(frames & (frames - 1)))
            fprintf(stderr, "[gles-present] check: frame %llu, %zu bytes differ; %llu frames differ so far\n",
                    (unsigned long long)frames, diff, (unsigned long long)bad);
    }
}

void Worker::run() {
#ifdef __linux__
    pthread_setname_np(pthread_self(), "gl-present");
#endif
    eglBindAPI(EGL_OPENGL_ES_API);
    std::unique_lock<std::mutex> l(mu);
    for (;;) {
        more.wait(l, [&] { return !items.empty(); });
        Item it = std::move(items.front());
        items.pop_front();
        l.unlock();
        if (it.forget) {
            forget(it.ctx);
        } else {
            const uint64_t t0 = now_ns();
            present(it);
            // Again, as when the present was made: a bind in between may have taken the old rows for the new ones.
            gles_ios_surface_written();
            if (it.job.hold) it.job.unhold(it.job.hold);
            free(it.job.check);
            work_ns += now_ns() - t0;
        }
        const bool was_forget = it.forget;
        it = Item{};   // what it held goes before the lock comes
        l.lock();
        if (was_forget) forgotten++;
        else done.store(done.load(std::memory_order_relaxed) + 1, std::memory_order_release);
        finished.notify_all();
    }
}

void Worker::read_back_kept() {
    if (kept.empty()) return;
    for (auto& [at, it] : kept) items.push_back(std::move(it));
    taken.fetch_add(kept.size(), std::memory_order_release);
    read_back += kept.size();
    kept.clear();
    kept_n.store(0, std::memory_order_release);
    recent[0] = recent[1] = nullptr;   // the reader waits for them now
    if (++missed >= 4) missed = 3, paused_until.store(now_ns() + 1000000000ull, std::memory_order_relaxed);
    more.notify_one();
}

int keep_mode() {
    static const int v = [] { const char* e = getenv("PURPLISH_GL_KEEP"); return e ? atoi(e) : 1; }();
    return v;
}

// A sleep of the calling guest thread, if it is one.
struct Sleep {
    void (*hook)(int) = gles_wait_hook;
    uint64_t t0 = now_ns();
    Sleep() { if (hook) hook(1); }
    ~Sleep() {
        if (hook) hook(0);
        w.wait_ns += now_ns() - t0;
    }
};

// The shown pixels of a frame, by the worker.
bool read_frame(const Item& from, uint32_t* out) {
    Item it = from;
    it.job.pixels = (uint8_t*)out;
    it.job.stride = (it.turned ? it.job.height : it.job.width) * 4;
    it.hold = nullptr;
    gles_egl_device_yield yield;
    std::unique_lock<std::mutex> l(w.mu);
    if (auto f = w.forgot.find(it.ctx); f != w.forgot.end() && f->second > it.born) return false;   // its app is gone
    w.items.push_back(std::move(it));
    const uint64_t want = w.taken.fetch_add(1, std::memory_order_release) + 1;
    w.more.notify_one();
    w.finished.wait(l, [&] { return gles_egl_present_done(want); });
    return true;
}

std::shared_ptr<gfx::GpuFrame> make_frame(const Item& it, void* sync, std::shared_ptr<void> keep, void* image) {
    std::shared_ptr<gfx::GpuFrame> f(new gfx::GpuFrame, FreeFrame{});
    f->image = image, f->sync = sync, f->keep = std::move(keep), f->done = std::make_shared<std::atomic<bool>>(false);
    f->tex_width = f->width = it.job.width, f->tex_height = f->height = it.job.height;
    return f;
}

// job is kept instead of read back. False: not possible.
bool keep_frame(const GLESPresentJob& job, void* ctx) {
    static const EGLint none[] = {EGL_NONE};
    void* sync = egl().sync(egl().dpy, 0x30F9 /* EGL_SYNC_FENCE_KHR */, none);
    if (!sync) return false;
    glFlush();
    auto& slot = *(std::shared_ptr<Slot>*)job.slot;
    Item it;
    it.job = job;
    it.job.hold = nullptr;
    it.ctx = ctx;
    it.frame = make_frame(it, sync, slot, slot->image);
    std::shared_ptr<gfx::GpuFrame> before;
    Item old;   // goes after the lock: giving the hold back takes the surface table's
    {
        std::lock_guard<std::mutex> l(w.mu);
        w.start();
        it.born = w.forgets;
        it.hold = std::shared_ptr<void>(job.hold, job.unhold);
        auto [at, fresh] = w.kept.try_emplace(job.pixels);
        if (!fresh) w.dropped++, w.missed = 0, old = std::move(at->second);
        at->second = it;
        w.kept_n.store((uint32_t)w.kept.size(), std::memory_order_release);
        w.owner.store(job.owner, std::memory_order_relaxed);
        w.frames++;
        before = std::move(w.recent[0]);
        w.recent[0] = std::move(w.recent[1]);
        w.recent[1] = it.frame;
        if (!(w.frames & (w.frames - 1)) && w.frames >= 64)
            fprintf(stderr, "[gles-present] %llu frames kept on the GPU: %llu never read back, %llu read back\n",
                    (unsigned long long)w.frames, (unsigned long long)w.dropped, (unsigned long long)w.read_back);
    }
    // Nothing else here waits for the GPU any more: no more than two frames are queued on it, as a device has it.
    if (before && !before->done->load(std::memory_order_acquire) &&
        egl().wait(egl().dpy, before->sync, 0, 0) == 0x30F5 /* EGL_TIMEOUT_EXPIRED_KHR */) {
        Sleep s;
        egl().wait(egl().dpy, before->sync, 0, 1000000000ull);
    }
    return true;
}

}  // namespace

extern "C" {

void gles_frames_wanted(bool on) {
    if (w.wanted.exchange(on) != on) fprintf(stderr, "[gles-present] the display %s frames from the GPU\n", on ? "takes" : "no longer takes");
}
void gles_frames_never(void) { w.never = true; }
bool gles_egl_frames_kept(void) {
    if (!w.wanted.load(std::memory_order_relaxed) || w.never.load(std::memory_order_relaxed) || !keep_mode() || !egl().ok) return false;
    const uint64_t until = w.paused_until.load(std::memory_order_relaxed);
    return !until || now_ns() >= until;
}

void* gles_egl_frame_slot(uint32_t texture) {
    if (!egl().ok) return nullptr;
    static const EGLint level0[] = {0x30BC /* EGL_GL_TEXTURE_LEVEL_KHR */, 0, EGL_NONE};
    void* image = egl().image(egl().dpy, eglGetCurrentContext(), 0x30B1 /* EGL_GL_TEXTURE_2D_KHR */,
                              (EGLClientBuffer)(uintptr_t)texture, level0);
    if (!image) {
        static unsigned said;
        if (said++ < 4) fprintf(stderr, "[gles-present] a frame's texture cannot be shared: EGL 0x%x\n", eglGetError());
        return nullptr;
    }
    auto s = std::make_shared<Slot>();
    s->image = image;
    return new std::shared_ptr<Slot>(std::move(s));
}
bool gles_egl_frame_slot_busy(void* slot) { return slot && ((std::shared_ptr<Slot>*)slot)->use_count() > 1; }
void gles_egl_frame_slot_drop(void* slot) { delete (std::shared_ptr<Slot>*)slot; }

void gles_egl_frame_overwritten(const uint8_t* pixels) {
    if (!w.kept_n.load(std::memory_order_acquire)) return;
    Item gone;
    std::lock_guard<std::mutex> l(w.mu);
    auto it = w.kept.find(pixels);
    if (it == w.kept.end()) return;
    gone = std::move(it->second);
    w.kept.erase(it);
    w.kept_n.store((uint32_t)w.kept.size(), std::memory_order_release);
}

bool gles_egl_present_later(const GLESPresentJob* job) {
    if (!job->hold || job->stride % 4 || job->stride < job->width * 4) return false;
    Item it;
    it.job = *job;
    it.ctx = gles_egl_worker_context();
    if (!it.ctx) return false;
    {
        // Another shape than the frame kept for this memory: not all of that is overwritten.
        std::lock_guard<std::mutex> l(w.mu);
        auto old = w.kept.find(job->pixels);
        if (old != w.kept.end()) {
            const Item& k = old->second;
            const uint32_t kw = k.turned ? k.job.height : k.job.width, kh = k.turned ? k.job.width : k.job.height;
            if (kw != job->width || kh != job->height || k.job.stride != job->stride) w.read_back_kept();
        }
    }
    if (job->slot && !job->check && gles_egl_frames_kept() && keep_frame(*job, it.ctx)) return true;
    gles_egl_frame_overwritten(job->pixels);
    it.fence = glFenceSync(GL_SYNC_GPU_COMMANDS_COMPLETE, 0);
    if (!it.fence) {
        while (glGetError() != GL_NO_ERROR) {}
        return false;
    }
    glFlush();   // the fence too: another context waits for it
    std::lock_guard<std::mutex> l(w.mu);
    w.start();
    w.items.push_back(std::move(it));
    w.owner.store(job->owner, std::memory_order_relaxed);
    w.taken.fetch_add(1, std::memory_order_release);
    w.more.notify_one();
    return true;
}

uint64_t gles_egl_presents_taken(void) { return w.taken.load(std::memory_order_acquire); }
bool gles_egl_present_done(uint64_t n) { return w.done.load(std::memory_order_acquire) >= n; }

void gles_egl_presents_settle(void) {
    if (w.kept_n.load(std::memory_order_acquire)) {
        std::lock_guard<std::mutex> l(w.mu);
        w.read_back_kept();
    }
    const uint64_t want = gles_egl_presents_taken();
    if (gles_egl_present_done(want)) return;
    Sleep s;
    gles_egl_device_yield yield;   // the worker needs it
    std::unique_lock<std::mutex> l(w.mu);
    w.finished.wait(l, [&] { return gles_egl_present_done(want); });
}

void gles_ios_settle_for(const void* opaque) {
    if (!w.kept_n.load(std::memory_order_acquire) && gles_egl_present_done(gles_egl_presents_taken())) return;
    if (opaque && w.owner.load(std::memory_order_relaxed) == opaque) return;
    glhold::drop();   // no GL context kept across a sleep (cpu/gl_hold.h)
    gles_egl_presents_settle();
}

void gles_ios_settle(void) { gles_ios_settle_for(nullptr); }

void gles_egl_presents_forget(void* ctx) {
    gles_egl_device_yield yield;
    std::unique_lock<std::mutex> l(w.mu);
    if (!w.started) return;
    Item it;
    it.ctx = ctx;
    it.forget = true;
    w.items.push_back(it);
    const uint64_t want = ++w.forgets;
    w.forgot[ctx] = want;
    w.more.notify_one();
    w.finished.wait(l, [&] { return w.forgotten >= want; });
}

void gles_egl_presents_stats(uint64_t* work_ns, uint64_t* wait_ns) {
    *work_ns = w.work_ns.exchange(0);
    *wait_ns = w.wait_ns.exchange(0);
}

}  // extern "C"

bool gles_frame_copy(const uint8_t* src, uint32_t src_stride, uint8_t* dst, uint32_t dst_stride, uint32_t dst_width,
                     uint32_t dst_height, bool turned, bool from_bottom, bool from_right, std::shared_ptr<void> dst_hold) {
    if (!w.kept_n.load(std::memory_order_acquire)) return false;
    Item old;   // freed after the lock
    std::lock_guard<std::mutex> l(w.mu);
    auto from = w.kept.find(src);
    if (from == w.kept.end() || src == dst) return false;
    const Item& f = from->second;
    if (f.turned || f.job.stride != src_stride || dst_width != (turned ? f.job.height : f.job.width) ||
        dst_height != (turned ? f.job.width : f.job.height))
        return false;
    Item it = f;
    it.job.pixels = dst, it.job.stride = dst_stride;
    it.hold = std::move(dst_hold);
    it.turned = turned, it.from_bottom = from_bottom, it.from_right = from_right;
    auto [at, fresh] = w.kept.try_emplace(dst);
    if (!fresh) {
        const Item& k = at->second;
        if (k.job.stride != dst_stride || (k.turned ? k.job.height : k.job.width) != dst_width ||
            (k.turned ? k.job.width : k.job.height) != dst_height)
            return false;   // the caller settles and copies
        old = std::move(at->second);
    }
    at->second = std::move(it);
    w.kept_n.store((uint32_t)w.kept.size(), std::memory_order_release);
    return true;
}

std::shared_ptr<gfx::GpuFrame> gles_frame_at(const uint8_t* pixels, uint32_t width, uint32_t height) {
    if (!w.kept_n.load(std::memory_order_acquire)) return nullptr;
    std::lock_guard<std::mutex> l(w.mu);
    auto at = w.kept.find(pixels);
    if (at == w.kept.end()) return nullptr;
    const Item& it = at->second;
    // A frame object of its own for the display: the turn is this memory's, the picture and its sync are shared.
    auto pic = it.frame;
    auto f = std::make_shared<gfx::GpuFrame>();
    f->image = pic->image, f->sync = pic->sync, f->keep = pic, f->done = pic->done;
    f->tex_width = pic->tex_width, f->tex_height = pic->tex_height;
    f->turned = it.turned, f->from_bottom = it.from_bottom, f->from_right = it.from_right;
    f->width = it.turned ? pic->tex_height : pic->tex_width, f->height = it.turned ? pic->tex_width : pic->tex_height;
    if (f->width != width || f->height != height) return nullptr;
    Item r = it;
    r.hold = nullptr;
    f->read = [r = std::move(r)](uint32_t* out) { return read_frame(r, out); };
    return f;
}
