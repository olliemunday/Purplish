// The guest's screen in the app's window (plat/android/app.h): a thread of its own uploads the newest frame to a
// GLES texture and draws it with EGL, only when a frame came or the window changed. A second thread turns
// AChoreographer's callbacks into the guest's vsync (purplish_host_vsync, as the iPhone app's display link does): an
// upload or a swap that waits for the GPU must not make the guest's ticks late. With no window, or while the app is
// not active, both sleep: the guest keeps its own timing (gfx/clcd.cpp's watchdog).
// PURPLISH_SCREEN_LOG=<s> (or setprop debug.purplish.screen_log): a line every s seconds or later, while there is
// a window, with frames, draws, ticks, how late these came and the thread's CPU time.
// PURPLISH_SCREEN_LOSE=<n> (or debug.purplish.screen_lose): a test: after every n-th draw the EGL context is
// dropped, as if it had been lost.
// Pixels are 0xXXRRGGBB words (B,G,R,x in memory): uploaded as RGBA, swapped in the shader.
#include <EGL/egl.h>
#include <GLES3/gl3.h>
#include <android/choreographer.h>
#include <android/looper.h>
#include <android/native_window.h>
#include <pthread.h>
#include <sys/system_properties.h>
#include <time.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <thread>
#include <utility>

#include "host/display.h"
#include "host/framegen_gl.h"
#include "host/sensors_android.h"
#include "gfx/gpu_frame.h"
#include "host/upscale_gl.h"
#include "kern/qos.h"
#include "plat/android/screen.h"
#include "plat/android/screen_logic.h"

extern "C" void purplish_host_vsync(uint64_t ts_ns);   // gfx/clcd.cpp
extern "C" uint64_t purplish_paced_present_age_ns();     // gfx/clcd.cpp: since a game held to 60 Hz presented
extern "C" double purplish_vsync_hz();                 // gfx/clcd.cpp: the guest panel's rate now

namespace host {
bool write_png(const std::string& path, const uint32_t* px, int w, int h);   // display_headless.cpp

namespace {

int64_t mono_ns() {
    return std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch())
        .count();
}

// A test setting: the environment's, else a system property (which adb can set for an app).
double setting(const char* env, const char* property) {
    char value[PROP_VALUE_MAX] = {};
    if (const char* e = getenv(env)) return atof(e);
    return __system_property_get(property, value) > 0 ? atof(value) : 0;
}

class Screen final : public Display, public purplish_app::Renderer {
public:
    Screen(int w, int h, DisplayCallbacks cb) : w_(w), h_(h) {
        for (auto& f : frames_) f.assign((size_t)w * h, 0);
        log_ns_ = (int64_t)(setting("PURPLISH_SCREEN_LOG", "debug.purplish.screen_log") * 1e9);
        lose_every_ = (uint64_t)setting("PURPLISH_SCREEN_LOSE", "debug.purplish.screen_lose");
        thread_ = std::thread([this] { loop(); });
        tick_thread_ = std::thread([this] { tick_loop(); });
        {
            std::unique_lock<std::mutex> lk(mu_);
            cv_.wait(lk, [this] { return looper_ != nullptr && tick_looper_ != nullptr; });
        }
        purplish_app::attach(this, cb, w, h);
    }
    ~Screen() override {
        purplish_app::detach(this);
        {
            std::lock_guard<std::mutex> lk(mu_);
            quit_ = true;
        }
        cv_.notify_all();
        ALooper_wake(looper_);
        thread_.join();
        ticking_ = false;
        tick_quit_ = true;
        ALooper_wake(tick_looper_);
        tick_thread_.join();
        ALooper_release(looper_);
        ALooper_release(tick_looper_);
        if (pending_) ANativeWindow_release(pending_);
    }

