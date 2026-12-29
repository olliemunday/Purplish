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
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <thread>

#include "host/display.h"
#include "host/sensors_android.h"
#include "host/upscale_gl.h"
#include "kern/qos.h"
#include "plat/android/screen.h"
#include "plat/android/screen_logic.h"

extern "C" void purplish_host_vsync(uint64_t ts_ns);   // gfx/clcd.cpp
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
            seq_++;
        }
        lit_ = false;
        purplish_app::resized(w, h);
    }
    void present(const uint32_t* px, int stride) override {
        {
            std::lock_guard<std::mutex> lk(frame_mu_);
            const int i = reading_ >= 0 ? 1 - reading_ : latest_;   // never the frame being uploaded
            uint32_t* to = frames_[i].data();
            if (stride == w_) memcpy(to, px, (size_t)w_ * h_ * 4);
            else
                for (int y = 0; y < h_; y++) memcpy(to + (size_t)y * w_, px + (size_t)y * stride, (size_t)w_ * 4);
            latest_ = i;
            seq_++;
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
    bool savePNG(const std::string& path) override {
        std::vector<uint32_t> px;
        int w, h;
        {
            std::lock_guard<std::mutex> lk(frame_mu_);
            px = frames_[latest_], w = w_, h = h_;
        }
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
        std::lock_guard<std::mutex> lk(frame_mu_);
        out = frames_[latest_];
        return true;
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

private:
    // Hands the thread what changed and waits until it has taken it.
    void sync(std::unique_lock<std::mutex>& lk) {
        const uint64_t want = ++asked_;
        ALooper_wake(looper_);
        cv_.wait(lk, [&] { return done_ >= want || quit_; });
    }

    static void on_frame(int64_t t, void* data) {
        Screen* s = static_cast<Screen*>(data);
        s->posted_ = false;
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
                if (fresh || redraw > 0) {
                    if (redraw > 0) redraw--;
                    draw();
                }
            }
            if (log_ns_) log_line();
            ALooper_pollOnce(showing_ && redraw > 0 ? 0 : -1, nullptr, nullptr, nullptr);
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
        drop_surface();
        if (context_ != EGL_NO_CONTEXT) {
            eglMakeCurrent(dpy_, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
            eglDestroyContext(dpy_, context_);
        }
        context_ = EGL_NO_CONTEXT;
        tex_ = program_ = 0;
        upscale_.lost();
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
        static const char* const fs = "precision mediump float; varying vec2 v; uniform sampler2D t;\n"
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
        glGenTextures(1, &tex_);
        glBindTexture(GL_TEXTURE_2D, tex_);
        for (auto [name, value] : {std::pair{GL_TEXTURE_MIN_FILTER, GL_LINEAR}, std::pair{GL_TEXTURE_MAG_FILTER, GL_LINEAR},
                                   std::pair{GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE},
                                   std::pair{GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE}})
            glTexParameteri(GL_TEXTURE_2D, (GLenum)name, value);
        glEnableVertexAttribArray(0);
        return true;
    }
    void upload() {
        int i, w, h;
        uint64_t seq;
        {
            std::lock_guard<std::mutex> lk(frame_mu_);
            if (seq_ == uploaded_) return;
            i = reading_ = latest_;
            seq = seq_, w = w_, h = h_;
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
    }
    void draw() {
        if (!ensure_egl()) return;   // tried again with the next frame or window
        EGLint w = 0, h = 0;
        eglQuerySurface(dpy_, surface_, EGL_WIDTH, &w);
        eglQuerySurface(dpy_, surface_, EGL_HEIGHT, &h);
        const bool scale = es3_ && upscale_.ready();
        int from_w, from_h;
        {
            std::lock_guard<std::mutex> lk(frame_mu_);
            from_w = w_, from_h = h_;
        }
        const bool sharp = host::UpscaleGl::wants_sharp(sharp_, from_w, from_h, w, h);
        const GLint format = scale ? host::UpscaleGl::format(sharp) : GL_RGBA;
        if (format != tex_format_) tex_format_ = format, tex_w_ = tex_h_ = 0, uploaded_ = 0;   // the picture again
        glBindTexture(GL_TEXTURE_2D, tex_);
        upload();
        static const float quad[] = {-1, -1, 1, -1, -1, 1, 1, 1};
        if (scale) {
            glDisableVertexAttribArray(0);
            upscale_.draw(tex_, tex_w_, tex_h_, w, h, sharp, stops_);
        } else {
            glUseProgram(program_);
            glViewport(0, 0, w, h);
            glEnableVertexAttribArray(0);
            glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 0, quad);
            glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
        }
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
    void log_line() {
        const int64_t now = mono_ns();
        if (now - logged_ < log_ns_) return;
        logged_ = now;
        timespec cpu{};
        clock_gettime(CLOCK_THREAD_CPUTIME_ID, &cpu);
        fprintf(stderr, "[screen] t %.1f: frames %llu, uploads %llu, shown %llu, callbacks %llu, ticks %llu, cpu %.3f s, "
                "ticks late by %.2f ms, at worst %.2f\n",
                now / 1e9, (unsigned long long)presented_, (unsigned long long)uploads_, (unsigned long long)shown_,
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
    uint64_t seq_ = 1;
    std::atomic<uint64_t> presented_{0}, shown_{0};
    std::atomic<bool> lit_{false}, dirty_{false}, showing_{false};
    std::atomic<bool> sharp_{true};
    std::atomic<float> stops_{0.2f};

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
    purplish_app::Pacer pacer_;     // tick thread
};

}  // namespace

std::unique_ptr<Display> create_android_display(int width, int height, DisplayCallbacks cb) {
    return std::make_unique<Screen>(width, height, std::move(cb));
}

}  // namespace host
