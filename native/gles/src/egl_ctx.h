/*
 * EGL contexts for the ES-host GL bridge off Apple, as plain C; the EGL twin of eagl_ctx.h.
 * Implemented by T17 (src/egl_ctx.cpp). Handles are opaque; release each +1 with gles_egl_release.
 * A context may be current on ONE thread at a time (unlike EAGL). A guest thread keeps its own between calls
 * (gles_egl_keep); making one current or releasing one waits for the thread that keeps a context of its
 * sharegroup to let go. Every other user of a context releases it when the bridge's lock is released.
 * Errors: NULL / false, details logged.
 *
 * License: GPL-2.0-or-later (links against qemu-ios's gles-host.c; see vendor/COPYING).
 */
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* A new context: ES 3 when es2 (an ES 2.0 guest), else ES 1.1. sharegroup: one returned earlier for a
 * context of the same API, or NULL. On success returns the context and, if sharegroup_out, the
 * retained sharegroup it is in. Initialises EGL on first use. NULL on failure. An ES 1.1 context is the
 * driver's, or an ES 3 one under the layer of es1_gl.h (egl_ctx.cpp's es1_mode). */
void *gles_egl_create(bool es2, void *sharegroup, void **sharegroup_out);
/* On this thread; NULL releases (which flushes). False: the context is lost (every later call on it
 * fails too), or EGL refused it. */
bool gles_egl_set_current(void *ctx);
void *gles_egl_get_current(void);       /* this thread's, not retained */
void gles_egl_release_thread(void);     /* before a thread that used GL exits (eglReleaseThread); also run at thread exit */
void gles_egl_release(void *obj);       /* a context or a sharegroup */
bool gles_egl_current_es1(void);        /* this thread's context is an ES 1.1 one */
bool gles_egl_current_es3(void);        /* it is an ES 3 one, also an ES 1.1 guest's under the layer */
/* This thread's context takes BGRA texels into GL_RGBA storage (APPLE_texture_format_BGRA8888, tried, not only
 * listed). When not, the bridge swaps red and blue itself on upload. */
bool gles_egl_bgra_in_rgba(void);

/* Whether ES1 guests get contexts (decided once, on the first ask or ES 1.1 context). When not, they are
 * refused when the guest makes them, as an unsupported API. PURPLISH_GL_ES1=0 says no. */
bool gles_egl_es1(void);
/* The bridge is releasing its lock: whether this thread keeps its current context (see egl_ctx.cpp). If so,
 * cpu/gl_hold.h's release lets it go later. PURPLISH_GL_EGL_KEEP=0: never. */
bool gles_egl_keep(void);
/* This thread lets go of its context, if it has one (vendor/gles-host-eagl2.c.inc). Needs no lock. */
void gles_host_thread_release(void);
/* The one GL device of a host whose contexts share its state (Windows; elsewhere these do nothing). All GL is done
 * holding it. Taking it binds this thread's context again if another has been bound since. Nests. */
void gles_egl_device_lock(void);
void gles_egl_device_unlock(void);
/* Around a wait for another thread that needs the device: lets all of this thread's hold go, and takes it back. */
int gles_egl_device_leave(void);
void gles_egl_device_back(int depth);
/* eglGetProcAddress, for extension functions; NULL before the first context if EGL will not start. */
void *gles_egl_proc(const char *name);

/* Shareable render-target storage (plug-in point: Android AHardwareBuffer, Linux dma-buf). Off: surfaces()
 * is false, create returns NULL, and the bridge presents with glReadPixels. An implementation keeps the
 * IOSurface rules: 4 bytes a pixel in B,G,R,A order, first row in memory = GL's row 0, lock returns the
 * base with the stride create reported. */
bool gles_egl_surfaces(void);
void *gles_egl_surface_create(uint32_t width, uint32_t height, size_t *stride);
bool gles_egl_tex_surface(void *surface, uint32_t target, uint32_t internal, uint32_t width, uint32_t height);
uint8_t *gles_egl_surface_lock(void *surface, bool readonly);
void gles_egl_surface_unlock(void *surface, bool readonly);

#ifdef __cplusplus
}
struct gles_egl_device_yield {
    int depth = gles_egl_device_leave();
    gles_egl_device_yield() = default;
    gles_egl_device_yield(const gles_egl_device_yield&) = delete;
    ~gles_egl_device_yield() { gles_egl_device_back(depth); }
};
#endif
