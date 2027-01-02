/*
 * The trap's front door for ios-user: what qemu-ios's hw/arm/guest-gles.c does (argument gather,
 * GLES_OP_BATCH replay, per-slot counters), without QEMU's BQL, TLB probes or the fault-in-and-retry
 * machinery. ios-user's guest memory is plain host memory, so a guest pointer either resolves or the
 * call is refused; nothing is retried.
 *
 * Derived from qemu-ios hw/arm/guest-gles.c (db230fe8e8). GPL-2.0-or-later, like the rest of the
 * vendored renderer (vendor/COPYING).
 */
#include "gles_compat.h"
#include "hw/arm/guest-services/general.h"
#include "gles_entry.h"

#include <pthread.h>
#include <stdlib.h>
#include <time.h>

int gles_compat_trace;

/* ---- serialisation: gles-host.c is one global renderer (gh, context tables) ---- */
#ifdef __EMSCRIPTEN__   /* ios-web: one cooperative thread, the lock is never contended (pthread stubs) */
#define PTHREAD_RECURSIVE_MUTEX_INITIALIZER PTHREAD_MUTEX_INITIALIZER
#elif !defined(__APPLE__) && !defined(_WIN32)   /* glibc's and bionic's name for it */
#define PTHREAD_RECURSIVE_MUTEX_INITIALIZER PTHREAD_RECURSIVE_MUTEX_INITIALIZER_NP
#endif
static pthread_mutex_t gles_mu = PTHREAD_RECURSIVE_MUTEX_INITIALIZER;

/* PURPLISH_GL_PROF: the time spent waiting for gles_mu (gles_compat.h). A free lock is taken by the
 * trylock and costs no clock reads; only a contended one is timed. */
int gles_mu_prof = -1;
uint64_t gles_mu_wait_ns, gles_mu_wait_n;

/* How deep this thread holds gles_mu (it is recursive): gles_mu_drop_for_wait only lets go of an outermost hold. */
static __thread int gles_mu_depth;

#ifdef GLES_HOST_EGL
void gles_host_thread_release(void);   /* vendor/gles-host-eagl2.c.inc */
void gles_egl_device_lock(void);       /* egl_ctx.h */
void gles_egl_device_unlock(void);
#endif

extern void (*gles_wait_hook)(int begin);   /* src/host.cpp */

/* Waiting for the lock: a sleep of the calling guest thread, so that others' yields do not wait for it. */
static void gles_mu_block(void)
{
    void (*hook)(int) = gles_wait_hook;
    if (hook) hook(1);
    pthread_mutex_lock(&gles_mu);
    if (hook) hook(0);
}

static void gles_mu_take(void)
{
    if (gles_mu_prof < 0) {
        const char *e = getenv("PURPLISH_GL_PROF");
        gles_mu_prof = e && atoi(e) > 0;
    }
#ifdef GLES_HOST_EGL
    if (pthread_mutex_trylock(&gles_mu) == 0) return;
    gles_host_thread_release();   /* the lock's owner may be waiting for the context this thread keeps (egl_ctx.cpp) */
#endif
    if (pthread_mutex_trylock(&gles_mu) == 0) return;
    if (!gles_mu_prof) {
        gles_mu_block();
        return;
    }
    struct timespec a, b;
    clock_gettime(CLOCK_MONOTONIC, &a);
    gles_mu_block();
    clock_gettime(CLOCK_MONOTONIC, &b);
    gles_mu_wait_ns += (uint64_t)(b.tv_sec - a.tv_sec) * 1000000000ull + (uint64_t)b.tv_nsec - (uint64_t)a.tv_nsec;
    gles_mu_wait_n++;
}

static void gles_mu_lock(void)
{
    gles_mu_take();
    gles_mu_depth++;
#ifdef GLES_HOST_EGL
    gles_egl_device_lock();
#endif
}

