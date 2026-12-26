// gles_keep: a guest thread keeps its host context current after a GL call (src/egl_ctx.cpp, EGL hosts), and every
// other thread still gets any context it asks for, with the work of its sharegroup done. The real gles::Host, with
// the calls the guest's OpenGLES shim sends; the threads here do what the kernel does for a guest thread: a "system
// call" or leaving guest code lets the context go (glhold::drop), and a thread in guest code does that when poked.
//   ninja gles_keep && ./gles_keep [rounds]      (needs GL; 0 = passed)
// PURPLISH_GL_EGL_KEEP=0 runs the same calls with nothing kept (the checks that need a kept context are left out).
#include <unistd.h>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <initializer_list>
#include <mutex>
#include <thread>
#include <vector>

#include "cpu/gl_hold.h"
#include "gles_host.h"
#define OUT_OF_TREE_BUILD 1             // the wire only, none of the host declarations
#include "hw/arm/guest-services/gles.h"  // GLES_ID_*, GLES_OP_*

namespace {

// ---- "guest memory": one buffer, shared by all tasks ----
constexpr uint32_t kHeap = 0x40000000, kHeapSize = 4u << 20;
uint8_t g_mem[kHeapSize];
std::atomic<uint32_t> g_brk{0};
uint32_t galloc(uint32_t n) {
    uint32_t a = g_brk.fetch_add((n + 15) & ~15u);
    if (a + n > kHeapSize) { fprintf(stderr, "guest heap full\n"); _exit(2); }
    return kHeap + a;
}
uint8_t* at(uint32_t va) { return g_mem + (va - kHeap); }
int gm_rw(void*, uint32_t va, void* buf, size_t len, bool write) {
    if (va < kHeap || va - kHeap > kHeapSize || len > kHeapSize - (va - kHeap)) return -1;
    memcpy(write ? (void*)at(va) : buf, write ? buf : (void*)at(va), len);
    return 0;
}
void* gm_translate(void*, uint32_t va, bool) { return va >= kHeap && va - kHeap < kHeapSize ? at(va) : nullptr; }

gles::Host* g_host;
std::atomic<int> g_failed{0};
bool g_keep = true;

void check(const char* what, bool ok, long got = 0) {
    static std::mutex mu;
    std::lock_guard<std::mutex> l(mu);
    static std::vector<const char*> said;
    if (ok) return;
    g_failed++;
    for (const char* s : said)
        if (s == what) return;
    said.push_back(what);
    printf("FAIL %s (got %ld)\n", what, got);
}
void passed(const char* what, int failed_before) { printf("%-72s %s\n", what, g_failed == failed_before ? "ok" : "FAIL"); }

// ---- one guest thread ----
struct Task { char name; };   // the GL host knows a task by this address

struct Guest {
    Task* task;
    gles::GuestMemory gm;
    uint32_t call, spill, data;
    std::atomic<bool> poked{false};
    std::atomic<unsigned> pokes{0};
    explicit Guest(Task* t) : task(t) {
        gm.opaque = t;
        gm.rw = gm_rw;
        gm.translate = gm_translate;
        call = galloc(64);
        spill = galloc(64);
        data = galloc(4096);
    }
    static void poke(void* self) {
        auto* g = static_cast<Guest*>(self);
        g->pokes++;
        g->poked = true;
    }
    // A GL call, as gles_service makes it.
    int64_t qc(uint32_t slot, uint32_t ctx, std::initializer_list<uint32_t> a) {
        uint32_t w[8] = {slot, ctx, (uint32_t)a.size(), 0, 0, 0, 0, 0};
        if (a.size() <= 4) {
            uint32_t i = 0;
            for (uint32_t v : a) w[4 + i++] = v;
        } else {
            memcpy(at(spill), a.begin(), a.size() * 4);
            w[3] = spill;
        }
        uint32_t number = gles::kCallGles;
        memcpy(at(call), &number, 4);
        memcpy(at(call + 4), w, 32);
        glhold::poke = {poke, this};
        if (!g_host->handle_call(gm, call)) { fprintf(stderr, "call %u not handled\n", slot); _exit(2); }
        glhold::poke = {};
        int64_t r = 0;
        memcpy(&r, at(call + 36), 8);
        return r;
    }
    void syscall() { glhold::drop(); }
    // A guest lock: taken free, spun on in guest code, or slept on in a system call.
    void lock(std::mutex& m, bool spin) {
        if (spin) {
            run_until([&] { return m.try_lock(); });
        } else if (!m.try_lock()) {
            syscall();
            m.lock();
        }
    }
    // Guest code, until `done`: it comes out when poked, lets the context go and goes back in.
    void run_until(const std::function<bool()>& done) {
        while (!done()) {
            if (poked.exchange(false)) glhold::drop();
            std::this_thread::yield();
        }
    }
    uint32_t word(uint32_t off) {
        uint32_t v;
        memcpy(&v, at(data + off), 4);
        return v;
    }
};

enum : uint32_t {
    TEXTURE_2D = 0x0DE1, FRAMEBUFFER = 0x8D40, COLOR_ATTACHMENT0 = 0x8CE0, FRAMEBUFFER_COMPLETE = 0x8CD5,
    COLOR_BUFFER_BIT = 0x4000, TEX_MIN = 0x2801, TEX_MAG = 0x2800, NEAREST = 0x2600, RGBA = 0x1908,
    UNSIGNED_BYTE = 0x1401, VIEWPORT = 0x0BA2,
};
uint32_t F(float f) {
    uint32_t u;
    memcpy(&u, &f, 4);
    return u;
}

// A context knows itself by its viewport: a call that ran on another context would see that one's.
struct Ctx {
    uint32_t handle = 0, mark = 0, fbo = 0;
};
struct Group {
    uint32_t handle = 0, texture = 0;
};
uint32_t make_group(Guest& g) { return (uint32_t)g.qc(GLES_OP_NEW_SHAREGROUP, 0, {}); }
Ctx make_ctx(Guest& g, uint32_t group, uint32_t mark, uint32_t api) {
    Ctx c;
    int64_t h = g.qc(GLES_OP_NEW_CONTEXT, 0, {group, api});
    if (h < 0) { fprintf(stderr, "no context of ES %u\n", api); _exit(2); }
    c.handle = (uint32_t)h;
    c.mark = mark;
    g.qc(GLES_ID_glViewport, c.handle, {0, 0, mark, mark});
    return c;
}
bool is_itself(Guest& g, const Ctx& c) {
    memset(at(g.data), 0, 16);
    g.qc(GLES_ID_glGetIntegerv, c.handle, {VIEWPORT, g.data});
    return g.word(8) == c.mark && g.word(12) == c.mark;
}
// The group's texture, made by `c`; each context that draws or reads gets a framebuffer of its own on it.
void make_texture(Guest& g, Group& grp, Ctx& c) {
    g.qc(GLES_ID_glGenTextures, c.handle, {1, g.data});
    grp.texture = g.word(0);
    g.qc(GLES_ID_glBindTexture, c.handle, {TEXTURE_2D, grp.texture});
    g.qc(GLES_ID_glTexParameteri, c.handle, {TEXTURE_2D, TEX_MIN, NEAREST});
    g.qc(GLES_ID_glTexParameteri, c.handle, {TEXTURE_2D, TEX_MAG, NEAREST});
    memset(at(g.data + 64), 0, 64);
    g.qc(GLES_ID_glTexImage2D, c.handle, {TEXTURE_2D, 0, RGBA, 4, 4, 0, RGBA, UNSIGNED_BYTE, g.data + 64});
    g.qc(GLES_ID_glFinish, c.handle, {});
}
void attach(Guest& g, const Group& grp, Ctx& c) {
    if (!c.fbo) {
        g.qc(GLES_ID_glGenFramebuffers, c.handle, {1, g.data});
        c.fbo = g.word(0);
    }
    g.qc(GLES_ID_glBindFramebuffer, c.handle, {FRAMEBUFFER, c.fbo});
    g.qc(GLES_ID_glFramebufferTexture2D, c.handle, {FRAMEBUFFER, COLOR_ATTACHMENT0, TEXTURE_2D, grp.texture, 0});
}
uint32_t colour(uint32_t n) { return 0xff000000u | ((n * 37 + 11) & 255) << 8 | ((n * 91 + 3) & 255); }   // RGBA8 word
// Drawn and left unflushed by one context ...
void paint(Guest& g, const Ctx& c, uint32_t n) {
    const uint32_t v = colour(n);
    g.qc(GLES_ID_glClearColor, c.handle,
         {F((v & 255) / 255.f), F((v >> 8 & 255) / 255.f), F((v >> 16 & 255) / 255.f), F(1)});
    g.qc(GLES_ID_glClear, c.handle, {COLOR_BUFFER_BIT});
}
// ... and seen by any context of the group.
uint32_t look(Guest& g, const Group& grp, Ctx& c) {
    attach(g, grp, c);
    memset(at(g.data + 128), 0, 4);
    g.qc(GLES_ID_glReadPixels, c.handle, {1, 1, 1, 1, RGBA, UNSIGNED_BYTE, g.data + 128});
    return g.word(128);
}

struct Flag {
    std::atomic<bool> v{false};
    void set() { v = true; }
    void wait() { while (!v) std::this_thread::yield(); }
};

}  // namespace

