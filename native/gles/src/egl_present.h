/*
 * Presents finished off the guest's thread, on an EGL host. The bridge has no storage it can share with the guest
 * (egl_ctx.h gles_egl_surfaces), so a frame gets into the drawable's memory with glReadPixels, and the presenting
 * guest thread used to wait for the GPU and then for the copy: about 3 ms of each frame on a Pixel 10. A device's
 * present returns at once. Here the bridge copies the frame on the GPU into a texture of its own and hands that over;
 * one worker thread, with a context of its own in the sharegroup, waits for the GPU and reads the pixels into the
 * surface's memory, which the job holds (gles_host.h GuestMemory::hold).
 *
 * Whoever reads a surface's memory must see the frame, as if the present had waited: gles_ios_settle returns once all
 * presents made before the call are in memory. It is called by a GL call of any task but the one that presented last
 * (before the bridge's lock, so the wait does not hold up the game), by the bridge's own reads of surface memory, and
 * in gfx/ by a surface's lock, the display's swap and the scaler.
 *
 * While the display can draw a frame from the GPU (gfx/gpu_frame.h) the read-back waits until such a reader comes, and
 * is dropped when a new frame for the same memory comes first. PURPLISH_GL_KEEP=0: always read back; 2: the display
 * compares its picture with a read-back.
 *
 * The worker takes no lock but its own and the surface table's (when it gives the hold back), so waiting for it is
 * allowed anywhere except under gfx::Gfx::mu.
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

typedef struct GLESPresentJob {
    uint32_t texture;               /* of the current context's sharegroup: the frame, its top row first */
    uint32_t width, height;
    uint8_t *pixels;                /* B,G,R,A, `stride` bytes a row; inside `hold` */
    uint32_t stride;
    void *hold;
    void (*unhold)(void *hold);
    uint8_t *check;                 /* malloc'ed, or NULL: the same frame read the old way, bottom row first; compared */
    const void *owner;              /* the presenting task */
    void *slot;                     /* gles_egl_frame_slot's for `texture`, or NULL: read back at once */
} GLESPresentJob;

/* May frames stay on the GPU now? */
bool gles_egl_frames_kept(void);
/* A texture of the current context as a place for frames (NULL: the host cannot share it); whether a frame in it is
 * still wanted; and the texture is about to be deleted. */
void *gles_egl_frame_slot(uint32_t texture);
bool gles_egl_frame_slot_busy(void *slot);
void gles_egl_frame_slot_drop(void *slot);
/* The memory at `pixels` is about to get other contents, all of it: a frame kept for it is dropped. */
void gles_egl_frame_overwritten(const uint8_t *pixels);

/* The current context's work so far, then the job. False: not taken (nothing changed), present by readback. */
bool gles_egl_present_later(const GLESPresentJob *job);
/* How many jobs were taken, and whether number `n` (from 1) is done. */
uint64_t gles_egl_presents_taken(void);
bool gles_egl_present_done(uint64_t n);
/* Until every job taken before the call is done. Keeps the caller's GL context. */
void gles_egl_presents_settle(void);
/* The same for a caller outside the bridge's lock, which lets go of the context it keeps first; `opaque`: only if
 * another task than this one presented last (NULL: always). */
void gles_ios_settle_for(const void *opaque);
void gles_ios_settle(void);
/* Before `worker` (gles_egl_worker_context's) goes away. */
void gles_egl_presents_forget(void *worker);
/* Worker time and callers' waiting time since the last call, for the profile line. */
void gles_egl_presents_stats(uint64_t *work_ns, uint64_t *wait_ns);

/* egl_ctx.cpp: an ES 3 context for the worker in the current context's sharegroup, made once for the group (NULL when
 * there is none), and making it current on the worker's thread (NULL: none). */
void *gles_egl_worker_context(void);
bool gles_egl_worker_current(void *worker);

#ifdef __cplusplus
}
#endif
