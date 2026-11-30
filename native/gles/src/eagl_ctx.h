/*
 * EAGL contexts for the ES-host GL bridge on iOS (vendor/gles-host-eagl2.c.inc), as plain C.
 * Objects are retained Objective-C objects passed as void * (CFBridgingRetain); release with
 * gles_eagl2_release. Each call runs in its own autorelease pool: callers are plain pthreads.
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

/* A new EAGLContext: ES 3 when es2 (an ES 2.0 guest), else ES 1.1. sharegroup: a retained
 * EAGLSharegroup of a context of the same API, or NULL for a new one. On success returns the
 * retained context and, if sharegroup_out, the retained sharegroup it is in. NULL on failure. */
void *gles_eagl2_create(bool es2, void *sharegroup, void **sharegroup_out);
/* [EAGLContext setCurrentContext:ctx] on this thread (ctx may be NULL). */
bool gles_eagl2_set_current(void *ctx);
void gles_eagl2_release(void *obj);

/* Render-target storage the CPU can read without glReadPixels (gles-host.c, gles_surface_ios_*).
 * A new 'BGRA' IOSurface, +1 retained (release with gles_eagl2_release); *stride = its bytes per row. */
void *gles_eagl2_iosurface_create(uint32_t width, uint32_t height, size_t *stride);
/* The texture bound at `target` in the current context takes the IOSurface as its storage
 * (internal format RGBA, format BGRA_EXT, unsigned byte). */
bool gles_eagl2_tex_iosurface(void *surface, uint32_t target, uint32_t internal, uint32_t width, uint32_t height);
/* IOSurfaceLock/Unlock; lock returns the base address or NULL. */
uint8_t *gles_eagl2_iosurface_lock(void *surface, bool readonly);
void gles_eagl2_iosurface_unlock(void *surface, bool readonly);

#ifdef __cplusplus
}
#endif