    // --- host::Display ---
    void resize(int w, int h) override {
        {
            std::unique_lock<std::mutex> lk(frame_mu_);
            cv_frame_.wait(lk, [this] { return reading_ < 0; });
            w_ = w, h_ = h;
            for (auto& f : frames_) f.assign((size_t)w * h, 0);
            kept_ = nullptr;
            seq_++;
        }
        lit_ = false;
        purplish_app::resized(w, h);
    }
    void present(const uint32_t* px, int stride) override {
        {
            std::lock_guard<std::mutex> lk(frame_mu_);
            if (skips_repeats() && !kept_ && stride == w_ && !memcmp(frames_[latest_].data(), px, (size_t)w_ * h_ * 4)) {
                presented_++;
                return;
            }
            const int i = reading_ >= 0 ? 1 - reading_ : latest_;   // never the frame being uploaded
            uint32_t* to = frames_[i].data();
            if (stride == w_) memcpy(to, px, (size_t)w_ * h_ * 4);
            else
                for (int y = 0; y < h_; y++) memcpy(to + (size_t)y * w_, px + (size_t)y * stride, (size_t)w_ * 4);
            latest_ = i;
            kept_ = nullptr;
            seq_++, arrived_ = mono_ns();
            if (!lit_.load(std::memory_order_relaxed))
                for (uint32_t p : frames_[i])
                    if (p & 0x00f0f0f0u) {
                        lit_ = true;
                        break;
                    }
        }
        presented_++;
        dirty_ = true;
        if (showing_.load()) ALooper_wake(looper_);
    }
    // A frame the guest's GL host still has on the GPU: the screen thread draws it into the texture where it would
    // upload the pixels.
    bool presentFrame(const std::shared_ptr<gfx::GpuFrame>& f) override {
        if (!takes_) return false;
        std::shared_ptr<gfx::GpuFrame> old;   // goes after the lock
        {
            std::lock_guard<std::mutex> lk(frame_mu_);
            if ((int)f->width != w_ || (int)f->height != h_) return false;
            if (skips_repeats() && kept_ && kept_->done == f->done) {
                presented_++;
                return true;
            }
            old = std::exchange(kept_, f);
            seq_++, arrived_ = mono_ns();
        }
        presented_++;
        dirty_ = true;
        ALooper_wake(looper_);
        return true;
    }
    bool savePNG(const std::string& path) override {
        std::vector<uint32_t> px;
        int w, h;
        if (!newest(px, w, h)) return false;
        return write_png(path, px.data(), w, h);
    }
    void run() override {
        std::unique_lock<std::mutex> lk(mu_);
        cv_.wait(lk, [this] { return quit_ || run_over_; });
    }
    void quit() override {
        {
            std::lock_guard<std::mutex> lk(mu_);
            run_over_ = true;
        }
        cv_.notify_all();
    }
    uint64_t framesPresented() const override { return presented_; }
    uint64_t framesShown() const override { return shown_; }
    bool latestFrame(std::vector<uint32_t>& out) override {
        int w, h;
        return newest(out, w, h);
    }
    void motionWanted(int sensor, uint32_t us) override { sensors_android::motion_wanted(sensor, us); }

    // --- purplish_app::Renderer ---
    void set_window(ANativeWindow* window) override {
        if (window) ANativeWindow_acquire(window);
        std::unique_lock<std::mutex> lk(mu_);
        if (pending_) ANativeWindow_release(pending_);
        pending_ = window;
        new_window_ = true;
        sync(lk);
    }
    void set_active(bool active) override {
        std::unique_lock<std::mutex> lk(mu_);
        active_ = active;
        sync(lk);
    }
    void stats(bool& lit, uint64_t& frames, uint64_t& shown) override {
        lit = lit_, frames = presented_, shown = shown_;
    }
    void set_upscale(bool sharp, float stops) override {
        stops_ = stops, sharp_ = sharp;
        dirty_ = true;
        if (showing_.load()) ALooper_wake(looper_);
    }
    void set_framegen(bool on) override { framegen_wanted_ = on; }

private:
    // backboardd at 120 Hz shows each frame of a game at 60 twice: the motion is between the ones that differ.
    bool skips_repeats() const { return framegen_wanted_ && purplish_paced_present_age_ns() < 100000000ull; }
    bool newest(std::vector<uint32_t>& out, int& w, int& h) {
        std::shared_ptr<gfx::GpuFrame> f;
        {
            std::lock_guard<std::mutex> lk(frame_mu_);
            f = kept_, w = w_, h = h_;
            if (!f) out = frames_[latest_];
        }
        if (!f) return true;
        out.assign((size_t)w * h, 0);
        return f->read(out.data());
    }

    // Hands the thread what changed and waits until it has taken it.
    void sync(std::unique_lock<std::mutex>& lk) {
        const uint64_t want = ++asked_;
        ALooper_wake(looper_);
        cv_.wait(lk, [&] { return done_ >= want || quit_; });
    }

    static void on_frame(int64_t t, void* data) {
        Screen* s = static_cast<Screen*>(data);
        s->posted_ = false;
        s->panel_ns_ = t - s->last_callback_, s->last_callback_ = t;
        if (!s->ticking_) return;
        s->post();
        s->callbacks_++;
        if (!s->pacer_.tick(t, purplish_vsync_hz())) return;
        const int64_t now = mono_ns(), late = now - t;   // the frame time and steady_clock are both CLOCK_MONOTONIC
        purplish_host_vsync((uint64_t)(late > 0 && late < 100000000 ? t : now));
        s->ticks_++;
        if (late > 0) s->late_sum_ += late;
        if (late > s->late_worst_) s->late_worst_ = late;
    }
    // On the tick thread, which owns posted_.
    void post() {
        if (posted_) return;
        AChoreographer_postFrameCallback64(AChoreographer_getInstance(), &Screen::on_frame, this);
        posted_ = true;
    }
    void tick_loop() {
        pthread_setname_np(pthread_self(), "tick");
        kern::qos::host_thread_ui("tick");
        ALooper* looper = ALooper_prepare(0);
        ALooper_acquire(looper);
        {
            std::lock_guard<std::mutex> lk(mu_);
            tick_looper_ = looper;
        }
        cv_.notify_all();
        while (!tick_quit_) {
            if (ticking_) post();
            ALooper_pollOnce(-1, nullptr, nullptr, nullptr);
        }
    }
    void show(bool on) {
        showing_ = on;
        take_frames(on);
        if (ticking_.exchange(on) != on && on) ALooper_wake(tick_looper_);
    }