#ifdef GLES_HOST_EGL
void gles_host_thread_leave(void);   /* vendor/gles-host-eagl2.c.inc */
#endif

static void gles_mu_unlock(void)
{
    gles_mu_depth--;
#ifdef GLES_HOST_EGL
    if (!gles_mu_depth) gles_host_thread_leave();   /* an EGL context is current on one thread at a time */
    gles_egl_device_unlock();
#endif
    pthread_mutex_unlock(&gles_mu);
}

/* A present waits for its own GPU work (glFinish) holding gles_mu, so every other process's GL call --
 * backboardd compositing the screen among them -- waited behind it: 3-6 ms a frame with Cut the Rope,
 * enough to make backboardd miss vsync. On the device each process has its own GL driver connection and
 * nothing is shared. The wait is on this thread's own context and touches no shared renderer state, so
 * the lock is let go for it; the caller puts its context back after gles_mu_retake. Only an outermost
 * hold is let go (a nested call keeps it), and PURPLISH_GL_PRESENT_UNLOCK=0 keeps the old behaviour. */
bool gles_mu_drop_for_wait(void)
{
    static int on = -1;
    if (on < 0) {
        const char *e = getenv("PURPLISH_GL_PRESENT_UNLOCK");
        on = !e || atoi(e) != 0;
    }
#ifdef GLES_HOST_EGL
    on = 0;   /* the context stays current across the wait, so no other thread may be let at it */
#endif
    if (!on || gles_mu_depth != 1) return false;
    gles_mu_depth = 0;
    pthread_mutex_unlock(&gles_mu);
    return true;
}

void gles_mu_retake(bool dropped)
{
    if (!dropped) return;
    gles_mu_take();
    gles_mu_depth = 1;
}

bool gles_native_begin(void) { return false; } /* no BQL to drop */
void gles_native_end(bool unlocked) { (void)unlocked; }
bool gles_guest_fault_pending(void) { return false; }

int gles_guest_rw(CPUState *cpu, vaddr va, void *buf, size_t len, bool write)
{
    return gles_compat_rw(cpu, va, buf, len, write);
}

bool guest_rw_ram(CPUState *cpu, vaddr va, uint8_t *buf, size_t len, bool write)
{
    return gles_compat_rw(cpu, va, buf, len, write) == 0;
}

/* ---- dirty pages (gles_compat.h): which host pages changed since the renderer last looked ----
 * With assume_dirty (the default) every surface page counts as written at every look, so a bound
 * IOSurface texture is re-read from guest memory at each draw that samples it: always correct, and
 * slow for big layers. Once the integrator reports guest writes (gles_ios_mark_written, e.g. from
 * IOSurfaceUnlock or a write-protect fault), turn assume_dirty off. */
static bool gles_assume_dirty = true;
static GHashTable *gles_dirty_pages;

bool gles_compat_page_dirty(ram_addr_t page)
{
    if (gles_assume_dirty) return true;
    return gles_dirty_pages && g_hash_table_contains(gles_dirty_pages, GSIZE_TO_POINTER(page >> TARGET_PAGE_BITS));
}

void gles_compat_page_clean(ram_addr_t start, size_t len)
{
    if (gles_assume_dirty || !gles_dirty_pages || !len) return;
    for (ram_addr_t p = start >> TARGET_PAGE_BITS; p <= (start + len - 1) >> TARGET_PAGE_BITS; p++) {
        g_hash_table_remove(gles_dirty_pages, GSIZE_TO_POINTER(p));
    }
}

void gles_ios_set_assume_dirty(bool on)
{
    gles_mu_lock();
    gles_assume_dirty = on;
    gles_mu_unlock();
}

void gles_ios_mark_written(const void *host, size_t len)
{
    if (!len) return;
    gles_mu_lock();
    if (!gles_dirty_pages) gles_dirty_pages = g_hash_table_new(g_direct_hash, g_direct_equal);
    uintptr_t a = (uintptr_t)host;
    for (uintptr_t p = a >> TARGET_PAGE_BITS; p <= (a + len - 1) >> TARGET_PAGE_BITS; p++) {
        g_hash_table_add(gles_dirty_pages, GSIZE_TO_POINTER(p));
    }
    gles_mu_unlock();
}

