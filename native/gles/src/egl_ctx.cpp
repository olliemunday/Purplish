// T03 stub for egl_ctx.h. Owner: T17.
#include "egl_ctx.h"
#include "plat/linux/stub.h"

void* gles_egl_create(bool, void*, void**) { PLAT_STUB_ONCE("T17"); return nullptr; }
bool gles_egl_set_current(void*) { return false; }
void* gles_egl_get_current(void) { return nullptr; }
void gles_egl_release_thread(void) {}
void gles_egl_release(void*) {}
void* gles_egl_surface_create(uint32_t, uint32_t, size_t*) { return nullptr; }
bool gles_egl_tex_surface(void*, uint32_t, uint32_t, uint32_t, uint32_t) { return false; }
uint8_t* gles_egl_surface_lock(void*, bool) { return nullptr; }
void gles_egl_surface_unlock(void*, bool) {}