    void loop() {
        pthread_setname_np(pthread_self(), "screen");
        ALooper* looper = ALooper_prepare(0);
        ALooper_acquire(looper);
        {
            std::lock_guard<std::mutex> lk(mu_);
            looper_ = looper;
        }
        cv_.notify_all();
        {
            std::unique_lock<std::mutex> lk(mu_);
            cv_.wait(lk, [this] { return tick_looper_ != nullptr; });
        }
        bool active = true;
        int redraw = 0;   // draws owed although no new frame came
        for (;;) {
            {
                std::unique_lock<std::mutex> lk(mu_);
                if (quit_) break;
                if (done_ != asked_) {
                    const uint64_t taking = asked_;
                    const bool swap = new_window_, now_active = active_;
                    ANativeWindow* next = pending_;
                    if (swap) pending_ = nullptr, new_window_ = false;
                    lk.unlock();
                    if (swap) {
                        drop_surface();
                        if (window_) ANativeWindow_release(window_);
                        window_ = next;
                        retries_ = 0;
                        if (window_)   // a 90 or 120 Hz screen may drop to the guest's rate
                            ANativeWindow_setFrameRate(window_, (float)purplish_vsync_hz(),
                                                       ANATIVEWINDOW_FRAME_RATE_COMPATIBILITY_FIXED_SOURCE);
                    }
                    // twice after a change: a resized window hands out the new size only after a swap
                    if (swap || now_active != active) redraw = 2;
                    active = now_active;
                    show(window_ != nullptr && active);
                    lk.lock();
                    done_ = taking;
                    cv_.notify_all();
                    continue;
                }
            }
            show(window_ != nullptr && active);
            if (showing_) {
                const bool fresh = dirty_.exchange(false);
                if (fresh || redraw > 0 || (real_due_ && mono_ns() >= real_due_)) {
                    const bool again = redraw > 0;
                    if (again) redraw--;
                    draw(again);
                }
            }
            if (log_ns_) log_line();
            log_framegen();
            int wait = showing_ && redraw > 0 ? 0 : -1;
            if (showing_ && real_due_ && wait < 0) wait = (int)std::max<int64_t>(0, (real_due_ - mono_ns() + 999999) / 1000000);
            ALooper_pollOnce(wait, nullptr, nullptr, nullptr);
        }
        drop_egl();
        if (window_) ANativeWindow_release(window_);
        window_ = nullptr;
    }