/* ---- the call, as guest-gles.c runs it ---- */
#define GLES_MAX_SLOTS (GLES_OP_BASE + 16)
#define GLES_MAX_ARGS 12
static uint64_t gles_slot_calls[GLES_MAX_SLOTS];
static uint64_t gles_total_calls, gles_bad_slots;

static void gles_trace_call(CPUState *cpu, uint32_t slot, uint32_t ctx, uint32_t argc, const uint32_t *args, int64_t r);

static int64_t gles_run_batch(CPUState *cpu, qc_gles_args_t *a)
{
    static uint32_t buf[GLES_BATCH_MAX_WORDS];
    uint32_t n = a->args[1], i = 0;

    if (a->argc != 2 || n > GLES_BATCH_MAX_WORDS ||
        gles_guest_rw(cpu, a->args[0], (uint8_t *)buf, n * 4, 0) != 0) {
        gles_bad_slots++;
        gles_host_refuse("bad-call:batch");
        return -1;
    }
    while (i < n) {
        uint32_t slot = buf[i] & 0xffff, argc = buf[i] >> 16;
        uint32_t args[GLES_MAX_ARGS] = { 0 };
        if (argc > GLES_MAX_ARGS || argc > n - i - 1 || slot >= GLES_OP_BASE) {
            gles_bad_slots++;
            gles_host_refuse("bad-call:batch-record");
            return -1;
        }
        memcpy(args, &buf[i + 1], argc * sizeof(uint32_t));
        gles_slot_calls[slot]++;
        gles_total_calls++;
        gles_trace_call(cpu, slot, a->ctx, argc, args, gles_host_call(cpu, slot, a->ctx, argc, args));
        i += 1 + argc;
    }
    return 0;
}

/* ---- native contexts per guest task ----
 * A guest process that dies without DELETE_CONTEXT (SIGKILL from SpringBoard or jetsam, a crash) used to leave
 * its host contexts and sharegroups (textures, renderbuffers, buffers: ~1.6 GB for Epic Citadel) alive until
 * the host process ended. Each handle remembers the address space (CPUState.opaque, one per task) that made
 * it; gles_ios_drop_owner queues a dead task's space and the next call (gles_ios_call, under gles_mu, on a
 * guest GL thread, so after the app's GL gate on iOS) deletes what it still owns, contexts before
 * sharegroups, as if the task had sent the deletes itself. Queued, not done at once: task death runs under
 * the kernel's lock, possibly while the iOS app is inactive (no GL allowed). A space reused by a new task
 * is safe: its first call runs the queued drop before anything new is created. */
typedef struct { uint32_t handle; bool group; void *owner; } GlesOwned;
static GlesOwned *gles_owned;
static size_t gles_owned_n, gles_owned_cap;
static pthread_mutex_t gles_dead_mu = PTHREAD_MUTEX_INITIALIZER;
static void **gles_dead;              /* queued dead owners (under gles_dead_mu) */
static size_t gles_dead_n, gles_dead_cap;
static volatile int gles_dead_pending;

static void gles_owned_add(uint32_t handle, bool group, void *owner)
{
    if (gles_owned_n == gles_owned_cap) {
        size_t cap = gles_owned_cap ? gles_owned_cap * 2 : 64;
        GlesOwned *p = realloc(gles_owned, cap * sizeof *p);
        if (!p) return;
        gles_owned = p; gles_owned_cap = cap;
    }
    gles_owned[gles_owned_n++] = (GlesOwned){ handle, group, owner };
}

static void gles_owned_remove(uint32_t handle)
{
    for (size_t i = 0; i < gles_owned_n; i++)
        if (gles_owned[i].handle == handle) { gles_owned[i] = gles_owned[--gles_owned_n]; return; }
}

