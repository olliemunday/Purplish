/* See egl_present.h. License: GPL-2.0-or-later (links against qemu-ios's gles-host.c; see vendor/COPYING). */
#include "egl_present.h"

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

extern "C" void gles_ios_surface_written(void);   // vendor/gles-host.c: bound surface textures compare their memory again
extern void (*gles_wait_hook)(int begin);   // src/host.cpp: a sleep of the calling guest thread

namespace {

constexpr GLenum kBgra = 0x80E1;   // GL_BGRA_EXT (GL_EXT_read_format_bgra)

uint64_t now_ns() {
    return (uint64_t)std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
}

struct Item {
    GLESPresentJob job{};
    void* ctx = nullptr;   // gles_egl_worker_context's
    GLsync fence = nullptr;
    bool forget = false;   // no job: drop what is kept for ctx
};

struct Worker {
    std::mutex mu;
    std::condition_variable more, finished;
    std::deque<Item> items;
    std::atomic<uint64_t> taken{0}, done{0};
    uint64_t forgets = 0, forgotten = 0;   // under mu
    std::atomic<const void*> owner{nullptr};
    std::atomic<uint64_t> work_ns{0}, wait_ns{0};
    bool started = false;

    struct Own { GLuint fbo = 0; bool bgra = false; };
    std::map<void*, Own> own;   // the worker's
    void* current = nullptr;

    void run();
    bool use(void* ctx);
    void present(Item& it);
    void forget(void* ctx);
};
// Never destroyed: guest threads may still wait on it while the process ends.
Worker& w = *new Worker;

bool Worker::use(void* ctx) {
    if (current == ctx) return true;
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
    if (!use(it.ctx)) return;
    if (it.fence) {
        while (glClientWaitSync(it.fence, 0, 1000000000ull) == GL_TIMEOUT_EXPIRED) {}
        glDeleteSync(it.fence);
    }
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
    glPixelStorei(GL_PACK_ROW_LENGTH, (GLint)(j.stride / 4));
    glReadPixels(0, 0, (GLsizei)j.width, (GLsizei)j.height, o.bgra ? kBgra : GL_RGBA, GL_UNSIGNED_BYTE, j.pixels);
    const GLenum err = glGetError();
    glFramebufferTexture2D(GL_READ_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, 0, 0);
    if (err) {
        static unsigned said;
        if (said++ < 8) fprintf(stderr, "[gles-present] reading a %ux%u frame failed: 0x%x\n", j.width, j.height, err);
        return;
    }
    if (!o.bgra)
        for (uint32_t y = 0; y < j.height; y++) {
            uint8_t* p = j.pixels + (size_t)y * j.stride;
            for (uint32_t x = 0; x < j.width; x++, p += 4) std::swap(p[0], p[2]);
        }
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
        Item it = items.front();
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
        l.lock();
        if (it.forget) forgotten++;
        else done.store(done.load(std::memory_order_relaxed) + 1, std::memory_order_release);
        finished.notify_all();
    }
}

}  // namespace

extern "C" {

bool gles_egl_present_later(const GLESPresentJob* job) {
    if (!job->hold || job->stride % 4 || job->stride < job->width * 4) return false;
    Item it;
    it.job = *job;
    it.ctx = gles_egl_worker_context();
    if (!it.ctx) return false;
    it.fence = glFenceSync(GL_SYNC_GPU_COMMANDS_COMPLETE, 0);
    if (!it.fence) {
        while (glGetError() != GL_NO_ERROR) {}
        return false;
    }
    glFlush();   // the fence too: another context waits for it
    std::lock_guard<std::mutex> l(w.mu);
    if (!w.started) {
        w.started = true;
        std::thread([] { w.run(); }).detach();
    }
    w.items.push_back(it);
    w.owner.store(job->owner, std::memory_order_relaxed);
    w.taken.fetch_add(1, std::memory_order_release);
    w.more.notify_one();
    return true;
}

uint64_t gles_egl_presents_taken(void) { return w.taken.load(std::memory_order_acquire); }
bool gles_egl_present_done(uint64_t n) { return w.done.load(std::memory_order_acquire) >= n; }

void gles_egl_presents_settle(void) {
    const uint64_t want = gles_egl_presents_taken();
    if (gles_egl_present_done(want)) return;
    const uint64_t t0 = now_ns();
    void (*hook)(int) = gles_wait_hook;
    if (hook) hook(1);
    {
        std::unique_lock<std::mutex> l(w.mu);
        w.finished.wait(l, [&] { return gles_egl_present_done(want); });
    }
    if (hook) hook(0);
    w.wait_ns += now_ns() - t0;
}

void gles_ios_settle_for(const void* opaque) {
    if (gles_egl_present_done(gles_egl_presents_taken())) return;
    if (opaque && w.owner.load(std::memory_order_relaxed) == opaque) return;
    glhold::drop();   // no GL context kept across a sleep (cpu/gl_hold.h)
    gles_egl_presents_settle();
}

void gles_ios_settle(void) { gles_ios_settle_for(nullptr); }

void gles_egl_presents_forget(void* ctx) {
    std::unique_lock<std::mutex> l(w.mu);
    if (!w.started) return;
    Item it;
    it.ctx = ctx;
    it.forget = true;
    w.items.push_back(it);
    const uint64_t want = ++w.forgets;
    w.more.notify_one();
    w.finished.wait(l, [&] { return w.forgotten >= want; });
}

void gles_egl_presents_stats(uint64_t* work_ns, uint64_t* wait_ns) {
    *work_ns = w.work_ns.exchange(0);
    *wait_ns = w.wait_ns.exchange(0);
}

}  // extern "C"