    // --- EGL, all on the screen thread ---
    void drop_surface() {
        if (surface_ == EGL_NO_SURFACE) return;
        eglMakeCurrent(dpy_, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
        eglDestroySurface(dpy_, surface_);
        surface_ = EGL_NO_SURFACE;
    }
    // The context and everything named in it. Not eglTerminate: the display is the guest's GL host's too.
    void drop_egl() {
        release_drawn(0);
        drop_surface();
        if (context_ != EGL_NO_CONTEXT) {
            eglMakeCurrent(dpy_, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
            eglDestroyContext(dpy_, context_);
        }
        context_ = EGL_NO_CONTEXT;
        tex_ = program_ = older_ = 0;
        upscale_.lost();
        framegen_.lost();
        older_w_ = older_h_ = 0;
        real_due_ = 0, made_fence_ = nullptr;
        frame_program_ = frame_fbo_ = frame_tex_ = 0;
        can_take_ = -1;
        tex_w_ = tex_h_ = 0;
        uploaded_ = 0;
    }
    bool fail(const char* what) {
        if (errors_++ < 20) fprintf(stderr, "[screen] %s: EGL 0x%x\n", what, eglGetError());
        drop_egl();
        return false;
    }
    bool ensure_egl() {
        if (dpy_ == EGL_NO_DISPLAY) {
            const EGLDisplay d = eglGetDisplay(EGL_DEFAULT_DISPLAY);
            if (d == EGL_NO_DISPLAY || !eglInitialize(d, nullptr, nullptr)) return fail("no display");
            const EGLint want[] = {EGL_RENDERABLE_TYPE, EGL_OPENGL_ES2_BIT, EGL_SURFACE_TYPE, EGL_WINDOW_BIT,
                                   EGL_RED_SIZE, 8, EGL_GREEN_SIZE, 8, EGL_BLUE_SIZE, 8, EGL_NONE};
            EGLint n = 0;
            if (!eglChooseConfig(d, want, &config_, 1, &n) || !n) return fail("no config");
            dpy_ = d;
        }
        if (context_ == EGL_NO_CONTEXT) {
            for (EGLint version : {3, 2}) {
                const EGLint es[] = {EGL_CONTEXT_CLIENT_VERSION, version, EGL_NONE};
                context_ = eglCreateContext(dpy_, config_, EGL_NO_CONTEXT, es);
                es3_ = version == 3;
                if (context_ != EGL_NO_CONTEXT) break;
            }
            if (context_ == EGL_NO_CONTEXT) return fail("no context");
        }
        if (surface_ == EGL_NO_SURFACE) {
            EGLint format = 0;
            eglGetConfigAttrib(dpy_, config_, EGL_NATIVE_VISUAL_ID, &format);
            ANativeWindow_setBuffersGeometry(window_, 0, 0, format);
            surface_ = eglCreateWindowSurface(dpy_, config_, window_, nullptr);
            if (surface_ == EGL_NO_SURFACE) return fail("no surface for the window");
            if (!eglMakeCurrent(dpy_, surface_, surface_, context_)) return fail("eglMakeCurrent");
        }
        return program_ || make_program() || fail("shaders");
    }
    bool make_program() {
        static const char* const vs = "attribute vec2 p; varying vec2 v;\n"
            "void main() { v = vec2(p.x, -p.y) * 0.5 + 0.5; gl_Position = vec4(p, 0.0, 1.0); }\n";
        static const char* const fs = "precision highp float; varying vec2 v; uniform sampler2D t;\n"
            "void main() { gl_FragColor = vec4(texture2D(t, v).bgr, 1.0); }\n";
        const GLuint p = glCreateProgram();
        for (auto [type, source] : {std::pair{GL_VERTEX_SHADER, vs}, std::pair{GL_FRAGMENT_SHADER, fs}}) {
            const GLuint s = glCreateShader((GLenum)type);
            glShaderSource(s, 1, &source, nullptr);
            glCompileShader(s);
            glAttachShader(p, s);
            glDeleteShader(s);
        }
        glBindAttribLocation(p, 0, "p");
        glLinkProgram(p);
        GLint ok = 0;
        glGetProgramiv(p, GL_LINK_STATUS, &ok);
        if (!ok) return false;
        program_ = p;
        glUseProgram(p);
        for (GLuint* t : {&older_, &tex_}) {
            glGenTextures(1, t);
            glBindTexture(GL_TEXTURE_2D, *t);
            for (auto [name, value] : {std::pair{GL_TEXTURE_MIN_FILTER, GL_LINEAR}, std::pair{GL_TEXTURE_MAG_FILTER, GL_LINEAR},
                                       std::pair{GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE},
                                       std::pair{GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE}})
                glTexParameteri(GL_TEXTURE_2D, (GLenum)name, value);
        }
        glEnableVertexAttribArray(0);
        return true;
    }
    // Whether frames may stay on the GPU: only while this thread draws them, after a first picture with something in it
    // (the app waits for that, and only pixels tell), and with what drawing them needs.
    void take_frames(bool on) {
        if (!gles_frames_wanted) return;
        takes_ = on && lit_ && can_take_ == 1 && (tex_format_ == GL_RGBA || srgb_control_);
        gles_frames_wanted(takes_);
    }
    // In the screen's context. An sRGB texture (the plain filter's) must take the stored values as they are.
    bool make_frame_program() {
        target_ = (Target)eglGetProcAddress("glEGLImageTargetTexture2DOES");
        wait_ = (Wait)eglGetProcAddress("eglWaitSyncKHR");
        const char* ext = (const char*)glGetString(GL_EXTENSIONS);
        srgb_control_ = ext && strstr(ext, "GL_EXT_sRGB_write_control");
        sync_ = (Sync)eglGetProcAddress("eglCreateSyncKHR");
        free_sync_ = (FreeSync)eglGetProcAddress("eglDestroySyncKHR");
        client_wait_ = (ClientWait)eglGetProcAddress("eglClientWaitSyncKHR");
        if (!es3_ || !target_ || !wait_ || !sync_ || !free_sync_ || !client_wait_ || !ext || !strstr(ext, "GL_OES_EGL_image")) return false;
        static const char* const vs = "#version 300 es\n"
            "void main() { gl_Position = vec4(gl_VertexID == 1 ? 3.0 : -1.0, gl_VertexID == 2 ? 3.0 : -1.0, 0.0, 1.0); }\n";
        // how: turned, from the bottom, from the right (gfx/turn.h); size: the shown picture's.
        static const char* const fs = "#version 300 es\nprecision highp float; precision highp int; precision highp sampler2D;\n"
            "uniform sampler2D t; uniform ivec3 how; uniform ivec2 size; out vec4 o;\n"
            "void main() { ivec2 d = ivec2(gl_FragCoord.xy);\n"
            "  if (how.x != 0) d = ivec2(how.z != 0 ? size.y - 1 - d.y : d.y, how.y != 0 ? size.x - 1 - d.x : d.x);\n"
            "  o = texelFetch(t, d, 0).bgra; }\n";
        const GLuint p = glCreateProgram();
        for (auto [type, source] : {std::pair{GL_VERTEX_SHADER, vs}, std::pair{GL_FRAGMENT_SHADER, fs}}) {
            const GLuint s = glCreateShader((GLenum)type);
            glShaderSource(s, 1, &source, nullptr);
            glCompileShader(s);
            glAttachShader(p, s);
            glDeleteShader(s);
        }
        glLinkProgram(p);
        GLint ok = 0;
        glGetProgramiv(p, GL_LINK_STATUS, &ok);
        if (!ok) {
            glDeleteProgram(p);
            return false;
        }
        frame_program_ = p;
        how_ = glGetUniformLocation(p, "how"), size_ = glGetUniformLocation(p, "size");
        glGenFramebuffers(1, &frame_fbo_);
        glGenTextures(1, &frame_tex_);
        glBindTexture(GL_TEXTURE_2D, frame_tex_);
        for (auto [name, value] : {std::pair{GL_TEXTURE_MIN_FILTER, GL_NEAREST}, std::pair{GL_TEXTURE_MAG_FILTER, GL_NEAREST},
                                   std::pair{GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE},
                                   std::pair{GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE}})
            glTexParameteri(GL_TEXTURE_2D, (GLenum)name, value);
        glBindTexture(GL_TEXTURE_2D, tex_);
        return true;
    }
    // f into tex_, which is bound. False: not possible.
    bool draw_frame(const std::shared_ptr<gfx::GpuFrame>& frame, int w, int h) {
        const gfx::GpuFrame& f = *frame;
        constexpr GLenum kFramebufferSrgb = 0x8DB9;
        const bool srgb = tex_format_ != GL_RGBA;
        if (!frame_program_ || (srgb && !srgb_control_)) return false;
        if (w != tex_w_ || h != tex_h_) {
            glTexImage2D(GL_TEXTURE_2D, 0, tex_format_, w, h, 0, GL_RGBA, GL_UNSIGNED_BYTE, nullptr);
            tex_w_ = w, tex_h_ = h;
        }
        wait_(dpy_, f.sync, 0);   // the GPU's, not this thread's
        glBindFramebuffer(GL_FRAMEBUFFER, frame_fbo_);
        glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, tex_, 0);
        glBindTexture(GL_TEXTURE_2D, frame_tex_);
        target_(GL_TEXTURE_2D, f.image);
        const bool ok = glGetError() == GL_NO_ERROR && glCheckFramebufferStatus(GL_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE;
        if (ok) {
            const GLenum all = GL_COLOR_ATTACHMENT0;
            if (srgb) glDisable(kFramebufferSrgb);
            glInvalidateFramebuffer(GL_FRAMEBUFFER, 1, &all);
            glDisableVertexAttribArray(0);
            glUseProgram(frame_program_);
            glUniform3i(how_, f.turned, f.from_bottom, f.from_right);
            glUniform2i(size_, w, h);
            glViewport(0, 0, w, h);
            glDrawArrays(GL_TRIANGLES, 0, 3);
            if (check_) check_frame(f, w, h);
            if (srgb) glEnable(kFramebufferSrgb);
            // The game draws into the picture again once nobody holds it: not before the GPU has read it here.
            if (void* s = sync_(dpy_, 0x30F9 /* EGL_SYNC_FENCE_KHR */, nullptr)) drawn_.push_back({frame, s});
            else glFinish();
        }
        glBindFramebuffer(GL_FRAMEBUFFER, 0);
        glBindTexture(GL_TEXTURE_2D, tex_);
        return ok;
    }
    // Lets go of the frames the GPU has drawn; waits when more than `most` are left.
    void release_drawn(size_t most) {
        while (!drawn_.empty()) {
            auto& [frame, s] = drawn_.front();
            if (drawn_.size() <= most && client_wait_(dpy_, s, 0, 0) == 0x30F5 /* EGL_TIMEOUT_EXPIRED_KHR */) return;
            if (drawn_.size() > most) client_wait_(dpy_, s, 1 /* flush */, 1000000000ull);
            frame->done->store(true, std::memory_order_release);
            free_sync_(dpy_, s);
            drawn_.pop_front();
        }
    }
    // PURPLISH_GL_KEEP=2: the drawn picture against the frame read back.
    void check_frame(const gfx::GpuFrame& f, int w, int h) {
        std::vector<uint32_t> got((size_t)w * h), want((size_t)w * h);
        glReadPixels(0, 0, w, h, GL_RGBA, GL_UNSIGNED_BYTE, got.data());
        if (!f.read(want.data())) return;
        size_t bad = 0;
        for (size_t i = 0; i < got.size(); i++) bad += got[i] != want[i];
        checked_++, checked_bad_ += bad != 0;
        if (bad ? checked_bad_ <= 16 : !(checked_ & (checked_ - 1)))
            fprintf(stderr, "[screen] check: frame %llu, %zu of %zu pixels differ; %llu frames differ so far\n",
                    (unsigned long long)checked_, bad, got.size(), (unsigned long long)checked_bad_);
    }
    // The frame shown now becomes the older one, and what comes goes into the other texture.
    void turn_over() {
        std::swap(tex_, older_), std::swap(tex_w_, older_w_), std::swap(tex_h_, older_h_);
        older_id_ = uploaded_;
        glBindTexture(GL_TEXTURE_2D, tex_);
    }
    // The newest frame into tex_, which is bound. False: it is there already.
    bool upload(bool keep_older) {
        int i, w, h;
        uint64_t seq;
        std::shared_ptr<gfx::GpuFrame> f;
        release_drawn(2);
        {
            std::lock_guard<std::mutex> lk(frame_mu_);
            if (seq_ == uploaded_) return false;
            if ((f = kept_)) seq = seq_, w = w_, h = h_, taken_ = arrived_;
        }
        if (keep_older) turn_over();
        if (f) {
            if (draw_frame(f, w, h)) {
                uploaded_ = seq;
                kept_drawn_++;
                return true;
            }
            // Not expected: the pixels instead, and no more such frames.
            if (can_take_ == 1) fprintf(stderr, "[screen] a frame on the GPU could not be drawn (0x%x)\n", glGetError());
            can_take_ = 0;
            take_frames(false);
            std::vector<uint32_t> px;
            if (newest(px, w, h)) {
                std::unique_lock<std::mutex> lk(frame_mu_);
                if (kept_ == f) frames_[latest_] = std::move(px), kept_ = nullptr;
            }
        }
        {
            std::lock_guard<std::mutex> lk(frame_mu_);
            i = reading_ = latest_;
            seq = seq_, w = w_, h = h_, taken_ = arrived_;
        }
        if (w != tex_w_ || h != tex_h_) {
            glTexImage2D(GL_TEXTURE_2D, 0, tex_format_, w, h, 0, GL_RGBA, GL_UNSIGNED_BYTE, frames_[i].data());
            tex_w_ = w, tex_h_ = h;
        } else {
            glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, w, h, GL_RGBA, GL_UNSIGNED_BYTE, frames_[i].data());
        }
        {
            std::lock_guard<std::mutex> lk(frame_mu_);
            reading_ = -1;
        }
        cv_frame_.notify_all();
        uploaded_ = seq;
        uploads_++;
        return true;
    }
    // Frame generation: only with a game held to 60 Hz on a screen that shows twice as many. The made picture goes out
    // at once and the frame itself half a gap after it came, as in host/upscale.mm: 8 ms later than without.
    bool generating() {
        if (!framegen_wanted_ || !es3_ || purplish_paced_present_age_ns() >= 100000000ull) return false;
        const int64_t now = mono_ns(), panel = panel_ns_;
        if (panel <= 0 || panel > 9500000 || now < framegen_rest_) return false;
        return framegen_.ready();
    }
    // Before each draw: was the GPU done with the last made picture when its half gap was over? `over`: the next frame
    // is there already.
    void check_made(bool over) {
        if (!made_fence_) return;
        bool late = glClientWaitSync(made_fence_, 0, 0) == GL_TIMEOUT_EXPIRED;
        const int64_t now = mono_ns();   // after the call: some drivers wait in it, or in the swap
        if (late && !over && now < real_due_) return;
        late = late || (real_due_ && now > real_due_ + 4000000);
        glDeleteSync(made_fence_);
        made_fence_ = nullptr;
        made_late_ += late;
        if (++made_checked_ < 60) return;
        if (made_late_ >= 30) {
            rest_s_ = std::min(rest_s_ * 2, 320);   // 10, 20, 40 s and so on, until it goes well again
            framegen_rest_ = now + rest_s_ * 1000000000ll;
            fprintf(stderr, "[framegen] %d of 60 too late: the GPU is busy, off for %d s\n", made_late_, rest_s_);
        } else {
            rest_s_ = 5;
        }
        made_late_ = made_checked_ = 0;
    }
    // The picture between the last two frames, 0: none, show the frame.
    GLuint make_between(int64_t before) {
        const int64_t gap = taken_ - before;
        if (gap < 11000000 || gap > 34000000 || older_w_ != tex_w_ || older_h_ != tex_h_ || !tex_w_) return 0;
        const GLuint t = framegen_.between(older_, older_id_, tex_, uploaded_, tex_w_, tex_h_, tex_format_);
        if (t) gap_ns_ = gap_ns_ ? (gap_ns_ * 7 + gap) / 8 : gap;
        return t;
    }
    void draw(bool again) {
        if (!ensure_egl()) return;   // tried again with the next frame or window
        EGLint w = 0, h = 0;
        eglQuerySurface(dpy_, surface_, EGL_WIDTH, &w);
        eglQuerySurface(dpy_, surface_, EGL_HEIGHT, &h);
        int from_w, from_h;
        {
            std::lock_guard<std::mutex> lk(frame_mu_);
            from_w = w_, from_h = h_;
        }
        const bool scale = (w != from_w || h != from_h) && es3_ && upscale_.ready();   // the 3D view asks for 1:1
        const bool sharp = host::UpscaleGl::wants_sharp(sharp_, from_w, from_h, w, h);
        const GLint format = scale ? host::UpscaleGl::format(sharp) : GL_RGBA;
        if (format != tex_format_) tex_format_ = format, tex_w_ = tex_h_ = older_w_ = older_h_ = 0, uploaded_ = 0;   // the picture again
        if (can_take_ < 0) can_take_ = make_frame_program();
        glBindTexture(GL_TEXTURE_2D, tex_);
        check_made(false);
        const bool generate = generating();
        const int64_t before = taken_;
        const bool fresh = upload(generate);
        if (!fresh && !again && real_due_ && mono_ns() < real_due_) return;   // woken early: the made picture stays
        if (fresh) {
            check_made(true);
            game_frames_ += generate, unseen_ += real_due_ != 0;   // the next frame came before the last one's turn
        }
        GLuint shown = fresh && generate ? make_between(before) : 0;
        const bool made = shown != 0;
        real_due_ = made ? taken_ + gap_ns_ / 2 : 0;
        if (!made) shown = tex_;
        static const float quad[] = {-1, -1, 1, -1, -1, 1, 1, 1};
        if (scale) {
            glDisableVertexAttribArray(0);
            upscale_.draw(shown, tex_w_, tex_h_, w, h, sharp, stops_);
        } else {
            glBindTexture(GL_TEXTURE_2D, shown);
            glUseProgram(program_);
            glViewport(0, 0, w, h);
            glEnableVertexAttribArray(0);
            glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 0, quad);
            glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
        }
        if (made) made_fence_ = glFenceSync(GL_SYNC_GPU_COMMANDS_COMPLETE, 0), made_++;
        if (!eglSwapBuffers(dpy_, surface_)) {
            fail("eglSwapBuffers");   // a lost context, or the window's surface is gone: made anew
            if (++retries_ <= 3) dirty_ = true, ALooper_wake(looper_);
            return;
        }
        retries_ = 0;
        const uint64_t n = ++shown_;
        if (w != drawn_w_ || h != drawn_h_) {   // the first draw, and a change of size
            fprintf(stderr, "[screen] drawing %dx%d into a %dx%d window\n", tex_w_, tex_h_, w, h);
            drawn_w_ = w, drawn_h_ = h;
        }
        if (lose_every_ && n % lose_every_ == 0) {
            fprintf(stderr, "[screen] test: dropping the EGL context after draw %llu\n", (unsigned long long)n);
            drop_egl();
            dirty_ = true;
            ALooper_wake(looper_);
        }
    }
    void log_framegen() {
        const int64_t now = mono_ns();
        if (!game_frames_ || now - framegen_logged_ < 5000000000) return;
        if (framegen_logged_)
            fprintf(stderr, "[framegen] %dx%d: %d of %d frames got a made one before them, %d real ones left out\n", tex_w_, tex_h_, made_,
                    game_frames_, unseen_);
        framegen_logged_ = now, made_ = game_frames_ = unseen_ = 0;
    }
    void log_line() {
        const int64_t now = mono_ns();
        if (now - logged_ < log_ns_) return;
        logged_ = now;
        timespec cpu{};
        clock_gettime(CLOCK_THREAD_CPUTIME_ID, &cpu);
        fprintf(stderr, "[screen] t %.1f: frames %llu, uploads %llu, from the GPU %llu, shown %llu, callbacks %llu, ticks %llu, cpu %.3f s, "
                "ticks late by %.2f ms, at worst %.2f\n",
                now / 1e9, (unsigned long long)presented_, (unsigned long long)uploads_, (unsigned long long)kept_drawn_, (unsigned long long)shown_,
                (unsigned long long)callbacks_, (unsigned long long)ticks_, cpu.tv_sec + cpu.tv_nsec / 1e9,
                late_sum_.exchange(0) / 1e6 / (double)std::max<uint64_t>(1, ticks_ - logged_ticks_), late_worst_.exchange(0) / 1e6);
        logged_ticks_ = ticks_;
    }