/* Track the lifecycle ops (never batched: their slots are >= GLES_OP_BASE). */
static void gles_owned_note(CPUState *cpu, uint32_t slot, uint32_t ctx, const uint32_t *args, uint32_t argc, int64_t r)
{
    if ((slot == GLES_OP_NEW_SHAREGROUP || slot == GLES_OP_NEW_CONTEXT) && r > 0)
        gles_owned_add((uint32_t)r, slot == GLES_OP_NEW_SHAREGROUP, cpu ? cpu->opaque : NULL);
    else if (slot == GLES_OP_DELETE_CONTEXT && r == 0) gles_owned_remove(ctx);
    else if (slot == GLES_OP_DELETE_SHAREGROUP && r == 0 && argc >= 1) gles_owned_remove(args[0]);
}

/* Under gles_mu. */
static void gles_drop_dead(void)
{
    if (!gles_dead_pending) return;
#ifdef GLES_HOST_EGL
    gles_host_thread_release();   /* deleting starts with no context current: not with one this thread kept */
#endif
    pthread_mutex_lock(&gles_dead_mu);
    void **dead = gles_dead;
    size_t n = gles_dead_n;
    gles_dead = NULL; gles_dead_n = gles_dead_cap = 0;
    gles_dead_pending = 0;
    pthread_mutex_unlock(&gles_dead_mu);
    for (size_t d = 0; d < n; d++) {
        unsigned nctx = 0, ngrp = 0;
        CPUState none = { dead[d], NULL, NULL };   /* the lifecycle ops never touch guest memory */
        for (int pass = 0; pass < 2; pass++)       /* contexts first: each holds a ref on its sharegroup */
            for (size_t i = 0; i < gles_owned_n;) {
                GlesOwned o = gles_owned[i];
                if (o.owner != dead[d] || o.group != (pass == 1)) { i++; continue; }
                gles_owned[i] = gles_owned[--gles_owned_n];
                uint32_t h = o.handle;
                if (o.group) { gles_host_call(&none, GLES_OP_DELETE_SHAREGROUP, 0, 1, &h); ngrp++; }
                else { gles_host_call(&none, GLES_OP_DELETE_CONTEXT, h, 0, NULL); nctx++; }
            }
        if (nctx || ngrp) fprintf(stderr, "[gles] dead task: dropped %u contexts, %u sharegroups\n", nctx, ngrp);
    }
    free(dead);
}

void gles_ios_drop_owner(void *owner)
{
    if (!owner) return;
    pthread_mutex_lock(&gles_dead_mu);
    if (gles_dead_n == gles_dead_cap) {
        size_t cap = gles_dead_cap ? gles_dead_cap * 2 : 16;
        void **p = realloc(gles_dead, cap * sizeof *p);
        if (!p) { pthread_mutex_unlock(&gles_dead_mu); return; }
        gles_dead = p; gles_dead_cap = cap;
    }
    gles_dead[gles_dead_n++] = owner;
    gles_dead_pending = 1;
    pthread_mutex_unlock(&gles_dead_mu);
}

/* Diagnostic, off unless PURPLISH_GL_TRACE=1 (read once). Then, on demand: while $HOME/Documents/gltrace exists (checked every 4096 calls; devicectl can put it
 * there), the next 8000 calls of every context go to Documents/gltrace.log (id, name, ctx, args, result),
 * then the trigger file is removed. Under gles_mu. */
