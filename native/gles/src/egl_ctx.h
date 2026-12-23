/*
 * EGL contexts for the ES-host GL bridge off Apple, as plain C; the EGL twin of eagl_ctx.h.
 * Implemented by T17 (src/egl_ctx.cpp). Handles are opaque; release each +1 with gles_egl_release.
 * A context may be current on ONE thread at a time (unlike EAGL): making it current elsewhere fails
 * until it is released there. Errors: NULL / false, details logged.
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
 * retained sharegroup it is in. Initialises EGL on first use. NULL on failure. */
void *gles_egl_create(bool es2, void *sharegroup, void **sharegroup_out);
bool gles_egl_set_current(void *ctx);   /* on this thread; NULL releases */
void *gles_egl_get_current(void);       /* this thread's, not retained */
void gles_egl_release_thread(void);     /* before a thread that used GL exits (eglReleaseThread) */
void gles_egl_release(void *obj);

/* Shareable render-target storage (plug-in point, Android AHardwareBuffer). Linux: create returns NULL
 * and the caller falls back to glReadPixels. */
void *gles_egl_surface_create(uint32_t width, uint32_t height, size_t *stride);
bool gles_egl_tex_surface(void *surface, uint32_t target, uint32_t internal, uint32_t width, uint32_t height);
uint8_t *gles_egl_surface_lock(void *surface, bool readonly);
void gles_egl_surface_unlock(void *surface, bool readonly);

#ifdef __cplusplus
}
#endif