    // frames: frame_mu_
    std::mutex frame_mu_;
    std::condition_variable cv_frame_;
    int w_, h_;
    std::vector<uint32_t> frames_[2];
    int latest_ = 0, reading_ = -1;
    std::shared_ptr<gfx::GpuFrame> kept_;   // the newest frame, when it is on the GPU: frames_ has an older one
    uint64_t seq_ = 1;
    int64_t arrived_ = 0;   // when seq_ came
    std::atomic<uint64_t> presented_{0}, shown_{0};
    std::atomic<bool> lit_{false}, dirty_{false}, showing_{false}, takes_{false};
    std::atomic<bool> sharp_{true};
    std::atomic<float> stops_{0.2f};
    std::atomic<bool> framegen_wanted_{false};
    std::atomic<int64_t> panel_ns_{0};   // between the last two callbacks of the real screen

    // the app's side: mu_
    std::mutex mu_;
    std::condition_variable cv_;
    std::thread thread_;
    ALooper* looper_ = nullptr;
    ANativeWindow* pending_ = nullptr;
    bool new_window_ = false, active_ = true, quit_ = false, run_over_ = false;
    uint64_t asked_ = 0, done_ = 0;

    // the screen thread's own
    ANativeWindow* window_ = nullptr;
    EGLDisplay dpy_ = EGL_NO_DISPLAY;
    EGLConfig config_ = nullptr;
    EGLContext context_ = EGL_NO_CONTEXT;
    EGLSurface surface_ = EGL_NO_SURFACE;
    GLuint program_ = 0, tex_ = 0;
    host::UpscaleGl upscale_;
    host::FramegenGl framegen_;
    GLuint older_ = 0;   // the frame before tex_'s, while frames are made
    int older_w_ = 0, older_h_ = 0;
    uint64_t older_id_ = 0;
    int64_t taken_ = 0;                  // when the frame in tex_ came
    int64_t gap_ns_ = 0, real_due_ = 0;  // a made picture is shown: when tex_ is to follow, else 0
    int64_t framegen_rest_ = 0, framegen_logged_ = 0;
    GLsync made_fence_ = nullptr;
    int rest_s_ = 5;
    int made_ = 0, game_frames_ = 0, unseen_ = 0, made_late_ = 0, made_checked_ = 0;
    using Target = void (*)(GLenum, void*);
    using Wait = EGLint (*)(EGLDisplay, void*, EGLint);
    Target target_ = nullptr;
    Wait wait_ = nullptr;
    using Sync = void* (*)(EGLDisplay, EGLenum, const EGLint*);
    using FreeSync = EGLBoolean (*)(EGLDisplay, void*);
    using ClientWait = EGLint (*)(EGLDisplay, void*, EGLint, uint64_t);
    Sync sync_ = nullptr;
    FreeSync free_sync_ = nullptr;
    ClientWait client_wait_ = nullptr;
    std::deque<std::pair<std::shared_ptr<gfx::GpuFrame>, void*>> drawn_;   // frames the GPU may still read, with the fence after
    GLuint frame_program_ = 0, frame_fbo_ = 0, frame_tex_ = 0;
    GLint how_ = -1, size_ = -1;
    bool srgb_control_ = false;
    int can_take_ = -1;   // -1: not known yet in this context
    const bool check_ = [] { const char* e = getenv("PURPLISH_GL_KEEP"); return e && atoi(e) == 2; }();
    uint64_t kept_drawn_ = 0, checked_ = 0, checked_bad_ = 0;
    bool es3_ = false;
    GLint tex_format_ = GL_RGBA;
    int tex_w_ = 0, tex_h_ = 0, drawn_w_ = 0, drawn_h_ = 0, retries_ = 0;
    unsigned errors_ = 0;
    uint64_t uploaded_ = 0, uploads_ = 0, lose_every_ = 0;
    std::atomic<uint64_t> callbacks_{0}, ticks_{0};
    uint64_t logged_ticks_ = 0;
    std::atomic<int64_t> late_sum_{0}, late_worst_{0};   // ns, since the last log line
    std::atomic<bool> ticking_{false}, tick_quit_{false};
    std::thread tick_thread_;
    ALooper* tick_looper_ = nullptr;
    int64_t log_ns_ = 0, logged_ = 0;
    bool posted_ = false;           // tick thread
    int64_t last_callback_ = 0;     // tick thread
    purplish_app::Pacer pacer_;     // tick thread
};

}  // namespace

std::unique_ptr<Display> create_android_display(int width, int height, DisplayCallbacks cb) {
    return std::make_unique<Screen>(width, height, std::move(cb));
}

}  // namespace host