static FILE *gles_tr_f;
unsigned gles_host_debug_error(void);   /* gles-host.c */
static unsigned gles_tr_left;
static uint64_t gles_tr_tick;
static bool gles_tr_tex;
static int gles_tr_on = -1;
/* PURPLISH_GL_TRACE=1: the on-demand call trace here and gles-host.c's extra refusal logging. */
bool gles_trace_enabled(void)
{
    if (gles_tr_on < 0) {
        const char *e = getenv("PURPLISH_GL_TRACE");
        gles_tr_on = e ? atoi(e) : 0;
    }
    return gles_tr_on;
}
/* Set by the integrator (native/main.cpp): the calling guest thread's pc, lr and r7 frame chain, for a trace line. */
void (*gles_trace_where)(FILE *f);
static void gles_trace_poll(void)
{
    if (gles_tr_left || (++gles_tr_tick & 4095) || !gles_trace_enabled()) return;
    const char *home = getenv("HOME");
    char trig[1024], out[1024];
    if (!home) return;
    snprintf(trig, sizeof trig, "%s/Documents/gltrace", home);
    if (access(trig, F_OK) != 0) return;
    snprintf(out, sizeof out, "%s/Documents/gltrace.log", home);
    if (!gles_tr_f) gles_tr_f = fopen(out, "a");
    if (!gles_tr_f) return;
    /* A trigger file holding "tex": only texture, pixel-store, framebuffer and object create/delete calls,
     * flushed per line, up to 200000 of them (a whole game round). */
    char mode[16] = { 0 };
    FILE *t = fopen(trig, "r");
    if (t) { if (!fgets(mode, sizeof mode, t)) mode[0] = 0; fclose(t); }
    gles_tr_tex = strncmp(mode, "tex", 3) == 0;
    unlink(trig);
    fprintf(gles_tr_f, "==== trace start (%llu calls in)%s\n", (unsigned long long)gles_tr_tick, gles_tr_tex ? " tex" : "");
    gles_tr_left = gles_tr_tex ? 200000 : 8000;
}
static bool gles_trace_tex_slot(const char *n)
{
    return strstr(n, "Tex") || strstr(n, "Framebuffer") || strstr(n, "Renderbuffer") || strstr(n, "Pixel") ||
           strstr(n, "Delete") || strstr(n, "Gen") || strstr(n, "Copy") || strstr(n, "Mipmap") || !strcmp(n, "?") ||
           strstr(n, "Finish");
}
static void gles_trace_call(CPUState *cpu, uint32_t slot, uint32_t ctx, uint32_t argc, const uint32_t *args, int64_t r)
{
    if (!gles_tr_left || !gles_tr_f) return;
    if (gles_tr_tex && !gles_trace_tex_slot(gles_id_name(slot))) return;
    fprintf(gles_tr_f, "%08x %4u %-28s", ctx, slot, gles_id_name(slot));
    for (uint32_t i = 0; i < argc && i < 10; i++) fprintf(gles_tr_f, " %x", args[i]);
    fprintf(gles_tr_f, " -> %lld", (long long)r);
    if (gles_tr_on > 1) {   /* PURPLISH_GL_TRACE=2: name the call the driver refuses (the guest's glGetError then misses it) */
        unsigned e = gles_host_debug_error();
        if (e) fprintf(gles_tr_f, " GLERROR 0x%x", e);
    }
    const char *nm = gles_id_name(slot);
    if (argc >= 2 && args[1] && args[0] && (strstr(nm, "glGen") || strstr(nm, "glDelete"))) {
        uint32_t ids[8] = { 0 }, n = args[0] < 8 ? args[0] : 8;
        if (gles_guest_rw(cpu, args[1], ids, n * 4, false) == 0) {
            fprintf(gles_tr_f, " names");
            for (uint32_t i = 0; i < n; i++) fprintf(gles_tr_f, " %u", ids[i]);
        }
    }
    if (gles_tr_tex && gles_trace_where && strstr(nm, "glDelete")) gles_trace_where(gles_tr_f);
    fputc('\n', gles_tr_f);
    if (gles_tr_tex) fflush(gles_tr_f);
    if (!--gles_tr_left) { fprintf(gles_tr_f, "==== trace end\n"); fflush(gles_tr_f); }
}