int main(int argc, char** argv) {
    const int rounds = argc > 1 ? atoi(argv[1]) : 300;
    setvbuf(stdout, nullptr, _IOLBF, 0);
    const char* e = getenv("PURPLISH_GL_EGL_KEEP");
    g_keep = !e || atoi(e) != 0;
    alarm(300);   // a deadlock ends the program, not the run

    gles::Host host({});
    g_host = &host;
    static Task ta{'a'}, tb{'b'};
    Guest main_thread(&ta);

    Group g1, g2;
    g1.handle = make_group(main_thread);
    g2.handle = make_group(main_thread);
    Ctx a1 = make_ctx(main_thread, g1.handle, 11, 2), a2 = make_ctx(main_thread, g1.handle, 12, 2);
    Ctx b1 = make_ctx(main_thread, g2.handle, 21, 2);
    const uint32_t g3 = make_group(main_thread);
    Ctx es1 = make_ctx(main_thread, g3, 31, 1);
    make_texture(main_thread, g1, a1);
    attach(main_thread, g1, a1);
    check("setup: the framebuffer is complete",
          main_thread.qc(GLES_ID_glCheckFramebufferStatus, a1.handle, {FRAMEBUFFER}) == FRAMEBUFFER_COMPLETE);
    check("setup: no GL error", main_thread.qc(GLES_ID_glGetError, a1.handle, {}) == 0);
    main_thread.syscall();

    // A holder that stays in guest code: the other thread gets the context, and sees what was drawn in it.
    auto busy_holder = [&](const char* what, Ctx& held, Ctx& wanted, bool same_group) {
        const int before = g_failed;
        Guest h(&ta), r(&ta);
        Flag kept, done;
        std::thread t([&] {
            if (same_group) { attach(h, g1, held); paint(h, held, 7); }
            else check(what, is_itself(h, held));
            kept.set();
            h.run_until([&] { return done.v.load(); });
            h.syscall();
        });
        kept.wait();
        if (same_group) check(what, look(r, g1, wanted) == colour(7), r.word(128));
        check(what, is_itself(r, wanted));
        if (g_keep && (same_group || held.handle == wanted.handle)) check("the holder was poked", h.pokes > 0);
        if (g_keep && !same_group && held.handle != wanted.handle) check("an unrelated holder is left alone", h.pokes == 0, h.pokes);
        r.syscall();
        done.set();
        t.join();
        passed(what, before);
    };
    busy_holder("busy holder, the same context", a1, a1, true);
    busy_holder("busy holder, a context of its group", a1, a2, true);
    busy_holder("busy holder, an unrelated context", a1, b1, false);
    busy_holder("busy holder of an ES 1.1 context", es1, es1, false);

    // A holder that is in a system call: nothing to poke.
    {
        const int before = g_failed;
        Guest h(&ta), r(&ta);
        Flag kept, done;
        std::thread t([&] {
            attach(h, g1, a1);
            paint(h, a1, 8);
            h.syscall();
            kept.set();
            done.wait();   // blocked
        });
        kept.wait();
        check("blocked holder: the work is seen", look(r, g1, a2) == colour(8), r.word(128));
        check("blocked holder: not poked", h.pokes == 0, h.pokes);
        r.syscall();
        done.set();
        t.join();
        passed("holder in a system call", before);
    }
    // The requester holds a kernel lock while it waits; the holder leaves guest code, then takes that lock.
    {
        const int before = g_failed;
        std::mutex lock;
        Guest h(&ta), r(&ta);
        Flag kept, locked;
        std::thread t([&] {
            check("lock order: holder", is_itself(h, a1));
            kept.set();
            h.run_until([&] { return locked.v.load(); });
            h.syscall();                      // the rule: let go before a lock a requester may hold
            std::lock_guard<std::mutex> l(lock);
        });
        kept.wait();
        {
            std::lock_guard<std::mutex> l(lock);
            locked.set();
            check("lock order: requester", is_itself(r, a1));
        }
        r.syscall();
        t.join();
        passed("requester holds a lock the holder takes next", before);
    }
    // A thread that ends while it keeps a context, with and without the kernel's drop.
    for (int drop = 0; drop < 2; drop++) {
        const int before = g_failed;
        Guest h(&ta), r(&ta);
        std::thread t([&] {
            attach(h, g1, a1);
            paint(h, a1, 9 + drop);
            if (drop) h.syscall();
        });
        t.join();
        check("exited holder: the work is seen", look(r, g1, a2) == colour(9 + drop), r.word(128));
        check("exited holder: its context is free", is_itself(r, a1));
        r.syscall();
        passed(drop ? "holder that exited" : "holder that exited while keeping", before);
    }
    // Delete a context, and then its group, while another thread keeps it.
    {
        const int before = g_failed;
        Guest h(&ta), r(&ta);
        const uint32_t grp = make_group(r);
        Ctx c = make_ctx(r, grp, 41, 2);
        r.syscall();
        Flag kept, done;
        std::thread t([&] {
            check("delete: holder", is_itself(h, c));
            kept.set();
            h.run_until([&] { return done.v.load(); });
            check("delete: the context is gone for its holder too",
                  h.qc(GLES_ID_glGetIntegerv, c.handle, {VIEWPORT, h.data}) == -1);
            h.syscall();
        });
        kept.wait();
        check("delete context", r.qc(GLES_OP_DELETE_CONTEXT, c.handle, {}) == 0);
        check("delete group", r.qc(GLES_OP_DELETE_SHAREGROUP, 0, {grp}) == 0);
        if (g_keep) check("delete: the holder was poked", h.pokes > 0);
        r.syscall();
        done.set();
        t.join();
        passed("context deleted while another thread keeps it", before);
    }
    // A task killed while its thread keeps a context: the next call of another task deletes it.
    {
        const int before = g_failed;
        Guest h(&tb), r(&ta);
        std::atomic<uint32_t> handle{0};
        Flag kept, done;
        std::thread t([&] {
            const uint32_t grp = make_group(h);
            Ctx c = make_ctx(h, grp, 51, 2);
            check("killed: holder", is_itself(h, c));
            handle = c.handle;
            kept.set();
            h.run_until([&] { return done.v.load(); });
            h.syscall();
        });
        kept.wait();
        host.drop_owner(&tb);
        check("killed: the other task's call runs", is_itself(r, b1));
        check("killed: its context is gone", r.qc(GLES_ID_glGetIntegerv, handle, {VIEWPORT, r.data}) == -1);
        if (g_keep) check("killed: the holder was poked", h.pokes > 0);
        r.syscall();
        done.set();
        t.join();
        passed("task killed while its thread keeps a context", before);
    }
    // Many threads: the same contexts, group-mates and unrelated ones, with system calls and guest code at random.
    {
        const int before = g_failed;
        Ctx* all[] = {&a1, &a2, &b1, &es1};
        std::mutex use[4];              // a guest uses a context on one thread at a time
        std::atomic<int> left{6};
        uint32_t painted = 100;         // group 1's texture holds colour(painted); under paint_mu
        std::mutex paint_mu;
        std::vector<std::thread> threads;
        {
            Guest g(&ta);
            attach(g, g1, a1);
            paint(g, a1, painted);
            g.syscall();
        }
        for (int n = 0; n < 6; n++)
            threads.emplace_back([&, n] {
                Guest g(&ta);
                unsigned seed = 1234 + n;
                for (int i = 0; i < rounds; i++) {
                    const int k = rand_r(&seed) % 4;
                    {
                        g.lock(use[k], rand_r(&seed) % 2);
                        std::lock_guard<std::mutex> u(use[k], std::adopt_lock);
                        check("many threads: the call is on its context", is_itself(g, *all[k]));
                        if (k < 2) {
                            g.lock(paint_mu, rand_r(&seed) % 2);
                            std::lock_guard<std::mutex> p(paint_mu, std::adopt_lock);
                            const uint32_t got = look(g, g1, *all[k]);
                            check("many threads: the group's work is seen", got == colour(painted), got);
                            paint(g, *all[k], ++painted);
                        }
                        // the context is another thread's next
                        if (rand_r(&seed) % 2) g.syscall();
                    }
                    switch (rand_r(&seed) % 4) {
                    case 0: g.syscall(); break;
                    case 1: std::this_thread::sleep_for(std::chrono::microseconds(rand_r(&seed) % 200)); g.syscall(); break;
                    default: {
                        int spin = rand_r(&seed) % 50;
                        g.run_until([&] { return spin-- <= 0; });
                    } break;
                    }
                }
                // still in guest code until everyone is done: others must be able to take what it keeps
                left--;
                g.run_until([&] { return left.load() == 0; });
                g.syscall();
            });
        for (auto& t : threads) t.join();
        passed("six threads over two sharegroups and an ES 1.1 context", before);
    }
    host.reset();
    printf("%s\n", g_failed ? "FAILED" : "passed");
    return g_failed ? 1 : 0;
}