#ifdef GLES_HOST_EGL
/* PURPLISH_GL_THREADS=1: how often guests move a context between threads. EAGL lets them; EGL does not while
 * the context is still current elsewhere, which is why the bridge lets go after each call. Prints a line at a
 * context's first call, at moves 1, 2, 4, 8... and every 16384 calls. Under gles_mu. */
static void gles_threads_note(uint32_t ctx)
{
    static int on = -1;
    static struct { uint32_t ctx; pthread_t thread; uint64_t calls, moves; } seen[256];
    static unsigned contexts, contexts_moved;
    static uint64_t calls, moves;
    if (on < 0) {
        const char *e = getenv("PURPLISH_GL_THREADS");
        on = e && atoi(e) != 0;
    }
    if (!on || !ctx) return;
    unsigned i = 0;
    while (i < contexts && seen[i].ctx != ctx) i++;
    if (i == sizeof seen / sizeof seen[0]) return;
    pthread_t self = pthread_self();
    calls++;
    if (i == contexts) {
        seen[i].ctx = ctx;
        seen[i].thread = self;
        contexts++;
        fprintf(stderr, "[gles-threads] context %08x first used on thread %lx\n", ctx, (unsigned long)self);
    }
    seen[i].calls++;
    if (!pthread_equal(seen[i].thread, self)) {
        seen[i].thread = self;
        if (!seen[i].moves++) contexts_moved++;
        moves++;
        if (!(seen[i].moves & (seen[i].moves - 1)))
            fprintf(stderr, "[gles-threads] context %08x move %" PRIu64 " after %" PRIu64 " calls, now thread %lx\n",
                    ctx, seen[i].moves, seen[i].calls, (unsigned long)self);
    }
    if (!(calls & 16383))
        fprintf(stderr, "[gles-threads] total: %" PRIu64 " calls, %u contexts, %u of them moved, %" PRIu64 " moves\n",
                calls, contexts, contexts_moved, moves);
}
#endif

static int64_t gles_handle_call(CPUState *cpu, qc_gles_args_t *a)
{
    gles_trace_poll();
    gles_drop_dead();
#ifdef GLES_HOST_EGL
    gles_threads_note(a->ctx);
#endif
#ifdef GLES_HOST_EGL
    /* As gles_drop_dead: making and deleting contexts starts with none current. */
    if (a->slot >= GLES_OP_NEW_SHAREGROUP && a->slot <= GLES_OP_DELETE_CONTEXT) gles_host_thread_release();
#endif
    if (a->slot == GLES_OP_BATCH) return gles_run_batch(cpu, a);
    if (a->slot >= GLES_MAX_SLOTS) {
        gles_bad_slots++;
        gles_host_refuse("bad-call:slot");
        return -1;
    }
    gles_slot_calls[a->slot]++;
    gles_total_calls++;
    if (gles_slot_calls[a->slot] == 1 && getenv("IT_GLES_VERBOSE")) {
        fprintf(stderr, "[gles] slot %u (%s) first call: ctx=0x%08x argc=%u spill=0x%08x args %08x %08x %08x %08x\n",
                a->slot, gles_id_name(a->slot), a->ctx, a->argc, a->spill,
                a->args[0], a->args[1], a->args[2], a->args[3]);
    }
    uint32_t args[GLES_MAX_ARGS] = { 0 };
    uint32_t argc = a->argc;
    if (argc > GLES_MAX_ARGS) {
        gles_bad_slots++;
        gles_host_refuse("bad-call:argc:%u", a->slot);
        return -1;
    }
    if (argc <= QC_GLES_INLINE_ARGS) {
        memcpy(args, a->args, argc * sizeof(uint32_t));
    } else {
        if (!a->spill) {
            gles_host_refuse("bad-call:no-spill:%u", a->slot);
            return -1;
        }
        if (gles_guest_rw(cpu, a->spill, args, argc * sizeof(uint32_t), false) != 0) {
            gles_host_refuse("guest-read:spill:%u", a->slot);
            return -1;
        }
    }
    int64_t r = gles_host_call(cpu, a->slot, a->ctx, argc, args);
    gles_trace_call(cpu, a->slot, a->ctx, argc, args, r);
    if (a->slot >= GLES_OP_NEW_SHAREGROUP && a->slot <= GLES_OP_DELETE_CONTEXT) gles_owned_note(cpu, a->slot, a->ctx, args, argc, r);
    return r;
}

/* Swap-time writeback (lazy flush): the calling task's contexts write back their dirty surfaces at `base`.
 * Only this task's contexts: another task's surface at the same address lives in other memory. */
int gles_host_writeback_ctx(CPUState *cpu, uint32_t ctx, uint32_t base);
void gles_host_set_lazy_flush(bool on);
void gles_host_set_framebuffer_fetch(bool on);
int gles_ios_writeback(struct CPUState *cpu, uint32_t base)
{
    int n = 0;
    gles_mu_lock();
#ifdef GLES_HOST_EGL
    gles_host_thread_release();
#endif
    for (size_t i = 0; i < gles_owned_n; i++) {
        if (gles_owned[i].group || gles_owned[i].owner != cpu->opaque) continue;
        int r = gles_host_writeback_ctx(cpu, gles_owned[i].handle, base);
        if (r > 0) n++;
    }
    gles_mu_unlock();
    return n;
}
void gles_ios_set_lazy_flush(bool on) { gles_host_set_lazy_flush(on); }
void gles_ios_set_framebuffer_fetch(bool on) { gles_host_set_framebuffer_fetch(on); }

int64_t qc_handle_gles(CPUState *cpu, qc_gles_args_t *a)
{
    gles_mu_lock();
    int64_t r = gles_handle_call(cpu, a);
    gles_mu_unlock();
    return r;
}

int64_t gles_ios_call(struct CPUState *cpu, const void *gles_args32)
{
    qc_gles_args_t a;
    QEMU_BUILD_BUG_ON(sizeof(a) != 32);
    memcpy(&a, gles_args32, sizeof(a));
    return qc_handle_gles(cpu, &a);
}

/* guest-package.c's QC_GLES_HELLO: protocol 1 (GUEST_GLES_PROTO); flags 0x100 verbose, 0x200 debug
 * are qemu-ios's GLES_HELLO_VERBOSE / _DEBUG (guest-package.h), offered only when asked for. */
int64_t gles_ios_hello(uint32_t proto, uint64_t name_table)
{
    static bool said;
    if (!said || proto != 1 || name_table != GLES_NAMES_VERSION) {
        said = true;
        fprintf(stderr, "[gles] shim hello: protocol %u, name table %08" PRIx64 " (host: 1, %08x)%s\n",
                proto, name_table, GLES_NAMES_VERSION,
                proto != 1 ? " -- PROTOCOL MISMATCH" :
                name_table != GLES_NAMES_VERSION ? " -- the shim was built from another table" : "");
    }
    return 1;
}

void gles_ios_reset(void)
{
    gles_mu_lock();
#ifdef GLES_HOST_EGL
    gles_host_thread_release();
#endif
    gles_host_reset();
    gles_owned_n = 0;   /* every native context is gone */
    gles_mu_unlock();
}

void gles_ios_dump_stats(void)
{
    gles_mu_lock();
    fprintf(stderr, "[gles] %" PRIu64 " calls total, %" PRIu64 " bad slots\n", gles_total_calls, gles_bad_slots);
    for (unsigned i = 0; i < GLES_MAX_SLOTS; i++) {
        if (gles_slot_calls[i]) {
            fprintf(stderr, "[gles]   slot %4u %-32s %" PRIu64 "\n", i, gles_id_name(i), gles_slot_calls[i]);
        }
    }
    gles_mu_unlock();
}

void gles_ios_set_trace(bool on) { gles_compat_trace = on; }
